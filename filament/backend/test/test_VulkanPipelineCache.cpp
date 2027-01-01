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
#include "ShaderGenerator.h"
#include "SharedShaders.h"
#include "Skip.h"
#include "TrianglePrimitive.h"

#include "vulkan/VulkanConstants.h"
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanPipelineCache.h"
#include "vulkan/utils/Image.h"
#endif

#include <private/backend/CommandBufferQueue.h>
#include <private/backend/CommandStream.h>
#include <private/backend/Driver.h>
#include <private/backend/PlatformFactory.h>

#include <backend/CallbackHandler.h>
#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include <backend/platforms/VulkanPlatform.h>
#include <bluevk/BlueVK.h>
#endif

#include <private/utils/FeatureFlagManager.h>

#include <utils/Condition.h>
#include <utils/Mutex.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
struct PipelineCacheTestPeer {
    static size_t compilerThreadCount(Driver const* driver) noexcept {
        return static_cast<VulkanDriver const*>(driver)
                ->mPipelineCache.mCompilerThreadPool.getThreadCount();
    }
};
#endif

namespace {

// What an application backs with a file: one value, whatever the key. Shared with the Platform's
// callbacks so it outlives the driver, which may still write to it from terminate().
struct BlobStore {
    utils::Mutex lock;
    utils::Condition inserted;
    utils::Condition insertStateChanged;
    std::vector<uint8_t> value;
    int inserts = 0;
    int retrieves = 0;
    int activeInserts = 0;
    int maxConcurrentInserts = 0;
    bool blockInsert = false;
    bool insertStarted = false;

    // The backend saves from its compiler thread, so a test waits for the write.
    bool waitForInsert(int expectedInserts = 1) {
        utils::UniqueLock guard(lock);
        return inserted.wait_for(guard, std::chrono::seconds(10),
                [this, expectedInserts]() UTILS_NO_THREAD_SAFETY_ANALYSIS {
                    return inserts >= expectedInserts;
                });
    }

    bool waitForInsertStarted() {
        utils::UniqueLock guard(lock);
        return insertStateChanged.wait_for(guard, std::chrono::seconds(10),
                [this]() UTILS_NO_THREAD_SAFETY_ANALYSIS { return insertStarted; });
    }

    void unblockInsert() {
        utils::LockGuard const guard(lock);
        blockInsert = false;
        insertStateChanged.notify_all();
    }

    void setBlockInsert(bool block) {
        utils::LockGuard const guard(lock);
        blockInsert = block;
    }

    int getMaxConcurrentInserts() {
        utils::LockGuard const guard(lock);
        return maxConcurrentInserts;
    }

    int getActiveInserts() {
        utils::LockGuard const guard(lock);
        return activeInserts;
    }

    static void attach(std::shared_ptr<BlobStore> const& store, Platform& platform) {
        platform.setBlobFunc(
                [store](void const*, size_t, void const* value, size_t size) {
                    utils::UniqueLock guard(store->lock);
                    store->activeInserts++;
                    if (store->activeInserts > store->maxConcurrentInserts) {
                        store->maxConcurrentInserts = store->activeInserts;
                    }
                    store->insertStarted = true;
                    store->insertStateChanged.notify_all();
                    store->insertStateChanged.wait(guard,
                            [&store]() UTILS_NO_THREAD_SAFETY_ANALYSIS {
                                return !store->blockInsert;
                            });
                    auto const* bytes = static_cast<uint8_t const*>(value);
                    store->value.assign(bytes, bytes + size);
                    store->inserts++;
                    store->activeInserts--;
                    store->inserted.notify_all();
                },
                [store](void const*, size_t, void* value, size_t size) -> size_t {
                    utils::LockGuard const guard(store->lock);
                    store->retrieves++;
                    if (!store->value.empty() && store->value.size() <= size) {
                        std::memcpy(value, store->value.data(), store->value.size());
                    }
                    return store->value.size();
                });
    }
};

// Flush events without a new pipeline before the backend writes its cache (gc() runs once per
// frame), with some margin.
constexpr int SETTLE_FRAMES = 130;

// VkPipelineCacheHeaderVersionOne, without depending on the Vulkan headers: 32 bytes, with
// pipelineCacheUUID at offset 16.
constexpr size_t CACHE_HEADER_SIZE = 32;
constexpr size_t CACHE_UUID_OFFSET = 16;

// Fullscreen triangle covering the entire [-1, 1] viewport; scissor rects select drawn quadrants.
std::string const kFullscreenVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.0, 1.0);
}
)");

std::string const kGreenFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)");

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
std::string makeVariantFragmentShader(int variant) {
    float const r = float((variant % 17) + 1) / 18.0f;
    float const g = float(((variant * 3) % 13) + 1) / 14.0f;
    float const b = float(((variant * 7) % 11) + 1) / 12.0f;
    return "#version 450 core\n"
           "layout(location = 0) out vec4 fragColor;\n"
           "void main() {\n"
           "    fragColor = vec4(" + std::to_string(r) + ", " + std::to_string(g) + ", " +
           std::to_string(b) + ", 1.0);\n"
           "}\n";
}

struct CapturedPipelineState {
    VkCullModeFlags cullMode = VK_CULL_MODE_NONE;
    VkBool32 depthWriteEnable = VK_FALSE;
    VkCompareOp depthCompareOp = VK_COMPARE_OP_NEVER;
    VkBlendFactor srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;
    VkBlendFactor dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
    VkBlendFactor srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    VkBlendFactor dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    VkBlendOp colorBlendOp = VK_BLEND_OP_MAX;
    VkBlendOp alphaBlendOp = VK_BLEND_OP_MAX;
    VkColorComponentFlags colorWriteMask = 0;
    bool hasVertexInputState = false;
    uint32_t vertexBindingCount = 0;
    uint32_t vertexAttributeCount = 0;
    bool allSyntheticR8G8B8A8 = false;
    bool hasDynamicVertexInput = false;
    bool hasRenderingInfo = false;
    uint32_t colorAttachmentCount = 0;
    bool hasNullColorFormatsPtr = true;
    VkFormat colorFormat0 = VK_FORMAT_UNDEFINED;
    VkFormat depthFormat = VK_FORMAT_UNDEFINED;
    VkFormat stencilFormat = VK_FORMAT_UNDEFINED;
};

