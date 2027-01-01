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

#include "vulkan/utils/Helper.h"

#include <private/backend/CommandBufferQueue.h>
#include <private/backend/CommandStream.h>
#include <private/backend/Driver.h>

#include <backend/DriverEnums.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>

#include <private/utils/FeatureFlagManager.h>

#include <utils/Panic.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>

namespace test {

using namespace filament;
using namespace filament::backend;

namespace {

constexpr uint32_t kVendorQualcomm = 0x5143;
constexpr uint32_t kVendorArm = 0x13B5;
constexpr uint32_t kVendorIntel = 0x8086;

struct TestFeatureFlagManager : public utils::FeatureFlagManager {
    using FeatureFlagManager::getFeatureFlagPtr;
    using FeatureFlagManager::setFeatureFlag;
};

class InspectingVulkanPlatform : public VulkanPlatform {
public:
    bool srgbSupported = true;
    bool recordFlagsAndUseHeadless = false;
    bool createVkSurfaceCalled = false;
    bool createDeviceCalled = false;
    bool requestedProtectedQueue = false;
    bool requestedProtectedMemoryFeature = false;
    bool requestedPipelineProtectedAccessFeature = false;
    bool requestedPipelineProtectedAccessExtension = false;
    uint64_t lastCreateSwapChainFlags = 0;
    SwapChainBundle lastCreatedBundle = {};

    Customization getCustomization() const noexcept override {
        Customization c;
        c.isSRGBSwapChainSupported = srgbSupported;
        return c;
    }

    SwapChainPtr createSwapChain(void* nativeWindow, uint64_t flags,
            VkExtent2D extent) override {
        lastCreateSwapChainFlags = flags;
        if (recordFlagsAndUseHeadless && extent.width == 0 && extent.height == 0) {
            SwapChainPtr const sc =
                    VulkanPlatform::createSwapChain(nullptr, flags, VkExtent2D{ 16, 16 });
            if (sc) {
                lastCreatedBundle = getSwapChainBundle(sc);
            }
            return sc;
        }
        SwapChainPtr const sc = VulkanPlatform::createSwapChain(nativeWindow, flags, extent);
        if (sc) {
            lastCreatedBundle = getSwapChainBundle(sc);
        }
        return sc;
    }

protected:
    ExtensionSet getSwapchainInstanceExtensions() const override {
        return {};
    }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        const_cast<InspectingVulkanPlatform*>(this)->createVkSurfaceCalled = true;
        return { VK_NULL_HANDLE, VkExtent2D{} };
    }

    VkDevice createVkDevice(VkDeviceCreateInfo const& createInfo) noexcept override {
        createDeviceCalled = true;
        for (uint32_t i = 0; i < createInfo.queueCreateInfoCount; ++i) {
            if ((createInfo.pQueueCreateInfos[i].flags & VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT) !=
                    0) {
                requestedProtectedQueue = true;
            }
        }
        for (uint32_t i = 0; i < createInfo.enabledExtensionCount; ++i) {
            if (std::strcmp(createInfo.ppEnabledExtensionNames[i],
                        VK_EXT_PIPELINE_PROTECTED_ACCESS_EXTENSION_NAME) == 0) {
                requestedPipelineProtectedAccessExtension = true;
            }
        }
        for (auto const* pNext = static_cast<VkBaseInStructure const*>(createInfo.pNext);
                pNext != nullptr; pNext = pNext->pNext) {
            if (pNext->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES) {
                auto const* pm =
                        reinterpret_cast<VkPhysicalDeviceProtectedMemoryFeatures const*>(pNext);
                if (pm->protectedMemory == VK_TRUE) {
                    requestedProtectedMemoryFeature = true;
                }
            } else if (pNext->sType ==
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_PROTECTED_ACCESS_FEATURES_EXT) {
                auto const* ppa =
                        reinterpret_cast<VkPhysicalDevicePipelineProtectedAccessFeaturesEXT const*>(
                                pNext);
                if (ppa->pipelineProtectedAccess == VK_TRUE) {
                    requestedPipelineProtectedAccessFeature = true;
                }
            }
        }
        return VulkanPlatform::createVkDevice(createInfo);
    }
};

void executeQueuedCommands(CommandBufferQueue& queue, CommandStream& stream) {
    queue.flush();
    auto buffers = queue.waitForCommands();
    for (auto& item : buffers) {
        if (item.begin) {
            try {
                stream.execute(item.begin);
            } catch (...) {
                queue.releaseBuffer(item);
                throw;
            }
            queue.releaseBuffer(item);
        }
    }
}

} // namespace

