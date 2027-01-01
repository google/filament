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

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/platform/VulkanPlatformSwapChainImpl.h"
#include "vulkan/utils/Image.h"
#endif

#include <private/filament/SamplerInterfaceBlock.h>

#include <private/backend/CommandBufferQueue.h>
#include <private/backend/CommandStream.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include <backend/platforms/VulkanPlatform.h>
#include <bluevk/BlueVK.h>
#endif

#include <private/utils/FeatureFlagManager.h>

#include <utils/Panic.h>

#include <math/vec4.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)

namespace test {

using namespace filament;
using namespace filament::backend;

namespace {

constexpr uint32_t kSize = 32;
constexpr size_t kMinCmdBufferSize = 1 * 1024 * 1024;
constexpr size_t kCmdBufferSize = 3 * kMinCmdBufferSize;

std::string const kFullscreenVs(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.0, 1.0);
}
)");

std::string const kSampleTexFs(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D test_tex;
void main() {
    fragColor = texelFetch(test_tex, ivec2(0, 0), 0);
}
)");

std::string const kSolidGreenFs(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)");

struct RecordedImageBarrier {
    VkPipelineStageFlags srcStageMask = 0;
    VkPipelineStageFlags dstStageMask = 0;
    VkAccessFlags srcAccessMask = 0;
    VkAccessFlags dstAccessMask = 0;
    VkImageLayout oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout newLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    VkImageSubresourceRange subresourceRange = {};
};

struct RecordedSubmitWait {
    VkSemaphore semaphore = VK_NULL_HANDLE;
    VkPipelineStageFlags waitStage = 0;
};

struct RecordedSubmit {
    std::vector<RecordedSubmitWait> waits;
    uint32_t commandBufferCount = 0;
};

struct VulkanHookRecorder {
    static VulkanHookRecorder* sActive;

    PFN_vkCmdPipelineBarrier origBarrier = nullptr;
    PFN_vkQueueSubmit origSubmit = nullptr;
    PFN_vkBeginCommandBuffer origBeginCmd = nullptr;
    PFN_vkDestroyImage origDestroyImage = nullptr;

    std::vector<RecordedImageBarrier> imageBarriers;
    std::vector<RecordedSubmit> submits;
    uint32_t beginCmdCount = 0;
    uint32_t submitCount = 0;
    uint32_t destroyImageCount = 0;

    VulkanHookRecorder() {
        assert(sActive == nullptr);
        sActive = this;
        origBarrier = bluevk::vkCmdPipelineBarrier;
        origSubmit = bluevk::vkQueueSubmit;
        origBeginCmd = bluevk::vkBeginCommandBuffer;
        origDestroyImage = bluevk::vkDestroyImage;
        bluevk::vkCmdPipelineBarrier = &hookCmdPipelineBarrier;
        bluevk::vkQueueSubmit = &hookQueueSubmit;
        bluevk::vkBeginCommandBuffer = &hookBeginCommandBuffer;
        bluevk::vkDestroyImage = &hookDestroyImage;
    }

    ~VulkanHookRecorder() {
        bluevk::vkCmdPipelineBarrier = origBarrier;
        bluevk::vkQueueSubmit = origSubmit;
        bluevk::vkBeginCommandBuffer = origBeginCmd;
        bluevk::vkDestroyImage = origDestroyImage;
        sActive = nullptr;
    }

    void reset() {
        imageBarriers.clear();
        submits.clear();
        beginCmdCount = 0;
        submitCount = 0;
        destroyImageCount = 0;
    }

    static VKAPI_ATTR void VKAPI_CALL hookCmdPipelineBarrier(VkCommandBuffer commandBuffer,
            VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
            VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount,
            const VkMemoryBarrier* pMemoryBarriers, uint32_t bufferMemoryBarrierCount,
            const VkBufferMemoryBarrier* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount,
            const VkImageMemoryBarrier* pImageMemoryBarriers) {
        auto* self = sActive;
        for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
            auto const& b = pImageMemoryBarriers[i];
            self->imageBarriers.push_back({
                .srcStageMask = srcStageMask,
                .dstStageMask = dstStageMask,
                .srcAccessMask = b.srcAccessMask,
                .dstAccessMask = b.dstAccessMask,
                .oldLayout = b.oldLayout,
                .newLayout = b.newLayout,
                .image = b.image,
                .subresourceRange = b.subresourceRange,
            });
        }
        self->origBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
                memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount,
                pBufferMemoryBarriers, imageMemoryBarrierCount, pImageMemoryBarriers);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL hookQueueSubmit(VkQueue queue, uint32_t submitCount,
            const VkSubmitInfo* pSubmits, VkFence fence) {
        auto* self = sActive;
        for (uint32_t i = 0; i < submitCount; ++i) {
            RecordedSubmit rec;
            rec.commandBufferCount = pSubmits[i].commandBufferCount;
            for (uint32_t w = 0; w < pSubmits[i].waitSemaphoreCount; ++w) {
                rec.waits.push_back({
                    .semaphore = pSubmits[i].pWaitSemaphores[w],
                    .waitStage = pSubmits[i].pWaitDstStageMask[w],
                });
            }
            self->submits.push_back(std::move(rec));
            self->submitCount++;
        }
        return self->origSubmit(queue, submitCount, pSubmits, fence);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL hookBeginCommandBuffer(VkCommandBuffer commandBuffer,
            const VkCommandBufferBeginInfo* pBeginInfo) {
        auto* self = sActive;
        self->beginCmdCount++;
        return self->origBeginCmd(commandBuffer, pBeginInfo);
    }

    static VKAPI_ATTR void VKAPI_CALL hookDestroyImage(VkDevice device, VkImage image,
            const VkAllocationCallbacks* pAllocator) {
        auto* self = sActive;
        self->destroyImageCount++;
        self->origDestroyImage(device, image, pAllocator);
    }
};

VulkanHookRecorder* VulkanHookRecorder::sActive = nullptr;

RenderPassParams makeClearPass(math::double4 color, uint32_t size = kSize) {
    RenderPassParams params = {};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::COLOR0;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = color;
    params.viewport = { 0, 0, size, size };
    return params;
}

void uploadSolidRgba8(DriverApi& api, Handle<HwTexture> tex, uint32_t level, uint32_t width,
        uint32_t height, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    size_t const bytes = size_t(width) * height * 4;
    auto* buf = static_cast<uint8_t*>(std::malloc(bytes));
    ASSERT_NE(buf, nullptr);
    for (size_t i = 0; i < bytes; i += 4) {
        buf[i + 0] = r;
        buf[i + 1] = g;
        buf[i + 2] = b;
        buf[i + 3] = a;
    }
    PixelBufferDescriptor pbd(buf, bytes, PixelDataFormat::RGBA, PixelDataType::UBYTE,
            [](void* p, size_t, void*) { std::free(p); });
    api.update3DImage(tex, level, 0, 0, 0, width, height, 1, std::move(pbd));
}

// Custom non-headless VulkanPlatform with a synthetic SwapChain backed by real VkImages and real
// VkSemaphores so VulkanSwapChain runs its full non-headless PRESENT + imageReadySemaphore path
// on llvmpipe without requiring a window system.
class MockSurfaceVulkanPlatform : public VulkanPlatform {
public:
    struct MockSwapChain : public Platform::SwapChain {
        static constexpr uint32_t kImageCount = 2;
        VkDevice device = VK_NULL_HANDLE;
        VkQueue queue = VK_NULL_HANDLE;
        VkImage images[kImageCount] = {};
        VkDeviceMemory memories[kImageCount] = {};
        VkSemaphore semaphores[kImageCount] = {};
        VkImage depthImage = VK_NULL_HANDLE;
        VkDeviceMemory depthMemory = VK_NULL_HANDLE;
        uint32_t nextIndex = 0;
        VkExtent2D extent = { kSize, kSize };
        VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
        VkFormat depthFormat = VK_FORMAT_D32_SFLOAT;
    };

    bool failNextTryAcquireWithTimeout = false;
    bool failAllAcquires = false;
    bool overrideTryAcquire = true;
    bool withDepth = false;
    bool transitionForPresent = true;
    uint32_t tryAcquireCalls = 0;
    uint32_t acquireCalls = 0;
    uint32_t submitsBeforeBlockingAcquire = 0;
    VulkanHookRecorder* recorder = nullptr;

    Customization getCustomization() const noexcept override {
        Customization c;
        c.transitionSwapChainImageLayoutForPresent = transitionForPresent;
        return c;
    }

