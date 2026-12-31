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

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/CommandBufferAgeCounter.h"
#include "vulkan/VulkanCommands.h"
#include "vulkan/VulkanConstants.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanHandles.h"
#include "vulkan/VulkanPipelineCache.h"

#include <backend/DriverEnums.h>
#include <backend/PipelineState.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

struct VulkanPipelineEvictionTestPeer {
    using PipelineKey = VulkanPipelineCache::PipelineKey;

    static VulkanContext& context(VulkanDriver& driver) noexcept { return driver.mContext; }

    static VulkanCommands& commands(VulkanDriver& driver) noexcept { return driver.mCommands; }

    static VulkanPipelineCache& pipelineCache(VulkanDriver& driver) noexcept {
        return driver.mPipelineCache;
    }

    static fvkmemory::resource_ptr<VulkanProgram> getProgram(VulkanDriver& driver,
            Handle<HwProgram> handle) {
        return fvkmemory::resource_ptr<VulkanProgram>::cast(&driver.mResourceManager, handle);
    }

    static void setPolicy(VulkanContext& context, PipelineCacheEvictionPolicy policy) noexcept {
        context.mPipelineCacheEvictionPolicy = policy;
    }

    static void setPipelineBinarySupported(VulkanContext& context) noexcept {
        context.mMaintenance5.maintenance5 = VK_TRUE;
        context.mPipelineBinaryFeatures.pipelineBinaries = VK_TRUE;
    }

    static void setPipelineProtectedAccessSupported(VulkanContext& context) noexcept {
        context.mPipelineProtectedAccessSupported = true;
    }

    // A key that differs from the others by its shader. The handles are never dereferenced because
    // the tests that use this replace the pipeline entry points.
    static PipelineKey makeKey(uint32_t id, bool protectedAccess = false) noexcept {
        PipelineKey key = {};
        key.shaders[0] = (VkShaderModule) (uintptr_t) (id + 1);
        key.layout = (VkPipelineLayout) (uintptr_t) 1;
        key.protectedAccess = protectedAccess ? 1 : 0;
        return key;
    }

    static VkPipeline getOrCreate(VulkanPipelineCache& cache, PipelineKey const& key,
            uint64_t age) noexcept {
        cache.mStaticPipelineKey = key;
        cache.mBoundRenderPass = (VkRenderPass) (uintptr_t) 1;
        return cache.getOrCreatePipeline(age)->handle;
    }

    static VkPipeline createForPrewarm(VulkanPipelineCache& cache,
            PipelineKey const& key) noexcept {
        return cache.createPipeline(key, (VkRenderPass) (uintptr_t) 1, nullptr);
    }

    static size_t size(VulkanPipelineCache const& cache) noexcept {
        // Every pipeline must be listed once in the index used to destroy programs.
        size_t indexed = 0;
        for (auto const& [shader, keys] : cache.mProgramKeys) {
            EXPECT_FALSE(keys.empty());
            for (size_t i = 0; i < keys.size(); i++) {
                EXPECT_EQ(keys[i].shaders[0], shader);
                auto const iter = cache.mPipelines.find(keys[i]);
                if (iter == cache.mPipelines.end()) {
                    ADD_FAILURE() << "The index lists a pipeline that is not in the cache.";
                    continue;
                }
                EXPECT_EQ(iter->second.programKeyIndex, i);
            }
            indexed += keys.size();
        }
        EXPECT_EQ(indexed, cache.mPipelines.size());
        return cache.mPipelines.size();
    }

    static size_t retiredCount(VulkanPipelineCache const& cache) noexcept {
        return cache.mRetiredPipelines.size();
    }

    static size_t totalBinarySize(VulkanPipelineCache const& cache) noexcept {
        return cache.mTotalPipelineBinarySize;
    }

    static VkPipelineCache vkPipelineCache(VulkanPipelineCache const& cache) noexcept {
        return cache.mPipelineCache;
    }
};

namespace {

using Peer = VulkanPipelineEvictionTestPeer;

// Replaces a BlueVK entry point for the lifetime of the object.
template<typename T>
class ScopedHook {
public:
    ScopedHook(T& target, T hook) : mTarget(target), original(target) { target = hook; }
    ~ScopedHook() { mTarget = original; }
    ScopedHook(ScopedHook const&) = delete;
    ScopedHook& operator=(ScopedHook const&) = delete;

private:
    T& mTarget;

public:
    T const original;
};

// Returns the first struct of the given type in a pNext chain, or null.
template<typename T>
T* findInChain(void const* pNext, VkStructureType type) {
    auto* s = static_cast<VkBaseOutStructure*>(const_cast<void*>(pNext));
    while (s && s->sType != type) {
        s = s->pNext;
    }
    return reinterpret_cast<T*>(s);
}

// Returns the given pNext chain without the structs of the given type.
void const* removeFromChain(void const* pNext, VkStructureType type) {
    auto* head = static_cast<VkBaseOutStructure*>(const_cast<void*>(pNext));
    for (VkBaseOutStructure** link = &head; *link;) {
        if ((*link)->sType == type) {
            *link = (*link)->pNext;
        } else {
            link = &(*link)->pNext;
        }
    }
    return head;
}

// Records how the backend creates, measures and destroys pipelines. Pipeline binaries are always
// faked, since few drivers support them. Pipelines are either faked or created by the driver.
class PipelineRecorder {
public:
    enum class Mode { FAKE, DRIVER };

    struct Creation {
        VkPipeline handle = VK_NULL_HANDLE;
        VkPipelineCache cache = VK_NULL_HANDLE;
        VkPipelineCreateFlags flags = 0;
        bool hasFlags2 = false;
        VkPipelineCreateFlags2KHR flags2 = 0;
    };

    explicit PipelineRecorder(Mode mode) : mMode(mode) { sInstance = this; }
    ~PipelineRecorder() {
        sInstance = nullptr;
        // Destroying a pipeline too early may block instead of failing the test, so the driver's
        // are only destroyed now.
        if (mMode == Mode::DRIVER && !destroyed.empty()) {
            bluevk::vkDeviceWaitIdle(mDevice);
            for (VkPipeline const pipeline : destroyed) {
                mDestroy.original(mDevice, pipeline, nullptr);
            }
        }
    }

    std::vector<Creation> created;
    std::vector<VkPipeline> destroyed;

    // Size of the single binary of each pipeline.
    size_t binarySize = 0;
    // Pipelines whose binaries were created, and whose captured data was released.
    std::vector<VkPipeline> measured;
    std::vector<VkPipeline> released;
    int liveBinaries = 0;

private:
    static VKAPI_ATTR VkResult VKAPI_CALL createGraphicsPipelines(VkDevice device,
            VkPipelineCache cache, uint32_t count, VkGraphicsPipelineCreateInfo const* infos,
            VkAllocationCallbacks const* allocator, VkPipeline* pipelines) {
        PipelineRecorder& self = *sInstance;
        EXPECT_EQ(count, 1u);
        VkGraphicsPipelineCreateInfo info = infos[0];
        Creation creation = { .cache = cache, .flags = info.flags };
        constexpr VkStructureType FLAGS_2 =
                VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR;
        if (auto const* flags2 =
                        findInChain<VkPipelineCreateFlags2CreateInfoKHR>(info.pNext, FLAGS_2)) {
            creation.hasFlags2 = true;
            creation.flags2 = flags2->flags;
        }
        VkResult result = VK_SUCCESS;
        if (self.mMode == Mode::FAKE) {
            pipelines[0] = (VkPipeline) (uintptr_t) ++self.mFakeCount;
        } else {
            // The device was not necessarily created with VK_KHR_maintenance5.
            info.pNext = removeFromChain(info.pNext, FLAGS_2);
            result = self.mCreate.original(device, cache, 1, &info, allocator, pipelines);
        }
        creation.handle = pipelines[0];
        self.created.push_back(creation);
        return result;
    }

