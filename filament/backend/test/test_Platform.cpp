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

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include "vulkan/utils/Conversion.h"
#include "vulkan/VulkanContext.h"
#endif

#include <private/backend/Driver.h>
#include <private/backend/PlatformFactory.h>

#include <backend/Platform.h>
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include <backend/platforms/VulkanPlatform.h>
#endif

#include <utils/Panic.h>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <utility>

namespace test {

using namespace filament;
using namespace filament::backend;

class PlatformTest : public BackendTest {
public:
    PlatformTest() = default;
};


TEST_F(PlatformTest, GetDeviceInfo) {
    Platform* platform = getPlatform();
    Driver* driver = &getDriver();
    auto backend = BackendTest::sBackend;

    ASSERT_NE(platform, nullptr);

    // Test valid queries for the current platform (will be either GL, Vulkan, or Metal depending on
    // host)
    if (backend == Backend::OPENGL) {
        platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_RENDERER, driver);
        platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_VENDOR, driver);
        platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_VERSION, driver);

        // Test that calling with nullptr driver on supported types returns empty CString
        EXPECT_TRUE(platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_RENDERER, nullptr)
                        .empty());
        EXPECT_TRUE(
                platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_VENDOR, nullptr).empty());
        EXPECT_TRUE(
                platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_VERSION, nullptr).empty());


        // Death tests for Vulkan info on OpenGL platform
#ifdef __EXCEPTIONS
        EXPECT_THROW(platform->getDeviceInfo(Platform::DeviceInfoType::VULKAN_DEVICE_NAME, nullptr), utils::PostconditionPanic);
#elif defined(GTEST_HAS_DEATH_TEST) && GTEST_HAS_DEATH_TEST
        // Death tests are unavailable on iOS-family platforms.
        EXPECT_DEATH(platform->getDeviceInfo(Platform::DeviceInfoType::VULKAN_DEVICE_NAME, nullptr),
                "Unsupported DeviceInfoType");
#endif
    } else if (backend == Backend::VULKAN) {
        platform->getDeviceInfo(Platform::DeviceInfoType::VULKAN_DEVICE_NAME, driver);
        platform->getDeviceInfo(Platform::DeviceInfoType::VULKAN_DRIVER_NAME, driver);
        platform->getDeviceInfo(Platform::DeviceInfoType::VULKAN_DRIVER_INFO, driver);

        // Death tests for OpenGL info on Vulkan platform
#ifdef __EXCEPTIONS
        EXPECT_THROW(platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_RENDERER, nullptr), utils::PostconditionPanic);
#elif defined(GTEST_HAS_DEATH_TEST) && GTEST_HAS_DEATH_TEST
        // Death tests are unavailable on iOS-family platforms.
        EXPECT_DEATH(platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_RENDERER, nullptr),
                "Unsupported DeviceInfoType");
#endif
    }
}

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
TEST_F(PlatformTest, VulkanRenderTargetFormatSupport) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test verifies Vulkan format feature queries.";
    }

    struct FormatFeature {
        TextureFormat textureFormat;
        VkFormat vulkanFormat;
        VkFormatFeatureFlagBits requiredFeature;
    };

    constexpr std::array FORMAT_FEATURES = {
        FormatFeature{ TextureFormat::RGBA8, VK_FORMAT_R8G8B8A8_UNORM,
                VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT },
        FormatFeature{ TextureFormat::DEPTH16, VK_FORMAT_D16_UNORM,
                VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT },
        FormatFeature{ TextureFormat::DEPTH24, VK_FORMAT_X8_D24_UNORM_PACK32,
                VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT },
        FormatFeature{ TextureFormat::DEPTH32F, VK_FORMAT_D32_SFLOAT,
                VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT },
        FormatFeature{ TextureFormat::DEPTH24_STENCIL8, VK_FORMAT_D24_UNORM_S8_UINT,
                VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT },
        FormatFeature{ TextureFormat::DEPTH32F_STENCIL8, VK_FORMAT_D32_SFLOAT_S8_UINT,
                VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT },
        FormatFeature{ TextureFormat::STENCIL8, VK_FORMAT_S8_UINT,
                VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT },
    };

    VkPhysicalDevice const physicalDevice =
            static_cast<VulkanPlatform*>(getPlatform())->getPhysicalDevice();
    for (FormatFeature const& format : FORMAT_FEATURES) {
        VkFormatProperties properties;
        bluevk::vkGetPhysicalDeviceFormatProperties(
                physicalDevice, format.vulkanFormat, &properties);
        bool const expected =
                (properties.optimalTilingFeatures & format.requiredFeature) != 0;
        EXPECT_EQ(expected, getDriver().isRenderTargetFormatSupported(format.textureFormat));
    }
    EXPECT_FALSE(getDriver().isTextureFormatMipmappable(TextureFormat::STENCIL8));
}