    SwapChainPtr createSwapChain(void* nativeWindow, uint64_t flags,
            VkExtent2D extent) override {
        if (!nativeWindow) {
            return VulkanPlatform::createSwapChain(nativeWindow, flags, extent);
        }
        auto* sc = new MockSwapChain();
        sc->device = getDevice();
        sc->queue = getGraphicsQueue();
        if (extent.width > 0 && extent.height > 0) {
            sc->extent = extent;
        }
        VkPhysicalDeviceMemoryProperties memProps;
        bluevk::vkGetPhysicalDeviceMemoryProperties(getPhysicalDevice(), &memProps);
        for (uint32_t i = 0; i < MockSwapChain::kImageCount; ++i) {
            VkImageCreateInfo imageInfo = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = sc->format,
                .extent = { sc->extent.width, sc->extent.height, 1 },
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            };
            VkResult res = bluevk::vkCreateImage(sc->device, &imageInfo, nullptr, &sc->images[i]);
            assert(res == VK_SUCCESS);

            VkMemoryRequirements reqs;
            bluevk::vkGetImageMemoryRequirements(sc->device, sc->images[i], &reqs);
            uint32_t memType = 0;
            for (uint32_t t = 0; t < memProps.memoryTypeCount; ++t) {
                if ((reqs.memoryTypeBits & (1u << t)) &&
                        (memProps.memoryTypes[t].propertyFlags &
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                    memType = t;
                    break;
                }
            }
            VkMemoryAllocateInfo allocInfo = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .allocationSize = reqs.size,
                .memoryTypeIndex = memType,
            };
            res = bluevk::vkAllocateMemory(sc->device, &allocInfo, nullptr, &sc->memories[i]);
            assert(res == VK_SUCCESS);
            res = bluevk::vkBindImageMemory(sc->device, sc->images[i], sc->memories[i], 0);
            assert(res == VK_SUCCESS);

            VkSemaphoreCreateInfo semInfo = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            res = bluevk::vkCreateSemaphore(sc->device, &semInfo, nullptr, &sc->semaphores[i]);
            assert(res == VK_SUCCESS);
        }
        if (withDepth) {
            VkImageCreateInfo depthInfo = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = sc->depthFormat,
                .extent = { sc->extent.width, sc->extent.height, 1 },
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
            };
            VkResult res = bluevk::vkCreateImage(sc->device, &depthInfo, nullptr, &sc->depthImage);
            assert(res == VK_SUCCESS);
            VkMemoryRequirements reqs;
            bluevk::vkGetImageMemoryRequirements(sc->device, sc->depthImage, &reqs);
            uint32_t memType = 0;
            for (uint32_t t = 0; t < memProps.memoryTypeCount; ++t) {
                if ((reqs.memoryTypeBits & (1u << t)) &&
                        (memProps.memoryTypes[t].propertyFlags &
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                    memType = t;
                    break;
                }
            }
            VkMemoryAllocateInfo allocInfo = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .allocationSize = reqs.size,
                .memoryTypeIndex = memType,
            };
            res = bluevk::vkAllocateMemory(sc->device, &allocInfo, nullptr, &sc->depthMemory);
            assert(res == VK_SUCCESS);
            res = bluevk::vkBindImageMemory(sc->device, sc->depthImage, sc->depthMemory, 0);
            assert(res == VK_SUCCESS);
        }
        return sc;
    }

    void destroy(SwapChainPtr handle) override {
        auto* sc = static_cast<MockSwapChain*>(handle);
        bluevk::vkQueueWaitIdle(sc->queue);
        if (sc->depthImage != VK_NULL_HANDLE) {
            bluevk::vkDestroyImage(sc->device, sc->depthImage, nullptr);
            bluevk::vkFreeMemory(sc->device, sc->depthMemory, nullptr);
        }
        for (uint32_t i = 0; i < MockSwapChain::kImageCount; ++i) {
            bluevk::vkDestroySemaphore(sc->device, sc->semaphores[i], nullptr);
            bluevk::vkDestroyImage(sc->device, sc->images[i], nullptr);
            bluevk::vkFreeMemory(sc->device, sc->memories[i], nullptr);
        }
        delete sc;
    }

    SwapChainBundle getSwapChainBundle(SwapChainPtr handle) override {
        auto* sc = static_cast<MockSwapChain*>(handle);
        SwapChainBundle bundle;
        bundle.colors.reserve(MockSwapChain::kImageCount);
        for (uint32_t i = 0; i < MockSwapChain::kImageCount; ++i) {
            bundle.colors.push_back(sc->images[i]);
        }
        bundle.depth = sc->depthImage;
        bundle.colorFormat = sc->format;
        bundle.depthFormat = sc->depthImage != VK_NULL_HANDLE ? sc->depthFormat : VK_FORMAT_UNDEFINED;
        bundle.extent = sc->extent;
        bundle.layerCount = 1;
        return bundle;
    }

    VkResult signalAndAcquire(MockSwapChain* sc, ImageSyncData* out) {
        uint32_t const idx = sc->nextIndex;
        sc->nextIndex = (sc->nextIndex + 1) % MockSwapChain::kImageCount;
        out->imageIndex = idx;
        out->imageReadySemaphore = sc->semaphores[idx];
        // Signal the semaphore on the queue (bypassing hook recorder) so the real Vulkan driver
        // can execute the wait without hanging.
        VkSubmitInfo sig = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &out->imageReadySemaphore,
        };
        auto submitFn = recorder ? recorder->origSubmit : bluevk::vkQueueSubmit;
        VkResult const res = submitFn(sc->queue, 1, &sig, VK_NULL_HANDLE);
        return res;
    }

    VkResult acquire(SwapChainPtr handle, ImageSyncData* outImageSyncData) override {
        acquireCalls++;
        if (recorder) {
            submitsBeforeBlockingAcquire = recorder->submitCount;
        }
        if (failAllAcquires) {
            return VK_ERROR_SURFACE_LOST_KHR;
        }
        return signalAndAcquire(static_cast<MockSwapChain*>(handle), outImageSyncData);
    }

    VkResult tryAcquire(SwapChainPtr handle, ImageSyncData* outImageSyncData) override {
        if (!overrideTryAcquire) {
            return VulkanPlatform::tryAcquire(handle, outImageSyncData);
        }
        tryAcquireCalls++;
        if (failAllAcquires) {
            return VK_ERROR_SURFACE_LOST_KHR;
        }
        if (failNextTryAcquireWithTimeout) {
            failNextTryAcquireWithTimeout = false;
            return VK_TIMEOUT;
        }
        return signalAndAcquire(static_cast<MockSwapChain*>(handle), outImageSyncData);
    }

    VkResult present(SwapChainPtr handle, uint32_t, VkSemaphore finishedDrawing) override {
        auto* sc = static_cast<MockSwapChain*>(handle);
        if (finishedDrawing != VK_NULL_HANDLE) {
            VkPipelineStageFlags const waitStage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
            VkSubmitInfo waitInfo = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .waitSemaphoreCount = 1,
                .pWaitSemaphores = &finishedDrawing,
                .pWaitDstStageMask = &waitStage,
            };
            auto submitFn = recorder ? recorder->origSubmit : bluevk::vkQueueSubmit;
            submitFn(sc->queue, 1, &waitInfo, VK_NULL_HANDLE);
        }
        return VK_SUCCESS;
    }

    bool hasResized(SwapChainPtr) override { return false; }
    bool isProtected(SwapChainPtr) override { return false; }
    VkResult recreate(SwapChainPtr) override { return VK_SUCCESS; }

protected:
    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }
    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, VkExtent2D{} };
    }
};

// Subclass that overrides acquire() with a custom SwapChainPtr without overriding tryAcquire(),
// verifying backwards compatibility of VulkanPlatform::tryAcquire().
class LegacyCustomSwapChainPlatform : public MockSurfaceVulkanPlatform {
public:
    LegacyCustomSwapChainPlatform() {
        overrideTryAcquire = false;
    }
};

class VulkanBarriersTest : public BackendTest {
protected:
    Handle<HwSwapChain> createHeadless() {
        DriverApi& api = getDriverApi();
        auto swapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, 0));
        api.makeCurrent(swapChain, swapChain);
        return swapChain;
    }

    PipelineState makePipeline(Shader const& shader, TrianglePrimitive const& tri) const {
        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        shader.addProgramToPipelineState(ps);
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = tri.getVertexBufferInfo();
        return ps;
    }

    void queueReadback(Handle<HwRenderTarget> rt, std::vector<uint8_t>& pixels, bool& done) {
        pixels.assign(kSize * kSize * 4, 0);
        done = false;
        PixelBufferDescriptor pbd(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &done);
        getDriverApi().readPixels(rt, 0, 0, kSize, kSize, std::move(pbd));
    }
};

TEST_F(VulkanBarriersTest, DeferredCreationAndTopOfPipeUndefinedBarriers) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific barrier and deferred-init verification");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    flushAndWait();

    VulkanHookRecorder recorder;

    // Creating textures must NOT open a command buffer or emit any barrier.
    auto uploadedTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));
    auto untouchedTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1, TextureUsage::SAMPLEABLE));
    executeCommands();

    EXPECT_EQ(recorder.beginCmdCount, 0u);
    EXPECT_TRUE(recorder.imageBarriers.empty());

    // First upload transitions UNDEFINED -> TRANSFER_DST with TOP_OF_PIPE_BIT (never ALL_GRAPHICS).
    uploadSolidRgba8(api, uploadedTex, 0, kSize, kSize, 255, 0, 0, 255);
    executeCommands();

    bool sawUndefinedToTransferDst = false;
    for (auto const& b : recorder.imageBarriers) {
        EXPECT_EQ(b.srcStageMask & VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, 0u);
        if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                b.newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            sawUndefinedToTransferDst = true;
            EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
            EXPECT_EQ(b.srcAccessMask, 0u);
        }
    }
    EXPECT_TRUE(sawUndefinedToTransferDst);

    // Binding untouchedTex and starting a render pass lazily transitions UNDEFINED -> SHADER_READ
    // with TOP_OF_PIPE_BIT -> FRAGMENT_SHADER_BIT.
    TrianglePrimitive triangle(api);
    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenVs,
        .fragmentShader = kSampleTexFs,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo }},
    });
    PipelineState const ps = makePipeline(shader, triangle);
    DescriptorSetHandle const ds = shader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, untouchedTex, SamplerParams{});

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ rtTex }}, {}, {}));

    recorder.reset();
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass({ 0.0, 0.0, 0.0, 1.0 }));
        api.bindDescriptorSet(ds, 0, {});
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    bool sawLazyUndefinedToFragRead = false;
    for (auto const& b : recorder.imageBarriers) {
        EXPECT_EQ(b.srcStageMask & VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, 0u);
        if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                b.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            sawLazyUndefinedToFragRead = true;
            EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
            EXPECT_EQ(b.srcAccessMask, 0u);
            EXPECT_EQ(b.dstStageMask,
                    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        }
    }
    EXPECT_TRUE(sawLazyUndefinedToFragRead);
}