    static VKAPI_ATTR void VKAPI_CALL destroyPipeline(VkDevice device, VkPipeline pipeline,
            VkAllocationCallbacks const*) {
        sInstance->mDevice = device;
        sInstance->destroyed.push_back(pipeline);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createPipelineBinaries(VkDevice,
            VkPipelineBinaryCreateInfoKHR const* info, VkAllocationCallbacks const*,
            VkPipelineBinaryHandlesInfoKHR* binaries) {
        PipelineRecorder& self = *sInstance;
        // The captured data can only be used once, and not after it was released.
        auto const isPipeline = [info](VkPipeline p) { return p == info->pipeline; };
        EXPECT_TRUE(std::none_of(self.released.begin(), self.released.end(), isPipeline));
        if (binaries->pPipelineBinaries) {
            binaries->pPipelineBinaries[0] = (VkPipelineBinaryKHR) (uintptr_t) 1;
            self.measured.push_back(info->pipeline);
            self.liveBinaries++;
        }
        binaries->pipelineBinaryCount = 1;
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL getPipelineBinaryData(VkDevice,
            VkPipelineBinaryDataInfoKHR const*, VkPipelineBinaryKeyKHR*, size_t* size, void*) {
        *size = sInstance->binarySize;
        return VK_SUCCESS;
    }

    static VKAPI_ATTR void VKAPI_CALL destroyPipelineBinary(VkDevice, VkPipelineBinaryKHR,
            VkAllocationCallbacks const*) {
        sInstance->liveBinaries--;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL releaseCapturedPipelineData(VkDevice,
            VkReleaseCapturedPipelineDataInfoKHR const* info, VkAllocationCallbacks const*) {
        sInstance->released.push_back(info->pipeline);
        return VK_SUCCESS;
    }

    static inline PipelineRecorder* sInstance = nullptr;

    Mode const mMode;
    uint32_t mFakeCount = 0;
    VkDevice mDevice = VK_NULL_HANDLE;
    ScopedHook<PFN_vkCreateGraphicsPipelines> mCreate{
        bluevk::vkCreateGraphicsPipelines, createGraphicsPipelines };
    ScopedHook<PFN_vkDestroyPipeline> mDestroy{ bluevk::vkDestroyPipeline, destroyPipeline };
    ScopedHook<PFN_vkCreatePipelineBinariesKHR> mCreateBinaries{
        bluevk::vkCreatePipelineBinariesKHR, createPipelineBinaries };
    ScopedHook<PFN_vkGetPipelineBinaryDataKHR> mGetBinaryData{
        bluevk::vkGetPipelineBinaryDataKHR, getPipelineBinaryData };
    ScopedHook<PFN_vkDestroyPipelineBinaryKHR> mDestroyBinary{
        bluevk::vkDestroyPipelineBinaryKHR, destroyPipelineBinary };
    ScopedHook<PFN_vkReleaseCapturedPipelineDataKHR> mRelease{
        bluevk::vkReleaseCapturedPipelineDataKHR, releaseCapturedPipelineData };
};

// Hands out the VkShaderModule handles of destroyed modules again as soon as possible, which
// drivers are free to do. The modules it creates must be destroyed before it is.
class ShaderModuleRecycler {
public:
    ShaderModuleRecycler() { sInstance = this; }
    ~ShaderModuleRecycler() { sInstance = nullptr; }

    size_t getHandleCount() const { return mModules.size(); }

    size_t getLiveCount() const {
        return mModules.size() -
                std::count(mModules.begin(), mModules.end(), VkShaderModule(VK_NULL_HANDLE));
    }

private:
    static VKAPI_ATTR VkResult VKAPI_CALL createShaderModule(VkDevice device,
            VkShaderModuleCreateInfo const* info, VkAllocationCallbacks const* allocator,
            VkShaderModule* module) {
        ShaderModuleRecycler& self = *sInstance;
        auto& modules = self.mModules;
        auto iter = std::find(modules.begin(), modules.end(), VkShaderModule(VK_NULL_HANDLE));
        if (iter == modules.end()) {
            iter = modules.insert(iter, VK_NULL_HANDLE);
        }
        *module = (VkShaderModule) (uintptr_t) (iter - modules.begin() + 1);
        return self.mCreate.original(device, info, allocator, &*iter);
    }

    static VKAPI_ATTR void VKAPI_CALL destroyShaderModule(VkDevice device, VkShaderModule module,
            VkAllocationCallbacks const* allocator) {
        ShaderModuleRecycler& self = *sInstance;
        self.mDestroy.original(device, self.getModule(module), allocator);
        if (uint64_t const index = (uint64_t) module; index - 1 < self.mModules.size()) {
            self.mModules[index - 1] = VK_NULL_HANDLE;
        }
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createGraphicsPipelines(VkDevice device,
            VkPipelineCache cache, uint32_t count, VkGraphicsPipelineCreateInfo const* infos,
            VkAllocationCallbacks const* allocator, VkPipeline* pipelines) {
        ShaderModuleRecycler& self = *sInstance;
        EXPECT_EQ(count, 1u);
        VkGraphicsPipelineCreateInfo info = infos[0];
        std::vector<VkPipelineShaderStageCreateInfo> stages(
                info.pStages, info.pStages + info.stageCount);
        for (auto& stage : stages) {
            stage.module = self.getModule(stage.module);
        }
        info.pStages = stages.data();
        return self.mCreatePipelines.original(device, cache, 1, &info, allocator, pipelines);
    }

    // The driver's module, given either a handle from this class or one that predates it.
    VkShaderModule getModule(VkShaderModule handle) const {
        uint64_t const index = (uint64_t) handle;
        return index - 1 < mModules.size() ? mModules[index - 1] : handle;
    }

    static inline ShaderModuleRecycler* sInstance = nullptr;

    std::vector<VkShaderModule> mModules;
    ScopedHook<PFN_vkCreateShaderModule> mCreate{
        bluevk::vkCreateShaderModule, createShaderModule };
    ScopedHook<PFN_vkDestroyShaderModule> mDestroy{
        bluevk::vkDestroyShaderModule, destroyShaderModule };
    ScopedHook<PFN_vkCreateGraphicsPipelines> mCreatePipelines{
        bluevk::vkCreateGraphicsPipelines, createGraphicsPipelines };
};

// A platform whose physical device reports the given support for the extensions that
// PipelineCacheEvictionPolicy::SIZE needs, whatever the real one supports.
class PipelineBinaryPlatform : public VulkanPlatform {
public:
    struct Support {
        bool maintenance5Extension = true;
        bool maintenance5Feature = true;
        bool pipelineBinaryExtension = true;
        bool pipelineBinaryFeature = true;
    };

    // The number of functions in VK_KHR_pipeline_binary that the backend needs.
    static constexpr int FUNCTION_COUNT = 4;

    // If missingFunction is less than FUNCTION_COUNT, that function cannot be loaded.
    PipelineBinaryPlatform(Support const& support, int missingFunction)
            : mSupport(support), mMissingFunction(missingFunction) {
        sInstance = this;
    }
    ~PipelineBinaryPlatform() override { sInstance = nullptr; }

    // What the backend enabled on the device.
    Support enabled = { false, false, false, false };

protected:
    // Called after the instance's entry points are loaded, and before the device is queried.
    VkPhysicalDevice selectVkPhysicalDevice(VkInstance instance) noexcept override {
        VkPhysicalDevice const device = VulkanPlatform::selectVkPhysicalDevice(instance);
        mEnumerate = std::make_unique<ScopedHook<PFN_vkEnumerateDeviceExtensionProperties>>(
                bluevk::vkEnumerateDeviceExtensionProperties, enumerateExtensions);
        mGetFeatures = std::make_unique<ScopedHook<PFN_vkGetPhysicalDeviceFeatures2>>(
                bluevk::vkGetPhysicalDeviceFeatures2, getFeatures);

        // The backend checks that these were loaded, but only the size policy calls them.
        replaceFunction(0, mCreateBinaries, bluevk::vkCreatePipelineBinariesKHR);
        replaceFunction(1, mGetBinaryData, bluevk::vkGetPipelineBinaryDataKHR);
        replaceFunction(2, mDestroyBinary, bluevk::vkDestroyPipelineBinaryKHR);
        replaceFunction(3, mReleaseData, bluevk::vkReleaseCapturedPipelineDataKHR);
        return device;
    }

    VkDevice createVkDevice(VkDeviceCreateInfo const& createInfo) noexcept override {
        mGetFeatures.reset();
        mEnumerate.reset();

        // The real device may not support what is faked here, so take it out.
        VkDeviceCreateInfo info = createInfo;
        std::vector<char const*> extensions;
        for (uint32_t i = 0; i < info.enabledExtensionCount; i++) {
            char const* name = info.ppEnabledExtensionNames[i];
            if (std::strcmp(name, VK_KHR_MAINTENANCE_5_EXTENSION_NAME) == 0) {
                enabled.maintenance5Extension = true;
            } else if (std::strcmp(name, VK_KHR_PIPELINE_BINARY_EXTENSION_NAME) == 0) {
                enabled.pipelineBinaryExtension = true;
            } else {
                extensions.push_back(name);
            }
        }
        info.enabledExtensionCount = uint32_t(extensions.size());
        info.ppEnabledExtensionNames = extensions.data();

        if (auto const* features = findInChain<VkPhysicalDeviceMaintenance5FeaturesKHR>(
                    info.pNext, MAINTENANCE_5_FEATURES)) {
            enabled.maintenance5Feature = features->maintenance5 == VK_TRUE;
        }
        if (auto const* features = findInChain<VkPhysicalDevicePipelineBinaryFeaturesKHR>(
                    info.pNext, PIPELINE_BINARY_FEATURES)) {
            enabled.pipelineBinaryFeature = features->pipelineBinaries == VK_TRUE;
        }
        info.pNext = removeFromChain(info.pNext, MAINTENANCE_5_FEATURES);
        info.pNext = removeFromChain(info.pNext, PIPELINE_BINARY_FEATURES);
        return VulkanPlatform::createVkDevice(info);
    }

    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, {} };
    }

private:
    static constexpr VkStructureType MAINTENANCE_5_FEATURES =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR;
    static constexpr VkStructureType PIPELINE_BINARY_FEATURES =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR;

    static VKAPI_ATTR VkResult VKAPI_CALL enumerateExtensions(VkPhysicalDevice device,
            char const* layer, uint32_t* count, VkExtensionProperties* properties) {
        PipelineBinaryPlatform const& self = *sInstance;
        auto const enumerate = self.mEnumerate->original;
        uint32_t realCount = 0;
        enumerate(device, layer, &realCount, nullptr);
        std::vector<VkExtensionProperties> extensions(realCount);
        enumerate(device, layer, &realCount, extensions.data());

        extensions.erase(std::remove_if(extensions.begin(), extensions.end(),
                [](VkExtensionProperties const& e) {
                    return std::strcmp(e.extensionName, VK_KHR_MAINTENANCE_5_EXTENSION_NAME) == 0 ||
                            std::strcmp(e.extensionName,
                                    VK_KHR_PIPELINE_BINARY_EXTENSION_NAME) == 0;
                }), extensions.end());
        auto const add = [&extensions](char const* name) {
            VkExtensionProperties extension = {};
            std::strncpy(extension.extensionName, name, VK_MAX_EXTENSION_NAME_SIZE - 1);
            extensions.push_back(extension);
        };
        if (self.mSupport.maintenance5Extension) {
            add(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
        }
        if (self.mSupport.pipelineBinaryExtension) {
            add(VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);
        }

        if (properties) {
            std::copy_n(extensions.begin(), std::min(size_t(*count), extensions.size()),
                    properties);
        }
        *count = uint32_t(extensions.size());
        return VK_SUCCESS;
    }

    static VKAPI_ATTR void VKAPI_CALL getFeatures(VkPhysicalDevice device,
            VkPhysicalDeviceFeatures2* features) {
        PipelineBinaryPlatform const& self = *sInstance;
        self.mGetFeatures->original(device, features);
        if (auto* maintenance5 = findInChain<VkPhysicalDeviceMaintenance5FeaturesKHR>(
                    features->pNext, MAINTENANCE_5_FEATURES)) {
            maintenance5->maintenance5 = self.mSupport.maintenance5Feature ? VK_TRUE : VK_FALSE;
        }
        if (auto* pipelineBinary = findInChain<VkPhysicalDevicePipelineBinaryFeaturesKHR>(
                    features->pNext, PIPELINE_BINARY_FEATURES)) {
            pipelineBinary->pipelineBinaries =
                    self.mSupport.pipelineBinaryFeature ? VK_TRUE : VK_FALSE;
        }
    }

    template<typename T>
    void replaceFunction(int index, std::unique_ptr<ScopedHook<T>>& hook, T& target) {
        void (*const notCalled)() = [] { FAIL(); };
        hook = std::make_unique<ScopedHook<T>>(target,
                index == mMissingFunction ? nullptr : reinterpret_cast<T>(notCalled));
    }

    static inline PipelineBinaryPlatform* sInstance = nullptr;

    Support const mSupport;
    int const mMissingFunction;
    std::unique_ptr<ScopedHook<PFN_vkCreatePipelineBinariesKHR>> mCreateBinaries;
    std::unique_ptr<ScopedHook<PFN_vkGetPipelineBinaryDataKHR>> mGetBinaryData;
    std::unique_ptr<ScopedHook<PFN_vkDestroyPipelineBinaryKHR>> mDestroyBinary;
    std::unique_ptr<ScopedHook<PFN_vkReleaseCapturedPipelineDataKHR>> mReleaseData;
    std::unique_ptr<ScopedHook<PFN_vkEnumerateDeviceExtensionProperties>> mEnumerate;
    std::unique_ptr<ScopedHook<PFN_vkGetPhysicalDeviceFeatures2>> mGetFeatures;
};

// Blocks the GPU at the current point of a command buffer, until resume() or destruction.
class GpuStall {
public:
    // Portability implementations (e.g. MoltenVK) only support events if a feature is enabled,
    // which the backend does not do.
    static bool isSupported(VkPhysicalDevice device) {
        uint32_t count = 0;
        bluevk::vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> extensions(count);
        bluevk::vkEnumerateDeviceExtensionProperties(device, nullptr, &count, extensions.data());
        return std::none_of(extensions.begin(), extensions.end(),
                [](VkExtensionProperties const& extension) {
                    return std::strcmp(extension.extensionName, "VK_KHR_portability_subset") == 0;
                });
    }

    // Returns null if the event cannot be created.
    static std::unique_ptr<GpuStall> create(VkDevice device, VkCommandBuffer commands) {
        VkEventCreateInfo const info = { .sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO };
        VkEvent event = VK_NULL_HANDLE;
        if (bluevk::vkCreateEvent(device, &info, nullptr, &event) != VK_SUCCESS) {
            return nullptr;
        }
        bluevk::vkCmdWaitEvents(commands, 1, &event, VK_PIPELINE_STAGE_HOST_BIT,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, nullptr, 0, nullptr, 0, nullptr);
        return std::unique_ptr<GpuStall>(new GpuStall(device, event));
    }

    ~GpuStall() {
        resume();
        bluevk::vkDeviceWaitIdle(mDevice);
        bluevk::vkDestroyEvent(mDevice, mEvent, nullptr);
    }

    void resume() { bluevk::vkSetEvent(mDevice, mEvent); }

private:
    GpuStall(VkDevice device, VkEvent event) : mDevice(device), mEvent(event) {}

    VkDevice const mDevice;
    VkEvent const mEvent;
};

constexpr uint32_t MAX_COUNT = uint32_t(FVK_MAX_PIPELINE_COUNT);

std::string const FULLSCREEN_VERTEX_SHADER(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.0, 1.0);
}
)");

std::string const GREEN_FRAGMENT_SHADER(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)");

std::string const BLUE_FRAGMENT_SHADER(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 0.0, 1.0, 1.0);
}
)");

} // namespace

