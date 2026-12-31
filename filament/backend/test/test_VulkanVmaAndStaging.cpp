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
#include "Skip.h"
#include "Workarounds.h"

#include "vulkan/utils/Conversion.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanMemory.h"
#include "vulkan/VulkanSmallImagePool.h"
#include "vulkan/VulkanStagePool.h"
#include "vulkan/VulkanTexture.h"

#include <backend/BufferDescriptor.h>
#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

struct VmaStagingTestPeer {
    static VmaAllocator allocator(VulkanDriver const& driver) noexcept {
        return driver.mAllocator;
    }

    static VulkanContext& context(VulkanDriver& driver) noexcept {
        return driver.mContext;
    }

    static VulkanSmallImagePool const& smallImagePool(VulkanDriver const& driver) noexcept {
        return driver.mSmallImagePool;
    }

    static VulkanStagePool& stagePool(VulkanDriver& driver) noexcept {
        return driver.mStagePool;
    }

    static size_t freeStageImageCount(VulkanDriver const& driver) noexcept {
        return driver.mStagePool.mFreeImages.size();
    }

    static VulkanStageImage const* singleFreeStageImage(VulkanDriver const& driver) noexcept {
        if (driver.mStagePool.mFreeImages.size() != 1) {
            return nullptr;
        }
        return *driver.mStagePool.mFreeImages.begin();
    }

    static bool anyStageHasNullMapping(VulkanDriver const& driver) noexcept {
        for (auto const& [remaining, stage] : driver.mStagePool.mStages) {
            if (stage->mapping() == nullptr) {
                return true;
            }
        }
        return false;
    }

    static size_t stageCount(VulkanDriver const& driver) noexcept {
        return driver.mStagePool.mStages.size();
    }

    static void setStageImageTilingOverride(VulkanDriver& driver, VkFormat format,
            VkImageTiling tiling) {
        driver.mStagePool.mStageImageTilings[format] = tiling;
    }

    static void clearStageImageTilingCache(VulkanDriver& driver) {
        driver.mStagePool.mStageImageTilings.clear();
    }

    static void advanceStagePoolFrame(VulkanDriver& driver) noexcept {
        ++driver.mStagePool.mCurrentFrame;
    }

    static VkBool32 getMaintenance4(VulkanContext const& ctx) noexcept {
        return ctx.mMaintenance4Features.maintenance4;
    }

    static void setMaintenance4(VulkanContext& ctx, VkBool32 value) noexcept {
        ctx.mMaintenance4Features.maintenance4 = value;
    }

    static void setUnifiedMemoryArchitecture(VulkanContext& ctx, bool value) noexcept {
        ctx.mIsUnifiedMemoryArchitecture = value;
    }

    static VmaAllocation textureAllocation(VulkanDriver& driver,
            Handle<HwTexture> handle) noexcept {
        auto tex = fvkmemory::resource_ptr<VulkanTexture>::cast(&driver.mResourceManager, handle);
        return tex ? tex->mState->mTextureImageAllocation : VK_NULL_HANDLE;
    }
};

namespace {

std::string buildVmaStatsString(VmaAllocator allocator) {
    char* raw = nullptr;
    vmaBuildStatsString(allocator, &raw, VK_TRUE);
    std::string result = raw ? std::string(raw) : std::string();
    if (raw) {
        vmaFreeStatsString(allocator, raw);
    }
    return result;
}

uint64_t totalVmaBlockBytes(VmaAllocator allocator) {
    VmaTotalStatistics stats = {};
    vmaCalculateStatistics(allocator, &stats);
    return stats.total.statistics.blockBytes;
}

struct Maintenance4HookState {
    PFN_vkGetDeviceImageMemoryRequirementsKHR realFn = nullptr;
    uint32_t callCount = 0;
};

Maintenance4HookState gMaintenance4Hook;

VKAPI_ATTR void VKAPI_CALL hookedGetDeviceImageMemoryRequirementsKHR(VkDevice device,
        VkDeviceImageMemoryRequirements const* pInfo, VkMemoryRequirements2* pMemoryRequirements) {
    ++gMaintenance4Hook.callCount;
    gMaintenance4Hook.realFn(device, pInfo, pMemoryRequirements);
}

struct ScopedMaintenance4Hook {
    ScopedMaintenance4Hook() {
        gMaintenance4Hook.realFn = bluevk::vkGetDeviceImageMemoryRequirementsKHR;
        gMaintenance4Hook.callCount = 0;
        if (gMaintenance4Hook.realFn != nullptr) {
            bluevk::vkGetDeviceImageMemoryRequirementsKHR =
                    hookedGetDeviceImageMemoryRequirementsKHR;
        }
    }
    ~ScopedMaintenance4Hook() {
        bluevk::vkGetDeviceImageMemoryRequirementsKHR = gMaintenance4Hook.realFn;
        gMaintenance4Hook.realFn = nullptr;
    }
    uint32_t count() const noexcept { return gMaintenance4Hook.callCount; }
};

// Fake Vulkan memory properties for testing VulkanSmallImagePool's UMA probe logic.
struct FakeUmaMemPropsState {
    VkPhysicalDeviceMemoryProperties memProps = {};
};

FakeUmaMemPropsState gFakeUmaMemProps;

VKAPI_ATTR void VKAPI_CALL fakeGetPhysicalDeviceMemoryProperties(VkPhysicalDevice,
        VkPhysicalDeviceMemoryProperties* pMemoryProperties) {
    *pMemoryProperties = gFakeUmaMemProps.memProps;
}

VKAPI_ATTR void VKAPI_CALL fakeGetImageMemoryRequirements(VkDevice, VkImage,
        VkMemoryRequirements* pMemoryRequirements) {
    pMemoryRequirements->size = 4096;
    pMemoryRequirements->alignment = 4096;
    pMemoryRequirements->memoryTypeBits = 0x3u;
}

VKAPI_ATTR void VKAPI_CALL fakeGetBufferMemoryRequirements(VkDevice, VkBuffer,
        VkMemoryRequirements* pMemoryRequirements) {
    pMemoryRequirements->size = 1024;
    pMemoryRequirements->alignment = 256;
    pMemoryRequirements->memoryTypeBits = 0x3u;
}

std::vector<uint8_t> makePatternPixels(uint32_t width, uint32_t height, uint32_t depth,
        uint32_t salt) {
    std::vector<uint8_t> data(size_t(width) * height * depth * 4);
    for (uint32_t z = 0; z < depth; ++z) {
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                size_t const idx = ((size_t(z) * height + y) * width + x) * 4;
                data[idx + 0] = uint8_t((x * 7u + y * 13u + z * 41u + salt) & 0xFFu);
                data[idx + 1] = uint8_t((x * 11u + y * 3u + z * 29u + salt) & 0xFFu);
                data[idx + 2] = uint8_t((x * 5u + y * 19u + z * 17u + salt) & 0xFFu);
                data[idx + 3] = 255u;
            }
        }
    }
    return data;
}