struct PipelineHookState {
    utils::Mutex mutex;
    utils::Condition cv;
    PFN_vkCreateGraphicsPipelines origCreateGraphicsPipelines = nullptr;
    PFN_vkGetPipelineCacheData origGetPipelineCacheData = nullptr;
    std::vector<CapturedPipelineState> captured;
    std::set<std::thread::id> workerThreadIds;
    int callsInHook = 0;
    int totalCreateCalls = 0;
    int completedCreateCalls = 0;
    bool pauseCreate = false;
    bool pauseOnlyFirstCall = false;
    int failFirstGetCacheDataCount = 0;
    int getCacheDataCalls = 0;

    static PipelineHookState*& active() noexcept {
        static PipelineHookState* sActive = nullptr;
        return sActive;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL hookedCreateGraphicsPipelines(
            VkDevice device,
            VkPipelineCache pipelineCache,
            uint32_t createInfoCount,
            VkGraphicsPipelineCreateInfo const* pCreateInfos,
            VkAllocationCallbacks const* pAllocator,
            VkPipeline* pPipelines) {
        PipelineHookState* state = active();
        {
            utils::UniqueLock lock(state->mutex);
            int const callIdx = state->totalCreateCalls++;
            state->callsInHook++;
            state->workerThreadIds.insert(std::this_thread::get_id());
            for (uint32_t i = 0; i < createInfoCount; ++i) {
                VkGraphicsPipelineCreateInfo const& ci = pCreateInfos[i];
                CapturedPipelineState cap;
                if (ci.pRasterizationState) {
                    cap.cullMode = ci.pRasterizationState->cullMode;
                }
                if (ci.pDepthStencilState) {
                    cap.depthWriteEnable = ci.pDepthStencilState->depthWriteEnable;
                    cap.depthCompareOp = ci.pDepthStencilState->depthCompareOp;
                }
                if (ci.pColorBlendState && ci.pColorBlendState->attachmentCount > 0 &&
                        ci.pColorBlendState->pAttachments) {
                    auto const& att = ci.pColorBlendState->pAttachments[0];
                    cap.srcColorBlendFactor = att.srcColorBlendFactor;
                    cap.dstColorBlendFactor = att.dstColorBlendFactor;
                    cap.srcAlphaBlendFactor = att.srcAlphaBlendFactor;
                    cap.dstAlphaBlendFactor = att.dstAlphaBlendFactor;
                    cap.colorBlendOp = att.colorBlendOp;
                    cap.alphaBlendOp = att.alphaBlendOp;
                    cap.colorWriteMask = att.colorWriteMask;
                }
                cap.hasVertexInputState = (ci.pVertexInputState != nullptr);
                if (ci.pVertexInputState) {
                    cap.vertexBindingCount = ci.pVertexInputState->vertexBindingDescriptionCount;
                    cap.vertexAttributeCount =
                            ci.pVertexInputState->vertexAttributeDescriptionCount;
                    cap.allSyntheticR8G8B8A8 =
                            cap.vertexAttributeCount > 0 && cap.vertexBindingCount > 0;
                    for (uint32_t a = 0; a < cap.vertexAttributeCount; ++a) {
                        if (ci.pVertexInputState->pVertexAttributeDescriptions[a].format !=
                                VK_FORMAT_R8G8B8A8_UNORM) {
                            cap.allSyntheticR8G8B8A8 = false;
                            break;
                        }
                    }
                    for (uint32_t b = 0; b < cap.vertexBindingCount; ++b) {
                        if (ci.pVertexInputState->pVertexBindingDescriptions[b].stride !=
                                sizeof(float) * 4) {
                            cap.allSyntheticR8G8B8A8 = false;
                            break;
                        }
                    }
                }
                if (ci.pDynamicState) {
                    for (uint32_t d = 0; d < ci.pDynamicState->dynamicStateCount; ++d) {
                        if (ci.pDynamicState->pDynamicStates[d] ==
                                VK_DYNAMIC_STATE_VERTEX_INPUT_EXT) {
                            cap.hasDynamicVertexInput = true;
                            break;
                        }
                    }
                }
                VkBaseInStructure const* pNext =
                        static_cast<VkBaseInStructure const*>(ci.pNext);
                while (pNext) {
                    if (pNext->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR) {
                        auto const* ri =
                                reinterpret_cast<VkPipelineRenderingCreateInfoKHR const*>(pNext);
                        cap.hasRenderingInfo = true;
                        cap.colorAttachmentCount = ri->colorAttachmentCount;
                        cap.hasNullColorFormatsPtr = (ri->pColorAttachmentFormats == nullptr);
                        if (ri->colorAttachmentCount > 0 && ri->pColorAttachmentFormats) {
                            cap.colorFormat0 = ri->pColorAttachmentFormats[0];
                        }
                        cap.depthFormat = ri->depthAttachmentFormat;
                        cap.stencilFormat = ri->stencilAttachmentFormat;
                        break;
                    }
                    pNext = pNext->pNext;
                }
                state->captured.push_back(cap);
            }
            state->cv.notify_all();
            if (!state->pauseOnlyFirstCall || callIdx == 0) {
                state->cv.wait(lock, [state]() UTILS_NO_THREAD_SAFETY_ANALYSIS {
                    return !state->pauseCreate;
                });
            }
        }
        VkResult const result = state->origCreateGraphicsPipelines(
                device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
        {
            utils::LockGuard const lock(state->mutex);
            state->callsInHook--;
            state->completedCreateCalls++;
            state->cv.notify_all();
        }
        return result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL hookedGetPipelineCacheData(
            VkDevice device,
            VkPipelineCache pipelineCache,
            size_t* pDataSize,
            void* pData) {
        PipelineHookState* state = active();
        bool shouldFail = false;
        {
            utils::LockGuard const lock(state->mutex);
            int const callIdx = state->getCacheDataCalls++;
            shouldFail = (callIdx < state->failFirstGetCacheDataCount);
            state->cv.notify_all();
        }
        if (shouldFail) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        return state->origGetPipelineCacheData(device, pipelineCache, pDataSize, pData);
    }

    void setPauseCreate(bool pause, bool onlyFirst = false) {
        utils::LockGuard const lock(mutex);
        pauseCreate = pause;
        pauseOnlyFirstCall = onlyFirst;
        cv.notify_all();
    }

    void setFailFirstGetCacheDataCount(int count) {
        utils::LockGuard const lock(mutex);
        failFirstGetCacheDataCount = count;
    }

    int getCacheDataCallCount() {
        utils::LockGuard const lock(mutex);
        return getCacheDataCalls;
    }

    int getCompletedCreateCalls() {
        utils::LockGuard const lock(mutex);
        return completedCreateCalls;
    }

    bool waitForCalls(int count) {
        utils::UniqueLock lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds(10),
                [this, count]() UTILS_NO_THREAD_SAFETY_ANALYSIS {
                    return totalCreateCalls >= count;
                });
    }

    bool waitForCompletedCalls(int count) {
        utils::UniqueLock lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds(10),
                [this, count]() UTILS_NO_THREAD_SAFETY_ANALYSIS {
                    return completedCreateCalls >= count;
                });
    }

    bool waitForGetCacheDataCalls(int count) {
        utils::UniqueLock lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds(10),
                [this, count]() UTILS_NO_THREAD_SAFETY_ANALYSIS {
                    return getCacheDataCalls >= count;
                });
    }