TEST(VulkanProtectedMemoryDecisionTest, FeatureFlagDefaultsAndMutability) {
    TestFeatureFlagManager flags;

    EXPECT_TRUE(flags.features.backend.vulkan.enable_protected_memory);
    auto const value = flags.getFeatureFlag("backend.vulkan.enable_protected_memory");
    ASSERT_TRUE(value.has_value());
    EXPECT_TRUE(*value);

    EXPECT_TRUE(fvkutils::isProtectedMemoryFeatureFlagEnabled(nullptr));
    EXPECT_TRUE(fvkutils::isProtectedMemoryFeatureFlagEnabled(&flags));

    // Flag is constant after engine creation, so runtime setFeatureFlag must refuse to modify it.
    EXPECT_FALSE(flags.setFeatureFlag("backend.vulkan.enable_protected_memory", false));
    EXPECT_TRUE(flags.features.backend.vulkan.enable_protected_memory);

    // Engine::Builder::feature() uses allowConstant=true during construction.
    bool* const ptr = flags.getFeatureFlagPtr(
            "backend.vulkan.enable_protected_memory", /*allowConstant=*/true);
    ASSERT_NE(ptr, nullptr);
    *ptr = false;
    EXPECT_FALSE(flags.features.backend.vulkan.enable_protected_memory);
    EXPECT_EQ(flags.getFeatureFlag("backend.vulkan.enable_protected_memory"), false);
    EXPECT_FALSE(fvkutils::isProtectedMemoryFeatureFlagEnabled(&flags));
}

TEST(VulkanProtectedMemoryDecisionTest, FlagOffDisablesProtectedMemoryAndPipelineProtectedAccess) {
    fvkutils::ProtectedMemorySupportParams params = {
        .featureFlagEnabled = true,
        .sharedContext = false,
        .physicalDeviceProtectedMemory = true,
        .physicalDevicePipelineProtectedAccess = true,
        .vendorId = kVendorQualcomm,
        .driverId = VK_DRIVER_ID_QUALCOMM_PROPRIETARY,
    };

    EXPECT_TRUE(fvkutils::shouldRequestProtectedMemory(params));
    auto const enabledResult =
            fvkutils::resolveProtectedMemorySupport(params, /*hasProtectedQueue=*/true);
    EXPECT_TRUE(enabledResult.protectedMemorySupported);
    EXPECT_TRUE(enabledResult.pipelineProtectedAccessSupported);

    params.featureFlagEnabled = false;
    EXPECT_FALSE(fvkutils::shouldRequestProtectedMemory(params));
    auto const disabledResult =
            fvkutils::resolveProtectedMemorySupport(params, /*hasProtectedQueue=*/true);
    EXPECT_FALSE(disabledResult.protectedMemorySupported);
    EXPECT_FALSE(disabledResult.pipelineProtectedAccessSupported);

    // Turning the flag off also disables ARM proprietary + pipelineProtectedAccess and PanVK.
    params.vendorId = kVendorArm;
    params.driverId = VK_DRIVER_ID_ARM_PROPRIETARY;
    EXPECT_FALSE(fvkutils::shouldRequestProtectedMemory(params));
    auto const armDisabled =
            fvkutils::resolveProtectedMemorySupport(params, /*hasProtectedQueue=*/true);
    EXPECT_FALSE(armDisabled.protectedMemorySupported);
    EXPECT_FALSE(armDisabled.pipelineProtectedAccessSupported);

    params.driverId = VK_DRIVER_ID_MESA_PANVK;
    EXPECT_FALSE(fvkutils::shouldRequestProtectedMemory(params));
    auto const panvkDisabled =
            fvkutils::resolveProtectedMemorySupport(params, /*hasProtectedQueue=*/true);
    EXPECT_FALSE(panvkDisabled.protectedMemorySupported);
    EXPECT_FALSE(panvkDisabled.pipelineProtectedAccessSupported);
}