struct ReadbackCapture {
    std::vector<uint8_t> pixels;
    bool completed = false;
};

struct LinearStageLayoutHookState {
    PFN_vkCmdPipelineBarrier realBarrier = nullptr;
    PFN_vkCmdBlitImage realBlit = nullptr;
    VkImage trackedImage = VK_NULL_HANDLE;
    bool sawPreinitToGeneral = false;
    bool sawGeneralToGeneral = false;
    bool sawUndefinedTransition = false;
    bool sawHostToTransferAccess = false;
    bool sawGeneralBlitSrc = false;
    bool sawNonGeneralBlitSrc = false;
};

LinearStageLayoutHookState gLinearStageLayoutHook;

VKAPI_ATTR void VKAPI_CALL hookedLinearStageCmdPipelineBarrier(VkCommandBuffer commandBuffer,
        VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
        VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount,
        VkMemoryBarrier const* pMemoryBarriers, uint32_t bufferMemoryBarrierCount,
        VkBufferMemoryBarrier const* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount,
        VkImageMemoryBarrier const* pImageMemoryBarriers) {
    for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
        auto const& b = pImageMemoryBarriers[i];
        if (gLinearStageLayoutHook.trackedImage == VK_NULL_HANDLE ||
                b.image == gLinearStageLayoutHook.trackedImage) {
            if (b.oldLayout == VK_IMAGE_LAYOUT_PREINITIALIZED &&
                    b.newLayout == VK_IMAGE_LAYOUT_GENERAL) {
                gLinearStageLayoutHook.sawPreinitToGeneral = true;
                if ((srcStageMask & VK_PIPELINE_STAGE_HOST_BIT) &&
                        (dstStageMask & VK_PIPELINE_STAGE_TRANSFER_BIT) &&
                        (b.srcAccessMask & VK_ACCESS_HOST_WRITE_BIT) &&
                        (b.dstAccessMask & VK_ACCESS_TRANSFER_READ_BIT)) {
                    gLinearStageLayoutHook.sawHostToTransferAccess = true;
                }
            } else if (b.oldLayout == VK_IMAGE_LAYOUT_GENERAL &&
                    b.newLayout == VK_IMAGE_LAYOUT_GENERAL) {
                gLinearStageLayoutHook.sawGeneralToGeneral = true;
                if ((srcStageMask & VK_PIPELINE_STAGE_HOST_BIT) &&
                        (dstStageMask & VK_PIPELINE_STAGE_TRANSFER_BIT) &&
                        (b.srcAccessMask & VK_ACCESS_HOST_WRITE_BIT) &&
                        (b.dstAccessMask & VK_ACCESS_TRANSFER_READ_BIT)) {
                    gLinearStageLayoutHook.sawHostToTransferAccess = true;
                }
            } else if (gLinearStageLayoutHook.trackedImage != VK_NULL_HANDLE &&
                    b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
                gLinearStageLayoutHook.sawUndefinedTransition = true;
            }
        }
    }
    gLinearStageLayoutHook.realBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
            memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount, pBufferMemoryBarriers,
            imageMemoryBarrierCount, pImageMemoryBarriers);
}