    void unpauseCreate() {
        setPauseCreate(false, false);
    }
};

struct PrewarmDriverHarness {
    struct ReadyState {
        utils::Mutex mutex;
        bool done = false;
    };

    static constexpr size_t kMinCommandBufferSize = 1 * 1024 * 1024;
    static constexpr size_t kCommandBufferSize = 3 * 1024 * 1024;

    utils::FeatureFlagManager featureFlags;
    std::shared_ptr<BlobStore> store;
    Platform* outerPlatform = nullptr;
    Platform* platform = nullptr;
    Driver* driver = nullptr;
    CommandBufferQueue queue{ kMinCommandBufferSize, kCommandBufferSize, false };
    std::unique_ptr<CommandStream> stream;
    std::optional<Cleanup> cleanup;
    std::vector<std::shared_ptr<ReadyState>> pendingReadyStates;
    PipelineHookState hook;
    bool hooksInstalled = false;

    PrewarmDriverHarness(bool enableDynamicState, bool enablePersistence,
            std::shared_ptr<BlobStore> blobStore = nullptr, bool enablePrewarming = true,
            Platform* outer = nullptr)
            : store(std::move(blobStore)),
              outerPlatform(outer) {
        featureFlags.features.backend.vulkan.enable_pipeline_cache_prewarming = enablePrewarming;
        featureFlags.features.backend.disable_parallel_shader_compile = false;
        featureFlags.features.backend.vulkan.enable_pipeline_dynamic_state = enableDynamicState;
        featureFlags.features.backend.vulkan.enable_pipeline_cache_persistence = enablePersistence;

        filament::backend::Backend backend = filament::backend::Backend::VULKAN;
        platform = PlatformFactory::create(&backend);
        if (store) {
            BlobStore::attach(store, *platform);
        }
        Platform::DriverConfig cfg;
        cfg.featureFlagManager = &featureFlags;
        driver = platform->createDriver(nullptr, cfg);
        stream = std::make_unique<CommandStream>(*driver, queue.getCircularBuffer());
        cleanup.emplace(*stream);
    }

    // Install BlueVK hooks after the driver exists (so BlueVK function pointers are loaded) and
    // before any prewarmed program is created.
    void installHooks() {
        ASSERT_FALSE(hooksInstalled);
        hook.origCreateGraphicsPipelines = bluevk::vkCreateGraphicsPipelines;
        hook.origGetPipelineCacheData = bluevk::vkGetPipelineCacheData;
        PipelineHookState::active() = &hook;
        bluevk::vkCreateGraphicsPipelines = &PipelineHookState::hookedCreateGraphicsPipelines;
        bluevk::vkGetPipelineCacheData = &PipelineHookState::hookedGetPipelineCacheData;
        hooksInstalled = true;
    }

    void restoreHooks() {
        if (!hooksInstalled) {
            return;
        }
        bluevk::vkCreateGraphicsPipelines = hook.origCreateGraphicsPipelines;
        bluevk::vkGetPipelineCacheData = hook.origGetPipelineCacheData;
        PipelineHookState::active() = nullptr;
        hooksInstalled = false;
    }

    void execute() {
        if (queue.getCircularBuffer().empty()) {
            return;
        }
        queue.flush();
        auto buffers = queue.waitForCommands();
        for (auto& item : buffers) {
            if (item.begin) {
                stream->execute(item.begin);
                queue.releaseBuffer(item);
            }
        }
    }

    void pumpEmptyFrames(int count) {
        for (int i = 0; i < count; ++i) {
            RenderFrame frame(*stream);
            execute();
        }
    }

    std::shared_ptr<ReadyState> registerReadyCallback(
            CompilerPriorityQueue priority = CompilerPriorityQueue::HIGH) {
        auto ready = std::make_shared<ReadyState>();
        pendingReadyStates.push_back(ready);
        stream->compilePrograms(
                priority, nullptr,
                [](void* user) {
                    auto* s = static_cast<ReadyState*>(user);
                    utils::LockGuard const lock(s->mutex);
                    s->done = true;
                },
                ready.get());
        execute();
        return ready;
    }