class VulkanPipelineEvictionTest : public BackendTest {
protected:
    static constexpr uint32_t SIZE = 16;

    void SetUp() override {
        SKIP_IF_NOT(Backend::VULKAN, "Pipeline eviction is a Vulkan backend feature");
    }

    VulkanDriver& getVulkanDriver() { return static_cast<VulkanDriver&>(getDriver()); }

    // A pipeline cache of its own, for the tests that fake the pipelines.
    std::unique_ptr<VulkanPipelineCache> createCache(VulkanContext const& context) {
        return std::make_unique<VulkanPipelineCache>(getVulkanDriver(),
                static_cast<VulkanPlatform&>(*getPlatform()), context, mAges);
    }

    static VulkanContext makeSizePolicyContext() {
        VulkanContext context;
        Peer::setPipelineBinarySupported(context);
        Peer::setPolicy(context, PipelineCacheEvictionPolicy::SIZE);
        return context;
    }

    // Uses a pipeline in a command buffer that completes immediately.
    VkPipeline use(VulkanPipelineCache& cache, Peer::PipelineKey const& key) {
        uint64_t const age = mAges.count();
        VkPipeline const pipeline = Peer::getOrCreate(cache, key, age);
        mAges.release(age);
        return pipeline;
    }

    VkPipeline use(VulkanPipelineCache& cache, uint32_t id) {
        return use(cache, Peer::makeKey(id));
    }