TEST_F(VulkanBarriersTest, PartialMipUploadAndSliceBySliceTransitionsAllMips) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific lazy mip transition verification");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenVs,
        .fragmentShader = kSampleTexFs,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo }},
    });
    PipelineState const ps = makePipeline(shader, triangle);

    constexpr uint8_t kLevels = 4;
    auto mipTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, kLevels,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));

    // Upload only mip 0, leaving mips 1..3 UNDEFINED.
    uploadSolidRgba8(api, mipTex, 0, kSize, kSize, 200, 100, 50, 255);
    flushAndWait();

    DescriptorSetHandle const ds = shader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, mipTex, SamplerParams{});

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ rtTex }}, {}, {}));

    VulkanHookRecorder recorder;
    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass({ 0.0, 0.0, 0.0, 1.0 }));
        api.bindDescriptorSet(ds, 0, {});
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    // Every untouched mip (1, 2, 3) must have been transitioned from UNDEFINED -> SHADER_READ,
    // while already-uploaded mip 0 must not be transitioned from UNDEFINED again.
    uint32_t undefinedTransitionedMipMask = 0;
    for (auto const& b : recorder.imageBarriers) {
        if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                b.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
            for (uint32_t m = b.subresourceRange.baseMipLevel;
                    m < b.subresourceRange.baseMipLevel + b.subresourceRange.levelCount; ++m) {
                undefinedTransitionedMipMask |= (1u << m);
            }
        }
    }
    EXPECT_EQ(undefinedTransitionedMipMask, (1u << 1) | (1u << 2) | (1u << 3));
    ASSERT_TRUE(readDone);
    EXPECT_EQ(pixels[0], 200);
    EXPECT_EQ(pixels[1], 100);
    EXPECT_EQ(pixels[2], 50);

    // Exercise VulkanTexture::transitionLayout() slice-by-slice directly by uploading layer 0 of a
    // 4-layer 2D array (leaving layers 1..3 UNDEFINED) and then uploading all 4 layers at once.
    auto arrayTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::RGBA8, 1, 8, 8, 4,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));
    // Upload layer 0 alone (layer 0 -> FRAG_READ; layers 1, 2, 3 remain UNDEFINED).
    {
        size_t const bytes = 8 * 8 * 4;
        auto* buf = static_cast<uint8_t*>(std::calloc(1, bytes));
        PixelBufferDescriptor pbd(buf, bytes, PixelDataFormat::RGBA, PixelDataType::UBYTE,
                [](void* p, size_t, void*) { std::free(p); });
        api.update3DImage(arrayTex, 0, 0, 0, 0, 8, 8, 1, std::move(pbd));
    }
    flushAndWait();

    recorder.reset();
    // Upload all 4 layers at once: transitionLayout() hits transitionSliceBySlice == true and must
    // transition ALL 4 layers (layer 0 from FRAG_READ, layers 1, 2, 3 from UNDEFINED) to
    // TRANSFER_DST without short-circuiting after layer 0.
    {
        size_t const bytes = 8 * 8 * 4 * 4;
        auto* buf = static_cast<uint8_t*>(std::calloc(1, bytes));
        PixelBufferDescriptor pbd(buf, bytes, PixelDataFormat::RGBA, PixelDataType::UBYTE,
                [](void* p, size_t, void*) { std::free(p); });
        api.update3DImage(arrayTex, 0, 0, 0, 0, 8, 8, 4, std::move(pbd));
    }
    flushAndWait();

    uint32_t toTransferDstLayerMask = 0;
    for (auto const& b : recorder.imageBarriers) {
        if (b.newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            for (uint32_t l = b.subresourceRange.baseArrayLayer;
                    l < b.subresourceRange.baseArrayLayer + b.subresourceRange.layerCount; ++l) {
                toTransferDstLayerMask |= (1u << l);
            }
        }
    }
    EXPECT_EQ(toTransferDstLayerMask, 0xFu);
}

TEST_F(VulkanBarriersTest, SiblingTextureViewsTransitionIndependently) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific sibling view lazy transition verification");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();

    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenVs,
        .fragmentShader = kSampleTexFs,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo }},
    });

    auto baseTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 4, TextureFormat::RGBA8,
            1, kSize, kSize, 1, TextureUsage::SAMPLEABLE));
    auto viewA = addCleanup(api.createTextureView(baseTex, 0, 1));
    auto viewB = addCleanup(api.createTextureView(baseTex, 1, 3));

    DescriptorSetHandle const dsA = shader.createDescriptorSet(api);
    DescriptorSetHandle const dsB = shader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(dsA, 0, viewA, SamplerParams{});
    api.updateDescriptorSetTexture(dsB, 0, viewB, SamplerParams{});

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ rtTex }}, {}, {}));

    VulkanHookRecorder recorder;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass({ 0.0, 0.0, 0.0, 1.0 }));
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    uint32_t transitionedMips = 0;
    for (auto const& b : recorder.imageBarriers) {
        if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                b.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            for (uint32_t m = b.subresourceRange.baseMipLevel;
                    m < b.subresourceRange.baseMipLevel + b.subresourceRange.levelCount; ++m) {
                transitionedMips |= (1u << m);
            }
        }
    }
    EXPECT_EQ(transitionedMips, 0xFu);
}

TEST_F(VulkanBarriersTest, AttachedTextureDefersLazySampledTransition) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific attached-texture deferral verification");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenVs,
        .fragmentShader = kSampleTexFs,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo }},
    });
    PipelineState const ps = makePipeline(shader, triangle);

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rt1 = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ rtTex }}, {}, {}));

    auto outTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
    auto rt2 = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ outTex }}, {}, {}));

    // Bind rtTex as a sampler BEFORE rendering into rtTex.
    DescriptorSetHandle const ds = shader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, rtTex, SamplerParams{});
    flushAndWait();

    VulkanHookRecorder recorder;
    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        // Pass 1 renders into rtTex: must NOT emit UNDEFINED -> SHADER_READ before COLOR_ATTACHMENT.
        api.beginRenderPass(rt1, makeClearPass({ 0.0, 1.0, 0.0, 1.0 }));
        api.endRenderPass();

        // Pass 2 samples rtTex: already in SHADER_READ from Pass 1's endRenderPass.
        api.beginRenderPass(rt2, makeClearPass({ 0.0, 0.0, 0.0, 1.0 }));
        api.bindDescriptorSet(ds, 0, {});
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();

        queueReadback(rt2, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    for (auto const& b : recorder.imageBarriers) {
        EXPECT_FALSE(b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                b.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    ASSERT_TRUE(readDone);
    EXPECT_EQ(pixels[0], 0);
    EXPECT_EQ(pixels[1], 255);
    EXPECT_EQ(pixels[2], 0);
}

TEST_F(VulkanBarriersTest, DestroyedPendingTextureSkipsBarrierAndReclaimsCleanly) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific pending sampled transition teardown verification");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT));
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ rtTex }}, {}, {}));
    DescriptorSetLayout dsl;
    dsl.descriptors.reserve(1);
    dsl.descriptors.push_back({
        DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 0,
    });
    auto dslh = addCleanup(api.createDescriptorSetLayout(std::move(dsl)));
    flushAndWait();

    auto createBindAndDestroy = [&]() {
        auto dsh = api.createDescriptorSet(dslh);
        auto tex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1, kSize,
                kSize, 1, TextureUsage::SAMPLEABLE);
        api.updateDescriptorSetTexture(dsh, 0, tex, SamplerParams{});
        api.destroyDescriptorSet(dsh);
        api.destroyTexture(tex);
        executeCommands();
    };

    // 1. Destroyed queued textures must be reclaimed by skipFrame(KEEP_CACHES), skipFrame(NONE),
    //    regular endFrame()/collectGarbage(), and skipFrame(EVICT_CACHES) without any render pass.
    VulkanHookRecorder recorder;
    createBindAndDestroy();
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();
    EXPECT_EQ(recorder.destroyImageCount, 1u);

    recorder.reset();
    createBindAndDestroy();
    api.skipFrame(SkipFrameFlags::NONE);
    executeCommands();
    EXPECT_EQ(recorder.destroyImageCount, 1u);

    recorder.reset();
    createBindAndDestroy();
    {
        RenderFrame frame(api);
        api.commit(swapChain);
    }
    executeCommands();
    EXPECT_EQ(recorder.destroyImageCount, 1u);

    recorder.reset();
    createBindAndDestroy();
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();
    EXPECT_EQ(recorder.destroyImageCount, 1u);

    // 2. Destroying an unbound queued texture before beginRenderPass() skips barriers for it
    //    and reclaims cleanly on GC.
    recorder.reset();
    {
        auto tex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1, kSize,
                kSize, 1, TextureUsage::SAMPLEABLE);
        api.destroyTexture(tex);
        executeCommands();
    }
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass({ 0.0, 0.0, 0.0, 1.0 }));
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    for (auto const& b : recorder.imageBarriers) {
        EXPECT_FALSE(b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                b.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    // Single-pass ResourceManager::gc() takes up to 3 frames for tex -> texState.
    for (int i = 0; i < 2 && recorder.destroyImageCount == 0; ++i) {
        {
            RenderFrame frame(api);
            api.commit(swapChain);
        }
        executeCommands();
    }
    EXPECT_EQ(recorder.destroyImageCount, 1u);

    // 3. ProbeRetained: destroying a texture handle while a live descriptor set still references
    //    it MUST still emit UNDEFINED -> SHADER_READ before the pass that draws with that set,
    //    and reclaim the VkImage once the descriptor set is also destroyed and GC'd.
    TrianglePrimitive triangle(api);
    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenVs,
        .fragmentShader = kSampleTexFs,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo }},
    });
    PipelineState const ps = makePipeline(shader, triangle);

    recorder.reset();
    auto liveDs = api.createDescriptorSet(shader.getDescriptorSetLayout());
    auto retainedTex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::SAMPLEABLE);
    api.updateDescriptorSetTexture(liveDs, 0, retainedTex, SamplerParams{});
    api.destroyTexture(retainedTex);
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass({ 0.0, 0.0, 0.0, 1.0 }));
        api.bindDescriptorSet(liveDs, 0, {});
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    bool sawRetainedTransition = false;
    for (auto const& b : recorder.imageBarriers) {
        if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                b.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            sawRetainedTransition = true;
        }
    }
    EXPECT_TRUE(sawRetainedTransition);
    EXPECT_EQ(recorder.destroyImageCount, 0u);

    api.destroyDescriptorSet(liveDs);
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    flushAndWait();
    for (int i = 0; i < 3 && recorder.destroyImageCount == 0; ++i) {
        api.skipFrame(SkipFrameFlags::KEEP_CACHES);
        executeCommands();
    }
    EXPECT_EQ(recorder.destroyImageCount, 1u);
}