    bool waitForReadyState(std::shared_ptr<ReadyState> const& ready) {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            driver->purge();
            {
                utils::LockGuard const lock(ready->mutex);
                if (ready->done) {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }

    bool waitForProgramsReady() {
        return waitForReadyState(registerReadyCallback());
    }

    bool isReady(std::shared_ptr<ReadyState> const& ready) {
        driver->purge();
        utils::LockGuard const lock(ready->mutex);
        return ready->done;
    }

    VkFormat expectedColorFormat() const {
        VkPhysicalDevice const pd = static_cast<VulkanPlatform*>(platform)->getPhysicalDevice();
        VkFormatProperties props = {};
        bluevk::vkGetPhysicalDeviceFormatProperties(pd, VK_FORMAT_R16G16B16A16_SFLOAT, &props);
        if (props.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) {
            return VK_FORMAT_R16G16B16A16_SFLOAT;
        }
        return VK_FORMAT_R8G8B8A8_UNORM;
    }

    VkFormat expectedDepthFormat() const {
        VkPhysicalDevice const pd = static_cast<VulkanPlatform*>(platform)->getPhysicalDevice();
        constexpr VkFormat candidates[] = {
            VK_FORMAT_D32_SFLOAT,
            VK_FORMAT_X8_D24_UNORM_PACK32,
            VK_FORMAT_D32_SFLOAT_S8_UINT,
            VK_FORMAT_D24_UNORM_S8_UINT,
        };
        for (VkFormat const fmt : candidates) {
            VkFormatProperties props = {};
            bluevk::vkGetPhysicalDeviceFormatProperties(pd, fmt, &props);
            if (props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
                return fmt;
            }
        }
        return VK_FORMAT_UNDEFINED;
    }

    ~PrewarmDriverHarness() {
        if (store) {
            store->unblockInsert();
        }
        hook.unpauseCreate();
        cleanup.reset();
        execute();
        driver->finish();
        driver->terminate();
        // Drain any null-handler callbacks queued before/during terminate() while
        // pendingReadyStates are still alive.
        driver->purge();
        restoreHooks();
        delete driver;
        delete platform;
        if (outerPlatform) {
            bluevk::bindInstance(static_cast<VulkanPlatform*>(outerPlatform)->getInstance());
        }
    }
};
#endif // defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)

} // namespace

class VulkanPipelineCacheTest : public BackendTest {
protected:
    static constexpr uint32_t kSize = 64;

    Handle<HwSwapChain> createHeadless() {
        DriverApi& api = getDriverApi();
        auto swapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, 0));
        api.makeCurrent(swapChain, swapChain);
        return swapChain;
    }

    Handle<HwTexture> createColorTexture() {
        TextureUsage const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE |
                TextureUsage::BLIT_SRC;
        return addCleanup(getDriverApi().createTexture(
                SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1, kSize, kSize, 1, usage));
    }

    static RenderPassParams makePass(TargetBufferFlags clear, TargetBufferFlags discardStart,
            TargetBufferFlags discardEnd, math::double4 clearColor = { 0.0, 0.0, 0.0, 1.0 }) {
        RenderPassParams params = {};
        params.flags.clear = clear;
        params.flags.discardStart = discardStart;
        params.flags.discardEnd = discardEnd;
        params.clearColor = clearColor;
        params.clearDepth = 1.0;
        params.viewport = { 0, 0, kSize, kSize };
        return params;
    }

    PipelineState makeGreenPipeline(Shader const& shader, TrianglePrimitive const& triangle) const {
        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        shader.addProgramToPipelineState(ps);
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();
        return ps;
    }

    void drawScissored(PipelineState const& ps, TrianglePrimitive const& triangle,
            Viewport const& scissor) {
        DriverApi& api = getDriverApi();
        api.scissor(scissor);
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
    }

    void queueReadback(Handle<HwRenderTarget> rt, std::vector<uint8_t>& pixels, bool& readDone) {
        pixels.assign(kSize * kSize * 4, 0);
        readDone = false;
        PixelBufferDescriptor descriptor(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) {
                    *static_cast<bool*>(user) = true;
                },
                &readDone);
        getDriverApi().readPixels(rt, 0, 0, kSize, kSize, std::move(descriptor));
    }

    static void expectPixel(std::vector<uint8_t> const& pixels, uint32_t x, uint32_t y,
            uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
        size_t const offset = (y * kSize + x) * 4;
        EXPECT_EQ(pixels[offset + 0], r);
        EXPECT_EQ(pixels[offset + 1], g);
        EXPECT_EQ(pixels[offset + 2], b);
        EXPECT_EQ(pixels[offset + 3], a);
    }
    // Draws one triangle, which creates a pipeline, then enough empty frames for the backend to
    // consider pipeline creation settled.
    void drawThenSettle() {
        auto& api = getDriverApi();
        auto swapChain = addCleanup(createSwapChain());
        api.makeCurrent(swapChain, swapChain);
        RenderTargetHandle renderTarget = addCleanup(api.createDefaultRenderTarget());

        Shader shader = SharedShaders::makeShader(api, *mCleanup, ShaderRequest{
                .mVertexType = VertexShaderType::Simple,
                .mFragmentType = FragmentShaderType::SolidColored,
                .mUniformType = ShaderUniformType::Simple,
        });
        TrianglePrimitive triangle(api);

        RenderPassParams params = getClearColorDepthRenderPass();
        params.viewport = getFullViewport();
        PipelineState ps = getColorWritePipelineState();
        shader.addProgramToPipelineState(ps);

        auto ubuffer = addCleanup(api.createBufferObject(sizeof(SimpleMaterialParams),
                BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
        shader.uploadUniform(api, ubuffer, SimpleMaterialParams{
                .color = float4(1, 0, 0, 1),
                .scaleMinusOne = float4(0, 0, -0.5, 0),
                .offset = float4(0, 0, 0, 0),
        });
        shader.bindUniform<SimpleMaterialParams>(api, ubuffer);

        {
            RenderFrame frame(api);
            api.beginRenderPass(renderTarget, params);
            ps.primitiveType = PrimitiveType::TRIANGLES;
            ps.vertexBufferInfo = triangle.getVertexBufferInfo();
            api.bindPipeline(ps);
            api.bindRenderPrimitive(triangle.getRenderPrimitive());
            api.draw2(0, 3, 1);
            api.endRenderPass();
            api.commit(swapChain);
        }
        flushAndWait();

        for (int i = 0; i < SETTLE_FRAMES; i++) {
            RenderFrame frame(api);
        }
        flushAndWait();
    }

    // A second Vulkan driver, created after its blob functions are set: the cache is read when
    // the driver is created, so it cannot be tested on the fixture's own driver.
    static void createAndTerminateDriver(std::shared_ptr<BlobStore> const& store) {
        filament::backend::Backend backend = filament::backend::Backend::VULKAN;
        Platform* platform = PlatformFactory::create(&backend);
        ASSERT_NE(platform, nullptr);
        BlobStore::attach(store, *platform);
        Driver* driver = platform->createDriver(nullptr, getDriverConfig());
        ASSERT_NE(driver, nullptr);
        driver->terminate();
        delete driver;
        delete platform;
    }
};

TEST_F(VulkanPipelineCacheTest, SavesOncePipelineCreationSettles) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    auto store = std::make_shared<BlobStore>();
    BlobStore::attach(store, *getPlatform());
    drawThenSettle();
    ASSERT_TRUE(store->waitForInsert());

    std::lock_guard const guard(store->lock);
    EXPECT_EQ(store->inserts, 1);
    EXPECT_FALSE(store->value.empty());
}