    // Uses the pipelines [begin, end) in a single command buffer that completes immediately.
    void useRange(VulkanPipelineCache& cache, uint32_t begin, uint32_t end) {
        uint64_t const age = mAges.count();
        for (uint32_t i = begin; i < end; i++) {
            Peer::getOrCreate(cache, Peer::makeKey(i), age);
        }
        mAges.release(age);
    }

    static void advance(VulkanPipelineCache& cache, int frames) {
        for (int i = 0; i < frames; i++) {
            cache.gc();
        }
    }

    void createTarget() {
        DriverApi& api = getDriverApi();
        mSwapChain = addCleanup(api.createSwapChainHeadless(SIZE, SIZE, 0));
        api.makeCurrent(mSwapChain, mSwapChain);
        auto const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, SIZE, SIZE, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE |
                        TextureUsage::BLIT_SRC));
        mRenderTarget = addCleanup(api.createRenderTarget(
                TargetBufferFlags::COLOR0, SIZE, SIZE, 1, 1, {{ texture }}, {}, {}));
    }

    static Shader createShader(DriverApi& api, Cleanup& cleanup, std::string const& fragment) {
        return Shader(api, cleanup, ShaderConfig{
            .vertexShader = FULLSCREEN_VERTEX_SHADER,
            .fragmentShader = fragment,
            .uniforms = {},
        });
    }

    // Fills the target in a frame of its own, and returns the color of its center.
    std::vector<uint8_t> drawFrame(Shader const& shader, TrianglePrimitive const& triangle) {
        std::vector<uint8_t> pixels(SIZE * SIZE * 4);
        {
            RenderFrame frame(getDriverApi());
            draw(shader, triangle, 1);
            getDriverApi().readPixels(mRenderTarget, 0, 0, SIZE, SIZE,
                    PixelBufferDescriptor(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                            PixelDataType::UBYTE));
            getDriverApi().commit(mSwapChain);
        }
        flushAndWait();
        size_t const center = (SIZE / 2 * SIZE + SIZE / 2) * 4;
        return { pixels.begin() + center, pixels.begin() + center + 4 };
    }

    // Draws once with each of the given number of pipelines.
    void draw(Shader const& shader, TrianglePrimitive const& triangle, uint32_t pipelineCount) {
        DriverApi& api = getDriverApi();
        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        shader.addProgramToPipelineState(ps);
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();

        RenderPassParams params = {};
        params.flags.clear = TargetBufferFlags::COLOR0;
        params.flags.discardStart = TargetBufferFlags::COLOR0;
        params.clearColor = { 1.0, 0.0, 0.0, 1.0 };
        params.viewport = { 0, 0, SIZE, SIZE };

        api.beginRenderPass(mRenderTarget, params);
        api.scissor({ 0, 0, SIZE, SIZE });
        for (uint32_t i = 0; i < pipelineCount; i++) {
            ps.polygonOffset.constant = float(i);
            api.bindPipeline(ps);
            api.bindRenderPrimitive(triangle.getRenderPrimitive());
            api.draw2(0, 3, 1);
        }
        api.endRenderPass();
    }

    // Runs frames that do not submit anything, without waiting for the GPU.
    void idleFrames(int count) {
        for (int i = 0; i < count; i++) {
            RenderFrame frame(getDriverApi());
        }
        executeCommands();
    }

    // Blocks the GPU before the commands that come next. Returns null if that is not possible.
    std::unique_ptr<GpuStall> stallGpu() {
        flushAndWait();
        auto const& platform = static_cast<VulkanPlatform&>(*getPlatform());
        if (!GpuStall::isSupported(platform.getPhysicalDevice())) {
            return nullptr;
        }
        return GpuStall::create(platform.getDevice(),
                Peer::commands(getVulkanDriver()).get().buffer());
    }

    // Stands for the command buffers of createCache().
    fvkutils::CommandBufferAgeCounter mAges;

    Handle<HwSwapChain> mSwapChain;
    Handle<HwRenderTarget> mRenderTarget;
};

// Below or at capacity, a pipeline survives however long it is unused.
TEST_F(VulkanPipelineEvictionTest, CountKeepsExpiredPipelinesUpToCapacity) {
    PipelineRecorder recorder(PipelineRecorder::Mode::FAKE);
    VulkanContext const context;
    auto cache = createCache(context);

    std::vector<VkPipeline> pipelines;
    for (uint32_t i = 0; i < MAX_COUNT; i++) {
        pipelines.push_back(use(*cache, i));
    }
    advance(*cache, FVK_MAX_PIPELINE_AGE * 3);

    EXPECT_TRUE(recorder.destroyed.empty());
    for (uint32_t i = 0; i < MAX_COUNT; i++) {
        EXPECT_EQ(use(*cache, i), pipelines[i]);
    }
    EXPECT_EQ(recorder.created.size(), size_t(MAX_COUNT));

    cache->terminate();
    EXPECT_EQ(recorder.destroyed.size(), size_t(MAX_COUNT));
}