TEST_F(VulkanBarriersTest, DisjointSiblingViewAndPartialMipAttachmentTransitionNonAttachedMips) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific per-subresource attachment skip verification");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenVs,
        .fragmentShader = kSampleTexFs,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo }},
    });

    // Case 1: Mip 1 sibling view bound as sampler while mip 0 of the same VkImage is attached.
    auto tex1 = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 3, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE));
    auto mip1View = addCleanup(api.createTextureView(tex1, /*baseLevel=*/1, /*levelCount=*/1));
    auto rtMip0 = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kSize, kSize, 1, 1,
            {{ tex1, /*level=*/0, /*layer=*/0 }}, {}, {}));
    DescriptorSetHandle const dsMip1 = shader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(dsMip1, 0, mip1View, SamplerParams{});
    flushAndWait();

    VulkanHookRecorder recorder;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rtMip0, makeClearPass({ 0.0, 1.0, 0.0, 1.0 }));
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    bool sawMip1ToShaderRead = false;
    bool sawMip0ToShaderReadFromUndefined = false;
    for (auto const& b : recorder.imageBarriers) {
        if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                b.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            for (uint32_t m = b.subresourceRange.baseMipLevel;
                    m < b.subresourceRange.baseMipLevel + b.subresourceRange.levelCount; ++m) {
                if (m == 1) sawMip1ToShaderRead = true;
                if (m == 0) sawMip0ToShaderReadFromUndefined = true;
            }
        }
    }
    EXPECT_TRUE(sawMip1ToShaderRead);
    EXPECT_FALSE(sawMip0ToShaderReadFromUndefined);

    // Case 2: Full view (mips 0..3) bound as sampler while mip 1 is attached to the RT.
    // Mips 0, 2, 3 must transition to SHADER_READ before the pass while mip 1 is deferred to
    // COLOR_ATTACHMENT.
    auto tex2 = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 4, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE));
    auto rtMip1 = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kSize >> 1,
            kSize >> 1, 1, 1, {{ tex2, /*level=*/1, /*layer=*/0 }}, {}, {}));
    DescriptorSetHandle const dsFull = shader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(dsFull, 0, tex2, SamplerParams{});
    flushAndWait();

    recorder.reset();
    {
        RenderFrame frame(api);
        api.beginRenderPass(rtMip1, makeClearPass({ 0.0, 1.0, 0.0, 1.0 }, kSize >> 1));
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    uint32_t shaderReadMips = 0;
    uint32_t colorAttachMips = 0;
    for (auto const& b : recorder.imageBarriers) {
        if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                b.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            for (uint32_t m = b.subresourceRange.baseMipLevel;
                    m < b.subresourceRange.baseMipLevel + b.subresourceRange.levelCount; ++m) {
                shaderReadMips |= (1u << m);
            }
        }
        if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                b.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
            for (uint32_t m = b.subresourceRange.baseMipLevel;
                    m < b.subresourceRange.baseMipLevel + b.subresourceRange.levelCount; ++m) {
                colorAttachMips |= (1u << m);
            }
        }
    }
    EXPECT_EQ(shaderReadMips, (1u << 0) | (1u << 2) | (1u << 3));
    EXPECT_EQ(colorAttachMips, (1u << 1));
}

TEST_F(VulkanBarriersTest, UntouchedTextureBoundInsideRenderPassAndVertexStageSync) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific inside-pass binding and VS sampling verification");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    std::string const kVertexSampleVs(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
layout(set = 0, binding = 0) uniform sampler2D test_tex;
layout(location = 0) out vec4 vColor;
void main() {
    vColor = texelFetch(test_tex, ivec2(0, 0), 0);
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.0, 1.0);
}
)");
    std::string const kPassthroughFs(R"(#version 450 core
layout(location = 0) in vec4 vColor;
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vColor;
}
)");

    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
        .vertexShader = kVertexSampleVs,
        .fragmentShader = kPassthroughFs,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo }},
    });
    PipelineState const ps = makePipeline(shader, triangle);

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ rtTex }}, {}, {}));

    // Pure SAMPLEABLE texture created BEFORE beginRenderPass(), bound AFTER beginRenderPass().
    auto untouchedTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1, TextureUsage::SAMPLEABLE));
    DescriptorSetHandle const ds = shader.createDescriptorSet(api);
    flushAndWait();

    VulkanHookRecorder recorder;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass({ 0.0, 0.0, 0.0, 1.0 }));
        api.updateDescriptorSetTexture(ds, 0, untouchedTex, SamplerParams{});
        api.bindDescriptorSet(ds, 0, {});
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    bool sawTransitionWithVertexStage = false;
    for (auto const& b : recorder.imageBarriers) {
        if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                b.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            sawTransitionWithVertexStage = true;
            EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
            EXPECT_NE(b.dstStageMask & VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0u);
            EXPECT_NE(b.dstStageMask & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0u);
        }
    }
    EXPECT_TRUE(sawTransitionWithVertexStage);
}

TEST_F(VulkanBarriersTest, OffscreenEndRenderPassBarriersStayFragmentOnly) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific end-of-pass barrier stage verification");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();

    auto colorTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE));
    auto depthTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::DEPTH24, 1, kSize, kSize, 1,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE));
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, 1, 1,
            {{ colorTex }}, { depthTex }, {}));
    flushAndWait();

    VulkanHookRecorder recorder;
    {
        RenderFrame frame(api);
        RenderPassParams params = makeClearPass({ 0.0, 1.0, 0.0, 1.0 });
        params.flags.clear = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
        params.flags.discardStart = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
        params.flags.discardEnd = TargetBufferFlags::NONE;
        api.beginRenderPass(rt, params);
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    bool sawColorEndBarrier = false;
    bool sawDepthEndBarrier = false;
    for (auto const& b : recorder.imageBarriers) {
        if (b.oldLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
                b.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            sawColorEndBarrier = true;
            EXPECT_EQ(b.dstStageMask, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            EXPECT_EQ(b.dstStageMask & VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0u);
        }
        if (b.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                b.newLayout == fvkutils::getVkLayout(VulkanLayout::DEPTH_SAMPLER)) {
            sawDepthEndBarrier = true;
            EXPECT_EQ(b.dstStageMask, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            EXPECT_EQ(b.dstStageMask & VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0u);
        }
    }
    EXPECT_TRUE(sawColorEndBarrier);
    EXPECT_TRUE(sawDepthEndBarrier);
}

TEST_F(VulkanBarriersTest, NonZeroMipAndLayerAttachmentAndZeroLayerCountNormalization) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific attachment subresource range verification");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();

    // 2-mip, 2-layer 2D array texture: attach mip 1, layer 0 (level != layer) across two passes
    // to verify emitBarriersBeginRenderPass() queries getLayout(layer, level) rather than swapped
    // (level, layer), and verify layerCount == 0 normalizes to 1.
    auto arrayTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 2,
            TextureFormat::RGBA8, 1, kSize, kSize, 2,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
    auto rtMip1Layer0 = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kSize >> 1,
            kSize >> 1, 1, /*layerCount=*/0, {{ arrayTex, /*level=*/1, /*layer=*/0 }}, {}, {}));
    flushAndWait();

    VulkanHookRecorder recorder;
    {
        RenderFrame frame(api);
        // Pass 1: transitions (layer=0, level=1) UNDEFINED -> COLOR_ATTACHMENT (layerCount=1).
        api.beginRenderPass(rtMip1Layer0, makeClearPass({ 1.0, 0.0, 0.0, 1.0 }, kSize >> 1));
        api.endRenderPass();

        // Pass 2: (layer=0, level=1) is already COLOR_ATTACHMENT (not sampleable, so endRenderPass
        // leaves it in COLOR_ATTACHMENT); must emit ZERO barriers.
        api.beginRenderPass(rtMip1Layer0, makeClearPass({ 0.0, 1.0, 0.0, 1.0 }, kSize >> 1));
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    uint32_t colorAttachBarriers = 0;
    for (auto const& b : recorder.imageBarriers) {
        if (b.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
            colorAttachBarriers++;
            EXPECT_EQ(b.subresourceRange.baseMipLevel, 1u);
            EXPECT_EQ(b.subresourceRange.baseArrayLayer, 0u);
            EXPECT_EQ(b.subresourceRange.layerCount, 1u);
        }
    }
    EXPECT_EQ(colorAttachBarriers, 1u);
}