TEST_F(VulkanPipelineCacheTest, LoadsWhatItSaved) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    auto saved = std::make_shared<BlobStore>();
    BlobStore::attach(saved, *getPlatform());
    drawThenSettle();
    ASSERT_TRUE(saved->waitForInsert());
    std::vector<uint8_t> bytes;
    {
        std::lock_guard const guard(saved->lock);
        ASSERT_FALSE(saved->value.empty());
        bytes = saved->value;
    }

    auto loaded = std::make_shared<BlobStore>();
    loaded->value = bytes;
    createAndTerminateDriver(loaded);

    // The new driver read the cache and created no pipeline, so its terminate() wrote nothing.
    std::lock_guard const guard(loaded->lock);
    EXPECT_GE(loaded->retrieves, 1);
    EXPECT_EQ(loaded->inserts, 0);
    EXPECT_EQ(loaded->value, bytes);
}

TEST_F(VulkanPipelineCacheTest, IgnoresDataFromSomewhereElse) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    // Not a pipeline cache at all: the engine must still come up.
    auto store = std::make_shared<BlobStore>();
    store->value.assign(256, uint8_t(0xAB));
    createAndTerminateDriver(store);

    std::lock_guard const guard(store->lock);
    EXPECT_GE(store->retrieves, 1);
}

TEST_F(VulkanPipelineCacheTest, IgnoresCacheFromAnotherDevice) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    // A real cache whose pipelineCacheUUID no longer matches, as after a driver update: rejected
    // before it reaches the driver, which may not ignore it as the spec requires.
    auto saved = std::make_shared<BlobStore>();
    BlobStore::attach(saved, *getPlatform());
    drawThenSettle();
    ASSERT_TRUE(saved->waitForInsert());
    std::vector<uint8_t> stale;
    {
        std::lock_guard const guard(saved->lock);
        ASSERT_GE(saved->value.size(), CACHE_HEADER_SIZE);
        stale = saved->value;
    }
    stale[CACHE_UUID_OFFSET] ^= 0xFF;

    auto store = std::make_shared<BlobStore>();
    store->value = stale;
    createAndTerminateDriver(store);

    std::lock_guard const guard(store->lock);
    EXPECT_GE(store->retrieves, 1);
}

// Draws with identical shader and pipeline state across a CLEAR pass and a subsequent LOAD pass on
// the same render target and command buffer. Verifies pipeline reuse across distinct, compatible
// render passes and that skipping redundant vkCmdBindPipeline produces valid output.
TEST_F(VulkanPipelineCacheTest, CompatibleRenderPassesReusePipeline) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makeGreenPipeline(shader, triangle);

    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));

    auto const clearPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });
    auto const loadPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE);

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);

        api.beginRenderPass(rt, clearPass);
        drawScissored(ps, triangle, { 0, 0, 20, kSize });
        api.endRenderPass();

        api.beginRenderPass(rt, loadPass);
        drawScissored(ps, triangle, { 44, 0, 20, kSize });
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 10, kSize / 2, 0, 255, 0);
    expectPixel(pixels, kSize / 2, kSize / 2, 255, 0, 0);
    expectPixel(pixels, 54, kSize / 2, 0, 255, 0);
}

// Compiles and caches a pipeline under a CLEAR pass, runs enough LOAD-only frames to evict the
// CLEAR VkRenderPass while keeping the VkPipeline hot, then draws again under LOAD and a recreated
// CLEAR pass. Verifies cached VkPipelines remain valid after their creation VkRenderPass is freed.
TEST_F(VulkanPipelineCacheTest, RenderPassEvictionDoesNotBreakCachedPipeline) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makeGreenPipeline(shader, triangle);

    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));

    auto clearPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });
    auto const loadPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE);

    // Frame 0: creates the CLEAR VkRenderPass and compiles the VkPipeline against it.
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, clearPass);
        drawScissored(ps, triangle, { 0, 0, kSize / 2, kSize });
        api.endRenderPass();
        api.commit(swapChain);
    }

    // Age out the CLEAR VkRenderPass while keeping the VkPipeline hot via LOAD draws.
    for (uint32_t i = 0; i < FVK_MAX_COMMAND_BUFFERS + 4; ++i) {
        RenderFrame frame(api);
        api.beginRenderPass(rt, loadPass);
        drawScissored(ps, triangle, { 0, 0, kSize / 2, kSize });
        api.endRenderPass();
        api.commit(swapChain);
    }

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);

        api.beginRenderPass(rt, loadPass);
        drawScissored(ps, triangle, { int32_t(kSize / 2), 0, kSize / 2, kSize });
        api.endRenderPass();

        clearPass.clearColor = { 0.0, 0.0, 1.0, 1.0 };
        api.beginRenderPass(rt, clearPass);
        drawScissored(ps, triangle, { 0, 0, kSize / 2, kSize });
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, kSize / 4, kSize / 2, 0, 255, 0);
    expectPixel(pixels, 3 * kSize / 4, kSize / 2, 0, 0, 255);
}

