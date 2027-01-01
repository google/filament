/*
 * Copyright (C) 2027 The Android Open Source Project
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

#include <private/backend/Driver.h>

#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <set>
#include <thread>
#include <utility>

#include <string.h>

namespace test {

using namespace filament::backend;

namespace {

class HeadlessPlatform : public VulkanPlatform {
protected:
    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, VkExtent2D{} };
    }
};

// Fails after creating its instance.
class FailingPlatform : public HeadlessPlatform {
protected:
    VkPhysicalDevice selectVkPhysicalDevice(VkInstance) noexcept override {
        return VK_NULL_HANDLE;
    }
};

// A platform and its driver, which terminate together.
struct Context {
    explicit Context(VulkanPlatform::VulkanSharedContext* sharedContext = nullptr)
            : driver(platform.createDriver(sharedContext, {})) {}

    ~Context() { terminate(); }

    void terminate() {
        if (driver) {
            driver->terminate();
            delete driver;
            driver = nullptr;
        }
    }

    VkInstance instance() const { return platform.getInstance(); }
    VkDevice device() const { return platform.getDevice(); }

    HeadlessPlatform platform;
    Driver* driver;
};

PFN_vkVoidFunction getCmdDraw() {
    return (PFN_vkVoidFunction) bluevk::vkCmdDraw;
}

// Device functions that only work with the driver of this device.
PFN_vkVoidFunction getDeviceCmdDraw(Context const& context) {
    return bluevk::vkGetDeviceProcAddr(context.device(), "vkCmdDraw");
}

// Device functions that work with all the devices of this instance.
PFN_vkVoidFunction getLoaderCmdDraw(VkInstance instance) {
    return bluevk::vkGetInstanceProcAddr(instance, "vkCmdDraw");
}

VulkanPlatform::VulkanSharedContext getSharedContext(Context const& owner) {
    return {
        .instance = owner.platform.getInstance(),
        .physicalDevice = owner.platform.getPhysicalDevice(),
        .logicalDevice = owner.platform.getDevice(),
        .graphicsQueueFamilyIndex = owner.platform.getGraphicsQueueFamilyIndex(),
        .graphicsQueueIndex = owner.platform.getGraphicsQueueIndex(),
    };
}

// Creates another device with the instance of the context.
VkDevice createDevice(Context const& context) {
    float const priority = 1.0f;
    VkDeviceQueueCreateInfo const queueInfo{
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = context.platform.getGraphicsQueueFamilyIndex(),
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    VkDeviceCreateInfo const info{
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queueInfo,
    };
    VkDevice device = VK_NULL_HANDLE;
    EXPECT_EQ(bluevk::vkCreateDevice(context.platform.getPhysicalDevice(), &info, nullptr, &device),
            VK_SUCCESS);
    return device;
}

// Changes a value, such as a function of BlueVK, until the end of the scope.
template<typename T>
class ScopedOverride {
public:
    ScopedOverride(T& target, T value) : mTarget(target), mPrevious(std::exchange(target, value)) {}
    ~ScopedOverride() { mTarget = mPrevious; }

    ScopedOverride(ScopedOverride const&) = delete;
    ScopedOverride& operator=(ScopedOverride const&) = delete;

private:
    T& mTarget;
    T const mPrevious;
};

// Records the instances that the functions of BlueVK are loaded from.
class LoadRecorder {
public:
    LoadRecorder() {
        sInstances.clear();
        sGetInstanceProcAddr =
                std::exchange(bluevk::vkGetInstanceProcAddr, getInstanceProcAddr);
    }

    ~LoadRecorder() { bluevk::vkGetInstanceProcAddr = sGetInstanceProcAddr; }

    std::set<VkInstance> takeInstances() { return std::exchange(sInstances, {}); }

private:
    static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL getInstanceProcAddr(VkInstance instance,
            char const* name) {
        // The first one is loaded with the instance functions. The second one is loaded with the
        // device functions, and never comes from the device because its extension is not enabled.
        if (strcmp(name, "vkCreateDevice") == 0 ||
                strcmp(name, "vkCreateSharedSwapchainsKHR") == 0) {
            sInstances.insert(instance);
        }
        return sGetInstanceProcAddr(instance, name);
    }

    static PFN_vkGetInstanceProcAddr sGetInstanceProcAddr;
    static std::set<VkInstance> sInstances;
};

PFN_vkGetInstanceProcAddr LoadRecorder::sGetInstanceProcAddr = nullptr;
std::set<VkInstance> LoadRecorder::sInstances;

PFN_vkDestroyDevice sDestroyDevice = nullptr;
int sDestroyDeviceCalls = 0;

VKAPI_ATTR void VKAPI_CALL countDestroyDevice(VkDevice device,
        VkAllocationCallbacks const* allocator) {
    sDestroyDeviceCalls++;
    sDestroyDevice(device, allocator);
}

int sDestroyInstanceCalls = 0;

VKAPI_ATTR void VKAPI_CALL countDestroyInstance(VkInstance, VkAllocationCallbacks const*) {
    sDestroyInstanceCalls++;
}

class VulkanDeviceBindingTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (BackendTest::sBackend != Backend::VULKAN) {
            GTEST_SKIP() << "This test requires the Vulkan backend.";
        }
    }
};

} // anonymous namespace

TEST_F(VulkanDeviceBindingTest, SingleDeviceSkipsTheLoader) {
    Context context;
    ASSERT_NE(context.driver, nullptr);
    EXPECT_EQ(getCmdDraw(), getDeviceCmdDraw(context));

    // The instance is in use, so this does nothing.
    bluevk::bindInstance(context.instance());
    EXPECT_EQ(getCmdDraw(), getDeviceCmdDraw(context));
}

TEST_F(VulkanDeviceBindingTest, FunctionsThatAreNotEnabledAreNotNull) {
    Context context;
    ASSERT_NE(context.driver, nullptr);
    // Filament never enables VK_KHR_display_swapchain.
    ASSERT_EQ(bluevk::vkGetDeviceProcAddr(context.device(), "vkCreateSharedSwapchainsKHR"),
            nullptr);
    EXPECT_EQ((PFN_vkVoidFunction) bluevk::vkCreateSharedSwapchainsKHR,
            bluevk::vkGetInstanceProcAddr(context.instance(), "vkCreateSharedSwapchainsKHR"));
}

TEST_F(VulkanDeviceBindingTest, DevicesOfTheSameInstanceUseTheLoader) {
    Context context;
    ASSERT_NE(context.driver, nullptr);
    VkDevice const device = createDevice(context);

    bluevk::bindDevice(context.instance(), device);
    EXPECT_EQ(getCmdDraw(), getLoaderCmdDraw(context.instance()));
    // This works with both devices.
    EXPECT_EQ(bluevk::vkDeviceWaitIdle(context.device()), VK_SUCCESS);
    EXPECT_EQ(bluevk::vkDeviceWaitIdle(device), VK_SUCCESS);

    bluevk::unbindDevice(device);
    EXPECT_EQ(getCmdDraw(), getDeviceCmdDraw(context));
    auto const destroyDevice = (PFN_vkDestroyDevice) bluevk::vkGetInstanceProcAddr(
            context.instance(), "vkDestroyDevice");
    destroyDevice(device, nullptr);
}

TEST_F(VulkanDeviceBindingTest, DevicesOfSeveralInstancesUseTheLoader) {
    Context first;
    ASSERT_NE(first.driver, nullptr);
    {
        Context second;
        ASSERT_NE(second.driver, nullptr);
        ASSERT_NE(first.device(), second.device());
        EXPECT_EQ(getCmdDraw(), getLoaderCmdDraw(second.instance()));
    }
    // Only the first device is left.
    EXPECT_EQ(getCmdDraw(), getDeviceCmdDraw(first));
}

// The functions must not come from an instance that is about to be destroyed.
TEST_F(VulkanDeviceBindingTest, FunctionsComeFromALiveInstance) {
    Context first;
    Context second;
    Context third;
    ASSERT_NE(first.driver, nullptr);
    ASSERT_NE(second.driver, nullptr);
    ASSERT_NE(third.driver, nullptr);
    VkInstance const firstInstance = first.instance();
    VkInstance const secondInstance = second.instance();
    LoadRecorder recorder;
    // The functions come from the third instance, so they must be loaded again.
    third.terminate();
    EXPECT_EQ(recorder.takeInstances(), std::set<VkInstance>{ firstInstance });

    // This does nothing because the functions already come from the loader.
    bluevk::bindDevice(secondInstance, second.device());
    bluevk::unbindDevice(second.device());
    EXPECT_EQ(recorder.takeInstances(), std::set<VkInstance>{});

    first.terminate();
    EXPECT_EQ(recorder.takeInstances(), std::set<VkInstance>{ secondInstance });
    second.terminate();
    EXPECT_EQ(recorder.takeInstances(), std::set<VkInstance>{ secondInstance });
}

// The remaining device isn't always the first one.
TEST_F(VulkanDeviceBindingTest, TerminateInCreationOrder) {
    Context first;
    Context second;
    ASSERT_NE(first.driver, nullptr);
    ASSERT_NE(second.driver, nullptr);
    first.terminate();
    EXPECT_EQ(getCmdDraw(), getDeviceCmdDraw(second));
    second.terminate();
}

TEST_F(VulkanDeviceBindingTest, SharedDeviceSkipsTheLoader) {
    Context owner;
    ASSERT_NE(owner.driver, nullptr);
    VulkanPlatform::VulkanSharedContext sharedContext = getSharedContext(owner);
    {
        Context shared(&sharedContext);
        ASSERT_NE(shared.driver, nullptr);
        EXPECT_EQ(getCmdDraw(), getDeviceCmdDraw(owner));

        // The formats are also available with a shared context.
        for (uint16_t i = 0; i <= uint16_t(TextureFormat::RGBA16_SNORM); ++i) {
            TextureFormat const format = TextureFormat(i);
            EXPECT_EQ(shared.driver->isTextureFormatSupported(format),
                    owner.driver->isTextureFormatSupported(format));
        }
        EXPECT_TRUE(shared.driver->isTextureFormatSupported(TextureFormat::RGBA8));
    }
    // The device is still bound by its owner.
    EXPECT_EQ(getCmdDraw(), getDeviceCmdDraw(owner));
}

// Sharing a context must not write to the functions, because other threads can be using them.
TEST_F(VulkanDeviceBindingTest, SharedDeviceDoesNotChangeTheFunctions) {
    Context owner;
    ASSERT_NE(owner.driver, nullptr);
    VulkanPlatform::VulkanSharedContext sharedContext = getSharedContext(owner);

    // Loading the functions would replace these.
    auto const cmdDraw = (PFN_vkCmdDraw) uintptr_t(1);
    auto const destroyInstance = (PFN_vkDestroyInstance) uintptr_t(2);
    auto const createInstance = (PFN_vkCreateInstance) uintptr_t(3);
    ScopedOverride const cmdDrawOverride(bluevk::vkCmdDraw, cmdDraw);
    ScopedOverride const destroyInstanceOverride(bluevk::vkDestroyInstance, destroyInstance);
    ScopedOverride const createInstanceOverride(bluevk::vkCreateInstance, createInstance);
    {
        Context shared(&sharedContext);
        ASSERT_NE(shared.driver, nullptr);
        EXPECT_EQ(bluevk::vkCmdDraw, cmdDraw);
    }
    EXPECT_EQ(bluevk::vkCmdDraw, cmdDraw);
    EXPECT_EQ(bluevk::vkDestroyInstance, destroyInstance);
    EXPECT_EQ(bluevk::vkCreateInstance, createInstance);
}

// This is meant for the thread sanitizer.
TEST_F(VulkanDeviceBindingTest, SharedDeviceCanBeBoundWhileItIsInUse) {
    Context owner;
    ASSERT_NE(owner.driver, nullptr);
    VkInstance const instance = owner.instance();
    VkDevice const device = owner.device();

    std::atomic_bool started = false;
    std::atomic_bool done = false;
    std::thread user([&started, &done, device]() {
        while (!done) {
            bluevk::vkGetDeviceProcAddr(device, "vkCmdDraw");
            VkFence fence = VK_NULL_HANDLE;
            VkFenceCreateInfo const info{ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
            bluevk::vkCreateFence(device, &info, nullptr, &fence);
            bluevk::vkDestroyFence(device, fence, nullptr);
            started = true;
        }
    });
    while (!started) {
        std::this_thread::yield();
    }
    for (int i = 0; i < 100; ++i) {
        EXPECT_TRUE(bluevk::initialize());
        bluevk::bindInstance(instance);
        bluevk::bindDevice(instance, device);
        bluevk::unbindDevice(device);
    }
    done = true;
    user.join();
    EXPECT_EQ(getCmdDraw(), getDeviceCmdDraw(owner));
}

// The functions must not come from the instance of a platform that failed, which is destroyed.
// Using the remaining device again must not change them.
TEST_F(VulkanDeviceBindingTest, FailedPlatformRestoresTheFunctions) {
    Context context;
    ASSERT_NE(context.driver, nullptr);
    FailingPlatform failing;
    EXPECT_EQ(failing.createDriver(nullptr, {}), nullptr);
    EXPECT_EQ(getCmdDraw(), getDeviceCmdDraw(context));

    LoadRecorder recorder;
    bluevk::bindInstance(context.instance());
    bluevk::bindDevice(context.instance(), context.device());
    bluevk::unbindDevice(context.device());
    EXPECT_EQ(recorder.takeInstances(), std::set<VkInstance>{});
}

// The functions change when binding a device for the first time, but never after that.
TEST_F(VulkanDeviceBindingTest, BindingADeviceAgainDoesNotChangeTheFunctions) {
    Context context;
    ASSERT_NE(context.driver, nullptr);
    VkInstance instance = VK_NULL_HANDLE;
    VkInstanceCreateInfo const info{ .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ASSERT_EQ(bluevk::vkCreateInstance(&info, nullptr, &instance), VK_SUCCESS);
    bluevk::bindInstance(instance);

    LoadRecorder recorder;
    bluevk::bindDevice(context.instance(), context.device());
    bluevk::unbindDevice(context.device());
    EXPECT_EQ(recorder.takeInstances(), std::set<VkInstance>{});

    // The instance of the device is in use, so this does nothing.
    bluevk::unbindInstance(context.instance());
    EXPECT_EQ(recorder.takeInstances(), std::set<VkInstance>{});

    auto const destroyInstance = (PFN_vkDestroyInstance) bluevk::vkGetInstanceProcAddr(
            instance, "vkDestroyInstance");
    bluevk::vkCreateDevice = nullptr;
    bluevk::unbindInstance(instance);
    EXPECT_EQ(recorder.takeInstances(), std::set<VkInstance>{ context.instance() });
    // The instance functions are also loaded again.
    EXPECT_NE(bluevk::vkCreateDevice, nullptr);
    EXPECT_EQ(getCmdDraw(), getDeviceCmdDraw(context));
    destroyInstance(instance, nullptr);
}

// With several instances, the functions of BlueVK might come from another one.
TEST_F(VulkanDeviceBindingTest, InstanceIsDestroyedWithItsOwnFunction) {
    Context context;
    ASSERT_NE(context.driver, nullptr);
    sDestroyInstanceCalls = 0;
    ScopedOverride<PFN_vkDestroyInstance> const destroyInstance(
            bluevk::vkDestroyInstance, countDestroyInstance);
    context.terminate();
    EXPECT_EQ(sDestroyInstanceCalls, 0);
}

TEST_F(VulkanDeviceBindingTest, NullHandlesAreNotBound) {
    Context context;
    ASSERT_NE(context.driver, nullptr);
#if defined(NDEBUG)
    bluevk::bindDevice(context.instance(), VK_NULL_HANDLE);
    bluevk::bindDevice(VK_NULL_HANDLE, context.device());
    EXPECT_EQ(getCmdDraw(), getDeviceCmdDraw(context));
    // The second call must not have increased the count.
    bluevk::unbindDevice(context.device());
    EXPECT_EQ(getCmdDraw(), getLoaderCmdDraw(context.instance()));
    bluevk::bindDevice(context.instance(), context.device());
#elif defined(GTEST_HAS_DEATH_TEST) && GTEST_HAS_DEATH_TEST
    EXPECT_DEATH(bluevk::bindDevice(context.instance(), VK_NULL_HANDLE), "");
    EXPECT_DEATH(bluevk::bindDevice(VK_NULL_HANDLE, context.device()), "");
#endif
}

// The device must be destroyed with the function that was loaded while it was bound. After that,
// the function might belong to the driver of another device.
TEST_F(VulkanDeviceBindingTest, TerminateUsesTheFunctionOfTheBoundDevice) {
    Context context;
    ASSERT_NE(context.driver, nullptr);
    sDestroyDeviceCalls = 0;
    sDestroyDevice = bluevk::vkDestroyDevice;
    bluevk::vkDestroyDevice = countDestroyDevice;
    context.terminate();
    EXPECT_EQ(sDestroyDeviceCalls, 1);
    EXPECT_NE(bluevk::vkDestroyDevice, countDestroyDevice);
}

TEST_F(VulkanDeviceBindingTest, NoDeviceUsesTheLoader) {
    Context context;
    ASSERT_NE(context.driver, nullptr);
    VkInstance const instance = context.instance();
    VkDevice const device = context.device();

    // Unbinding a device that isn't bound does nothing.
    bluevk::unbindDevice(VK_NULL_HANDLE);
    EXPECT_EQ(getCmdDraw(), getDeviceCmdDraw(context));

    bluevk::unbindDevice(device);
    EXPECT_EQ(getCmdDraw(), getLoaderCmdDraw(instance));
    bluevk::unbindDevice(device);
    EXPECT_EQ(getCmdDraw(), getLoaderCmdDraw(instance));

    // The driver is going to unbind it.
    bluevk::bindDevice(instance, device);
    EXPECT_EQ(getCmdDraw(), getDeviceCmdDraw(context));
}

// Without vkGetDeviceProcAddr(), all the functions come from the loader.
TEST_F(VulkanDeviceBindingTest, NoDeviceProcAddrUsesTheLoader) {
    Context context;
    ASSERT_NE(context.driver, nullptr);
    bluevk::unbindDevice(context.device());
    // This loads vkGetDeviceProcAddr(), so it must be before the override.
    bluevk::bindInstance(context.instance());
    ScopedOverride<PFN_vkGetDeviceProcAddr> const noDeviceProcAddr(
            bluevk::vkGetDeviceProcAddr, nullptr);
    bluevk::bindDevice(context.instance(), context.device());
    EXPECT_EQ(getCmdDraw(), getLoaderCmdDraw(context.instance()));
}

} // namespace test