TEST_F(VulkanBarriersTest, UpdateImageWithBlitAndReadTextureOnUndefinedNeverRestoreUndefined) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific UNDEFINED consumer verification");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenVs,
        .fragmentShader = kSampleTexFs,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo }},
    });
    PipelineState const ps = makePipeline(shader, triangle);

    // RGBA16F uploaded with RGBA/UBYTE forces VulkanTexture::updateImageWithBlit().
    auto blitTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA16F,
            1, kSize, kSize, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));
    flushAndWait();

    VulkanHookRecorder recorder;
    uploadSolidRgba8(api, blitTex, 0, kSize, kSize, 0, 255, 0, 255);
    flushAndWait();

    bool sawUndefinedToTransferDst = false;
    bool sawTransferDstToShaderRead = false;
    for (auto const& b : recorder.imageBarriers) {
        EXPECT_NE(b.newLayout, VK_IMAGE_LAYOUT_UNDEFINED);
        if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                b.newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            sawUndefinedToTransferDst = true;
            EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
        }
        if (b.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL &&
                b.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            sawTransferDstToShaderRead = true;
        }
    }
    EXPECT_TRUE(sawUndefinedToTransferDst);
    EXPECT_TRUE(sawTransferDstToShaderRead);

    // Sample blitTex to confirm data integrity.
    DescriptorSetHandle const ds = shader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, blitTex, SamplerParams{});
    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ rtTex }}, {}, {}));

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass({ 0.0, 0.0, 0.0, 1.0 }));
        api.bindDescriptorSet(ds, 0, {});
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    EXPECT_EQ(pixels[0], 0);
    EXPECT_EQ(pixels[1], 255);
    EXPECT_EQ(pixels[2], 0);

    // Also verify readTexture() on an untouched UNDEFINED layer (layer=1, level=0) never restores
    // VK_IMAGE_LAYOUT_UNDEFINED and transitions to SHADER_READ_ONLY_OPTIMAL.
    auto arrayTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::RGBA8, 1, 8, 8, 2,
            TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    flushAndWait();

    recorder.reset();
    std::vector<uint8_t> layerPixels(8 * 8 * 4, 0);
    bool layerReadDone = false;
    PixelBufferDescriptor layerPbd(layerPixels.data(), layerPixels.size(), PixelDataFormat::RGBA,
            PixelDataType::UBYTE,
            [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &layerReadDone);
    api.readTexture(arrayTex, /*level=*/0, /*layer=*/1, 0, 0, 8, 8, std::move(layerPbd));
    flushAndWait();

    ASSERT_TRUE(layerReadDone);
    bool sawTransferSrcToShaderRead = false;
    for (auto const& b : recorder.imageBarriers) {
        EXPECT_NE(b.newLayout, VK_IMAGE_LAYOUT_UNDEFINED);
        if (b.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL &&
                b.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            sawTransferSrcToShaderRead = true;
            EXPECT_EQ(b.subresourceRange.baseArrayLayer, 1u);
            EXPECT_EQ(b.subresourceRange.baseMipLevel, 0u);
        }
    }
    EXPECT_TRUE(sawTransferSrcToShaderRead);
}

TEST(VulkanSwapChainBarriersTest, ChainingWaitStagesTryAcquirePreFlushAndBlitWidening) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    MockSurfaceVulkanPlatform platform;
    platform.withDepth = true;
    Platform::DriverConfig const driverConfig;
    Driver* const driver = platform.createDriver(nullptr, driverConfig);
    ASSERT_NE(driver, nullptr);

    CommandBufferQueue queue(kMinCmdBufferSize, kCmdBufferSize, /*paused=*/false);
    CommandStream api(*driver, queue.getCircularBuffer());

    auto executeAndDrain = [&]() {
        queue.flush();
        auto buffers = queue.waitForCommands();
        for (auto& item : buffers) {
            if (item.begin) {
                api.execute(item.begin);
                queue.releaseBuffer(item);
            }
        }
        driver->purge();
    };

    auto flushAndWait = [&]() {
        api.finish();
        executeAndDrain();
    };

    {
        Cleanup cleanup(api);
        // Non-null sentinel nativeWindow triggers MockSurfaceVulkanPlatform's non-headless path.
        auto swapChain = cleanup.add(api.createSwapChain(reinterpret_cast<void*>(0x1), 0));
        auto defaultRt = cleanup.add(api.createDefaultRenderTarget());
        api.makeCurrent(swapChain, swapChain);

        TrianglePrimitive triangle(api);
        Shader greenShader(api, cleanup, ShaderConfig{
            .vertexShader = kFullscreenVs,
            .fragmentShader = kSolidGreenFs,
            .uniforms = {},
        });
        PipelineState ps = {};
        ps.rasterState.colorWrite = true;
        ps.rasterState.depthWrite = false;
        ps.rasterState.depthFunc = RasterState::DepthFunc::A;
        ps.rasterState.culling = CullingMode::NONE;
        greenShader.addProgramToPipelineState(ps);
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();

        auto offscreenTex = cleanup.add(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, kSize, kSize, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE |
                        TextureUsage::BLIT_SRC));
        auto offscreenRt = cleanup.add(api.createRenderTarget(
                TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ offscreenTex }}, {}, {}));
        flushAndWait();

        VulkanHookRecorder recorder;
        platform.recorder = &recorder;

        // Frame 1 & Frame 2 (image 0 and image 1): first use is UNDEFINED -> COLOR_ATTACHMENT,
        // wait stage is COLOR_ATTACHMENT_OUTPUT_BIT (never ALL_COMMANDS_BIT), and present is
        // COLOR_ATTACHMENT -> PRESENT with BOTTOM_OF_PIPE_BIT.
        for (int f = 0; f < 2; ++f) {
            recorder.reset();
            api.makeCurrent(swapChain, swapChain);
            {
                RenderFrame frame(api);
                api.beginRenderPass(defaultRt, makeClearPass({ 0.0, 0.0, 1.0, 1.0 }));
                api.bindPipeline(ps);
                api.bindRenderPrimitive(triangle.getRenderPrimitive());
                api.draw2(0, 3, 1);
                api.endRenderPass();
                api.commit(swapChain);
            }
            flushAndWait();

            bool sawUndefinedToColor = false;
            bool sawColorToPresent = false;
            for (auto const& b : recorder.imageBarriers) {
                if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                        b.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                    sawUndefinedToColor = true;
                    EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                    EXPECT_EQ(b.srcAccessMask, 0u);
                }
                if (b.oldLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
                        b.newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) {
                    sawColorToPresent = true;
                    EXPECT_EQ(b.dstStageMask, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                    EXPECT_EQ(b.dstAccessMask, 0u);
                }
            }
            EXPECT_TRUE(sawUndefinedToColor);
            EXPECT_TRUE(sawColorToPresent);

            if (f == 1) {
                // Frame 2 shares the swapchain depth image (already in DEPTH_STENCIL_ATTACHMENT)
                // and must emit a LATE_FRAGMENT_TESTS -> EARLY_FRAGMENT_TESTS barrier.
                bool sawDepthSelfBarrier = false;
                for (auto const& b : recorder.imageBarriers) {
                    if (b.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                            b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
                        sawDepthSelfBarrier = true;
                        EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
                        EXPECT_EQ(b.dstStageMask, VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT);
                        EXPECT_EQ(b.srcAccessMask, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                        EXPECT_EQ(b.dstAccessMask, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                    }
                }
                EXPECT_TRUE(sawDepthSelfBarrier);
            }

            bool sawAcquireWait = false;
            for (auto const& s : recorder.submits) {
                for (auto const& w : s.waits) {
                    EXPECT_EQ(w.waitStage & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0u);
                    if (w.waitStage == VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) {
                        sawAcquireWait = true;
                    }
                }
            }
            EXPECT_TRUE(sawAcquireWait);
        }

        // Frame 3 (reuses image 0, now in PRESENT): record an offscreen pass first, force
        // tryAcquire() to return VK_TIMEOUT, and verify:
        //  - offscreen pass is flushed BEFORE blocking acquire() runs,
        //  - PRESENT -> COLOR_ATTACHMENT chains with COLOR_ATTACHMENT_OUTPUT_BIT,
        //  - bound state is invalidated so drawing into swapchain still outputs green.
        recorder.reset();
        platform.tryAcquireCalls = 0;
        platform.acquireCalls = 0;
        platform.submitsBeforeBlockingAcquire = 0;
        platform.failNextTryAcquireWithTimeout = true;

        std::vector<uint8_t> scPixels(kSize * kSize * 4, 0);
        bool scReadDone = false;
        api.makeCurrent(swapChain, swapChain);
        {
            RenderFrame frame(api);
            // Offscreen pass opens command buffer recording.
            api.beginRenderPass(offscreenRt, makeClearPass({ 1.0, 0.0, 0.0, 1.0 }));
            api.bindPipeline(ps);
            api.bindRenderPrimitive(triangle.getRenderPrimitive());
            api.draw2(0, 3, 1);
            api.endRenderPass();

            // Swapchain pass triggers tryAcquire() -> VK_TIMEOUT -> flush offscreen -> acquire().
            api.beginRenderPass(defaultRt, makeClearPass({ 0.0, 0.0, 1.0, 1.0 }));
            api.bindPipeline(ps);
            api.bindRenderPrimitive(triangle.getRenderPrimitive());
            api.draw2(0, 3, 1);
            api.endRenderPass();

            PixelBufferDescriptor pbd(scPixels.data(), scPixels.size(), PixelDataFormat::RGBA,
                    PixelDataType::UBYTE,
                    [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; },
                    &scReadDone);
            api.readPixels(defaultRt, 0, 0, kSize, kSize, std::move(pbd));
            api.commit(swapChain);
        }
        flushAndWait();

        EXPECT_EQ(platform.tryAcquireCalls, 1u);
        EXPECT_EQ(platform.acquireCalls, 1u);
        EXPECT_GE(platform.submitsBeforeBlockingAcquire, 1u);
        ASSERT_TRUE(scReadDone);
        EXPECT_EQ(scPixels[0], 0);
        EXPECT_EQ(scPixels[1], 255);
        EXPECT_EQ(scPixels[2], 0);

        bool sawPresentToColor = false;
        for (auto const& b : recorder.imageBarriers) {
            if (b.oldLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR &&
                    b.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                sawPresentToColor = true;
                EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                EXPECT_EQ(b.srcAccessMask, 0u);
            }
        }
        EXPECT_TRUE(sawPresentToColor);

        // Frame 4 (reuses image 1, in PRESENT): blitDEPRECATED() directly into defaultRt followed
        // by a render pass on the same acquired image must:
        //  - widen the acquire wait stage with TRANSFER_BIT,
        //  - include TRANSFER_BIT in PRESENT -> TRANSFER_DST srcStageMask,
        //  - restore PRESENT with dstStageMask == COLOR_ATTACHMENT_OUTPUT_BIT so the subsequent
        //    PRESENT -> COLOR_ATTACHMENT transition chains with it.
        recorder.reset();
        api.makeCurrent(swapChain, swapChain);
        {
            RenderFrame frame(api);
            api.blitDEPRECATED(TargetBufferFlags::COLOR0, defaultRt, { 0, 0, kSize, kSize },
                    offscreenRt, { 0, 0, kSize, kSize }, SamplerMagFilter::NEAREST);
            api.beginRenderPass(defaultRt, makeClearPass({ 0.0, 1.0, 0.0, 1.0 }));
            api.endRenderPass();
            api.commit(swapChain);
        }
        flushAndWait();

        bool sawWidenedTransferWait = false;
        for (auto const& s : recorder.submits) {
            for (auto const& w : s.waits) {
                if ((w.waitStage & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) &&
                        (w.waitStage & VK_PIPELINE_STAGE_TRANSFER_BIT)) {
                    sawWidenedTransferWait = true;
                }
            }
        }
        EXPECT_TRUE(sawWidenedTransferWait);

        bool sawPresentToTransferDst = false;
        bool sawTransferDstToPresentChained = false;
        bool sawFollowupPresentToColor = false;
        for (auto const& b : recorder.imageBarriers) {
            if (b.oldLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR &&
                    b.newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
                sawPresentToTransferDst = true;
                EXPECT_NE(b.srcStageMask & VK_PIPELINE_STAGE_TRANSFER_BIT, 0u);
            }
            if (b.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL &&
                    b.newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) {
                sawTransferDstToPresentChained = true;
                EXPECT_EQ(b.dstStageMask, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
            }
            if (b.oldLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR &&
                    b.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                sawFollowupPresentToColor = true;
                EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
            }
        }
        EXPECT_TRUE(sawPresentToTransferDst);
        EXPECT_TRUE(sawTransferDstToPresentChained);
        EXPECT_TRUE(sawFollowupPresentToColor);

        // Fresh swapchain blitDEPRECATED() on first frame (UNDEFINED -> TRANSFER_DST): srcStageMask
        // must be promoted from TOP_OF_PIPE_BIT to TRANSFER_BIT.
        auto freshSwapChain = cleanup.add(api.createSwapChain(reinterpret_cast<void*>(0x2), 0));
        api.makeCurrent(freshSwapChain, freshSwapChain);
        flushAndWait();

        recorder.reset();
        {
            RenderFrame frame(api);
            api.blitDEPRECATED(TargetBufferFlags::COLOR0, defaultRt, { 0, 0, kSize, kSize },
                    offscreenRt, { 0, 0, kSize, kSize }, SamplerMagFilter::NEAREST);
            api.commit(freshSwapChain);
        }
        flushAndWait();

        bool sawUndefinedToTransferDstChained = false;
        for (auto const& b : recorder.imageBarriers) {
            if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                    b.newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
                sawUndefinedToTransferDstChained = true;
                EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT);
                EXPECT_EQ(b.srcAccessMask, 0u);
            }
        }
        EXPECT_TRUE(sawUndefinedToTransferDstChained);

        // Failed acquire during blitDEPRECATED() into defaultRt must return cleanly without
        // emitting barriers or submitting work.
        recorder.reset();
        platform.failAllAcquires = true;
        api.makeCurrent(freshSwapChain, freshSwapChain);
        {
            RenderFrame frame(api);
            api.blitDEPRECATED(TargetBufferFlags::COLOR0, defaultRt, { 0, 0, kSize, kSize },
                    offscreenRt, { 0, 0, kSize, kSize }, SamplerMagFilter::NEAREST);
            api.commit(freshSwapChain);
        }
        flushAndWait();
        platform.failAllAcquires = false;
        EXPECT_TRUE(recorder.imageBarriers.empty());
        EXPECT_EQ(recorder.submitCount, 0u);

        platform.recorder = nullptr;
    }
    flushAndWait();

    driver->terminate();
    delete driver;
}