// Draws with identical shader and pipeline state into a color-only RT and then an incompatible
// color+depth RT on the same command buffer (where compatibleRenderPassHash is the only differing
// PipelineKey field). Verifies incompatible render passes do not alias cached or bound pipelines.
TEST_F(VulkanPipelineCacheTest, IncompatibleRenderPassesDoNotAliasPipeline) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makeGreenPipeline(shader, triangle);

    auto colorOnlyTex = createColorTexture();
    auto colorOnlyRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorOnlyTex }}, {}, {}));

    auto colorDepthTex = createColorTexture();
    auto depthTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::DEPTH32F, 1, kSize, kSize, 1, TextureUsage::DEPTH_ATTACHMENT));
    auto colorDepthRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, 1, 1,
            {{ colorDepthTex }}, { depthTex }, {}));

    auto const clearColorOnly = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });
    auto const clearColorDepth = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH,
            { 0.0, 0.0, 1.0, 1.0 });

    std::vector<uint8_t> pixelsColorOnly;
    std::vector<uint8_t> pixelsColorDepth;
    bool readDone0 = false;
    bool readDone1 = false;
    {
        RenderFrame frame(api);

        api.beginRenderPass(colorOnlyRt, clearColorOnly);
        drawScissored(ps, triangle, { 0, 0, kSize / 2, kSize });
        api.endRenderPass();

        api.beginRenderPass(colorDepthRt, clearColorDepth);
        drawScissored(ps, triangle, { int32_t(kSize / 2), 0, kSize / 2, kSize });
        api.endRenderPass();

        queueReadback(colorOnlyRt, pixelsColorOnly, readDone0);
        queueReadback(colorDepthRt, pixelsColorDepth, readDone1);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone0);
    ASSERT_TRUE(readDone1);
    expectPixel(pixelsColorOnly, kSize / 4, kSize / 2, 0, 255, 0);
    expectPixel(pixelsColorOnly, 3 * kSize / 4, kSize / 2, 255, 0, 0);
    expectPixel(pixelsColorDepth, kSize / 4, kSize / 2, 0, 0, 255);
    expectPixel(pixelsColorDepth, 3 * kSize / 4, kSize / 2, 0, 255, 0);
}

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
TEST_F(VulkanPipelineCacheTest, PersistenceOnlyUsesSingleCompilerThread) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    auto store = std::make_shared<BlobStore>();
    PrewarmDriverHarness harness(/*enableDynamicState=*/true, /*enablePersistence=*/true, store,
            /*enablePrewarming=*/false, getPlatform());
    EXPECT_EQ(PipelineCacheTestPeer::compilerThreadCount(harness.driver), 1u);
}

TEST_F(VulkanPipelineCacheTest, PrewarmAlignsPipelineStateWithDynamicVertexInput) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    PrewarmDriverHarness harness(/*enableDynamicState=*/true, /*enablePersistence=*/false,
            nullptr, true, getPlatform());
    if (!harness.driver->isParallelShaderCompileSupported()) {
        GTEST_SKIP() << "Device lacks dynamic rendering or vertex input dynamic state";
    }
    EXPECT_GE(PipelineCacheTestPeer::compilerThreadCount(harness.driver), 2u);
    EXPECT_LE(PipelineCacheTestPeer::compilerThreadCount(harness.driver), 4u);
    harness.installHooks();

    Shader shader(*harness.stream, *harness.cleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = makeVariantFragmentShader(1),
            .uniforms = {},
    });
    harness.execute();
    ASSERT_TRUE(harness.waitForProgramsReady());

    VkFormat const expColor = harness.expectedColorFormat();
    VkFormat const expDepth = harness.expectedDepthFormat();
    VkFormat const expStencil =
            fvkutils::isVkStencilFormat(expDepth) ? expDepth : VK_FORMAT_UNDEFINED;

    std::lock_guard const lock(harness.hook.mutex);
    ASSERT_FALSE(harness.hook.captured.empty());
    CapturedPipelineState const& cap = harness.hook.captured[0];
    EXPECT_EQ(cap.cullMode, VK_CULL_MODE_BACK_BIT);
    EXPECT_EQ(cap.depthWriteEnable, VK_TRUE);
    EXPECT_EQ(cap.depthCompareOp, VK_COMPARE_OP_GREATER_OR_EQUAL);
    EXPECT_EQ(cap.srcColorBlendFactor, VK_BLEND_FACTOR_ONE);
    EXPECT_EQ(cap.dstColorBlendFactor, VK_BLEND_FACTOR_ZERO);
    EXPECT_EQ(cap.srcAlphaBlendFactor, VK_BLEND_FACTOR_ONE);
    EXPECT_EQ(cap.dstAlphaBlendFactor, VK_BLEND_FACTOR_ZERO);
    EXPECT_EQ(cap.colorBlendOp, VK_BLEND_OP_ADD);
    EXPECT_EQ(cap.alphaBlendOp, VK_BLEND_OP_ADD);
    EXPECT_EQ(cap.colorWriteMask, 0xfu);
    EXPECT_FALSE(cap.hasVertexInputState);
    EXPECT_TRUE(cap.hasDynamicVertexInput);
    ASSERT_TRUE(cap.hasRenderingInfo);
    EXPECT_EQ(cap.colorAttachmentCount, 1u);
    EXPECT_FALSE(cap.hasNullColorFormatsPtr);
    EXPECT_EQ(cap.colorFormat0, expColor);
    EXPECT_EQ(cap.depthFormat, expDepth);
    EXPECT_EQ(cap.stencilFormat, expStencil);
}