VKAPI_ATTR void VKAPI_CALL hookedLinearStageCmdBlitImage(VkCommandBuffer commandBuffer,
        VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage,
        VkImageLayout dstImageLayout, uint32_t regionCount, VkImageBlit const* pRegions,
        VkFilter filter) {
    if (gLinearStageLayoutHook.trackedImage == VK_NULL_HANDLE ||
            srcImage == gLinearStageLayoutHook.trackedImage) {
        if (srcImageLayout == VK_IMAGE_LAYOUT_GENERAL) {
            gLinearStageLayoutHook.sawGeneralBlitSrc = true;
        } else {
            gLinearStageLayoutHook.sawNonGeneralBlitSrc = true;
        }
    }
    gLinearStageLayoutHook.realBlit(commandBuffer, srcImage, srcImageLayout, dstImage,
            dstImageLayout, regionCount, pRegions, filter);
}

struct ScopedLinearStageLayoutHook {
    explicit ScopedLinearStageLayoutHook(VkImage trackedImage = VK_NULL_HANDLE) {
        gLinearStageLayoutHook = {};
        gLinearStageLayoutHook.realBarrier = bluevk::vkCmdPipelineBarrier;
        gLinearStageLayoutHook.realBlit = bluevk::vkCmdBlitImage;
        gLinearStageLayoutHook.trackedImage = trackedImage;
        bluevk::vkCmdPipelineBarrier = hookedLinearStageCmdPipelineBarrier;
        bluevk::vkCmdBlitImage = hookedLinearStageCmdBlitImage;
    }
    ~ScopedLinearStageLayoutHook() {
        bluevk::vkCmdPipelineBarrier = gLinearStageLayoutHook.realBarrier;
        bluevk::vkCmdBlitImage = gLinearStageLayoutHook.realBlit;
    }
};

} // namespace

TEST_F(BackendTest, VulkanVmaInitialLargeHeapBlockSizeIs4MiB) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific VMA block size verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    VmaAllocator const allocator = VmaStagingTestPeer::allocator(vkDriver);

    // Trigger a small staging upload and GPU buffer allocation so VMA opens initial default-pool
    // blocks on the touched memory types.
    auto ubo = addCleanup(api.createBufferObject(
            256, BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    auto* data = static_cast<uint8_t*>(std::calloc(256, 1));
    ASSERT_NE(data, nullptr);
    BufferDescriptor bd(data, 256, [](void* buf, size_t, void*) { std::free(buf); }, nullptr);
    api.updateBufferObject(ubo, std::move(bd), 0);
    flushAndWait();

    EXPECT_GE(VmaStagingTestPeer::stageCount(vkDriver), 1u);
    EXPECT_FALSE(VmaStagingTestPeer::anyStageHasNullMapping(vkDriver));

    VkPhysicalDeviceMemoryProperties const* memProps = nullptr;
    vmaGetMemoryProperties(allocator, &memProps);
    ASSERT_NE(memProps, nullptr);

    VmaTotalStatistics stats = {};
    vmaCalculateStatistics(allocator, &stats);

    constexpr VkDeviceSize kLargeHeapThreshold = 1024ull * 1024ull * 1024ull; // 1 GiB
    constexpr VkDeviceSize kExpectedInitialBlock = 4u * 1024u * 1024u;        // 4 MiB
    bool hasLargeHeap = false;
    for (uint32_t h = 0; h < memProps->memoryHeapCount; ++h) {
        if (memProps->memoryHeaps[h].size > kLargeHeapThreshold) {
            hasLargeHeap = true;
            break;
        }
    }
    if (!hasLargeHeap) {
        GTEST_SKIP() << "Device has no memory heap > 1 GiB";
    }

    bool checkedLargeHeapType = false;

    for (uint32_t i = 0; i < memProps->memoryTypeCount; ++i) {
        auto const& typeStats = stats.memoryType[i].statistics;
        if (typeStats.blockCount == 0) {
            continue;
        }
        uint32_t const heapIndex = memProps->memoryTypes[i].heapIndex;
        VkDeviceSize const heapSize = memProps->memoryHeaps[heapIndex].size;
        if (heapSize > kLargeHeapThreshold && typeStats.blockCount == 1 &&
                typeStats.allocationBytes <= 2u * 1024u * 1024u) {
            // With preferredLargeHeapBlockSize = 32 MiB and VMA's 1/8 initial scaling, the first
            // default-pool block is 4 MiB (whereas unset default 256 MiB would open 32 MiB).
            EXPECT_EQ(typeStats.blockBytes, kExpectedInitialBlock)
                    << "Memory type " << i << " opened an unexpectedly large initial block";
            checkedLargeHeapType = true;
        }
    }
    EXPECT_TRUE(checkedLargeHeapType);
}

TEST_F(BackendTest, VulkanSmallImagePoolUmaProbeRequiresHostCoherent) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific VulkanSmallImagePool probe verification");

    auto* vkPlatform = static_cast<VulkanPlatform*>(getPlatform());
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());

    VmaVulkanFunctions funcs = {
        .vkGetInstanceProcAddr = bluevk::vkGetInstanceProcAddr,
        .vkGetDeviceProcAddr = bluevk::vkGetDeviceProcAddr,
        .vkGetPhysicalDeviceMemoryProperties = fakeGetPhysicalDeviceMemoryProperties,
        .vkGetBufferMemoryRequirements = fakeGetBufferMemoryRequirements,
        .vkGetImageMemoryRequirements = fakeGetImageMemoryRequirements,
    };
    VmaAllocatorCreateInfo const allocInfo = {
        .flags = VMA_ALLOCATOR_CREATE_EXTERNALLY_SYNCHRONIZED_BIT,
        .physicalDevice = vkPlatform->getPhysicalDevice(),
        .device = vkPlatform->getDevice(),
        .preferredLargeHeapBlockSize = 32u * 1024u * 1024u,
        .pVulkanFunctions = &funcs,
        .instance = vkPlatform->getInstance(),
        .vulkanApiVersion = VK_API_VERSION_1_0,
    };

    VulkanContext umaContext = VmaStagingTestPeer::context(vkDriver);
    VmaStagingTestPeer::setUnifiedMemoryArchitecture(umaContext, true);

    // Case 1: UMA device exposing non-coherent DEVICE_LOCAL|HOST_VISIBLE (type 0) and coherent
    // DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT (type 1). Small images select type 0 while
    // VulkanBufferCache selects type 1, so VulkanSmallImagePool must create a pool.
    gFakeUmaMemProps.memProps = {
        .memoryTypeCount = 2,
        .memoryTypes = {
            { VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0 },
            { VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0 },
        },
        .memoryHeapCount = 1,
        .memoryHeaps = {
            { 4ull * 1024ull * 1024ull * 1024ull, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT },
        },
    };
    {
        VmaAllocator tmpAllocator = VK_NULL_HANDLE;
        ASSERT_EQ(vmaCreateAllocator(&allocInfo, &tmpAllocator), VK_SUCCESS);
        VulkanSmallImagePool pool(tmpAllocator, umaContext);
        EXPECT_TRUE(pool.hasPool());
        EXPECT_NE(pool.getPool(0x3u), VK_NULL_HANDLE);
        EXPECT_EQ(pool.getPool(0x2u), VK_NULL_HANDLE);
        pool.terminate();
        vmaDestroyAllocator(tmpAllocator);
    }

    // Case 2: UMA device whose first DEVICE_LOCAL type is already HOST_VISIBLE|HOST_COHERENT.
    // Both images and buffers select type 0, so VulkanSmallImagePool disables itself.
    gFakeUmaMemProps.memProps = {
        .memoryTypeCount = 1,
        .memoryTypes = {
            { VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0 },
        },
        .memoryHeapCount = 1,
        .memoryHeaps = {
            { 4ull * 1024ull * 1024ull * 1024ull, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT },
        },
    };
    {
        VmaAllocator tmpAllocator = VK_NULL_HANDLE;
        ASSERT_EQ(vmaCreateAllocator(&allocInfo, &tmpAllocator), VK_SUCCESS);
        VulkanSmallImagePool pool(tmpAllocator, umaContext);
        EXPECT_FALSE(pool.hasPool());
        EXPECT_EQ(pool.getPool(0x1u), VK_NULL_HANDLE);
        pool.terminate();
        vmaDestroyAllocator(tmpAllocator);
    }
}