TEST(VulkanSwapChainBarriersTest, CustomPlatformWithoutTryAcquireOverrideFallsBackToAcquire) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    LegacyCustomSwapChainPlatform platform;
    Platform::DriverConfig const driverConfig;
    Driver* const driver = platform.createDriver(nullptr, driverConfig);
    ASSERT_NE(driver, nullptr);

    CommandBufferQueue queue(kMinCmdBufferSize, kCmdBufferSize, /*paused=*/false);
    CommandStream api(*driver, queue.getCircularBuffer());

    auto flushAndWait = [&]() {
        api.finish();
        queue.flush();
        auto buffers = queue.waitForCommands();
        for (auto& item : buffers) {
            if (item.begin) {
                api.execute(item.begin);
                queue.releaseBuffer(item);
            }
        }
        driver->purge();
    };

    {
        Cleanup cleanup(api);
        auto swapChain = cleanup.add(api.createSwapChain(reinterpret_cast<void*>(0x1), 0));
        auto defaultRt = cleanup.add(api.createDefaultRenderTarget());
        api.makeCurrent(swapChain, swapChain);

        auto offscreenTex = cleanup.add(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT));
        auto offscreenRt = cleanup.add(api.createRenderTarget(
                TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ offscreenTex }}, {}, {}));

        {
            RenderFrame frame(api);
            // Record an offscreen pass so mCommands->isRecording() is true when defaultRt acquires.
            api.beginRenderPass(offscreenRt, makeClearPass({ 1.0, 0.0, 0.0, 1.0 }));
            api.endRenderPass();

            api.beginRenderPass(defaultRt, makeClearPass({ 0.0, 1.0, 0.0, 1.0 }));
            api.endRenderPass();
            api.commit(swapChain);
        }
        flushAndWait();

        EXPECT_EQ(platform.acquireCalls, 1u);
    }
    flushAndWait();

    driver->terminate();
    delete driver;
}

template<typename Handle>
Handle makeFakeVkHandle(uintptr_t value) {
    if constexpr (std::is_pointer_v<Handle>) {
        return reinterpret_cast<Handle>(value);
    } else {
        return static_cast<Handle>(value);
    }
}

struct WsiMockHooks {
    static WsiMockHooks* sActive;

    std::vector<VkResult> acquireResults;
    size_t acquireCallIndex = 0;
    std::vector<uint64_t> timeouts;
    std::vector<VkSemaphore> semaphores;
    VkImage fakeImage = VK_NULL_HANDLE;

    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR origCaps = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR origFormats = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR origModes = nullptr;
    PFN_vkCreateSwapchainKHR origCreateSc = nullptr;
    PFN_vkDestroySwapchainKHR origDestroySc = nullptr;
    PFN_vkDestroySurfaceKHR origDestroySurf = nullptr;
    PFN_vkGetSwapchainImagesKHR origGetImgs = nullptr;
    PFN_vkAcquireNextImageKHR origAcquire = nullptr;

    WsiMockHooks() {
        assert(sActive == nullptr);
        sActive = this;
        origCaps = bluevk::vkGetPhysicalDeviceSurfaceCapabilitiesKHR;
        origFormats = bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR;
        origModes = bluevk::vkGetPhysicalDeviceSurfacePresentModesKHR;
        origCreateSc = bluevk::vkCreateSwapchainKHR;
        origDestroySc = bluevk::vkDestroySwapchainKHR;
        origDestroySurf = bluevk::vkDestroySurfaceKHR;
        origGetImgs = bluevk::vkGetSwapchainImagesKHR;
        origAcquire = bluevk::vkAcquireNextImageKHR;

        bluevk::vkGetPhysicalDeviceSurfaceCapabilitiesKHR = &hookGetCaps;
        bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR = &hookGetFormats;
        bluevk::vkGetPhysicalDeviceSurfacePresentModesKHR = &hookGetModes;
        bluevk::vkCreateSwapchainKHR = &hookCreateSc;
        bluevk::vkDestroySwapchainKHR = &hookDestroySc;
        bluevk::vkDestroySurfaceKHR = &hookDestroySurf;
        bluevk::vkGetSwapchainImagesKHR = &hookGetImgs;
        bluevk::vkAcquireNextImageKHR = &hookAcquire;
    }