TEST_F(VulkanPipelineCacheTest, PrewarmUsesFallbackVertexInputWhenDynamicStateDisabled) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    PrewarmDriverHarness harness(/*enableDynamicState=*/false, /*enablePersistence=*/false,
            nullptr, true, getPlatform());
    if (!harness.driver->isParallelShaderCompileSupported()) {
        GTEST_SKIP() << "Device lacks dynamic rendering or vertex input dynamic state";
    }
    harness.installHooks();

    Shader shader(*harness.stream, *harness.cleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = makeVariantFragmentShader(2),
            .uniforms = {},
    });
    harness.execute();
    ASSERT_TRUE(harness.waitForProgramsReady());

    VkFormat const expColor = harness.expectedColorFormat();
    VkFormat const expDepth = harness.expectedDepthFormat();

    std::lock_guard const lock(harness.hook.mutex);
    ASSERT_FALSE(harness.hook.captured.empty());
    CapturedPipelineState const& cap = harness.hook.captured[0];
    EXPECT_EQ(cap.cullMode, VK_CULL_MODE_BACK_BIT);
    EXPECT_EQ(cap.depthWriteEnable, VK_TRUE);
    EXPECT_EQ(cap.depthCompareOp, VK_COMPARE_OP_GREATER_OR_EQUAL);
    EXPECT_EQ(cap.colorWriteMask, 0xfu);
    EXPECT_TRUE(cap.hasVertexInputState);
    EXPECT_EQ(cap.vertexBindingCount, MAX_VERTEX_ATTRIBUTE_COUNT);
    EXPECT_EQ(cap.vertexAttributeCount, MAX_VERTEX_ATTRIBUTE_COUNT);
    EXPECT_TRUE(cap.allSyntheticR8G8B8A8);
    EXPECT_FALSE(cap.hasDynamicVertexInput);
    ASSERT_TRUE(cap.hasRenderingInfo);
    EXPECT_EQ(cap.colorAttachmentCount, 1u);
    EXPECT_EQ(cap.colorFormat0, expColor);
    EXPECT_EQ(cap.depthFormat, expDepth);
}

TEST_F(VulkanPipelineCacheTest, MultiThreadedPrewarmAndMidQueueDestruction) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    PrewarmDriverHarness harness(/*enableDynamicState=*/true, /*enablePersistence=*/false,
            nullptr, true, getPlatform());
    if (!harness.driver->isParallelShaderCompileSupported()) {
        GTEST_SKIP() << "Device lacks dynamic rendering or vertex input dynamic state";
    }
    harness.installHooks();
    harness.hook.setPauseCreate(true, /*onlyFirst=*/false);

    constexpr int kProgramCount = 12;
    std::vector<ProgramHandle> programs;
    programs.reserve(kProgramCount);
    for (int i = 0; i < kProgramCount; ++i) {
        ShaderGenerator gen(kFullscreenVertexShader, makeVariantFragmentShader(100 + i),
                BackendTest::sBackend, BackendTest::sIsMobilePlatform);
        programs.push_back(harness.stream->createProgram(gen.getProgram(*harness.stream)));
    }
    harness.execute();

    // Wait until at least two worker threads enter vkCreateGraphicsPipelines concurrently (the
    // pool scales to clamp(hw / 2, 2, 4), so always >= 2 workers).
    ASSERT_TRUE(harness.hook.waitForCalls(2));
    {
        utils::LockGuard const lock(harness.hook.mutex);
        EXPECT_GE(harness.hook.workerThreadIds.size(), 2u);
    }

    // Destroy half the programs while workers are paused so queued jobs observe cancellation.
    for (int i = kProgramCount / 2; i < kProgramCount; ++i) {
        harness.stream->destroyProgram(programs[i]);
    }
    harness.execute();

    // Register the ready callback before unpausing so it deterministically waits on canceled jobs.
    auto ready = harness.registerReadyCallback();
    harness.hook.unpauseCreate();
    ASSERT_TRUE(harness.waitForReadyState(ready));
    EXPECT_EQ(harness.hook.getCompletedCreateCalls(), kProgramCount / 2);

    for (int i = 0; i < kProgramCount / 2; ++i) {
        harness.stream->destroyProgram(programs[i]);
    }
    harness.execute();
}

TEST_F(VulkanPipelineCacheTest, CallbackWaitsForEarlierBatchAcrossWorkers) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    PrewarmDriverHarness harness(/*enableDynamicState=*/true, /*enablePersistence=*/false,
            nullptr, true, getPlatform());
    if (!harness.driver->isParallelShaderCompileSupported()) {
        GTEST_SKIP() << "Device lacks dynamic rendering or vertex input dynamic state";
    }
    harness.installHooks();
    // Block only the first vkCreateGraphicsPipelines() call (batch A) while allowing batch B to
    // run to completion on another worker thread.
    harness.hook.setPauseCreate(true, /*onlyFirst=*/true);

    Shader shaderA(*harness.stream, *harness.cleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = makeVariantFragmentShader(401),
            .uniforms = {},
    });
    harness.execute();
    ASSERT_TRUE(harness.hook.waitForCalls(1));
    auto readyA = harness.registerReadyCallback();

    Shader shaderB(*harness.stream, *harness.cleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = makeVariantFragmentShader(402),
            .uniforms = {},
    });
    harness.execute();
    ASSERT_TRUE(harness.hook.waitForCompletedCalls(1));
    auto readyB = harness.registerReadyCallback();

    // Even though batch B has finished compiling, neither callback A nor callback B may fire
    // while batch A (submitted earlier) is still blocked inside vkCreateGraphicsPipelines().
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(harness.isReady(readyA));
    EXPECT_FALSE(harness.isReady(readyB));

    harness.hook.unpauseCreate();
    EXPECT_TRUE(harness.waitForReadyState(readyA));
    EXPECT_TRUE(harness.waitForReadyState(readyB));
}