TEST_F(BackendTest, VulkanTextureUsesVmaCreateImageMaintenance4AndUmaFallback) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific vmaCreateImage and maintenance4 verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    VmaAllocator const allocator = VmaStagingTestPeer::allocator(vkDriver);
    VulkanContext& ctx = VmaStagingTestPeer::context(vkDriver);

    // Path 1: VK_KHR_maintenance4 path (when supported by the active device).
    if (ctx.isMaintenance4Supported()) {
        ScopedMaintenance4Hook hook;
        auto smallTex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
                64, 64, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE);
        auto largeTex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
                1024, 1024, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE);
        executeCommands();

        EXPECT_GE(hook.count(), 2u);

        std::string const stats = buildVmaStatsString(allocator);
        EXPECT_NE(stats.find("IMAGE_OPTIMAL"), std::string::npos);
        EXPECT_EQ(stats.find("IMAGE_UNKNOWN"), std::string::npos);

        uint64_t const bytesWithLarge = totalVmaBlockBytes(allocator);
        api.destroyTexture(largeTex);
        api.destroyTexture(smallTex);
        flushAndWait();
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        executeCommands();
        uint64_t const bytesAfterDestroy = totalVmaBlockBytes(allocator);
        // The 1024x1024 RGBA8 texture (4 MiB >= 2 MiB threshold) must have used a dedicated
        // allocation whose VkDeviceMemory is returned immediately on destruction.
        EXPECT_GE(bytesWithLarge - bytesAfterDestroy, 4u * 1024u * 1024u);
    }

    // Path 2: UMA fallback path (!isMaintenance4Supported() && !smallImagePool.hasPool()).
    if (!VmaStagingTestPeer::smallImagePool(vkDriver).hasPool()) {
        VkBool32 const savedMaint4 = VmaStagingTestPeer::getMaintenance4(ctx);
        VmaStagingTestPeer::setMaintenance4(ctx, VK_FALSE);
        struct Restore {
            VulkanContext& ctx;
            VkBool32 saved;
            ~Restore() { VmaStagingTestPeer::setMaintenance4(ctx, saved); }
        } restore{ ctx, savedMaint4 };

        ScopedMaintenance4Hook hook;
        auto smallTex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
                64, 64, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE);
        auto small3dTex = api.createTexture(SamplerType::SAMPLER_3D, 1, TextureFormat::RGBA8, 1,
                16, 16, 8, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE);
        auto largeTex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
                1024, 1024, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE);
        auto largeCubeTex = api.createTexture(SamplerType::SAMPLER_CUBEMAP, 4, TextureFormat::RGBA8,
                1, 512, 512, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE);
        // Verify compressed texture size estimation uses block dimensions: a 512x512 4x4-block
        // texture (16 B/block) is 256 KiB (< 2 MiB -> suballocated), whereas assuming 1x1 blocks
        // would overestimate it as 4 MiB (>= 2 MiB -> dedicated).
        auto* vkPlatform = static_cast<VulkanPlatform*>(getPlatform());
        TextureFormat compressedFmt = TextureFormat::UNUSED;
        for (TextureFormat candidate : {
                     TextureFormat::DXT5_RGBA,
                     TextureFormat::ETC2_EAC_RGBA8,
                     TextureFormat::RGBA_ASTC_4x4,
             }) {
            VkFormatProperties fmtProps = {};
            bluevk::vkGetPhysicalDeviceFormatProperties(vkPlatform->getPhysicalDevice(),
                    fvkutils::getVkFormat(candidate), &fmtProps);
            constexpr VkFormatFeatureFlags kRequired =
                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            if ((fmtProps.optimalTilingFeatures & kRequired) == kRequired) {
                compressedFmt = candidate;
                break;
            }
        }
        Handle<HwTexture> compressedTex;
        if (compressedFmt != TextureFormat::UNUSED) {
            compressedTex = api.createTexture(SamplerType::SAMPLER_2D, 1, compressedFmt, 1, 512,
                    512, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE);
        }

        executeCommands();

        // Fallback path must not invoke vkGetDeviceImageMemoryRequirementsKHR.
        EXPECT_EQ(hook.count(), 0u);

        if (compressedTex) {
            VmaAllocation const compAlloc =
                    VmaStagingTestPeer::textureAllocation(vkDriver, compressedTex);
            ASSERT_NE(compAlloc, VK_NULL_HANDLE);
            VmaAllocationInfo2 compInfo2 = {};
            vmaGetAllocationInfo2(allocator, compAlloc, &compInfo2);
            EXPECT_EQ(compInfo2.dedicatedMemory, VK_FALSE);
        }
        {
            VmaAllocation const largeAlloc =
                    VmaStagingTestPeer::textureAllocation(vkDriver, largeTex);
            ASSERT_NE(largeAlloc, VK_NULL_HANDLE);
            VmaAllocationInfo2 largeInfo2 = {};
            vmaGetAllocationInfo2(allocator, largeAlloc, &largeInfo2);
            EXPECT_EQ(largeInfo2.dedicatedMemory, VK_TRUE);
        }

        std::string const stats = buildVmaStatsString(allocator);
        EXPECT_NE(stats.find("IMAGE_OPTIMAL"), std::string::npos);
        EXPECT_EQ(stats.find("IMAGE_UNKNOWN"), std::string::npos);

        uint64_t const bytesWithLarge = totalVmaBlockBytes(allocator);
        if (compressedTex) {
            api.destroyTexture(compressedTex);
        }
        api.destroyTexture(largeTex);
        api.destroyTexture(largeCubeTex);
        api.destroyTexture(small3dTex);
        api.destroyTexture(smallTex);
        flushAndWait();
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        executeCommands();
        uint64_t const bytesAfterDestroy = totalVmaBlockBytes(allocator);
        // Both largeTex (4 MiB) and largeCubeTex (> 6 MiB) must have been dedicated.
        EXPECT_GE(bytesWithLarge - bytesAfterDestroy, 10u * 1024u * 1024u);
    }
}