// Above capacity, only the excess is evicted, starting with the pipelines unused for the longest.
TEST_F(VulkanPipelineEvictionTest, CountEvictsOldestExpiredPipelines) {
    constexpr uint32_t EXPIRED = 16;
    constexpr uint32_t EXCESS = 8;

    PipelineRecorder recorder(PipelineRecorder::Mode::FAKE);
    VulkanContext const context;
    auto cache = createCache(context);

    // Pipelines that expire while the cache is below capacity. The last ones are the oldest, so
    // that the order of creation is not what is being tested.
    std::vector<VkPipeline> pipelines(EXPIRED);
    for (uint32_t i = 0; i < EXPIRED; i++) {
        pipelines[i] = use(*cache, i);
    }
    for (uint32_t i = 0; i < EXPIRED; i++) {
        advance(*cache, 1);
        use(*cache, EXPIRED - 1 - i);
    }
    advance(*cache, FVK_MAX_PIPELINE_AGE * 2);
    ASSERT_TRUE(recorder.destroyed.empty());

    // The oldest one is used again, so it must be kept.
    use(*cache, EXPIRED - 1);
    for (uint32_t i = EXPIRED; i < MAX_COUNT + EXCESS; i++) {
        pipelines.push_back(use(*cache, i));
    }
    ASSERT_EQ(Peer::size(*cache), size_t(MAX_COUNT + EXCESS));

    advance(*cache, 1);
    std::vector<VkPipeline> const expected(pipelines.begin() + EXPIRED - 1 - EXCESS,
            pipelines.begin() + EXPIRED - 1);
    std::sort(recorder.destroyed.begin(), recorder.destroyed.end());
    EXPECT_EQ(recorder.destroyed, expected);
    EXPECT_EQ(Peer::size(*cache), size_t(MAX_COUNT));

    // Nothing else is evicted now that the cache is at capacity, and the other pipelines can still
    // be found.
    advance(*cache, 1);
    EXPECT_EQ(recorder.destroyed.size(), size_t(EXCESS));
    size_t const createdCount = recorder.created.size();
    for (uint32_t i = 0; i < MAX_COUNT + EXCESS; i++) {
        if (i < EXPIRED - 1 - EXCESS || i >= EXPIRED - 1) {
            EXPECT_EQ(use(*cache, i), pipelines[i]) << "pipeline " << i;
        }
    }
    EXPECT_EQ(recorder.created.size(), createdCount);
    EXPECT_NE(use(*cache, EXPIRED - 2), pipelines[EXPIRED - 2]);

    cache->terminate();
}

// Pipelines that were used recently are likely to be used again, so the cache goes over capacity
// instead of evicting them.
TEST_F(VulkanPipelineEvictionTest, CountNeverEvictsBeforeExpiration) {
    constexpr uint32_t EXCESS = 200;

    PipelineRecorder recorder(PipelineRecorder::Mode::FAKE);
    VulkanContext const context;
    auto cache = createCache(context);

    std::vector<VkPipeline> pipelines;
    for (uint32_t i = 0; i < MAX_COUNT + EXCESS; i++) {
        pipelines.push_back(use(*cache, i));
    }
    advance(*cache, FVK_MAX_PIPELINE_AGE);
    EXPECT_TRUE(recorder.destroyed.empty());
    EXPECT_EQ(Peer::size(*cache), size_t(MAX_COUNT + EXCESS));

    advance(*cache, 1);
    EXPECT_EQ(recorder.destroyed.size(), size_t(EXCESS));
    EXPECT_EQ(Peer::size(*cache), size_t(MAX_COUNT));

    // What was removed from the cache is exactly what was destroyed.
    std::vector<VkPipeline> const destroyed = recorder.destroyed;
    for (uint32_t i = 0; i < MAX_COUNT + EXCESS; i++) {
        bool const isDestroyed = std::find(destroyed.begin(), destroyed.end(), pipelines[i]) !=
                destroyed.end();
        EXPECT_EQ(use(*cache, i) != pipelines[i], isDestroyed) << "pipeline " << i;
    }

    cache->terminate();
}

// However long ago a pipeline was used, it is not evicted while the GPU may still be using it.
TEST_F(VulkanPipelineEvictionTest, NeverEvictsPipelineInFlight) {
    for (auto const policy : { PipelineCacheEvictionPolicy::COUNT,
                 PipelineCacheEvictionPolicy::TTL_ONLY }) {
        PipelineRecorder recorder(PipelineRecorder::Mode::FAKE);
        VulkanContext context;
        Peer::setPolicy(context, policy);
        auto cache = createCache(context);

        // The oldest pipelines, each used by two command buffers that complete in a different
        // order. The first use creates the pipeline, and the second one finds it.
        VkPipeline const first = use(*cache, 0);
        uint64_t const firstAge = mAges.count();
        EXPECT_EQ(Peer::getOrCreate(*cache, Peer::makeKey(0), firstAge), first);
        uint64_t const secondAge = mAges.count();
        VkPipeline const second = Peer::getOrCreate(*cache, Peer::makeKey(1), secondAge);
        EXPECT_EQ(use(*cache, 1), second);

        advance(*cache, 1);
        useRange(*cache, 2, MAX_COUNT + 2);
        auto const isDestroyed = [&recorder](VkPipeline pipeline) {
            return std::count(recorder.destroyed.begin(), recorder.destroyed.end(), pipeline) > 0;
        };
        advance(*cache, FVK_MAX_PIPELINE_AGE * 2);
        EXPECT_FALSE(isDestroyed(first));
        EXPECT_FALSE(isDestroyed(second));
        EXPECT_EQ(use(*cache, 0), first);
        EXPECT_EQ(use(*cache, 1), second);
        // Other pipelines are evicted in their place.
        EXPECT_GE(recorder.destroyed.size(), 2u);

        mAges.release(firstAge);
        mAges.release(secondAge);
        advance(*cache, FVK_MAX_PIPELINE_AGE + 1);
        useRange(*cache, MAX_COUNT + 2, MAX_COUNT * 2 + 2);
        advance(*cache, 1);
        EXPECT_TRUE(isDestroyed(first));
        EXPECT_TRUE(isDestroyed(second));
        cache->terminate();
    }
}

TEST_F(VulkanPipelineEvictionTest, TimeToLiveEvictsEveryExpiredPipeline) {
    PipelineRecorder recorder(PipelineRecorder::Mode::FAKE);
    VulkanContext context;
    Peer::setPolicy(context, PipelineCacheEvictionPolicy::TTL_ONLY);
    auto cache = createCache(context);

    for (uint32_t i = 0; i < 4; i++) {
        use(*cache, i);
    }
    advance(*cache, FVK_MAX_PIPELINE_AGE);
    EXPECT_TRUE(recorder.destroyed.empty());
    VkPipeline const kept = use(*cache, 2);
    advance(*cache, 1);
    EXPECT_EQ(recorder.destroyed.size(), 3u);
    EXPECT_EQ(use(*cache, 2), kept);

    cache->terminate();
}