TEST(VulkanProtectedMemoryDecisionTest, HardwareAndVendorRulesWhenFlagOn) {
    fvkutils::ProtectedMemorySupportParams const base = {
        .featureFlagEnabled = true,
        .sharedContext = false,
        .physicalDeviceProtectedMemory = true,
        .physicalDevicePipelineProtectedAccess = false,
        .vendorId = kVendorQualcomm,
        .driverId = VK_DRIVER_ID_QUALCOMM_PROPRIETARY,
    };

    // Generic GPU without VK_EXT_pipeline_protected_access.
    {
        EXPECT_TRUE(fvkutils::shouldRequestProtectedMemory(base));
        auto const withQueue = fvkutils::resolveProtectedMemorySupport(base, true);
        EXPECT_TRUE(withQueue.protectedMemorySupported);
        EXPECT_FALSE(withQueue.pipelineProtectedAccessSupported);

        auto const withoutQueue = fvkutils::resolveProtectedMemorySupport(base, false);
        EXPECT_FALSE(withoutQueue.protectedMemorySupported);
        EXPECT_FALSE(withoutQueue.pipelineProtectedAccessSupported);
    }

    // Without a protected queue, VK_EXT_pipeline_protected_access must stay disabled too.
    {
        auto params = base;
        params.physicalDevicePipelineProtectedAccess = true;
        EXPECT_TRUE(fvkutils::shouldRequestProtectedMemory(params));
        auto const withoutQueue = fvkutils::resolveProtectedMemorySupport(params, false);
        EXPECT_FALSE(withoutQueue.protectedMemorySupported);
        EXPECT_FALSE(withoutQueue.pipelineProtectedAccessSupported);
    }

    // Physical device lacking protectedMemory feature.
    {
        auto params = base;
        params.physicalDeviceProtectedMemory = false;
        params.physicalDevicePipelineProtectedAccess = true;
        EXPECT_FALSE(fvkutils::shouldRequestProtectedMemory(params));
        auto const res = fvkutils::resolveProtectedMemorySupport(params, true);
        EXPECT_FALSE(res.protectedMemorySupported);
        EXPECT_FALSE(res.pipelineProtectedAccessSupported);
    }

    // Shared context disables protected memory.
    {
        auto params = base;
        params.sharedContext = true;
        params.physicalDevicePipelineProtectedAccess = true;
        EXPECT_FALSE(fvkutils::shouldRequestProtectedMemory(params));
        auto const res = fvkutils::resolveProtectedMemorySupport(params, true);
        EXPECT_FALSE(res.protectedMemorySupported);
        EXPECT_FALSE(res.pipelineProtectedAccessSupported);
    }

    // Intel is blocklisted regardless of VK_EXT_pipeline_protected_access.
    {
        auto params = base;
        params.vendorId = kVendorIntel;
        params.driverId = VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA;
        params.physicalDevicePipelineProtectedAccess = true;
        EXPECT_FALSE(fvkutils::shouldRequestProtectedMemory(params));
        auto const res = fvkutils::resolveProtectedMemorySupport(params, true);
        EXPECT_FALSE(res.protectedMemorySupported);
        EXPECT_FALSE(res.pipelineProtectedAccessSupported);
    }

    // ARM proprietary requires VK_EXT_pipeline_protected_access.
    {
        auto params = base;
        params.vendorId = kVendorArm;
        params.driverId = VK_DRIVER_ID_ARM_PROPRIETARY;
        EXPECT_FALSE(fvkutils::shouldRequestProtectedMemory(params));
        auto const noPpa = fvkutils::resolveProtectedMemorySupport(params, true);
        EXPECT_FALSE(noPpa.protectedMemorySupported);
        EXPECT_FALSE(noPpa.pipelineProtectedAccessSupported);

        params.physicalDevicePipelineProtectedAccess = true;
        EXPECT_TRUE(fvkutils::shouldRequestProtectedMemory(params));
        auto const withPpa = fvkutils::resolveProtectedMemorySupport(params, true);
        EXPECT_TRUE(withPpa.protectedMemorySupported);
        EXPECT_TRUE(withPpa.pipelineProtectedAccessSupported);
    }

    // ARM Mesa PanVK does not require VK_EXT_pipeline_protected_access.
    {
        auto params = base;
        params.vendorId = kVendorArm;
        params.driverId = VK_DRIVER_ID_MESA_PANVK;
        EXPECT_TRUE(fvkutils::shouldRequestProtectedMemory(params));
        auto const noPpa = fvkutils::resolveProtectedMemorySupport(params, true);
        EXPECT_TRUE(noPpa.protectedMemorySupported);
        EXPECT_FALSE(noPpa.pipelineProtectedAccessSupported);

        params.physicalDevicePipelineProtectedAccess = true;
        auto const withPpa = fvkutils::resolveProtectedMemorySupport(params, true);
        EXPECT_TRUE(withPpa.protectedMemorySupported);
        EXPECT_TRUE(withPpa.pipelineProtectedAccessSupported);
    }
}

