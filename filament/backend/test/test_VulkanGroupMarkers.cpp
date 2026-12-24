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
#include "Skip.h"

#include "vulkan/VulkanCommands.h"
#include "vulkan/VulkanDriver.h"

#include <backend/Platform.h>

#include <bluevk/BlueVK.h>

#include <private/utils/InternalDebugRegistry.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace test {

using namespace bluevk;
using namespace filament::backend;

struct VulkanGroupMarkersTestPeer {
    static VulkanCommands& commands(VulkanDriver& driver) noexcept { return driver.mCommands; }
};

namespace {

bool isDebugUtilsAvailable() {
    uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> extensions(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, extensions.data());
    return std::any_of(extensions.begin(), extensions.end(), [](auto const& extension) {
        return strcmp(extension.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0;
    });
}

// Records a command that has no side effect, so that the command buffer has something to submit.
void recordWork(VulkanCommandBuffer& commands) {
    VkMemoryBarrier const barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
    };
    vkCmdPipelineBarrier(commands.buffer(), VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

} // namespace

class VulkanGroupMarkersTest : public BackendTest {
protected:
    VulkanGroupMarkersTest() : BackendTest(makeDriverConfig()) {}

    void SetUp() override {
        SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan group markers");
        if (!isDebugUtilsAvailable()) {
            GTEST_SKIP() << "VK_EXT_debug_utils is not available";
        }

        // Every check below passes trivially when group markers are disabled.
        commands().pushGroupMarker("probe");
        ASSERT_EQ(topMarker(), "probe") << "Group markers are disabled";
        commands().popGroupMarker();

        // The driver records commands when it is created. Submit them so that the pools are idle.
        commands().flush();
    }

    VulkanCommands& commands() {
        return VulkanGroupMarkersTestPeer::commands(static_cast<VulkanDriver&>(getDriver()));
    }

    std::string topMarker() { return commands().getTopGroupMarker().c_str_safe(); }

private:
    static Platform::DriverConfig makeDriverConfig() {
        static bool enableDebugUtilsNames = true;
        static utils::InternalDebugRegistry debugRegistry;
        debugRegistry.registerProperty("d.vulkan.debug_utils_names", &enableDebugUtilsNames);
        Platform::DriverConfig config = getDriverConfig();
        config.debugRegistry = &debugRegistry;
        return config;
    }
};

TEST_F(VulkanGroupMarkersTest, IdleGroupsSubmitNothing) {
    if (getDriverApi().isProtectedContentSupported()) {
        // The protected pool is created on first use. Leave it idle, like the regular one.
        recordWork(commands().getProtected());
        ASSERT_TRUE(commands().flush());
    }

    commands().pushGroupMarker("idle");
    ASSERT_EQ(topMarker(), "idle");
    commands().insertEventMarker("event", 5);
    commands().popGroupMarker();
    EXPECT_FALSE(commands().flush());

    commands().pushGroupMarker("idle across flush");
    EXPECT_FALSE(commands().flush());
    commands().popGroupMarker();
    EXPECT_FALSE(commands().flush());

    commands().pushGroupMarker("busy");
    recordWork(commands().get());
    commands().popGroupMarker();
    EXPECT_TRUE(commands().flush());
}

TEST_F(VulkanGroupMarkersTest, NestedGroupsSpanningFlushStayBalanced) {
    commands().pushGroupMarker("outer");
    ASSERT_EQ(topMarker(), "outer");
    commands().pushGroupMarker("");
    EXPECT_EQ(topMarker(), "");

    // Both groups were opened while idle, so they are replayed here.
    recordWork(commands().get());
    commands().pushGroupMarker("inner");
    EXPECT_EQ(topMarker(), "inner");
    EXPECT_TRUE(commands().flush());

    // Closed while idle, so it must not be replayed below.
    commands().popGroupMarker();
    EXPECT_EQ(topMarker(), "");

    recordWork(commands().get());
    commands().popGroupMarker();
    EXPECT_EQ(topMarker(), "outer");
    commands().popGroupMarker();
    EXPECT_EQ(topMarker(), "");
    EXPECT_TRUE(commands().flush());
    EXPECT_FALSE(commands().flush());
}

TEST_F(VulkanGroupMarkersTest, DeeplyNestedGroupsSpanningFlushStayBalanced) {
    // Enough groups to wrap an 8-bit counter back to zero.
    constexpr int GROUP_COUNT = 256;

    for (int i = 0; i < GROUP_COUNT; ++i) {
        commands().pushGroupMarker(std::to_string(i).c_str());
        ASSERT_EQ(topMarker(), std::to_string(i));
    }
    recordWork(commands().get());
    EXPECT_TRUE(commands().flush());

    recordWork(commands().get());
    for (int i = GROUP_COUNT - 1; i >= 0; --i) {
        ASSERT_EQ(topMarker(), std::to_string(i));
        commands().popGroupMarker();
    }
    EXPECT_EQ(topMarker(), "");
    EXPECT_TRUE(commands().flush());
}

TEST_F(VulkanGroupMarkersTest, ProtectedPoolCreatedInsideGroupReplaysIt) {
    if (!getDriverApi().isProtectedContentSupported()) {
        GTEST_SKIP() << "Protected content is not supported";
    }

    commands().pushGroupMarker("outer");
    ASSERT_EQ(topMarker(), "outer");

    recordWork(commands().getProtected());
    EXPECT_EQ(topMarker(), "outer");

    // Closes the group on the protected command buffer, which asserts that it was replayed there.
    commands().popGroupMarker();
    EXPECT_EQ(topMarker(), "");
    EXPECT_TRUE(commands().flush());
}

} // namespace test