TEST_F(BackendTest, VulkanUpdateImageWithBlitLinearAndOptimalReuseAndRowPitch) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific staging image reuse and rowPitch verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto uploadAndVerify = [&](uint32_t width, uint32_t height, uint32_t layers, uint32_t salt,
                                   char const* label, uint8_t alignment = 1) {
        std::vector<uint8_t> const expected = makePatternPixels(width, height, layers, salt);
        size_t const packedRowBytes = size_t(width) * 4;
        size_t const alignedRowBytes = PixelBufferDescriptor::computeDataSize(
                PixelDataFormat::RGBA, PixelDataType::UBYTE, width, 1, alignment);
        size_t const uploadBytes = alignedRowBytes * height * layers;
        auto* uploadBuf = static_cast<uint8_t*>(std::calloc(uploadBytes, 1));
        ASSERT_NE(uploadBuf, nullptr) << label;
        for (uint32_t z = 0; z < layers; ++z) {
            for (uint32_t y = 0; y < height; ++y) {
                std::memcpy(uploadBuf + (size_t(z) * height + y) * alignedRowBytes,
                        expected.data() + (size_t(z) * height + y) * packedRowBytes,
                        packedRowBytes);
            }
        }

        SamplerType const samplerType =
                layers > 1 ? SamplerType::SAMPLER_2D_ARRAY : SamplerType::SAMPLER_2D;

        // RGBA16F texture updated from RGBA/UBYTE forces updateImageWithBlit().
        auto tex = api.createTexture(samplerType, 1, TextureFormat::RGBA16F, 1, width, height,
                layers,
                TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE |
                        TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC);
        PixelBufferDescriptor pbd(uploadBuf, uploadBytes, PixelDataFormat::RGBA,
                PixelDataType::UBYTE, alignment, 0, 0, 0,
                [](void* buf, size_t, void*) { std::free(buf); }, nullptr);

        api.update3DImage(tex, 0, 0, 0, 0, width, height, layers, std::move(pbd));

        // Blit each layer into an RGBA8 render target and read back all pixels to verify exact
        // row-by-row copy (catches any linear rowPitch mismatch or optimal srcOffsets error).
        auto readbackTex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
                width, height, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_DST TEXTURE_USAGE_READ_PIXELS);
        auto readbackRt = api.createRenderTarget(TargetBufferFlags::COLOR0, width, height, 1, 1,
                { { readbackTex } }, {}, {});

        for (uint32_t layer = 0; layer < layers; ++layer) {
            auto srcRt = api.createRenderTarget(TargetBufferFlags::COLOR0, width, height, 1, 1,
                    { { tex, 0, uint16_t(layer) } }, {}, {});
            api.blitDEPRECATED(TargetBufferFlags::COLOR0, readbackRt,
                    { 0, 0, width, height }, srcRt,
                    { 0, 0, width, height }, SamplerMagFilter::NEAREST);

            ReadbackCapture capture;
            capture.pixels.assign(size_t(width) * height * 4, 0);
            PixelBufferDescriptor readPbd(capture.pixels.data(), capture.pixels.size(),
                    PixelDataFormat::RGBA, PixelDataType::UBYTE,
                    [](void*, size_t, void* user) {
                        static_cast<ReadbackCapture*>(user)->completed = true;
                    },
                    &capture);
            api.readPixels(readbackRt, 0, 0, width, height, std::move(readPbd));
            flushAndWait();

            ASSERT_TRUE(capture.completed) << label << " layer=" << layer;
            size_t const layerOffset = size_t(layer) * width * height * 4;
            for (uint32_t y = 0; y < height; ++y) {
                for (uint32_t x = 0; x < width; ++x) {
                    size_t const idx = (size_t(y) * width + x) * 4;
                    for (uint32_t c = 0; c < 4; ++c) {
                        EXPECT_NEAR(capture.pixels[idx + c], expected[layerOffset + idx + c], 1)
                                << label << " layer=" << layer << " (" << x << "," << y
                                << ") ch=" << c;
                    }
                }
            }
            api.destroyRenderTarget(srcRt);
        }

        api.destroyRenderTarget(readbackRt);
        api.destroyTexture(readbackTex);
        api.destroyTexture(tex);
        // Reclaim completed command buffers so the staging image moves into mFreeImages.
        api.skipFrame(SkipFrameFlags::KEEP_CACHES);
        api.skipFrame(SkipFrameFlags::KEEP_CACHES);
        executeCommands();
    };

    // Ensure clean starting state.
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();
    ASSERT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 0u);

    // --- Phase 1: Linear tiling (if supported by device for VK_FORMAT_R8G8B8A8_UNORM) ---
    {
        auto* vkPlatform = static_cast<VulkanPlatform*>(getPlatform());
        VkFormatProperties fmtProps = {};
        bluevk::vkGetPhysicalDeviceFormatProperties(vkPlatform->getPhysicalDevice(),
                VK_FORMAT_R8G8B8A8_UNORM, &fmtProps);
        if (fmtProps.linearTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) {
            {
                ScopedLinearStageLayoutHook layoutHook;
                uploadAndVerify(64, 64, 1, 11, "linear 64x64");
                EXPECT_TRUE(gLinearStageLayoutHook.sawPreinitToGeneral);
                EXPECT_TRUE(gLinearStageLayoutHook.sawHostToTransferAccess);
                EXPECT_TRUE(gLinearStageLayoutHook.sawGeneralBlitSrc);
            }
            ASSERT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 1u);
            VulkanStageImage const* img = VmaStagingTestPeer::singleFreeStageImage(vkDriver);
            ASSERT_NE(img, nullptr);
            EXPECT_EQ(img->tiling(), VK_IMAGE_TILING_LINEAR);
            EXPECT_EQ(img->layout(), VK_IMAGE_LAYOUT_GENERAL);
            EXPECT_EQ(img->width(), 64u);
            EXPECT_EQ(img->height(), 64u);
            EXPECT_NE(img->mapping(), nullptr);
            EXPECT_GE(img->rowPitch(), 64u * 4u);

            // 48x48 has area 2304; 64x64 area 4096 <= 2 * 2304 = 4608, so the 64x64 linear image
            // must be reused with rowPitch >= 256 > 48 * 4 and stay in GENERAL layout.
            {
                ScopedLinearStageLayoutHook layoutHook(img->image());
                uploadAndVerify(48, 48, 1, 37, "linear 48x48 reusing 64x64");
                EXPECT_TRUE(gLinearStageLayoutHook.sawGeneralToGeneral);
                EXPECT_TRUE(gLinearStageLayoutHook.sawHostToTransferAccess);
                EXPECT_FALSE(gLinearStageLayoutHook.sawUndefinedTransition);
                EXPECT_TRUE(gLinearStageLayoutHook.sawGeneralBlitSrc);
                EXPECT_FALSE(gLinearStageLayoutHook.sawNonGeneralBlitSrc);
            }
            ASSERT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 1u);
            img = VmaStagingTestPeer::singleFreeStageImage(vkDriver);
            ASSERT_NE(img, nullptr);
            EXPECT_EQ(img->width(), 64u);
            EXPECT_EQ(img->height(), 64u);
            EXPECT_EQ(img->layout(), VK_IMAGE_LAYOUT_GENERAL);

            // 48x24x2 stacks into a 48x48 tall 2D staging rect -> also reuses 64x64.
            uploadAndVerify(48, 24, 2, 73, "linear 48x24x2 array reusing 64x64");
            ASSERT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 1u);

            // 17x13 (NPOT) with 8-byte aligned source rows (pbdRowSize = 72 != rowSize = 68):
            // 64x64 exceeds 2x area cap (442), so a new 17x13 linear staging image must be
            // allocated and copied row-by-row using both source alignment and driver rowPitch.
            uploadAndVerify(17, 13, 1, 101, "linear 17x13 NPOT 8-byte aligned", 8);
            EXPECT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 2u);
        }
    }

    // --- Phase 2: Optimal tiling (forced via tiling cache override) ---
    {
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        executeCommands();
        ASSERT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 0u);

        struct RestoreTilings {
            VulkanDriver& driver;
            ~RestoreTilings() { VmaStagingTestPeer::clearStageImageTilingCache(driver); }
        } restoreTilings{ vkDriver };

        VmaStagingTestPeer::setStageImageTilingOverride(vkDriver, VK_FORMAT_R8G8B8A8_UNORM,
                VK_IMAGE_TILING_OPTIMAL);

        uploadAndVerify(64, 64, 1, 19, "optimal 64x64");
        ASSERT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 1u);
        VulkanStageImage const* img = VmaStagingTestPeer::singleFreeStageImage(vkDriver);
        ASSERT_NE(img, nullptr);
        EXPECT_EQ(img->tiling(), VK_IMAGE_TILING_OPTIMAL);
        EXPECT_EQ(img->width(), 64u);
        EXPECT_EQ(img->height(), 64u);
        EXPECT_EQ(img->mapping(), nullptr);
        EXPECT_EQ(img->rowPitch(), 0u);

        // 48x48 reuses the 64x64 optimal staging image.
        uploadAndVerify(48, 48, 1, 53, "optimal 48x48 reusing 64x64");
        ASSERT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 1u);
        img = VmaStagingTestPeer::singleFreeStageImage(vkDriver);
        ASSERT_NE(img, nullptr);
        EXPECT_EQ(img->width(), 64u);
        EXPECT_EQ(img->height(), 64u);

        // 17x13 exceeds 2x area cap -> allocates a fresh 17x13 optimal staging image. Use 8-byte
        // row alignment (pbdRowSize = 72 != rowSize = 68) to verify adjustedMemcpy() handles
        // source alignment padding even when the destination staging buffer is tightly packed.
        uploadAndVerify(17, 13, 1, 89, "optimal 17x13 NPOT 8-byte aligned", 8);
        EXPECT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 2u);
    }
}