TEST(VulkanProtectedMemoryPlatformTest, FlagOffOmitsProtectedFeatureQueueAndExtensionOnDevice) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    utils::FeatureFlagManager featureFlags;
    featureFlags.features.backend.vulkan.enable_protected_memory = false;

    Platform::DriverConfig driverConfig;
    driverConfig.featureFlagManager = &featureFlags;

    InspectingVulkanPlatform platform;
    Driver* const driver = platform.createDriver(nullptr, driverConfig);
    ASSERT_NE(driver, nullptr);

    EXPECT_TRUE(platform.createDeviceCalled);
    EXPECT_FALSE(platform.requestedProtectedQueue);
    EXPECT_FALSE(platform.requestedProtectedMemoryFeature);
    EXPECT_FALSE(platform.requestedPipelineProtectedAccessFeature);
    EXPECT_FALSE(platform.requestedPipelineProtectedAccessExtension);
    EXPECT_EQ(platform.getProtectedGraphicsQueue(), VK_NULL_HANDLE);
    EXPECT_EQ(platform.getProtectedGraphicsQueueFamilyIndex(), 0xFFFFFFFFu);
    EXPECT_FALSE(driver->isProtectedContentSupported());
    EXPECT_FALSE(driver->isProtectedTexturesSupported());

    driver->terminate();
    delete driver;
}

TEST(VulkanProtectedMemoryPlatformTest, UnsupportedProtectedSwapChainFailsCleanly) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    utils::FeatureFlagManager featureFlags;
    featureFlags.features.backend.vulkan.enable_protected_memory = false;

    Platform::DriverConfig driverConfig;
    driverConfig.featureFlagManager = &featureFlags;

    InspectingVulkanPlatform platform;
    Driver* const driver = platform.createDriver(nullptr, driverConfig);
    ASSERT_NE(driver, nullptr);
    ASSERT_FALSE(driver->isProtectedContentSupported());

    int dummyWindow = 0;

    // Direct VulkanPlatform::createSwapChain refuses windowed protected swapchains without
    // creating a surface.
    EXPECT_EQ(platform.createSwapChain(&dummyWindow, SWAP_CHAIN_CONFIG_PROTECTED_CONTENT,
                      VkExtent2D{ 0, 0 }),
            nullptr);
    EXPECT_FALSE(platform.createVkSurfaceCalled);

    // Headless swapchains keep working: VulkanPlatform::createSwapChain warns and clears
    // SWAP_CHAIN_CONFIG_PROTECTED_CONTENT (matching the path taken on devices that report
    // protected content support as well as those that do not).
    VulkanPlatform::SwapChainPtr const headlessPlatformSc = platform.createSwapChain(nullptr,
            SWAP_CHAIN_CONFIG_PROTECTED_CONTENT, VkExtent2D{ 16, 16 });
    ASSERT_NE(headlessPlatformSc, nullptr);
    EXPECT_FALSE(platform.isProtected(headlessPlatformSc));
    platform.destroy(headlessPlatformSc);

    CommandBufferQueue queue(64 * 1024, 192 * 1024, false);
    CommandStream stream(*driver, queue.getCircularBuffer());

    // DriverApi::createSwapChainHeadless warns, clears SWAP_CHAIN_CONFIG_PROTECTED_CONTENT,
    // preserves unrelated flags, and creates an unprotected headless swapchain.
    auto const headlessDriverSc = stream.createSwapChainHeadless(16, 16,
            SWAP_CHAIN_CONFIG_PROTECTED_CONTENT | SWAP_CHAIN_CONFIG_READABLE);
    executeQueuedCommands(queue, stream);
    EXPECT_EQ(platform.lastCreateSwapChainFlags, SWAP_CHAIN_CONFIG_READABLE);
    EXPECT_FALSE(platform.lastCreatedBundle.isProtected);
    stream.destroySwapChain(headlessDriverSc);
    executeQueuedCommands(queue, stream);