// Measuring a pipeline requires the capture bit, which has to be passed in a struct that replaces
// the regular flags, and forbids using a VkPipelineCache.
TEST_F(VulkanPipelineEvictionTest, SizeCapturesPipelineBinaries) {
    PipelineRecorder recorder(PipelineRecorder::Mode::FAKE);
    VulkanContext context = makeSizePolicyContext();
    auto cache = createCache(context);

    use(*cache, 0);
    ASSERT_EQ(recorder.created.size(), 1u);
    EXPECT_TRUE(recorder.created[0].hasFlags2);
    EXPECT_EQ(recorder.created[0].flags2, VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR);
    EXPECT_EQ(recorder.created[0].flags, 0u);
    EXPECT_EQ(recorder.created[0].cache, VkPipelineCache(VK_NULL_HANDLE));
    cache->terminate();

    // The protected access flags must not be lost.
    Peer::setPipelineProtectedAccessSupported(context);
    cache = createCache(context);
    recorder.created.clear();
    use(*cache, Peer::makeKey(0, false));
    use(*cache, Peer::makeKey(0, true));
    ASSERT_EQ(recorder.created.size(), 2u);
    EXPECT_EQ(recorder.created[0].flags2, VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR |
            VK_PIPELINE_CREATE_2_NO_PROTECTED_ACCESS_BIT_EXT);
    EXPECT_EQ(recorder.created[1].flags2, VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR |
            VK_PIPELINE_CREATE_2_PROTECTED_ACCESS_ONLY_BIT_EXT);
    EXPECT_EQ(recorder.created[0].flags, 0u);
    EXPECT_EQ(recorder.created[1].flags, 0u);

    // Prewarmed pipelines are destroyed immediately, all they do is fill the VkPipelineCache.
    recorder.created.clear();
    recorder.measured.clear();
    Peer::createForPrewarm(*cache, Peer::makeKey(1));
    ASSERT_EQ(recorder.created.size(), 1u);
    EXPECT_FALSE(recorder.created[0].hasFlags2);
    EXPECT_EQ(recorder.created[0].flags,
            VkPipelineCreateFlags(VK_PIPELINE_CREATE_NO_PROTECTED_ACCESS_BIT_EXT));
    EXPECT_EQ(recorder.created[0].cache, Peer::vkPipelineCache(*cache));
    EXPECT_TRUE(recorder.measured.empty());
    cache->terminate();
}

TEST_F(VulkanPipelineEvictionTest, CountDoesNotCapturePipelineBinaries) {
    PipelineRecorder recorder(PipelineRecorder::Mode::FAKE);
    VulkanContext context;
    Peer::setPipelineBinarySupported(context);
    Peer::setPipelineProtectedAccessSupported(context);
    auto cache = createCache(context);

    use(*cache, Peer::makeKey(0, true));
    ASSERT_EQ(recorder.created.size(), 1u);
    EXPECT_FALSE(recorder.created[0].hasFlags2);
    EXPECT_EQ(recorder.created[0].flags,
            VkPipelineCreateFlags(VK_PIPELINE_CREATE_PROTECTED_ACCESS_ONLY_BIT_EXT));
    EXPECT_NE(recorder.created[0].cache, VkPipelineCache(VK_NULL_HANDLE));
    EXPECT_EQ(recorder.created[0].cache, Peer::vkPipelineCache(*cache));
    EXPECT_TRUE(recorder.measured.empty());
    cache->terminate();
}

TEST_F(VulkanPipelineEvictionTest, SizeEvictsOldestExpiredPipelines) {
    constexpr uint32_t CAPACITY = 16;
    constexpr uint32_t EXCESS = 4;
    constexpr size_t BINARY_SIZE = FVK_MAX_PIPELINE_CACHE_SIZE / CAPACITY;

    PipelineRecorder recorder(PipelineRecorder::Mode::FAKE);
    recorder.binarySize = BINARY_SIZE;
    VulkanContext const context = makeSizePolicyContext();
    auto cache = createCache(context);

    // Below capacity. The last ones are the oldest, so that the order of creation is not what is
    // being tested.
    std::vector<VkPipeline> pipelines(CAPACITY - 1);
    for (uint32_t i = 0; i < CAPACITY - 1; i++) {
        pipelines[i] = use(*cache, i);
    }
    for (uint32_t i = 0; i < CAPACITY - 1; i++) {
        advance(*cache, 1);
        use(*cache, CAPACITY - 2 - i);
    }
    EXPECT_EQ(Peer::totalBinarySize(*cache), (CAPACITY - 1) * BINARY_SIZE);
    advance(*cache, FVK_MAX_PIPELINE_AGE * 2);
    EXPECT_TRUE(recorder.destroyed.empty());

    // Exactly at capacity.
    pipelines.push_back(use(*cache, CAPACITY - 1));
    EXPECT_EQ(Peer::totalBinarySize(*cache), FVK_MAX_PIPELINE_CACHE_SIZE);
    advance(*cache, 1);
    EXPECT_TRUE(recorder.destroyed.empty());

    // Above capacity, only the excess is evicted.
    for (uint32_t i = CAPACITY; i < CAPACITY + EXCESS; i++) {
        pipelines.push_back(use(*cache, i));
    }
    EXPECT_EQ(Peer::totalBinarySize(*cache), (CAPACITY + EXCESS) * BINARY_SIZE);
    advance(*cache, 1);
    std::vector<VkPipeline> const expected(pipelines.begin() + CAPACITY - 1 - EXCESS,
            pipelines.begin() + CAPACITY - 1);
    std::sort(recorder.destroyed.begin(), recorder.destroyed.end());
    EXPECT_EQ(recorder.destroyed, expected);
    EXPECT_EQ(Peer::totalBinarySize(*cache), FVK_MAX_PIPELINE_CACHE_SIZE);

    // Above capacity, but nothing has expired.
    for (uint32_t i = 0; i < CAPACITY + EXCESS; i++) {
        use(*cache, i);
    }
    EXPECT_EQ(Peer::totalBinarySize(*cache), (CAPACITY + EXCESS) * BINARY_SIZE);
    advance(*cache, FVK_MAX_PIPELINE_AGE);
    EXPECT_EQ(recorder.destroyed.size(), size_t(EXCESS));
    advance(*cache, 1);
    EXPECT_EQ(recorder.destroyed.size(), size_t(EXCESS * 2));
    EXPECT_EQ(Peer::totalBinarySize(*cache), FVK_MAX_PIPELINE_CACHE_SIZE);

    cache->terminate();
    EXPECT_EQ(Peer::totalBinarySize(*cache), 0u);
}

// The captured data is released right after it is measured, so a pipeline can only be measured when
// it is created, even if its size turns out to be zero.
TEST_F(VulkanPipelineEvictionTest, SizeMeasuresPipelinesOnce) {
    PipelineRecorder recorder(PipelineRecorder::Mode::FAKE);
    VulkanContext const context = makeSizePolicyContext();
    auto cache = createCache(context);

    VkPipeline const pipeline = use(*cache, 0);
    for (int i = 0; i < 3; i++) {
        EXPECT_EQ(use(*cache, 0), pipeline);
        advance(*cache, 1);
    }
    EXPECT_EQ(recorder.measured, std::vector<VkPipeline>{ pipeline });
    EXPECT_EQ(recorder.released, std::vector<VkPipeline>{ pipeline });
    EXPECT_EQ(recorder.liveBinaries, 0);
    cache->terminate();
}

// A driver that does not report any size does not let the cache grow forever.
TEST_F(VulkanPipelineEvictionTest, SizeAlsoLimitsCount) {
    constexpr uint32_t EXCESS = 8;

    PipelineRecorder recorder(PipelineRecorder::Mode::FAKE);
    VulkanContext const context = makeSizePolicyContext();
    auto cache = createCache(context);

    for (uint32_t i = 0; i < MAX_COUNT + EXCESS; i++) {
        use(*cache, i);
    }
    EXPECT_EQ(Peer::totalBinarySize(*cache), 0u);
    advance(*cache, FVK_MAX_PIPELINE_AGE + 1);
    EXPECT_EQ(recorder.destroyed.size(), size_t(EXCESS));
    EXPECT_EQ(Peer::size(*cache), size_t(MAX_COUNT));
    cache->terminate();
}