TEST_F(VulkanPipelineCacheTest, CriticalCallbackDoesNotWaitForBlockedLowJob) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    PrewarmDriverHarness harness(/*enableDynamicState=*/true, /*enablePersistence=*/false,
            nullptr, true, getPlatform());
    if (!harness.driver->isParallelShaderCompileSupported()) {
        GTEST_SKIP() << "Device lacks dynamic rendering or vertex input dynamic state";
    }
    harness.installHooks();
    // Block only the first vkCreateGraphicsPipelines() call (the LOW job) while letting the
    // CRITICAL job finish on another worker thread.
    harness.hook.setPauseCreate(true, /*onlyFirst=*/true);

    ShaderGenerator lowGen(kFullscreenVertexShader, makeVariantFragmentShader(501),
            BackendTest::sBackend, BackendTest::sIsMobilePlatform);
    Program lowProg = lowGen.getProgram(*harness.stream);
    lowProg.priorityQueue(CompilerPriorityQueue::LOW);
    ProgramHandle lowHandle = harness.stream->createProgram(std::move(lowProg));
    harness.execute();
    ASSERT_TRUE(harness.hook.waitForCalls(1));
    auto readyLow = harness.registerReadyCallback(CompilerPriorityQueue::LOW);

    ShaderGenerator critGen(kFullscreenVertexShader, makeVariantFragmentShader(502),
            BackendTest::sBackend, BackendTest::sIsMobilePlatform);
    Program critProg = critGen.getProgram(*harness.stream);
    critProg.priorityQueue(CompilerPriorityQueue::CRITICAL);
    ProgramHandle critHandle = harness.stream->createProgram(std::move(critProg));
    harness.execute();
    auto readyCrit = harness.registerReadyCallback(CompilerPriorityQueue::CRITICAL);

    // CRITICAL callback must fire promptly even while the LOW job is still blocked.
    ASSERT_TRUE(harness.waitForReadyState(readyCrit));
    EXPECT_FALSE(harness.isReady(readyLow));
    {
        utils::LockGuard const lock(harness.hook.mutex);
        EXPECT_EQ(harness.hook.callsInHook, 1);
    }

    harness.hook.unpauseCreate();
    EXPECT_TRUE(harness.waitForReadyState(readyLow));

    harness.stream->destroyProgram(critHandle);
    harness.stream->destroyProgram(lowHandle);
    harness.execute();
}

TEST_F(VulkanPipelineCacheTest, PrewarmAndPersistenceSerializePipelineCacheSaves) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    auto store = std::make_shared<BlobStore>();
    PrewarmDriverHarness harness(/*enableDynamicState=*/true, /*enablePersistence=*/true, store,
            true, getPlatform());
    if (!harness.driver->isParallelShaderCompileSupported()) {
        GTEST_SKIP() << "Device lacks dynamic rendering or vertex input dynamic state";
    }
    harness.installHooks();

    // Block the first save inside insertBlob().
    store->setBlockInsert(true);

    Shader shader1(*harness.stream, *harness.cleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = makeVariantFragmentShader(201),
            .uniforms = {},
    });
    harness.execute();
    ASSERT_TRUE(harness.waitForProgramsReady());

    harness.pumpEmptyFrames(SETTLE_FRAMES);
    ASSERT_TRUE(store->waitForInsertStarted());

    // While save #1 is blocked on one worker thread, create another program. With >= 2 workers,
    // prewarm #2 still completes promptly without stalling behind save #1.
    Shader shader2(*harness.stream, *harness.cleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = makeVariantFragmentShader(202),
            .uniforms = {},
    });
    harness.execute();
    ASSERT_TRUE(harness.waitForProgramsReady());

    // Advance past another quiet period while save #1 is still blocked: mSaveInFlight must prevent
    // a concurrent save #2 while keeping mPipelinesUnsaved set.
    int const callsBeforeWait = harness.hook.getCacheDataCallCount();
    harness.pumpEmptyFrames(SETTLE_FRAMES);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_EQ(store->getMaxConcurrentInserts(), 1);
    EXPECT_EQ(store->getActiveInserts(), 1);
    EXPECT_EQ(harness.hook.getCacheDataCallCount(), callsBeforeWait);

    // Unblock save #1 and pump frames until the deferred save #2 runs (avoiding any race between
    // insertBlob() returning and mSaveInFlight clearing on the worker thread).
    store->unblockInsert();
    ASSERT_TRUE(store->waitForInsert(1));
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (harness.hook.getCacheDataCallCount() < callsBeforeWait + 1 &&
            std::chrono::steady_clock::now() < deadline) {
        harness.pumpEmptyFrames(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_GE(harness.hook.getCacheDataCallCount(), callsBeforeWait + 1);
    EXPECT_EQ(store->getMaxConcurrentInserts(), 1);
}

TEST_F(VulkanPipelineCacheTest, FailedPipelineCacheSaveRetriesAfterQuietPeriod) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    auto store = std::make_shared<BlobStore>();
    PrewarmDriverHarness harness(/*enableDynamicState=*/true, /*enablePersistence=*/true, store,
            true, getPlatform());
    if (!harness.driver->isParallelShaderCompileSupported()) {
        GTEST_SKIP() << "Device lacks dynamic rendering or vertex input dynamic state";
    }
    harness.installHooks();
    harness.hook.setFailFirstGetCacheDataCount(1);

    Shader shader(*harness.stream, *harness.cleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = makeVariantFragmentShader(301),
            .uniforms = {},
    });
    harness.execute();
    ASSERT_TRUE(harness.waitForProgramsReady());

    // First settle period triggers a failing vkGetPipelineCacheData().
    harness.pumpEmptyFrames(SETTLE_FRAMES);
    ASSERT_TRUE(harness.hook.waitForGetCacheDataCalls(1));
    harness.pumpEmptyFrames(5);
    EXPECT_EQ(harness.hook.getCacheDataCallCount(), 1);
    {
        utils::LockGuard const guard(store->lock);
        EXPECT_EQ(store->inserts, 0);
    }

    // mPipelinesUnsaved must have been restored so a later quiet period retries and succeeds.
    // Pump until the retry completes (with deadline) so descheduling between failure return and
    // mSaveInFlight clearing cannot flake.
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool saved = false;
    while (std::chrono::steady_clock::now() < deadline) {
        harness.pumpEmptyFrames(10);
        {
            utils::LockGuard const guard(store->lock);
            if (store->inserts >= 1) {
                saved = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(saved);
    EXPECT_GE(harness.hook.getCacheDataCallCount(), 2);
}
#endif // defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)

} // namespace test