namespace {

int sFormatPropertiesCalls = 0;

VKAPI_ATTR void VKAPI_CALL countFormatProperties(VkPhysicalDevice, VkFormat,
        VkFormatProperties*) {
    sFormatPropertiesCalls++;
}

} // namespace

// Verifies the format support of all the texture formats, and that it doesn't query the device.
TEST_F(PlatformTest, VulkanFormatSupportIsCached) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test verifies Vulkan format feature queries.";
    }

    VkPhysicalDevice const physicalDevice =
            static_cast<VulkanPlatform*>(getPlatform())->getPhysicalDevice();
    constexpr uint16_t FORMAT_COUNT = uint16_t(TextureFormat::RGBA16_SNORM) + 1;
    std::array<VkFormatFeatureFlags, FORMAT_COUNT> expected = {};
    for (uint16_t i = 0; i < FORMAT_COUNT; ++i) {
        VkFormat const format = fvkutils::getVkFormat(TextureFormat(i));
        if (format != VK_FORMAT_UNDEFINED) {
            VkFormatProperties properties;
            bluevk::vkGetPhysicalDeviceFormatProperties(physicalDevice, format, &properties);
            expected[i] = properties.optimalTilingFeatures;
        }
    }

    sFormatPropertiesCalls = 0;
    PFN_vkGetPhysicalDeviceFormatProperties const getFormatProperties =
            std::exchange(bluevk::vkGetPhysicalDeviceFormatProperties, countFormatProperties);
    Driver& driver = getDriver();
    for (uint16_t i = 0; i < FORMAT_COUNT; ++i) {
        TextureFormat const format = TextureFormat(i);
        SCOPED_TRACE(i);
        EXPECT_EQ(driver.isTextureFormatSupported(format), expected[i] != 0);
        EXPECT_EQ(driver.isTextureFormatFilterable(format),
                (expected[i] & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0);
        VkFormatFeatureFlags const attachmentFeature =
                isDepthFormat(format) || isStencilFormat(format)
                        ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT
                        : VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
        EXPECT_EQ(driver.isRenderTargetFormatSupported(format),
                (expected[i] & attachmentFeature) != 0);
    }
    bluevk::vkGetPhysicalDeviceFormatProperties = getFormatProperties;
    EXPECT_EQ(sFormatPropertiesCalls, 0);

    // If this fails, then RGBA16_SNORM isn't the last format anymore. Update
    // VulkanContext::LAST_TEXTURE_FORMAT, and FORMAT_COUNT above.
    EXPECT_EQ(fvkutils::getVkFormat(TextureFormat(FORMAT_COUNT)), VK_FORMAT_UNDEFINED);
    for (uint16_t const format : { FORMAT_COUNT, uint16_t(0xFFFF) }) {
        EXPECT_FALSE(driver.isTextureFormatSupported(TextureFormat(format)));
        EXPECT_EQ(VulkanContext{}.getFormatProperties(TextureFormat(format)).optimalTilingFeatures,
                0u);
    }
}

namespace {

class FailingVulkanPlatform : public VulkanPlatform {
public:
    enum class FailureStage {
        CREATE_INSTANCE,
        SELECT_PHYSICAL_DEVICE,
        CREATE_LOGICAL_DEVICE,
    };

    explicit FailingVulkanPlatform(FailureStage stage) noexcept : mStage(stage) {}