// The driver uses the count policy unless told otherwise: a pipeline that is not used for a while
// is not created again.
TEST_F(VulkanPipelineEvictionTest, DriverKeepsUnusedPipeline) {
    EXPECT_EQ(Peer::context(getVulkanDriver()).getPipelineCacheEvictionPolicy(),
            PipelineCacheEvictionPolicy::COUNT);

    DriverApi& api = getDriverApi();
    createTarget();
    Shader const shader = createShader(api, *mCleanup, GREEN_FRAGMENT_SHADER);
    TrianglePrimitive const triangle(api);
    flushAndWait();

    PipelineRecorder recorder(PipelineRecorder::Mode::DRIVER);
    std::vector<uint8_t> const green = { 0, 255, 0, 255 };
    EXPECT_EQ(drawFrame(shader, triangle), green);
    idleFrames(FVK_MAX_PIPELINE_AGE * 2);
    EXPECT_EQ(drawFrame(shader, triangle), green);
    EXPECT_EQ(recorder.created.size(), 1u);
    EXPECT_TRUE(recorder.destroyed.empty());
}

// The pipelines of a destroyed program are of no use, so they do not wait to be evicted.
TEST_F(VulkanPipelineEvictionTest, DestroyedProgramDestroysItsPipelines) {
    constexpr size_t BINARY_SIZE = 1024;

    DriverApi& api = getDriverApi();
    createTarget();
    TrianglePrimitive const triangle(api);
    Shader const other = createShader(api, *mCleanup, BLUE_FRAGMENT_SHADER);
    auto cleanup = std::make_unique<Cleanup>(api);
    Shader const shader = createShader(api, *cleanup, GREEN_FRAGMENT_SHADER);
    flushAndWait();

    VulkanDriver& driver = getVulkanDriver();
    VulkanPipelineCache const& cache = Peer::pipelineCache(driver);
    Peer::setPipelineBinarySupported(Peer::context(driver));
    Peer::setPolicy(Peer::context(driver), PipelineCacheEvictionPolicy::SIZE);

    PipelineRecorder recorder(PipelineRecorder::Mode::DRIVER);
    recorder.binarySize = BINARY_SIZE;
    drawFrame(other, triangle);
    draw(shader, triangle, 3);
    flushAndWait();
    ASSERT_EQ(recorder.created.size(), 4u);
    EXPECT_EQ(Peer::size(cache), 4u);
    EXPECT_EQ(Peer::totalBinarySize(cache), 4 * BINARY_SIZE);

    // The GPU is done with them, so they are destroyed without waiting for the end of a frame.
    cleanup.reset();
    executeCommands();
    std::vector<VkPipeline> expected;
    for (size_t i = 1; i < 4; i++) {
        expected.push_back(recorder.created[i].handle);
    }
    std::sort(expected.begin(), expected.end());
    std::sort(recorder.destroyed.begin(), recorder.destroyed.end());
    EXPECT_EQ(recorder.destroyed, expected);
    EXPECT_EQ(Peer::size(cache), 1u);
    EXPECT_EQ(Peer::retiredCount(cache), 0u);
    EXPECT_EQ(Peer::totalBinarySize(cache), BINARY_SIZE);

    // The other program is not affected.
    EXPECT_EQ(drawFrame(other, triangle), (std::vector<uint8_t>{ 0, 0, 255, 255 }));
    EXPECT_EQ(recorder.created.size(), 4u);
}

// Frames may end without the GPU making any progress, in which case the pipelines of a destroyed
// program must be kept, for as many frames as it takes.
TEST_F(VulkanPipelineEvictionTest, DestroyedProgramKeepsPipelinesInFlight) {
    DriverApi& api = getDriverApi();
    createTarget();
    TrianglePrimitive const triangle(api);
    VulkanPipelineCache const& cache = Peer::pipelineCache(getVulkanDriver());

    for (bool const skipFrames : { false, true }) {
        auto cleanup = std::make_unique<Cleanup>(api);
        Shader const shader = createShader(api, *cleanup, GREEN_FRAGMENT_SHADER);

        PipelineRecorder recorder(PipelineRecorder::Mode::DRIVER);
        auto const stall = stallGpu();
        if (!stall) {
            GTEST_SKIP() << "The device does not support events";
        }
        {
            RenderFrame frame(api);
            draw(shader, triangle, 2);
        }
        cleanup.reset();
        idleFrames(FVK_MAX_PIPELINE_AGE + 10);
        EXPECT_TRUE(recorder.destroyed.empty());
        EXPECT_EQ(Peer::size(cache), 0u);
        EXPECT_EQ(Peer::retiredCount(cache), 2u);

        stall->resume();
        flushAndWait();
        EXPECT_TRUE(recorder.destroyed.empty());
        if (skipFrames) {
            api.skipFrame(SkipFrameFlags::KEEP_CACHES);
            executeCommands();
        } else {
            idleFrames(1);
        }
        EXPECT_EQ(recorder.destroyed.size(), 2u);
        EXPECT_EQ(Peer::retiredCount(cache), 0u);
    }
}

// Same as above for pipelines that are evicted because the cache is over capacity.
TEST_F(VulkanPipelineEvictionTest, DriverKeepsPipelinesInFlightOverCapacity) {
    constexpr uint32_t EXCESS = 4;

    DriverApi& api = getDriverApi();
    createTarget();
    TrianglePrimitive const triangle(api);
    Shader const shader = createShader(api, *mCleanup, GREEN_FRAGMENT_SHADER);
    VulkanPipelineCache const& cache = Peer::pipelineCache(getVulkanDriver());

    PipelineRecorder recorder(PipelineRecorder::Mode::DRIVER);
    auto const stall = stallGpu();
    if (!stall) {
        GTEST_SKIP() << "The device does not support events";
    }
    {
        RenderFrame frame(api);
        draw(shader, triangle, MAX_COUNT + EXCESS);
    }
    idleFrames(FVK_MAX_PIPELINE_AGE + 10);
    EXPECT_TRUE(recorder.destroyed.empty());
    EXPECT_EQ(Peer::size(cache), size_t(MAX_COUNT + EXCESS));

    stall->resume();
    flushAndWait();
    idleFrames(1);
    EXPECT_EQ(recorder.destroyed.size(), size_t(EXCESS));
    EXPECT_EQ(Peer::size(cache), size_t(MAX_COUNT));
}

// Drivers may reuse the VkShaderModule handles of destroyed programs for new ones, which must not
// bring back the pipelines of the destroyed ones.
TEST_F(VulkanPipelineEvictionTest, NewProgramDoesNotReuseDestroyedProgramPipeline) {
    DriverApi& api = getDriverApi();
    createTarget();
    TrianglePrimitive const triangle(api);
    Shader const other = createShader(api, *mCleanup, BLUE_FRAGMENT_SHADER);
    flushAndWait();

    std::vector<uint8_t> const green = { 0, 255, 0, 255 };
    std::vector<uint8_t> const blue = { 0, 0, 255, 255 };
    ShaderModuleRecycler recycler;
    for (int i = 0; i < 4; i++) {
        bool const isGreen = i % 2 == 0;
        {
            Cleanup cleanup(api);
            Shader const shader = createShader(api, cleanup,
                    isGreen ? GREEN_FRAGMENT_SHADER : BLUE_FRAGMENT_SHADER);
            EXPECT_EQ(drawFrame(shader, triangle), isGreen ? green : blue) << "program " << i;
        }
        // The driver keeps a reference to the last program that was bound.
        drawFrame(other, triangle);
        idleFrames(2);
        ASSERT_EQ(recycler.getLiveCount(), 0u);
    }
    // Every program had the same two handles.
    EXPECT_EQ(recycler.getHandleCount(), 2u);
}