TEST_F(BackendTest, VulkanLargeStagingImageDedicatedAndEvictedOnSkipFrame) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific large staging image eviction verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    VmaAllocator const allocator = VmaStagingTestPeer::allocator(vkDriver);
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();
    ASSERT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 0u);

    // 1024x1024 RGBA/UBYTE is 4 MiB (> 2 MiB and > STAGE_SIZE = 1 MiB). Uploading into an RGBA16F
    // texture forces updateImageWithBlit() -> dedicated VulkanStageImage.
    constexpr uint32_t kLargeSize = 1024;
    size_t const dataBytes = size_t(kLargeSize) * kLargeSize * 4;
    void* uploadBuf = std::calloc(dataBytes, 1);
    ASSERT_NE(uploadBuf, nullptr);

    auto tex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA16F, 1,
            kLargeSize, kLargeSize, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE);
    PixelBufferDescriptor pbd(uploadBuf, dataBytes, PixelDataFormat::RGBA, PixelDataType::UBYTE,
            [](void* buf, size_t, void*) { std::free(buf); }, nullptr);
    api.update3DImage(tex, 0, 0, 0, 0, kLargeSize, kLargeSize, 1, std::move(pbd));
    flushAndWait();

    // Destroy the texture and reclaim completed command buffers while keeping caches so only the
    // 4 MiB staging image remains in mFreeImages.
    api.destroyTexture(tex);
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();

    ASSERT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 1u);
    VulkanStageImage const* freeImg = VmaStagingTestPeer::singleFreeStageImage(vkDriver);
    ASSERT_NE(freeImg, nullptr);
    VmaAllocationInfo2 imgInfo2 = {};
    vmaGetAllocationInfo2(allocator, freeImg->memory(), &imgInfo2);
    EXPECT_EQ(imgInfo2.dedicatedMemory, VK_TRUE);

    uint64_t const bytesBeforeEvict = totalVmaBlockBytes(allocator);

    // EVICT_CACHES destroys the dedicated staging image and returns its VkDeviceMemory directly.
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();

    EXPECT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 0u);
    uint64_t const bytesAfterEvict = totalVmaBlockBytes(allocator);
    EXPECT_GE(bytesBeforeEvict - bytesAfterEvict, dataBytes);
}