    bool createInstanceCalled = false;
    bool selectPhysicalDeviceCalled = false;
    bool createDeviceCalled = false;
    VkInstance createdInstance = VK_NULL_HANDLE;
    VkInstance selectPhysicalDeviceInstanceArg = VK_NULL_HANDLE;
    VkPhysicalDevice selectedPhysicalDevice = VK_NULL_HANDLE;

protected:
    ExtensionSet getSwapchainInstanceExtensions() const override {
        return {};
    }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, VkExtent2D{} };
    }

    VkInstance createVkInstance(VkInstanceCreateInfo const& createInfo) noexcept override {
        createInstanceCalled = true;
        if (mStage == FailureStage::CREATE_INSTANCE) {
            return VK_NULL_HANDLE;
        }
        createdInstance = VulkanPlatform::createVkInstance(createInfo);
        return createdInstance;
    }

    VkPhysicalDevice selectVkPhysicalDevice(VkInstance instance) noexcept override {
        selectPhysicalDeviceCalled = true;
        selectPhysicalDeviceInstanceArg = instance;
        if (mStage == FailureStage::SELECT_PHYSICAL_DEVICE) {
            return VK_NULL_HANDLE;
        }
        selectedPhysicalDevice = VulkanPlatform::selectVkPhysicalDevice(instance);
        return selectedPhysicalDevice;
    }

    VkDevice createVkDevice(VkDeviceCreateInfo const& createInfo) noexcept override {
        createDeviceCalled = true;
        if (mStage == FailureStage::CREATE_LOGICAL_DEVICE) {
            return VK_NULL_HANDLE;
        }
        return VulkanPlatform::createVkDevice(createInfo);
    }

private:
    FailureStage mStage;
};

} // namespace

TEST(VulkanPlatformTest, CreateDriverFailsGracefullyOnNullInstance) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    FailingVulkanPlatform platform(FailingVulkanPlatform::FailureStage::CREATE_INSTANCE);
    Platform::DriverConfig const driverConfig;
    Driver* const driver = platform.createDriver(nullptr, driverConfig);

    EXPECT_EQ(driver, nullptr);
    EXPECT_TRUE(platform.createInstanceCalled);
    EXPECT_FALSE(platform.selectPhysicalDeviceCalled);
    EXPECT_FALSE(platform.createDeviceCalled);
    EXPECT_EQ(platform.getInstance(), VK_NULL_HANDLE);
    EXPECT_EQ(platform.getPhysicalDevice(), VK_NULL_HANDLE);
    EXPECT_EQ(platform.getDevice(), VK_NULL_HANDLE);
}

TEST(VulkanPlatformTest, CreateDriverFailsGracefullyOnNullPhysicalDevice) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    FailingVulkanPlatform platform(FailingVulkanPlatform::FailureStage::SELECT_PHYSICAL_DEVICE);
    Platform::DriverConfig const driverConfig;
    Driver* const driver = platform.createDriver(nullptr, driverConfig);

    EXPECT_EQ(driver, nullptr);
    EXPECT_TRUE(platform.createInstanceCalled);
    EXPECT_NE(platform.createdInstance, VK_NULL_HANDLE);
    EXPECT_TRUE(platform.selectPhysicalDeviceCalled);
    EXPECT_EQ(platform.selectPhysicalDeviceInstanceArg, platform.createdInstance);
    EXPECT_FALSE(platform.createDeviceCalled);
    EXPECT_EQ(platform.getInstance(), VK_NULL_HANDLE);
    EXPECT_EQ(platform.getPhysicalDevice(), VK_NULL_HANDLE);
    EXPECT_EQ(platform.getDevice(), VK_NULL_HANDLE);
}

TEST(VulkanPlatformTest, CreateDriverFailsGracefullyOnNullLogicalDevice) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    FailingVulkanPlatform platform(FailingVulkanPlatform::FailureStage::CREATE_LOGICAL_DEVICE);
    Platform::DriverConfig const driverConfig;
    Driver* const driver = platform.createDriver(nullptr, driverConfig);

    EXPECT_EQ(driver, nullptr);
    EXPECT_TRUE(platform.createInstanceCalled);
    EXPECT_NE(platform.createdInstance, VK_NULL_HANDLE);
    EXPECT_TRUE(platform.selectPhysicalDeviceCalled);
    EXPECT_NE(platform.selectedPhysicalDevice, VK_NULL_HANDLE);
    EXPECT_TRUE(platform.createDeviceCalled);
    EXPECT_EQ(platform.getInstance(), VK_NULL_HANDLE);
    EXPECT_EQ(platform.getPhysicalDevice(), VK_NULL_HANDLE);
    EXPECT_EQ(platform.getDevice(), VK_NULL_HANDLE);
}
#endif

} // namespace test