    ~WsiMockHooks() {
        bluevk::vkGetPhysicalDeviceSurfaceCapabilitiesKHR = origCaps;
        bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR = origFormats;
        bluevk::vkGetPhysicalDeviceSurfacePresentModesKHR = origModes;
        bluevk::vkCreateSwapchainKHR = origCreateSc;
        bluevk::vkDestroySwapchainKHR = origDestroySc;
        bluevk::vkDestroySurfaceKHR = origDestroySurf;
        bluevk::vkGetSwapchainImagesKHR = origGetImgs;
        bluevk::vkAcquireNextImageKHR = origAcquire;
        sActive = nullptr;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL hookGetCaps(VkPhysicalDevice, VkSurfaceKHR,
            VkSurfaceCapabilitiesKHR* caps) {
        *caps = {
            .minImageCount = 2,
            .maxImageCount = 4,
            .currentExtent = { kSize, kSize },
            .currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
            .supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        };
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL hookGetFormats(VkPhysicalDevice, VkSurfaceKHR,
            uint32_t* count, VkSurfaceFormatKHR* fmts) {
        if (!fmts) {
            *count = 1;
            return VK_SUCCESS;
        }
        fmts[0] = { VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
        *count = 1;
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL hookGetModes(VkPhysicalDevice, VkSurfaceKHR,
            uint32_t* count, VkPresentModeKHR* modes) {
        if (!modes) {
            *count = 1;
            return VK_SUCCESS;
        }
        modes[0] = VK_PRESENT_MODE_FIFO_KHR;
        *count = 1;
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL hookCreateSc(VkDevice, const VkSwapchainCreateInfoKHR*,
            const VkAllocationCallbacks*, VkSwapchainKHR* sc) {
        *sc = makeFakeVkHandle<VkSwapchainKHR>(0x1234);
        return VK_SUCCESS;
    }

    static VKAPI_ATTR void VKAPI_CALL hookDestroySc(VkDevice, VkSwapchainKHR,
            const VkAllocationCallbacks*) {}

    static VKAPI_ATTR void VKAPI_CALL hookDestroySurf(VkInstance, VkSurfaceKHR,
            const VkAllocationCallbacks*) {}

    static VKAPI_ATTR VkResult VKAPI_CALL hookGetImgs(VkDevice, VkSwapchainKHR, uint32_t* count,
            VkImage* imgs) {
        if (!imgs) {
            *count = 1;
            return VK_SUCCESS;
        }
        imgs[0] = sActive->fakeImage;
        *count = 1;
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL hookAcquire(VkDevice, VkSwapchainKHR, uint64_t timeout,
            VkSemaphore sem, VkFence, uint32_t* imageIndex) {
        sActive->timeouts.push_back(timeout);
        sActive->semaphores.push_back(sem);
        VkResult const res = sActive->acquireResults[sActive->acquireCallIndex++];
        if (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR) {
            *imageIndex = 0;
        }
        return res;
    }
};

WsiMockHooks* WsiMockHooks::sActive = nullptr;

TEST(VulkanSwapChainBarriersTest, SurfaceSwapChainTryAcquirePreservesSemaphoreOnTimeout) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    // Platform using VulkanPlatform's real createSwapChain / tryAcquire / acquire / destroy
    // implementation, returning a synthetic VkSurfaceKHR intercepted by WsiMockHooks.
    class FakeSurfaceVulkanPlatform : public VulkanPlatform {
    protected:
        ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }
        SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
            return { makeFakeVkHandle<VkSurfaceKHR>(0x5678), VkExtent2D{ kSize, kSize } };
        }
    };

    FakeSurfaceVulkanPlatform platform;
    Platform::DriverConfig const driverConfig;
    Driver* const driver = platform.createDriver(nullptr, driverConfig);
    ASSERT_NE(driver, nullptr);

    VkImage fakeImage = VK_NULL_HANDLE;
    VkImageCreateInfo imgInfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { kSize, kSize, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
    };
    ASSERT_EQ(bluevk::vkCreateImage(platform.getDevice(), &imgInfo, nullptr, &fakeImage),
            VK_SUCCESS);

    {
        WsiMockHooks mock;
        mock.fakeImage = fakeImage;
        mock.acquireResults = { VK_TIMEOUT, VK_NOT_READY, VK_SUCCESS, VK_SUCCESS };

        VulkanPlatform::SwapChainPtr const sc =
                platform.createSwapChain(reinterpret_cast<void*>(0x1), 0);
        ASSERT_NE(sc, nullptr);

        VulkanPlatform::ImageSyncData syncData;
        EXPECT_EQ(platform.tryAcquire(sc, &syncData), VK_TIMEOUT);
        EXPECT_EQ(syncData.imageReadySemaphore, VK_NULL_HANDLE);

        EXPECT_EQ(platform.tryAcquire(sc, &syncData), VK_NOT_READY);
        EXPECT_EQ(syncData.imageReadySemaphore, VK_NULL_HANDLE);

        EXPECT_EQ(platform.tryAcquire(sc, &syncData), VK_SUCCESS);
        VkSemaphore const firstSucceededSem = syncData.imageReadySemaphore;
        EXPECT_NE(firstSucceededSem, VK_NULL_HANDLE);

        EXPECT_EQ(platform.acquire(sc, &syncData), VK_SUCCESS);
        VkSemaphore const secondSucceededSem = syncData.imageReadySemaphore;
        EXPECT_NE(secondSucceededSem, VK_NULL_HANDLE);
        EXPECT_NE(secondSucceededSem, firstSucceededSem);

        ASSERT_EQ(mock.timeouts.size(), 4u);
        EXPECT_EQ(mock.timeouts[0], 0u);
        EXPECT_EQ(mock.timeouts[1], 0u);
        EXPECT_EQ(mock.timeouts[2], 0u);
        EXPECT_EQ(mock.timeouts[3], UINT64_MAX);

        // Calls 0, 1, 2 must reuse the exact same semaphore (index not advanced on
        // timeout/not-ready), and call 3 must advance to the next semaphore slot.
        EXPECT_EQ(mock.semaphores[0], mock.semaphores[1]);
        EXPECT_EQ(mock.semaphores[1], mock.semaphores[2]);
        EXPECT_EQ(mock.semaphores[2], firstSucceededSem);
        EXPECT_NE(mock.semaphores[3], mock.semaphores[2]);

        platform.destroy(sc);
    }

    bluevk::vkDestroyImage(platform.getDevice(), fakeImage, nullptr);
    driver->terminate();
    delete driver;
}

TEST(VulkanSwapChainBarriersTest, EarlyAcquireCommitWithoutRenderPassAndReadPixelsBeforeRender) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    utils::FeatureFlagManager flags;
    flags.features.backend.vulkan.enable_acquire_swapchain_in_make_current = true;
    Platform::DriverConfig driverConfig;
    driverConfig.featureFlagManager = &flags;

    MockSurfaceVulkanPlatform platform;
    Driver* const driver = platform.createDriver(nullptr, driverConfig);
    ASSERT_NE(driver, nullptr);

    CommandBufferQueue queue(kMinCmdBufferSize, kCmdBufferSize, /*paused=*/false);
    CommandStream api(*driver, queue.getCircularBuffer());

    auto flushAndWait = [&]() {
        api.finish();
        queue.flush();
        auto buffers = queue.waitForCommands();
        for (auto& item : buffers) {
            if (item.begin) {
                api.execute(item.begin);
                queue.releaseBuffer(item);
            }
        }
        driver->purge();
    };

    {
        Cleanup cleanup(api);
        auto swapChain = cleanup.add(api.createSwapChain(reinterpret_cast<void*>(0x1), 0));
        auto defaultRt = cleanup.add(api.createDefaultRenderTarget());
        flushAndWait();

        VulkanHookRecorder recorder;
        platform.recorder = &recorder;

        // ProbeEarly: makeCurrent() acquires an UNDEFINED image, then commit() runs without any
        // default-RT render pass. UNDEFINED -> PRESENT must chain with COLOR_ATTACHMENT_OUTPUT_BIT.
        {
            RenderFrame frame(api);
            api.makeCurrent(swapChain, swapChain);
            api.commit(swapChain);
        }
        flushAndWait();

        bool sawUndefinedToPresentChained = false;
        for (auto const& b : recorder.imageBarriers) {
            if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                    b.newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) {
                sawUndefinedToPresentChained = true;
                EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                EXPECT_EQ(b.srcAccessMask, 0u);
            }
        }
        EXPECT_TRUE(sawUndefinedToPresentChained);

        // ProbeRead: makeCurrent() acquires image 1 (UNDEFINED), then readPixels(defaultRt) runs
        // before any render pass. mCommands must widen the acquire wait stage with TRANSFER_BIT,
        // transition UNDEFINED -> TRANSFER_SRC with srcStage = TRANSFER_BIT, and submit (consuming
        // imageReadySemaphore) before VulkanReadPixels submits its copy.
        recorder.reset();
        std::vector<uint8_t> pixels(kSize * kSize * 4, 0);
        bool readDone = false;
        {
            RenderFrame frame(api);
            api.makeCurrent(swapChain, swapChain);
            PixelBufferDescriptor pbd(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                    PixelDataType::UBYTE,
                    [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; },
                    &readDone);
            api.readPixels(defaultRt, 0, 0, kSize, kSize, std::move(pbd));
            api.commit(swapChain);
        }
        flushAndWait();

        ASSERT_TRUE(readDone);
        ASSERT_GE(recorder.submits.size(), 2u);
        bool sawFirstSubmitAcquireWaitWithTransfer = false;
        for (auto const& w : recorder.submits[0].waits) {
            if ((w.waitStage & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) &&
                    (w.waitStage & VK_PIPELINE_STAGE_TRANSFER_BIT)) {
                sawFirstSubmitAcquireWaitWithTransfer = true;
            }
        }
        EXPECT_TRUE(sawFirstSubmitAcquireWaitWithTransfer);

        bool sawUndefinedToTransferSrcChained = false;
        for (auto const& b : recorder.imageBarriers) {
            if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                    b.newLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
                sawUndefinedToTransferSrcChained = true;
                EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT);
                EXPECT_EQ(b.srcAccessMask, 0u);
            }
        }
        EXPECT_TRUE(sawUndefinedToTransferSrcChained);