#ifdef __EXCEPTIONS
    // Direct DriverApi windowed calls fail cleanly with PreconditionPanic rather than crashing or
    // creating an unprotected window surface.
    stream.createSwapChain(&dummyWindow, SWAP_CHAIN_CONFIG_PROTECTED_CONTENT);
    EXPECT_THROW(executeQueuedCommands(queue, stream), utils::PreconditionPanic);
    EXPECT_FALSE(platform.createVkSurfaceCalled);
#endif

    driver->terminate();
    delete driver;
}

TEST(VulkanProtectedMemoryPlatformTest, UnsupportedSwapChainFlagsClearedWithoutSettingOtherBits) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    utils::FeatureFlagManager featureFlags;
    featureFlags.features.backend.vulkan.enable_protected_memory = false;

    Platform::DriverConfig driverConfig;
    driverConfig.featureFlagManager = &featureFlags;

    InspectingVulkanPlatform platform;
    platform.srgbSupported = false;
    platform.recordFlagsAndUseHeadless = true;

    Driver* const driver = platform.createDriver(nullptr, driverConfig);
    ASSERT_NE(driver, nullptr);
    ASSERT_FALSE(driver->isSRGBSwapChainSupported());
    ASSERT_FALSE(driver->isMSAASwapChainSupported(4));
    ASSERT_FALSE(driver->isProtectedContentSupported());

    CommandBufferQueue queue(64 * 1024, 192 * 1024, false);
    CommandStream stream(*driver, queue.getCircularBuffer());

    // Headless with unsupported sRGB: only sRGB is cleared; READABLE stays set; PROTECTED and
    // STENCIL must not be set, and the resulting format must be UNORM.
    auto const headlessSc = stream.createSwapChainHeadless(16, 16,
            SWAP_CHAIN_CONFIG_SRGB_COLORSPACE | SWAP_CHAIN_CONFIG_READABLE);
    executeQueuedCommands(queue, stream);
    EXPECT_EQ(platform.lastCreateSwapChainFlags, SWAP_CHAIN_CONFIG_READABLE);
    EXPECT_EQ(platform.lastCreatedBundle.colorFormat, VK_FORMAT_R8G8B8A8_UNORM);
    stream.destroySwapChain(headlessSc);
    executeQueuedCommands(queue, stream);

    // Windowed with unsupported MSAAx4: only MSAAx4 is cleared; READABLE stays set; PROTECTED,
    // SRGB, and STENCIL must not be set.
    int dummyWindow = 0;
    auto const msaaSc = stream.createSwapChain(&dummyWindow,
            SWAP_CHAIN_CONFIG_MSAA_4_SAMPLES | SWAP_CHAIN_CONFIG_READABLE);
    executeQueuedCommands(queue, stream);
    EXPECT_EQ(platform.lastCreateSwapChainFlags, SWAP_CHAIN_CONFIG_READABLE);
    stream.destroySwapChain(msaaSc);
    executeQueuedCommands(queue, stream);

    // Windowed with both unsupported sRGB and MSAAx4: both are cleared, READABLE preserved.
    auto const bothSc = stream.createSwapChain(&dummyWindow,
            SWAP_CHAIN_CONFIG_SRGB_COLORSPACE | SWAP_CHAIN_CONFIG_MSAA_4_SAMPLES |
                    SWAP_CHAIN_CONFIG_READABLE);
    executeQueuedCommands(queue, stream);
    EXPECT_EQ(platform.lastCreateSwapChainFlags, SWAP_CHAIN_CONFIG_READABLE);
    stream.destroySwapChain(bothSc);
    executeQueuedCommands(queue, stream);

    driver->terminate();
    delete driver;
}

} // namespace test