TEST_F(BackendTest, VulkanStageImageReusePrefersMruWithSmallestAreaTiebreak) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific staging image MRU/tiebreak verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    VulkanStagePool& stagePool = VmaStagingTestPeer::stagePool(vkDriver);

    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();
    ASSERT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 0u);

    // Hold both images concurrently so neither is reused while acquiring the other, then release
    // both in the same frame so they share the same mLastAccessed.
    {
        auto imgLarge = stagePool.acquireImage(PixelDataFormat::RGBA, PixelDataType::UBYTE, 64, 64);
        auto imgMedium =
                stagePool.acquireImage(PixelDataFormat::RGBA, PixelDataType::UBYTE, 56, 56);
        EXPECT_EQ(imgLarge->width(), 64u);
        EXPECT_EQ(imgMedium->width(), 56u);
    }
    // Drain ResourceManager so both staging images return to mFreeImages.
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();
    ASSERT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 2u);

    // Tie on mLastAccessed: requesting 48x48 (both fit within 2x area = 4608) must pick 56x56
    // (smaller area).
    {
        auto chosen = stagePool.acquireImage(PixelDataFormat::RGBA, PixelDataType::UBYTE, 48, 48);
        EXPECT_EQ(chosen->width(), 56u);
        EXPECT_EQ(chosen->height(), 56u);
    }
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();

    // Advance the stage pool frame and touch 64x64 (by requesting 60x60 so 56x56 cannot fit),
    // making 64x64 strictly more recently used than 56x56.
    VmaStagingTestPeer::advanceStagePoolFrame(vkDriver);
    {
        auto touched = stagePool.acquireImage(PixelDataFormat::RGBA, PixelDataType::UBYTE, 60, 60);
        EXPECT_EQ(touched->width(), 64u);
        EXPECT_EQ(touched->height(), 64u);
    }
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();

    // Now requesting 48x48 must prefer the MRU 64x64 image over the older 56x56 image.
    {
        auto chosen = stagePool.acquireImage(PixelDataFormat::RGBA, PixelDataType::UBYTE, 48, 48);
        EXPECT_EQ(chosen->width(), 64u);
        EXPECT_EQ(chosen->height(), 64u);
    }
    // Flush the initial layout transitions recorded by acquireImage() before destroying images.
    flushAndWait();
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();
    EXPECT_EQ(VmaStagingTestPeer::freeStageImageCount(vkDriver), 0u);
}