        // ProbeReadAfterFlush: makeCurrent() acquires an image, an offscreen pass + api.flush()
        // consumes imageReadySemaphore (leaving the swapchain image in UNDEFINED/PRESENT with
        // hasInjectedDependency() == false), and readPixels(defaultRt) runs before any swapchain
        // render pass. mCommands must still transition to TRANSFER_SRC with TRANSFER_BIT chaining
        // to mLastSubmit, and VulkanReadPixels must restore COLOR_ATTACHMENT (never leave it in
        // TRANSFER_SRC).
        auto offscreenTex = cleanup.add(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT));
        auto offscreenRt = cleanup.add(api.createRenderTarget(
                TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ offscreenTex }}, {}, {}));
        auto freshSwapChain = cleanup.add(api.createSwapChain(reinterpret_cast<void*>(0x2), 0));
        flushAndWait();

        recorder.reset();
        readDone = false;
        {
            RenderFrame frame(api);
            api.makeCurrent(freshSwapChain, freshSwapChain);
            api.beginRenderPass(offscreenRt, makeClearPass({ 0.0, 1.0, 0.0, 1.0 }));
            api.endRenderPass();
            api.flush();
            PixelBufferDescriptor pbd(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                    PixelDataType::UBYTE,
                    [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; },
                    &readDone);
            api.readPixels(defaultRt, 0, 0, kSize, kSize, std::move(pbd));
            api.commit(freshSwapChain);
        }
        flushAndWait();

        ASSERT_TRUE(readDone);
        ASSERT_GE(recorder.submits.size(), 3u);
        // Submit 1 (index 1) is the mCommands pre-transition, which must chain via mLastSubmit's
        // TRANSFER_BIT wait stage.
        bool sawLastSubmitTransferWait = false;
        for (auto const& w : recorder.submits[1].waits) {
            if (w.waitStage & VK_PIPELINE_STAGE_TRANSFER_BIT) {
                sawLastSubmitTransferWait = true;
            }
        }
        EXPECT_TRUE(sawLastSubmitTransferWait);

        bool sawAfterFlushUndefinedToTransferSrc = false;
        bool sawRestoreTransferSrcToColor = false;
        for (auto const& b : recorder.imageBarriers) {
            if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                    b.newLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
                sawAfterFlushUndefinedToTransferSrc = true;
                EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT);
                EXPECT_EQ(b.srcAccessMask, 0u);
            }
            if (b.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL &&
                    b.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                sawRestoreTransferSrcToColor = true;
            }
        }
        EXPECT_TRUE(sawAfterFlushUndefinedToTransferSrc);
        EXPECT_TRUE(sawRestoreTransferSrcToColor);

        // When transitionSwapChainImageLayoutForPresent == false, readPixels(defaultRt) must still
        // restore COLOR_ATTACHMENT (never leave the image in TRANSFER_SRC) and commit() must emit
        // no PRESENT transition.
        platform.transitionForPresent = false;
        auto noPresentSc = cleanup.add(api.createSwapChain(reinterpret_cast<void*>(0x3), 0));
        flushAndWait();

        recorder.reset();
        readDone = false;
        {
            RenderFrame frame(api);
            api.makeCurrent(noPresentSc, noPresentSc);
            PixelBufferDescriptor pbd(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                    PixelDataType::UBYTE,
                    [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; },
                    &readDone);
            api.readPixels(defaultRt, 0, 0, kSize, kSize, std::move(pbd));
            api.commit(noPresentSc);
        }
        flushAndWait();

        ASSERT_TRUE(readDone);
        bool sawNoPresentRestoreToColor = false;
        bool sawUnexpectedPresent = false;
        for (auto const& b : recorder.imageBarriers) {
            if (b.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL &&
                    b.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                sawNoPresentRestoreToColor = true;
            }
            if (b.newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) {
                sawUnexpectedPresent = true;
            }
        }
        EXPECT_TRUE(sawNoPresentRestoreToColor);
        EXPECT_FALSE(sawUnexpectedPresent);

        platform.recorder = nullptr;
    }
    flushAndWait();

    driver->terminate();
    delete driver;
}

TEST(VulkanSwapChainBarriersTest, WrapperSubclassOverridingAcquireIsInvokedDuringTryAcquire) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    // Subclass using base VulkanPlatform::createSwapChain() and wrapping VulkanPlatform::acquire()
    // without overriding tryAcquire(). During tryAcquire() probes, acquire() must still be invoked
    // and base VulkanPlatform::acquire() must execute with timeout 0.
    class WrapperAcquirePlatform : public VulkanPlatform {
    public:
        uint32_t wrapperAcquireCalls = 0;

        VkResult acquire(SwapChainPtr handle, ImageSyncData* outImageSyncData) override {
            wrapperAcquireCalls++;
            return VulkanPlatform::acquire(handle, outImageSyncData);
        }

    protected:
        ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }
        SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
            return { makeFakeVkHandle<VkSurfaceKHR>(0x5678), VkExtent2D{ kSize, kSize } };
        }
    };

    WrapperAcquirePlatform platform;
    Platform::DriverConfig const driverConfig;
    Driver* const driver = platform.createDriver(nullptr, driverConfig);
    ASSERT_NE(driver, nullptr);

    VkImage fakeImage = VK_NULL_HANDLE;
    VkImageCreateInfo imgInfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { kSize, kSize, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
    };
    ASSERT_EQ(bluevk::vkCreateImage(platform.getDevice(), &imgInfo, nullptr, &fakeImage),
            VK_SUCCESS);

    {
        WsiMockHooks mock;
        mock.fakeImage = fakeImage;
        mock.acquireResults = { VK_TIMEOUT, VK_SUCCESS };

        VulkanPlatform::SwapChainPtr const sc =
                platform.createSwapChain(reinterpret_cast<void*>(0x1), 0);
        ASSERT_NE(sc, nullptr);

        VulkanPlatform::ImageSyncData syncData;
        EXPECT_EQ(platform.tryAcquire(sc, &syncData), VK_TIMEOUT);
        EXPECT_EQ(platform.wrapperAcquireCalls, 1u);
        EXPECT_EQ(syncData.imageReadySemaphore, VK_NULL_HANDLE);

        EXPECT_EQ(platform.acquire(sc, &syncData), VK_SUCCESS);
        EXPECT_EQ(platform.wrapperAcquireCalls, 2u);
        EXPECT_NE(syncData.imageReadySemaphore, VK_NULL_HANDLE);

        ASSERT_EQ(mock.timeouts.size(), 2u);
        EXPECT_EQ(mock.timeouts[0], 0u);
        EXPECT_EQ(mock.timeouts[1], UINT64_MAX);

        platform.destroy(sc);
    }

    bluevk::vkDestroyImage(platform.getDevice(), fakeImage, nullptr);
    driver->terminate();
    delete driver;
}

TEST_F(VulkanBarriersTest, InsideRenderPassUninitializedAttachmentBindPrecondition) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific inside-pass uninitialized bind precondition");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT));
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ rtTex }}, {}, {}));

    // Attachment-capable texture stays UNDEFINED (not queued in createTextureCommon). Binding it
    // to a descriptor set while inside an active render pass must fail precondition cleanly.
    auto uninitAttachTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE));
    DescriptorSetLayout dsl;
    dsl.descriptors.reserve(1);
    dsl.descriptors.push_back({
        DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 0,
    });
    auto dslh = addCleanup(api.createDescriptorSetLayout(std::move(dsl)));
    auto dsh = addCleanup(api.createDescriptorSet(dslh));
    flushAndWait();

#ifdef __EXCEPTIONS
    // Case 1: attachment-capable texture (not queued in createTextureCommon).
    api.beginFrame(0, 0, 0);
    api.beginRenderPass(rt, makeClearPass({ 0.0, 0.0, 0.0, 1.0 }));
    api.updateDescriptorSetTexture(dsh, 0, uninitAttachTex, SamplerParams{});
    EXPECT_THROW(executeCommands(), utils::PreconditionPanic);
    api.endRenderPass();
    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();

    // Case 2: pure SAMPLEABLE texture created INSIDE an active render pass (already queued in
    // createTextureCommon with mPendingSampledTransition == true, still UNDEFINED).
    api.beginFrame(0, 0, 0);
    api.beginRenderPass(rt, makeClearPass({ 0.0, 0.0, 0.0, 1.0 }));
    auto inPassSampleableTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1, TextureUsage::SAMPLEABLE));
    api.updateDescriptorSetTexture(dsh, 0, inPassSampleableTex, SamplerParams{});
    EXPECT_THROW(executeCommands(), utils::PreconditionPanic);
    api.endRenderPass();
    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();
#endif
}

} // anonymous namespace

} // namespace test

#endif // defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