// Evicting many pipelines of a single program keeps track of the others.
TEST_F(VulkanPipelineEvictionTest, EvictsManyPipelinesOfOneProgram) {
    constexpr uint32_t EXCESS = 200;

    PipelineRecorder recorder(PipelineRecorder::Mode::FAKE);
    VulkanContext const context;
    auto cache = createCache(context);

    auto const makeKey = [](uint32_t i) {
        Peer::PipelineKey key = Peer::makeKey(0);
        key.vertexBuffers[0].stride = i;
        return key;
    };
    std::vector<VkPipeline> pipelines;
    for (uint32_t i = 0; i < MAX_COUNT + EXCESS; i++) {
        pipelines.push_back(use(*cache, makeKey(i)));
    }
    EXPECT_EQ(Peer::size(*cache), size_t(MAX_COUNT + EXCESS));
    advance(*cache, FVK_MAX_PIPELINE_AGE + 1);
    EXPECT_EQ(recorder.destroyed.size(), size_t(EXCESS));
    EXPECT_EQ(Peer::size(*cache), size_t(MAX_COUNT));

    // The evicted ones are created again, which puts them back in the index.
    std::vector<VkPipeline> const destroyed = recorder.destroyed;
    for (uint32_t i = 0; i < MAX_COUNT + EXCESS; i++) {
        bool const isDestroyed = std::find(destroyed.begin(), destroyed.end(), pipelines[i]) !=
                destroyed.end();
        EXPECT_EQ(use(*cache, makeKey(i)) != pipelines[i], isDestroyed) << "pipeline " << i;
    }
    EXPECT_EQ(Peer::size(*cache), size_t(MAX_COUNT + EXCESS));
    cache->terminate();
}

// Destroying a program affects all of its remaining pipelines, and no others.
TEST_F(VulkanPipelineEvictionTest, RetireProgramAfterEviction) {
    constexpr uint32_t PROGRAM_PIPELINES = 8;
    constexpr uint32_t EVICTED = 3;

    Shader const shader = createShader(getDriverApi(), *mCleanup, GREEN_FRAGMENT_SHADER);
    flushAndWait();
    auto const program = Peer::getProgram(getVulkanDriver(), shader.getProgram());

    PipelineRecorder recorder(PipelineRecorder::Mode::FAKE);
    VulkanContext const context;
    auto cache = createCache(context);

    // Evict some of the program's pipelines.
    std::vector<VkPipeline> pipelines;
    for (uint32_t i = 0; i < PROGRAM_PIPELINES; i++) {
        Peer::PipelineKey key = Peer::makeKey(0);
        key.shaders[0] = program->getVertexShader();
        key.subpassIndex = uint8_t(i);
        pipelines.push_back(use(*cache, key));
        advance(*cache, 1);
    }
    advance(*cache, FVK_MAX_PIPELINE_AGE + 1);
    for (uint32_t i = 0; i < MAX_COUNT - PROGRAM_PIPELINES + EVICTED; i++) {
        use(*cache, i);
    }
    advance(*cache, 1);
    ASSERT_EQ(recorder.destroyed,
            std::vector<VkPipeline>(pipelines.begin(), pipelines.begin() + EVICTED));
    EXPECT_EQ(Peer::size(*cache), size_t(MAX_COUNT));

    cache->retireProgram(program);
    std::sort(recorder.destroyed.begin(), recorder.destroyed.end());
    EXPECT_EQ(recorder.destroyed, pipelines);
    EXPECT_EQ(Peer::size(*cache), size_t(MAX_COUNT - PROGRAM_PIPELINES + EVICTED));

    // There is nothing left to destroy.
    cache->retireProgram(program);
    EXPECT_EQ(recorder.destroyed.size(), size_t(PROGRAM_PIPELINES));
    cache->terminate();
}

// Pipelines that were retired while in flight are not leaked if the cache terminates next.
TEST_F(VulkanPipelineEvictionTest, TerminateDestroysRetiredPipelines) {
    Shader const shader = createShader(getDriverApi(), *mCleanup, GREEN_FRAGMENT_SHADER);
    flushAndWait();
    auto const program = Peer::getProgram(getVulkanDriver(), shader.getProgram());

    PipelineRecorder recorder(PipelineRecorder::Mode::FAKE);
    VulkanContext const context;
    auto cache = createCache(context);
    Peer::PipelineKey key = Peer::makeKey(0);
    key.shaders[0] = program->getVertexShader();
    uint64_t const age = mAges.count();
    VkPipeline const retired = Peer::getOrCreate(*cache, key, age);
    VkPipeline const other = use(*cache, 0);

    cache->retireProgram(program);
    EXPECT_EQ(Peer::size(*cache), 1u);
    EXPECT_EQ(Peer::retiredCount(*cache), 1u);
    EXPECT_TRUE(recorder.destroyed.empty());
    mAges.release(age);
    cache->terminate();
    std::sort(recorder.destroyed.begin(), recorder.destroyed.end());
    EXPECT_EQ(recorder.destroyed, (std::vector<VkPipeline>{ retired, other }));
}

// VK_KHR_pipeline_binary depends on VK_KHR_maintenance5, so neither is enabled without the other.
// This is not a VulkanPipelineEvictionTest because BlueVK can only be bound to one instance.
TEST(VulkanPipelineBinaryTest, IsEnabledWithMaintenance5) {
    SKIP_IF_NOT(Backend::VULKAN, "Pipeline binaries are a Vulkan backend feature");

    constexpr int NONE = PipelineBinaryPlatform::FUNCTION_COUNT;
    struct {
        char const* name;
        PipelineBinaryPlatform::Support support;
        int missingFunction;
        bool expected;
    } const cases[] = {
        { "both", { true, true, true, true }, NONE, true },
        { "no maintenance5 extension", { false, true, true, true }, NONE, false },
        { "no maintenance5 feature", { true, false, true, true }, NONE, false },
        { "no pipeline binary extension", { true, true, false, true }, NONE, false },
        { "no pipeline binary feature", { true, true, true, false }, NONE, false },
        { "no vkCreatePipelineBinariesKHR", { true, true, true, true }, 0, false },
        { "no vkGetPipelineBinaryDataKHR", { true, true, true, true }, 1, false },
        { "no vkDestroyPipelineBinaryKHR", { true, true, true, true }, 2, false },
        { "no vkReleaseCapturedPipelineDataKHR", { true, true, true, true }, 3, false },
    };
    for (auto const& c : cases) {
        SCOPED_TRACE(c.name);
        PipelineBinaryPlatform platform(c.support, c.missingFunction);
        Driver* driver = platform.createDriver(nullptr, Platform::DriverConfig{});
        ASSERT_NE(driver, nullptr);

        EXPECT_EQ(platform.enabled.maintenance5Extension, c.expected);
        EXPECT_EQ(platform.enabled.maintenance5Feature, c.expected);
        EXPECT_EQ(platform.enabled.pipelineBinaryExtension, c.expected);
        EXPECT_EQ(platform.enabled.pipelineBinaryFeature, c.expected);

        VulkanContext& context = Peer::context(static_cast<VulkanDriver&>(*driver));
        EXPECT_EQ(context.isMaintenance5Supported(), c.expected);
        EXPECT_EQ(context.isPipelineBinarySupported(), c.expected);

        // Supporting the size policy does not make it the default.
        EXPECT_EQ(context.getPipelineCacheEvictionPolicy(), PipelineCacheEvictionPolicy::COUNT);
        Peer::setPolicy(context, PipelineCacheEvictionPolicy::SIZE);
        EXPECT_EQ(context.getPipelineCacheEvictionPolicy(),
                c.expected ? PipelineCacheEvictionPolicy::SIZE
                           : PipelineCacheEvictionPolicy::COUNT);

        driver->terminate();
        delete driver;
    }
}

} // namespace test