TEST_F(BackendTest, VulkanAlignedRgbReshapeUploadDoesNotOverread) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific aligned RGB reshape ASan regression test");

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    // 5x13 RGB/UBYTE with alignment=8 has 16-byte source rows (208 bytes total). reshape()
    // expands it to a tightly packed 277-byte RGBA buffer; if alignment=8 were left on the
    // reshaped descriptor, adjustedMemcpy() would step by 24-byte RGBA rows (312 bytes) and
    // over-read past the reshaped buffer under ASan.
    constexpr uint32_t kWidth = 5;
    constexpr uint32_t kHeight = 13;
    constexpr uint8_t kAlignment = 8;
    size_t const srcRowBytes = PixelBufferDescriptor::computeDataSize(
            PixelDataFormat::RGB, PixelDataType::UBYTE, kWidth, 1, kAlignment);
    size_t const srcTotalBytes = srcRowBytes * kHeight;
    ASSERT_EQ(srcRowBytes, 16u);
    ASSERT_EQ(srcTotalBytes, 208u);

    // Exercise both direct buffer-to-image copy (RGB8 -> VK_FORMAT_R8G8B8A8_UNORM) and
    // updateImageWithBlit() (RGB/UBYTE -> RGBA16F).
    for (TextureFormat fmt : { TextureFormat::RGB8, TextureFormat::RGBA16F }) {
        auto tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, fmt, 1, kWidth,
                kHeight, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));
        auto* srcBuf = static_cast<uint8_t*>(std::malloc(srcTotalBytes));
        ASSERT_NE(srcBuf, nullptr);
        std::memset(srcBuf, 0x5Au, srcTotalBytes);

        PixelBufferDescriptor pbd(srcBuf, srcTotalBytes, PixelDataFormat::RGB,
                PixelDataType::UBYTE, kAlignment, 0, 0, 0,
                [](void* buf, size_t, void*) { std::free(buf); }, nullptr);
        api.update3DImage(tex, 0, 0, 0, 0, kWidth, kHeight, 1, std::move(pbd));
        flushAndWait();
    }
}

} // namespace test
