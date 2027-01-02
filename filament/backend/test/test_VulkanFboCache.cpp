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

#include "Lifetimes.h"
#include "Shader.h"
#include "Skip.h"
#include "TrianglePrimitive.h"

#include "vulkan/memory/ResourceManager.h"
#include "vulkan/utils/CommandBufferAgeCounter.h"
#include "vulkan/VulkanConstants.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanDescriptorSetCache.h"
#include "vulkan/VulkanFboCache.h"
#include "vulkan/VulkanHandles.h"
#include "vulkan/VulkanStagePool.h"
#include "vulkan/VulkanTexture.h"

#include <private/backend/CommandBufferQueue.h>
#include <private/backend/CommandStream.h>
#include <private/backend/Driver.h>
#include <private/filament/SamplerInterfaceBlock.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

namespace {

static_assert(sizeof(VulkanFboCache::RenderPassKey) == 56,
        "RenderPassKey size must remain 56 bytes.");

template<typename VkHandle>
VkHandle makeFakeVkHandle(uint64_t value) {
    if constexpr (std::is_pointer_v<VkHandle>) {
        return reinterpret_cast<VkHandle>(static_cast<uintptr_t>(value));
    } else {
        return static_cast<VkHandle>(value);
    }
}

struct RecordedDepthAttachmentDesc {
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkAttachmentLoadOp loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    VkAttachmentStoreOp storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    VkAttachmentLoadOp stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    VkAttachmentStoreOp stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    VkImageLayout initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout subpassLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout finalLayout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct RecordedDepthBarrier {
    VkPipelineStageFlags srcStageMask = 0;
    VkPipelineStageFlags dstStageMask = 0;
    VkAccessFlags srcAccessMask = 0;
    VkAccessFlags dstAccessMask = 0;
    VkImageLayout oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout newLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageAspectFlags aspectMask = 0;
    uint32_t endRenderPassEpoch = 0;
};

// RAII interceptor for vkCreateRenderPass, vkDestroyRenderPass, vkCmdPipelineBarrier, and
// vkCmdEndRenderPass. Safe on BackendTest because executeCommands() runs synchronously.
class ScopedRenderPassRecorder {
public:
    explicit ScopedRenderPassRecorder(bool forwardToDriver = true)
        : mForwardToDriver(forwardToDriver),
          mOrigCreateRenderPass(bluevk::vkCreateRenderPass),
          mOrigDestroyRenderPass(bluevk::vkDestroyRenderPass),
          mOrigPipelineBarrier(bluevk::vkCmdPipelineBarrier),
          mOrigEndRenderPass(bluevk::vkCmdEndRenderPass) {
        assert(sInstance == nullptr);
        sInstance = this;
        bluevk::vkCreateRenderPass = &onCreateRenderPass;
        if (!mForwardToDriver) {
            bluevk::vkDestroyRenderPass = &onDestroyRenderPass;
        } else {
            bluevk::vkCmdPipelineBarrier = &onPipelineBarrier;
            bluevk::vkCmdEndRenderPass = &onEndRenderPass;
        }
    }

    ~ScopedRenderPassRecorder() {
        bluevk::vkCreateRenderPass = mOrigCreateRenderPass;
        bluevk::vkDestroyRenderPass = mOrigDestroyRenderPass;
        bluevk::vkCmdPipelineBarrier = mOrigPipelineBarrier;
        bluevk::vkCmdEndRenderPass = mOrigEndRenderPass;
        sInstance = nullptr;
    }

    ScopedRenderPassRecorder(ScopedRenderPassRecorder const&) = delete;
    ScopedRenderPassRecorder& operator=(ScopedRenderPassRecorder const&) = delete;

    std::vector<RecordedDepthAttachmentDesc> const& depthRenderPasses() const {
        return mDepthRenderPasses;
    }
    std::vector<RecordedDepthBarrier> const& depthBarriers() const { return mDepthBarriers; }

private:
    static VKAPI_ATTR VkResult VKAPI_CALL onCreateRenderPass(VkDevice device,
            const VkRenderPassCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
            VkRenderPass* pRenderPass) {
        auto* self = sInstance;
        if (pCreateInfo && pCreateInfo->subpassCount > 0 && pCreateInfo->pSubpasses &&
                pCreateInfo->pSubpasses[0].pDepthStencilAttachment) {
            auto const* dsRef = pCreateInfo->pSubpasses[0].pDepthStencilAttachment;
            if (dsRef->attachment < pCreateInfo->attachmentCount && pCreateInfo->pAttachments) {
                auto const& desc = pCreateInfo->pAttachments[dsRef->attachment];
                self->mDepthRenderPasses.push_back(RecordedDepthAttachmentDesc{
                    .format = desc.format,
                    .loadOp = desc.loadOp,
                    .storeOp = desc.storeOp,
                    .stencilLoadOp = desc.stencilLoadOp,
                    .stencilStoreOp = desc.stencilStoreOp,
                    .initialLayout = desc.initialLayout,
                    .subpassLayout = dsRef->layout,
                    .finalLayout = desc.finalLayout,
                });
            }
        }
        if (self->mForwardToDriver && self->mOrigCreateRenderPass) {
            return self->mOrigCreateRenderPass(device, pCreateInfo, pAllocator, pRenderPass);
        }
        *pRenderPass = makeFakeVkHandle<VkRenderPass>(++self->mNextFakeHandle);
        return VK_SUCCESS;
    }

    static VKAPI_ATTR void VKAPI_CALL onDestroyRenderPass(VkDevice, VkRenderPass,
            const VkAllocationCallbacks*) {}

    static VKAPI_ATTR void VKAPI_CALL onPipelineBarrier(VkCommandBuffer commandBuffer,
            VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
            VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount,
            const VkMemoryBarrier* pMemoryBarriers, uint32_t bufferMemoryBarrierCount,
            const VkBufferMemoryBarrier* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount,
            const VkImageMemoryBarrier* pImageMemoryBarriers) {
        auto* self = sInstance;
        for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
            auto const& b = pImageMemoryBarriers[i];
            if ((b.subresourceRange.aspectMask &
                        (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0) {
                self->mDepthBarriers.push_back(RecordedDepthBarrier{
                    .srcStageMask = srcStageMask,
                    .dstStageMask = dstStageMask,
                    .srcAccessMask = b.srcAccessMask,
                    .dstAccessMask = b.dstAccessMask,
                    .oldLayout = b.oldLayout,
                    .newLayout = b.newLayout,
                    .aspectMask = b.subresourceRange.aspectMask,
                    .endRenderPassEpoch = self->mEndRenderPassEpoch,
                });
            }
        }
        if (self->mForwardToDriver && self->mOrigPipelineBarrier) {
            self->mOrigPipelineBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
                    memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount,
                    pBufferMemoryBarriers, imageMemoryBarrierCount, pImageMemoryBarriers);
        }
    }

    static VKAPI_ATTR void VKAPI_CALL onEndRenderPass(VkCommandBuffer commandBuffer) {
        auto* self = sInstance;
        if (self->mForwardToDriver && self->mOrigEndRenderPass) {
            self->mOrigEndRenderPass(commandBuffer);
        }
        self->mEndRenderPassEpoch++;
    }

    static inline ScopedRenderPassRecorder* sInstance = nullptr;
    bool mForwardToDriver = true;
    PFN_vkCreateRenderPass mOrigCreateRenderPass = nullptr;
    PFN_vkDestroyRenderPass mOrigDestroyRenderPass = nullptr;
    PFN_vkCmdPipelineBarrier mOrigPipelineBarrier = nullptr;
    PFN_vkCmdEndRenderPass mOrigEndRenderPass = nullptr;
    uint64_t mNextFakeHandle = 0x100;
    uint32_t mEndRenderPassEpoch = 0;
    std::vector<RecordedDepthAttachmentDesc> mDepthRenderPasses;
    std::vector<RecordedDepthBarrier> mDepthBarriers;
};

// Mocked BlueVK hooks for pure unit testing of VulkanDescriptorSetCache::cloneSet() without a live
// VkDevice.
class ScopedMockDescriptorSetVk {
public:
    ScopedMockDescriptorSetVk()
        : mOrigCreatePool(bluevk::vkCreateDescriptorPool),
          mOrigDestroyPool(bluevk::vkDestroyDescriptorPool),
          mOrigAllocateSets(bluevk::vkAllocateDescriptorSets),
          mOrigUpdateSets(bluevk::vkUpdateDescriptorSets),
          mOrigCreateImageView(bluevk::vkCreateImageView),
          mOrigDestroyImageView(bluevk::vkDestroyImageView),
          mOrigDestroyLayout(bluevk::vkDestroyDescriptorSetLayout) {
        assert(sInstance == nullptr);
        sInstance = this;
        bluevk::vkCreateDescriptorPool = &onCreatePool;
        bluevk::vkDestroyDescriptorPool = &onDestroyPool;
        bluevk::vkAllocateDescriptorSets = &onAllocateSets;
        bluevk::vkUpdateDescriptorSets = &onUpdateSets;
        bluevk::vkCreateImageView = &onCreateImageView;
        bluevk::vkDestroyImageView = &onDestroyImageView;
        bluevk::vkDestroyDescriptorSetLayout = &onDestroyLayout;
    }

    ~ScopedMockDescriptorSetVk() {
        bluevk::vkCreateDescriptorPool = mOrigCreatePool;
        bluevk::vkDestroyDescriptorPool = mOrigDestroyPool;
        bluevk::vkAllocateDescriptorSets = mOrigAllocateSets;
        bluevk::vkUpdateDescriptorSets = mOrigUpdateSets;
        bluevk::vkCreateImageView = mOrigCreateImageView;
        bluevk::vkDestroyImageView = mOrigDestroyImageView;
        bluevk::vkDestroyDescriptorSetLayout = mOrigDestroyLayout;
        sInstance = nullptr;
    }

    ScopedMockDescriptorSetVk(ScopedMockDescriptorSetVk const&) = delete;
    ScopedMockDescriptorSetVk& operator=(ScopedMockDescriptorSetVk const&) = delete;

private:
    static VKAPI_ATTR VkResult VKAPI_CALL onCreatePool(VkDevice,
            const VkDescriptorPoolCreateInfo*, const VkAllocationCallbacks*,
            VkDescriptorPool* pPool) {
        *pPool = makeFakeVkHandle<VkDescriptorPool>(++sInstance->mNextHandle);
        return VK_SUCCESS;
    }
    static VKAPI_ATTR void VKAPI_CALL onDestroyPool(VkDevice, VkDescriptorPool,
            const VkAllocationCallbacks*) {}
    static VKAPI_ATTR VkResult VKAPI_CALL onAllocateSets(VkDevice,
            const VkDescriptorSetAllocateInfo* pAllocateInfo, VkDescriptorSet* pSets) {
        for (uint32_t i = 0; i < pAllocateInfo->descriptorSetCount; ++i) {
            pSets[i] = makeFakeVkHandle<VkDescriptorSet>(++sInstance->mNextHandle);
        }
        return VK_SUCCESS;
    }
    static VKAPI_ATTR void VKAPI_CALL onUpdateSets(VkDevice, uint32_t,
            const VkWriteDescriptorSet*, uint32_t, const VkCopyDescriptorSet*) {}
    static VKAPI_ATTR VkResult VKAPI_CALL onCreateImageView(VkDevice,
            const VkImageViewCreateInfo*, const VkAllocationCallbacks*, VkImageView* pView) {
        *pView = makeFakeVkHandle<VkImageView>(++sInstance->mNextHandle);
        return VK_SUCCESS;
    }
    static VKAPI_ATTR void VKAPI_CALL onDestroyImageView(VkDevice, VkImageView,
            const VkAllocationCallbacks*) {}
    static VKAPI_ATTR void VKAPI_CALL onDestroyLayout(VkDevice, VkDescriptorSetLayout,
            const VkAllocationCallbacks*) {}

    static inline ScopedMockDescriptorSetVk* sInstance = nullptr;
    uint64_t mNextHandle = 0x1000;
    PFN_vkCreateDescriptorPool mOrigCreatePool = nullptr;
    PFN_vkDestroyDescriptorPool mOrigDestroyPool = nullptr;
    PFN_vkAllocateDescriptorSets mOrigAllocateSets = nullptr;
    PFN_vkUpdateDescriptorSets mOrigUpdateSets = nullptr;
    PFN_vkCreateImageView mOrigCreateImageView = nullptr;
    PFN_vkDestroyImageView mOrigDestroyImageView = nullptr;
    PFN_vkDestroyDescriptorSetLayout mOrigDestroyLayout = nullptr;
};

bool isStoreOpNoneExtName(std::string_view name) {
    return name == VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME ||
           name == VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME ||
           name == VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME;
}

// Headless VulkanPlatform subclass that optionally hides STORE_OP_NONE extensions during device
// creation and records which STORE_OP_NONE extensions were actually enabled on VkDevice.
class StoreOpNoneProbePlatform : public VulkanPlatform {
public:
    explicit StoreOpNoneProbePlatform(bool hideStoreOpNone) : mHideStoreOpNone(hideStoreOpNone) {
        assert(sInstance == nullptr);
        sInstance = this;
    }

    ~StoreOpNoneProbePlatform() override {
        if (mOrigEnumerateDeviceExts) {
            bluevk::vkEnumerateDeviceExtensionProperties = mOrigEnumerateDeviceExts;
        }
        sInstance = nullptr;
    }

    uint32_t enabledStoreOpNoneExtensionCount() const { return mEnabledStoreOpNoneCount; }
    bool deviceAdvertisedStoreOpNone() const { return mDeviceAdvertisedStoreOpNone; }

protected:
    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, VkExtent2D{} };
    }

    VkPhysicalDevice selectVkPhysicalDevice(VkInstance instance) noexcept override {
        VkPhysicalDevice const dev = VulkanPlatform::selectVkPhysicalDevice(instance);
        mOrigEnumerateDeviceExts = bluevk::vkEnumerateDeviceExtensionProperties;
        bluevk::vkEnumerateDeviceExtensionProperties = &onEnumerateDeviceExtensionProperties;
        return dev;
    }

    VkDevice createVkDevice(const VkDeviceCreateInfo& createInfo) noexcept override {
        mEnabledStoreOpNoneCount = 0;
        for (uint32_t i = 0; i < createInfo.enabledExtensionCount; ++i) {
            if (isStoreOpNoneExtName(createInfo.ppEnabledExtensionNames[i])) {
                mEnabledStoreOpNoneCount++;
            }
        }
        return VulkanPlatform::createVkDevice(createInfo);
    }

private:
    static VKAPI_ATTR VkResult VKAPI_CALL onEnumerateDeviceExtensionProperties(
            VkPhysicalDevice physicalDevice, const char* pLayerName, uint32_t* pPropertyCount,
            VkExtensionProperties* pProperties) {
        auto* self = sInstance;
        uint32_t rawCount = 0;
        VkResult res = self->mOrigEnumerateDeviceExts(physicalDevice, pLayerName, &rawCount,
                nullptr);
        if (res != VK_SUCCESS) {
            return res;
        }
        std::vector<VkExtensionProperties> raw(rawCount);
        if (rawCount > 0) {
            res = self->mOrigEnumerateDeviceExts(physicalDevice, pLayerName, &rawCount, raw.data());
            if (res != VK_SUCCESS) {
                return res;
            }
        }
        std::vector<VkExtensionProperties> filtered;
        filtered.reserve(raw.size());
        for (auto const& prop : raw) {
            if (isStoreOpNoneExtName(prop.extensionName)) {
                self->mDeviceAdvertisedStoreOpNone = true;
                if (self->mHideStoreOpNone) {
                    continue;
                }
            }
            filtered.push_back(prop);
        }
        if (!pProperties) {
            *pPropertyCount = static_cast<uint32_t>(filtered.size());
            return VK_SUCCESS;
        }
        uint32_t const toCopy = std::min(*pPropertyCount, static_cast<uint32_t>(filtered.size()));
        for (uint32_t i = 0; i < toCopy; ++i) {
            pProperties[i] = filtered[i];
        }
        *pPropertyCount = toCopy;
        return toCopy < filtered.size() ? VK_INCOMPLETE : VK_SUCCESS;
    }

    static inline StoreOpNoneProbePlatform* sInstance = nullptr;
    bool mHideStoreOpNone = false;
    bool mDeviceAdvertisedStoreOpNone = false;
    uint32_t mEnabledStoreOpNoneCount = 0;
    PFN_vkEnumerateDeviceExtensionProperties mOrigEnumerateDeviceExts = nullptr;
};

VulkanFboCache::RenderPassKey makeBaseRenderPassKey() {
    VulkanFboCache::RenderPassKey key = {};
    key.base.colorFormat[0] = VK_FORMAT_R8G8B8A8_UNORM;
    key.base.depthStencilFormat = VK_FORMAT_D32_SFLOAT;
    key.base.samples = 4;
    key.base.needsResolveMask = 1;
    key.base.subpassMask = 0;
    key.base.viewCount = 1;
    key.clear = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
    key.discardStart = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
    key.discardEnd = TargetBufferFlags::DEPTH;
    key.initialDepthStencilLayout = VulkanLayout::DEPTH_STENCIL_ATTACHMENT;
    key.usesLazilyAllocatedMemory = 1;
    return key;
}

// Covers the center pixel (32, 32) while leaving corner (0, 0) untouched.
std::string const kCenterVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 0.5 + vec2(0.25, 0.25), 0.25, 1.0);
}
)");

// Covers the entire viewport at depth 0.75 (behind kCenterVertexShader at 0.25).
std::string const kFullscreenFarVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.75, 1.0);
}
)");

std::string const kGreenFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)");

std::string const kBlueFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 0.0, 1.0, 1.0);
}
)");

std::string const kSampleDepthFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D test_tex;
void main() {
    float d = texelFetch(test_tex, ivec2(0, 0), 0).r;
    fragColor = vec4(d, d, d, 1.0);
}
)");

// Covers the entire viewport at depth 0.5 (between 0.25 and 1.0).
std::string const kFullscreenMidVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.5, 1.0);
}
)");

// Covers the entire viewport at depth 0.25.
std::string const kFullscreenNearVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.25, 1.0);
}
)");

// Covers the entire viewport at depth 0.1 (in front of 0.25).
std::string const kFullscreenFrontVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.1, 1.0);
}
)");

std::string const kSampleDepthAtFragCoordFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D test_tex;
void main() {
    float d = texelFetch(test_tex, ivec2(gl_FragCoord.xy), 0).r;
    fragColor = vec4(d, 0.0, 0.0, 1.0);
}
)");

std::string const kMrtFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor0;
layout(location = 1) out vec4 fragColor1;
void main() {
    fragColor0 = vec4(0.0, 1.0, 0.0, 1.0);
    fragColor1 = vec4(1.0, 1.0, 0.0, 1.0);
}
)");

} // anonymous namespace

// Verifies that load/store/clear flags, initial depth layout, and lazy-memory state produce
// distinct RenderPassKeys while yielding identical CompatibleRenderPassKey hashes and FboKeys,
// ensuring compatible render passes share a cached VkFramebuffer.
TEST(VulkanFboCacheKeyTest, CompatibleHashIgnoresLoadStoreAndLayout) {
    VulkanFboCache::RenderPassKey const k1 = makeBaseRenderPassKey();
    VulkanFboCache::RenderPassKey k2 = k1;
    k2.clear = TargetBufferFlags::NONE;
    k2.discardStart = TargetBufferFlags::NONE;
    k2.discardEnd = TargetBufferFlags::NONE;
    k2.initialDepthStencilLayout = VulkanLayout::DEPTH_SAMPLER;
    k2.usesLazilyAllocatedMemory = 0;
    k2.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;

    VulkanFboCache::RenderPassEq rpEq;
    EXPECT_FALSE(rpEq(k1, k2));

    // Mutating readOnlyDepthStencil alone must produce a distinct RenderPassKey while preserving
    // the CompatibleRenderPassKey hash and FboKey so VkFramebuffer remains shared.
    VulkanFboCache::RenderPassKey k3 = k1;
    k3.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;
    EXPECT_FALSE(rpEq(k1, k3));
    EXPECT_EQ(VulkanFboCache::hashCompatibleRenderPass(k1.base),
            VulkanFboCache::hashCompatibleRenderPass(k3.base));

    uint64_t const h1 = VulkanFboCache::hashCompatibleRenderPass(k1.base);
    uint64_t const h2 = VulkanFboCache::hashCompatibleRenderPass(k2.base);
    EXPECT_EQ(h1, h2);

    VulkanFboCache::FboKey fb1 = {};
    fb1.compatibleRenderPassHash = h1;
    fb1.attachments.width = 128;
    fb1.attachments.height = 128;
    fb1.attachments.layers = 1;

    VulkanFboCache::FboKey fb2 = fb1;
    fb2.compatibleRenderPassHash = h2;

    VulkanFboCache::FboKeyEqualFn fbEq;
    EXPECT_TRUE(fbEq(fb1, fb2));
}

// Verifies that mutating any Vulkan render-pass compatibility field (color/depth formats, sample
// count, resolve mask, subpass mask, or multiview count) changes the CompatibleRenderPassKey hash,
// preventing incompatible render passes from aliasing the same FboKey.
TEST(VulkanFboCacheKeyTest, CompatibleHashDistinguishesCompatibilityFields) {
    VulkanFboCache::RenderPassKey const ref = makeBaseRenderPassKey();
    uint64_t const refHash = VulkanFboCache::hashCompatibleRenderPass(ref.base);
    VulkanFboCache::RenderPassEq rpEq;

    auto expectDifferent = [&](VulkanFboCache::RenderPassKey const& mutated) {
        EXPECT_FALSE(rpEq(ref, mutated));
        EXPECT_NE(refHash, VulkanFboCache::hashCompatibleRenderPass(mutated.base));
    };

    {
        auto k = ref;
        k.base.colorFormat[0] = VK_FORMAT_R16G16B16A16_SFLOAT;
        expectDifferent(k);
    }
    {
        auto k = ref;
        k.base.colorFormat[1] = VK_FORMAT_R8G8B8A8_UNORM;
        expectDifferent(k);
    }
    {
        auto k = ref;
        k.base.depthStencilFormat = VK_FORMAT_D24_UNORM_S8_UINT;
        expectDifferent(k);
    }
    {
        auto k = ref;
        k.base.samples = 1;
        expectDifferent(k);
    }
    {
        auto k = ref;
        k.base.needsResolveMask = 0;
        expectDifferent(k);
    }
    {
        auto k = ref;
        k.base.subpassMask = 1;
        expectDifferent(k);
    }
    {
        auto k = ref;
        k.base.viewCount = 2;
        expectDifferent(k);
    }
}

TEST(VulkanFboCacheKeyTest, StoreOpNoneExtensionPruning) {
    auto contains = [](VulkanPlatform::ExtensionSet const& exts, char const* name) {
        return std::any_of(exts.begin(), exts.end(), [name](utils::ImmutableCString const& item) {
            return std::string_view(item.data(), item.size()) == name;
        });
    };

    auto check = [&](std::vector<char const*> input, char const* expectedWinner) {
        VulkanPlatform::ExtensionSet exts;
        exts.reserve(input.size() + 1);
        exts.emplace_back(VK_KHR_MULTIVIEW_EXTENSION_NAME);
        for (char const* name : input) {
            exts.emplace_back(name);
        }
        fvkutils::pruneStoreOpNoneExtensions(exts);

        // Unrelated extensions must never be dropped.
        EXPECT_TRUE(contains(exts, VK_KHR_MULTIVIEW_EXTENSION_NAME));

        int storeOpNoneCount = 0;
        for (char const* candidate : { VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME,
                     VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME,
                     VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME }) {
            if (contains(exts, candidate)) {
                storeOpNoneCount++;
            }
        }
        if (expectedWinner) {
            EXPECT_EQ(storeOpNoneCount, 1);
            EXPECT_TRUE(contains(exts, expectedWinner));
        } else {
            EXPECT_EQ(storeOpNoneCount, 0);
        }
    };

    check({}, nullptr);
    check({ VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME },
            VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME);
    check({ VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME },
            VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME);
    check({ VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME,
            VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME },
            VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME);
    check({ VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME },
            VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME);
    check({ VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME,
            VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME },
            VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME);
    check({ VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME,
            VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME },
            VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME);
    check({ VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME,
            VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME,
            VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME },
            VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME);
}

TEST(VulkanFboCacheKeyTest, SubpassDepthStencilLayoutSelection) {
    constexpr uint8_t kNone = 0;
    constexpr uint8_t kRoD = RenderPassParams::READONLY_DEPTH;
    constexpr uint8_t kRoS = RenderPassParams::READONLY_STENCIL;
    constexpr uint8_t kRoDS = kRoD | kRoS;

    // Depth-only format
    EXPECT_EQ(VulkanFboCache::getSubpassDepthStencilLayout(VK_FORMAT_D32_SFLOAT, kNone),
            VulkanLayout::DEPTH_STENCIL_ATTACHMENT);
    EXPECT_EQ(VulkanFboCache::getSubpassDepthStencilLayout(VK_FORMAT_D32_SFLOAT, kRoD),
            VulkanLayout::DEPTH_SAMPLER);
    EXPECT_EQ(VulkanFboCache::getSubpassDepthStencilLayout(VK_FORMAT_D32_SFLOAT, kRoS),
            VulkanLayout::DEPTH_STENCIL_ATTACHMENT);
    EXPECT_EQ(VulkanFboCache::getSubpassDepthStencilLayout(VK_FORMAT_D32_SFLOAT, kRoDS),
            VulkanLayout::DEPTH_SAMPLER);

    // Stencil-only format
    EXPECT_EQ(VulkanFboCache::getSubpassDepthStencilLayout(VK_FORMAT_S8_UINT, kNone),
            VulkanLayout::DEPTH_STENCIL_ATTACHMENT);
    EXPECT_EQ(VulkanFboCache::getSubpassDepthStencilLayout(VK_FORMAT_S8_UINT, kRoD),
            VulkanLayout::DEPTH_STENCIL_ATTACHMENT);
    EXPECT_EQ(VulkanFboCache::getSubpassDepthStencilLayout(VK_FORMAT_S8_UINT, kRoS),
            VulkanLayout::DEPTH_SAMPLER);
    EXPECT_EQ(VulkanFboCache::getSubpassDepthStencilLayout(VK_FORMAT_S8_UINT, kRoDS),
            VulkanLayout::DEPTH_SAMPLER);

    // Combined depth-stencil format
    EXPECT_EQ(VulkanFboCache::getSubpassDepthStencilLayout(VK_FORMAT_D32_SFLOAT_S8_UINT, kNone),
            VulkanLayout::DEPTH_STENCIL_ATTACHMENT);
    EXPECT_EQ(VulkanFboCache::getSubpassDepthStencilLayout(VK_FORMAT_D32_SFLOAT_S8_UINT, kRoD),
            VulkanLayout::DEPTH_READ_ONLY_STENCIL_ATTACHMENT);
    EXPECT_EQ(VulkanFboCache::getSubpassDepthStencilLayout(VK_FORMAT_D32_SFLOAT_S8_UINT, kRoS),
            VulkanLayout::DEPTH_ATTACHMENT_STENCIL_READ_ONLY);
    EXPECT_EQ(VulkanFboCache::getSubpassDepthStencilLayout(VK_FORMAT_D32_SFLOAT_S8_UINT, kRoDS),
            VulkanLayout::DEPTH_SAMPLER);
}

TEST(VulkanFboCacheKeyTest, RenderPassStoreOpSelectionAndFallback) {
    fvkmemory::ResourceManager resourceManager(1024 * 1024, false, true);
    ScopedRenderPassRecorder recorder(/* forwardToDriver */ false);

    {
        VulkanFboCache cacheWithStoreNone(VK_NULL_HANDLE, 16, /* storeOpNoneSupported */ true);
        VulkanFboCache cacheWithoutStoreNone(VK_NULL_HANDLE, 16, /* storeOpNoneSupported */ false);

        // 1. Depth-only READONLY_DEPTH with clear/discardStart/discardEnd set (e.g. transient):
        //    roDepth must take precedence -> LOAD + STORE_OP_NONE + DEPTH_STENCIL_READ_ONLY_OPTIMAL.
        VulkanFboCache::RenderPassKey key = {};
        key.base.colorFormat[0] = VK_FORMAT_R8G8B8A8_UNORM;
        key.base.depthStencilFormat = VK_FORMAT_D32_SFLOAT;
        key.base.samples = 1;
        key.base.viewCount = 1;
        key.clear = TargetBufferFlags::DEPTH;
        key.discardStart = TargetBufferFlags::DEPTH;
        key.discardEnd = TargetBufferFlags::DEPTH;
        key.initialDepthStencilLayout = VulkanLayout::DEPTH_SAMPLER;
        key.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;

        cacheWithStoreNone.getRenderPass(key, &resourceManager);
        ASSERT_EQ(recorder.depthRenderPasses().size(), 1u);
        auto const& rp0 = recorder.depthRenderPasses()[0];
        EXPECT_EQ(rp0.loadOp, VK_ATTACHMENT_LOAD_OP_LOAD);
        EXPECT_EQ(rp0.storeOp, VK_ATTACHMENT_STORE_OP_NONE);
        EXPECT_EQ(rp0.initialLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        EXPECT_EQ(rp0.subpassLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        EXPECT_EQ(rp0.finalLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);

        // 2. Same key without STORE_OP_NONE support must fall back to STORE_OP_STORE (not DONT_CARE).
        cacheWithoutStoreNone.getRenderPass(key, &resourceManager);
        ASSERT_EQ(recorder.depthRenderPasses().size(), 2u);
        auto const& rp1 = recorder.depthRenderPasses()[1];
        EXPECT_EQ(rp1.loadOp, VK_ATTACHMENT_LOAD_OP_LOAD);
        EXPECT_EQ(rp1.storeOp, VK_ATTACHMENT_STORE_OP_STORE);

        // 3. Combined D32F_S8 with READONLY_DEPTH only -> depth STORE_OP_NONE, stencil STORE.
        key.base.depthStencilFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
        key.clear = TargetBufferFlags::NONE;
        key.discardStart = TargetBufferFlags::NONE;
        key.discardEnd = TargetBufferFlags::NONE;
        key.initialDepthStencilLayout = VulkanLayout::DEPTH_READ_ONLY_STENCIL_ATTACHMENT;
        key.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;
        cacheWithStoreNone.getRenderPass(key, &resourceManager);
        ASSERT_EQ(recorder.depthRenderPasses().size(), 3u);
        auto const& rp2 = recorder.depthRenderPasses()[2];
        EXPECT_EQ(rp2.storeOp, VK_ATTACHMENT_STORE_OP_NONE);
        EXPECT_EQ(rp2.stencilStoreOp, VK_ATTACHMENT_STORE_OP_STORE);
        EXPECT_EQ(rp2.subpassLayout, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);
        EXPECT_EQ(rp2.finalLayout, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);

        // 4. Combined D32F_S8 with READONLY_STENCIL only -> depth STORE, stencil STORE_OP_NONE.
        key.initialDepthStencilLayout = VulkanLayout::DEPTH_ATTACHMENT_STENCIL_READ_ONLY;
        key.readOnlyDepthStencil = RenderPassParams::READONLY_STENCIL;
        cacheWithStoreNone.getRenderPass(key, &resourceManager);
        ASSERT_EQ(recorder.depthRenderPasses().size(), 4u);
        auto const& rp3 = recorder.depthRenderPasses()[3];
        EXPECT_EQ(rp3.storeOp, VK_ATTACHMENT_STORE_OP_STORE);
        EXPECT_EQ(rp3.stencilStoreOp, VK_ATTACHMENT_STORE_OP_NONE);
        EXPECT_EQ(rp3.subpassLayout, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL);
        EXPECT_EQ(rp3.finalLayout, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL);

        // 5. Fallback without STORE_OP_NONE on combined D32F_S8 with READONLY_STENCIL -> both STORE.
        cacheWithoutStoreNone.getRenderPass(key, &resourceManager);
        ASSERT_EQ(recorder.depthRenderPasses().size(), 5u);
        auto const& rp4 = recorder.depthRenderPasses()[4];
        EXPECT_EQ(rp4.storeOp, VK_ATTACHMENT_STORE_OP_STORE);
        EXPECT_EQ(rp4.stencilStoreOp, VK_ATTACHMENT_STORE_OP_STORE);

        cacheWithStoreNone.terminate();
        cacheWithoutStoreNone.terminate();
    }

    resourceManager.drain();
    resourceManager.terminate();
}

TEST(VulkanFboCacheKeyTest, DriverWorkaroundTracksStoreOpNoneAvailability) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific STORE_OP_NONE probe test");

    // When STORE_OP_NONE extensions are hidden, ALLOW_READ_ONLY_ANCILLARY_FEEDBACK_LOOP must be
    // false and zero STORE_OP_NONE extensions may be enabled on the VkDevice.
    {
        StoreOpNoneProbePlatform platform(/* hideStoreOpNone */ true);
        Platform::DriverConfig const config{};
        Driver* driver = platform.createDriver(nullptr, config);
        ASSERT_NE(driver, nullptr);
        EXPECT_EQ(platform.enabledStoreOpNoneExtensionCount(), 0u);
        EXPECT_FALSE(driver->isWorkaroundNeeded(
                Workaround::ALLOW_READ_ONLY_ANCILLARY_FEEDBACK_LOOP));
        driver->terminate();
        delete driver;
    }

    // When STORE_OP_NONE extensions are exposed by the device, pruneExtensions must keep at most
    // one and ALLOW_READ_ONLY_ANCILLARY_FEEDBACK_LOOP must match availability.
    {
        StoreOpNoneProbePlatform platform(/* hideStoreOpNone */ false);
        Platform::DriverConfig const config{};
        Driver* driver = platform.createDriver(nullptr, config);
        ASSERT_NE(driver, nullptr);
        EXPECT_LE(platform.enabledStoreOpNoneExtensionCount(), 1u);
        if (platform.deviceAdvertisedStoreOpNone()) {
            EXPECT_EQ(platform.enabledStoreOpNoneExtensionCount(), 1u);
            EXPECT_TRUE(driver->isWorkaroundNeeded(
                    Workaround::ALLOW_READ_ONLY_ANCILLARY_FEEDBACK_LOOP));
        } else {
            EXPECT_FALSE(driver->isWorkaroundNeeded(
                    Workaround::ALLOW_READ_ONLY_ANCILLARY_FEEDBACK_LOOP));
        }
        driver->terminate();
        delete driver;
    }
}

// Regression test for debug mDebugBoundTextures tracking across VulkanDescriptorSetCache::cloneSet
// (which inserts newSet into tsl::robin_map and can rehash while copying bindings from srcSet) and
// overlapping VkImage/subresource-range detection across distinct texture view wrappers.
TEST(VulkanFboCacheKeyTest, DebugCloneSetAndTextureViewRangeCheck) {
    ScopedMockDescriptorSetVk mockVk;
    VulkanContext const context;
    fvkmemory::ResourceManager resourceManager(1024 * 1024, false, true);
    VulkanStagePool stagePool(VK_NULL_HANDLE, &resourceManager, nullptr, VK_NULL_HANDLE, nullptr);
    fvkutils::CommandBufferAgeCounter ageCounter;

    VulkanDescriptorSetCache cache(VK_NULL_HANDLE, &resourceManager, ageCounter);
    {
        DescriptorSetLayout dslDesc;
        dslDesc.descriptors.reserve(2);
        dslDesc.descriptors.push_back({
            .type = DescriptorType::SAMPLER_2D_FLOAT,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 0,
            .flags = DescriptorFlags::NONE,
            .count = 0,
        });
        dslDesc.descriptors.push_back({
            .type = DescriptorType::SAMPLER_EXTERNAL,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 1,
            .flags = DescriptorFlags::NONE,
            .count = 0,
        });
        auto layout = fvkmemory::resource_ptr<VulkanDescriptorSetLayout>::construct(
                &resourceManager, std::move(dslDesc),
                makeFakeVkHandle<VkDescriptorSetLayout>(0x2001));

        auto const dsHandle = Handle<HwDescriptorSet>(
                resourceManager.allocHandle<VulkanDescriptorSet>().getId());
        auto set = cache.createSet(dsHandle, layout);
        set->boundLayout = makeFakeVkHandle<VkDescriptorSetLayout>(0x2002);

        VkImage const sharedImage = makeFakeVkHandle<VkImage>(0x3001);
        VkImage const otherImage = makeFakeVkHandle<VkImage>(0x3002);
        auto depthTex = fvkmemory::resource_ptr<VulkanTexture>::construct(&resourceManager,
                context, VkDevice(VK_NULL_HANDLE), VmaAllocator(VK_NULL_HANDLE), &resourceManager,
                nullptr, sharedImage, VkDeviceMemory(VK_NULL_HANDLE), VK_FORMAT_D32_SFLOAT_S8_UINT,
                VkSamplerYcbcrConversion(VK_NULL_HANDLE), VkDeviceMemory(VK_NULL_HANDLE),
                VkBuffer(VK_NULL_HANDLE), Platform::ExternalImageHandle(), uint8_t(3) /* levels */,
                uint8_t(1) /* samples */, 32u, 32u, 4u /* depth/layers */,
                TextureUsage::DEPTH_ATTACHMENT | TextureUsage::STENCIL_ATTACHMENT |
                        TextureUsage::SAMPLEABLE,
                stagePool);

        // Bind a 2-level texture view starting at mip 1 sharing `sharedImage` with `depthTex`.
        auto viewTex = fvkmemory::resource_ptr<VulkanTexture>::construct(&resourceManager,
                VkDevice(VK_NULL_HANDLE), VkPhysicalDevice(VK_NULL_HANDLE), context,
                VmaAllocator(VK_NULL_HANDLE), nullptr, depthTex, uint8_t(1) /* baseLevel */,
                uint8_t(2) /* levelCount */);
        cache.updateSampler(set, /* binding */ 0, viewTex, makeFakeVkHandle<VkSampler>(0x4001));

        // Clone repeatedly with binding 1 (external sampler) masked out so binding 0 is copied on
        // every clone, forcing multiple tsl::robin_map rehashes.
        fvkutils::SamplerBitmask extMask;
        extMask.set(1 + fvkutils::getFragmentStageShift<fvkutils::SamplerBitmask>());
        for (int i = 0; i < 32; ++i) {
            cache.cloneSet(set, extMask);
        }

        cache.bind(0, set, {});
#ifndef NDEBUG
        VkImageSubresourceRange const overlapping = {
            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 2, 1, 0, 1
        };
        VkImageSubresourceRange const disjointMip = {
            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1
        };
        VkImageSubresourceRange const disjointLayer = {
            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 1, 2, 4, 1
        };
        EXPECT_TRUE(cache.isImageRangeBoundInActiveSet(1, 0, sharedImage, overlapping));
        EXPECT_FALSE(cache.isImageRangeBoundInActiveSet(1, 0, sharedImage, disjointMip));
        EXPECT_FALSE(cache.isImageRangeBoundInActiveSet(1, 0, sharedImage, disjointLayer));
        EXPECT_FALSE(cache.isImageRangeBoundInActiveSet(1, 0, otherImage, overlapping));
#else
        (void) otherImage;
#endif
        cache.terminate();
    }

    resourceManager.drain();
    resourceManager.terminate();
}

// Verifies the fallback path when STORE_OP_NONE extensions are absent: read-only depth passes fall
// back to STORE_OP_STORE and must emit same-layout DEPTH_STENCIL_READ_ONLY_OPTIMAL barriers both
// before and after each read-only pass so STORE_OP_STORE writes are synchronized for subsequent
// depth loads/stores and shader reads.
TEST(VulkanFboCacheKeyTest, FallbackReadOnlyDepthEmitsBeginAndEndBarriers) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific STORE_OP_NONE fallback barrier test");

    constexpr uint32_t kDim = 32;
    StoreOpNoneProbePlatform platform(/* hideStoreOpNone */ true);
    Platform::DriverConfig const config{};
    Driver* driver = platform.createDriver(nullptr, config);
    ASSERT_NE(driver, nullptr);
    ASSERT_FALSE(driver->isWorkaroundNeeded(Workaround::ALLOW_READ_ONLY_ANCILLARY_FEEDBACK_LOOP));

    {
        CommandBufferQueue cbq(1024 * 1024, 2 * 1024 * 1024, /* paused */ false);
        CommandStream api(*driver, cbq.getCircularBuffer());
        auto executeAll = [&]() {
            cbq.flush();
            auto buffers = cbq.waitForCommands();
            for (auto& item : buffers) {
                if (item.begin) {
                    api.execute(item.begin);
                    cbq.releaseBuffer(item);
                }
            }
        };

        auto swapChain = api.createSwapChainHeadless(kDim, kDim, 0);
        api.makeCurrent(swapChain, swapChain);

        auto colorTex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
                kDim, kDim, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE);
        auto depthTex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::DEPTH32F, 1,
                kDim, kDim, 1, TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE);

        auto rt = api.createRenderTarget(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                kDim, kDim, 1, 1, {{ colorTex }}, { depthTex }, {});

        api.finish();
        executeAll();

        ScopedRenderPassRecorder recorder;

        RenderPassParams writePass = {};
        writePass.flags.clear = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
        writePass.flags.discardStart = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
        writePass.flags.discardEnd = TargetBufferFlags::NONE;
        writePass.clearDepth = 1.0;
        writePass.viewport = { 0, 0, kDim, kDim };

        RenderPassParams roPass = {};
        roPass.flags.clear = TargetBufferFlags::COLOR0;
        roPass.flags.discardStart = TargetBufferFlags::COLOR0;
        roPass.flags.discardEnd = TargetBufferFlags::NONE;
        roPass.viewport = { 0, 0, kDim, kDim };
        roPass.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;

        api.beginFrame(0, 0, 0);
        // Pass 1 (epoch 0 -> 1): writable depth, ends with ATTACHMENT -> READ_ONLY transition.
        api.beginRenderPass(rt, writePass);
        api.endRenderPass();
        // Pass 2 (epoch 1 -> 2): read-only fallback with STORE_OP_STORE; needs begin + end barrier.
        api.beginRenderPass(rt, roPass);
        api.endRenderPass();
        // Pass 3 (epoch 2 -> 3): second read-only fallback pass; needs begin + end barrier.
        api.beginRenderPass(rt, roPass);
        api.endRenderPass();
        api.flush();
        api.commit(swapChain);
        api.endFrame(0);
        api.finish();
        executeAll();

        // Fallback must never emit VK_ATTACHMENT_STORE_OP_NONE.
        bool sawReadOnlyLayoutStoreOp = false;
        for (auto const& rp : recorder.depthRenderPasses()) {
            EXPECT_NE(rp.storeOp, VK_ATTACHMENT_STORE_OP_NONE);
            if (rp.subpassLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                sawReadOnlyLayoutStoreOp = true;
                EXPECT_EQ(rp.storeOp, VK_ATTACHMENT_STORE_OP_STORE);
            }
        }
        EXPECT_TRUE(sawReadOnlyLayoutStoreOp);

        // Expected same-layout READ_ONLY -> READ_ONLY barriers in fallback mode:
        // - epoch 1: pass 1 end (ATTACHMENT -> READ_ONLY) + pass 2 begin (READ_ONLY -> READ_ONLY)
        // - epoch 2: pass 2 end (READ_ONLY -> READ_ONLY) + pass 3 begin (READ_ONLY -> READ_ONLY)
        // - epoch 3: pass 3 end (READ_ONLY -> READ_ONLY)
        constexpr VkAccessFlags kExpectedDstAccess =
                VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        uint32_t epoch1AttachToRo = 0;
        uint32_t epoch1SameRo = 0;
        uint32_t epoch2SameRo = 0;
        uint32_t epoch3SameRo = 0;
        for (auto const& b : recorder.depthBarriers()) {
            if (b.endRenderPassEpoch == 1u) {
                if (b.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                        b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                    epoch1AttachToRo++;
                } else if (b.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL &&
                        b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                    epoch1SameRo++;
                    EXPECT_EQ(b.srcAccessMask, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                    EXPECT_EQ(b.dstAccessMask, kExpectedDstAccess);
                }
            } else if (b.endRenderPassEpoch == 2u &&
                    b.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL &&
                    b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                epoch2SameRo++;
                EXPECT_EQ(b.srcAccessMask, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                EXPECT_EQ(b.dstAccessMask, kExpectedDstAccess);
            } else if (b.endRenderPassEpoch == 3u &&
                    b.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL &&
                    b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                epoch3SameRo++;
                EXPECT_EQ(b.srcAccessMask, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                EXPECT_EQ(b.dstAccessMask, kExpectedDstAccess);
            }
        }
        EXPECT_EQ(epoch1AttachToRo, 1u);
        EXPECT_EQ(epoch1SameRo, 1u);
        EXPECT_EQ(epoch2SameRo, 2u);
        EXPECT_EQ(epoch3SameRo, 1u);

        api.destroyRenderTarget(rt);
        api.destroyTexture(depthTex);
        api.destroyTexture(colorTex);
        api.destroySwapChain(swapChain);
        api.finish();
        executeAll();
        cbq.requestExit();
    }

    driver->terminate();
    delete driver;
}

class VulkanFboCacheTest : public BackendTest {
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

    Handle<HwTexture> createDepthTexture() {
        return addCleanup(getDriverApi().createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::DEPTH32F, 1, kSize, kSize, 1,
                TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE));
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

    PipelineState makePipeline(Shader const& shader, TrianglePrimitive const& triangle) const {
        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        shader.addProgramToPipelineState(ps);
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();
        return ps;
    }

    void drawTriangle(PipelineState const& ps, TrianglePrimitive const& triangle) {
        DriverApi& api = getDriverApi();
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
};

// Executes a CLEAR pass followed by a LOAD + draw pass on the same color render target and
// verifies both the preserved clear color and drawn geometry. Exercises framebuffer reuse across
// distinct but Vulkan-compatible render passes with differing load/store ops.
TEST_F(VulkanFboCacheTest, CompatibleRenderPassesReuseFramebuffer) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makePipeline(shader, triangle);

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
        api.endRenderPass();

        api.beginRenderPass(rt, loadPass);
        drawTriangle(ps, triangle);
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 0, 0, 255, 0, 0);
    expectPixel(pixels, kSize / 2, kSize / 2, 0, 255, 0);
}

// Creates a cached framebuffer under a CLEAR pass, runs enough LOAD-only frames to evict the
// CLEAR VkRenderPass from the cache, then renders again with LOAD and a recreated CLEAR pass.
// Verifies cached VkFramebuffers remain valid after their creation VkRenderPass is destroyed.
TEST_F(VulkanFboCacheTest, RenderPassEvictionDoesNotBreakCachedFramebuffer) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));

    auto clearPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 0.0, 0.0, 1.0, 1.0 });
    auto const loadPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE);

    // Frame 0: creates the CLEAR pass and caches the framebuffer with it.
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, clearPass);
        api.endRenderPass();
        api.commit(swapChain);
    }

    // Age out the CLEAR pass while keeping the framebuffer hot via LOAD passes.
    for (uint32_t i = 0; i < FVK_MAX_COMMAND_BUFFERS + 4; ++i) {
        RenderFrame frame(api);
        api.beginRenderPass(rt, loadPass);
        api.endRenderPass();
        api.commit(swapChain);
    }

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, loadPass);
        api.endRenderPass();

        clearPass.clearColor = { 0.0, 1.0, 0.0, 1.0 };
        api.beginRenderPass(rt, clearPass);
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 0, 0, 0, 255, 0);
}

// Renders near geometry (z=0.25) to a color+depth target, samples the depth attachment in a
// second target (forcing a depth-sampler layout round-trip), then reloads color+depth and draws
// far geometry (z=0.75). Verifies depth preservation and FBO reuse on a color+depth target.
TEST_F(VulkanFboCacheTest, DepthLayoutTransitionReusesFramebuffer) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader greenNearShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    Shader blueFarShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenFarVertexShader,
            .fragmentShader = kBlueFragmentShader,
            .uniforms = {},
    });
    SamplerInterfaceBlock::SamplerInfo const depthSamplerInfo{
            "backend_test", "test_tex", 0,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader sampleDepthShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kSampleDepthFragmentShader,
            .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, depthSamplerInfo }},
    });

    auto colorTex = createColorTexture();
    auto depthTex = createDepthTexture();
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            kSize, kSize, 1, 1, {{ colorTex }}, { depthTex }, {}));

    auto scratchColor = createColorTexture();
    auto scratchRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ scratchColor }}, {}, {}));

    PipelineState nearPs = makePipeline(greenNearShader, triangle);
    nearPs.rasterState.depthWrite = true;
    nearPs.rasterState.depthFunc = RasterState::DepthFunc::L;

    PipelineState farPs = makePipeline(blueFarShader, triangle);
    farPs.rasterState.depthWrite = false;
    farPs.rasterState.depthFunc = RasterState::DepthFunc::L;

    PipelineState const samplePs = makePipeline(sampleDepthShader, triangle);
    DescriptorSetHandle const ds = sampleDepthShader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, depthTex, SamplerParams{
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST,
    });

    auto const clearColorDepth = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
            { 1.0, 0.0, 0.0, 1.0 });
    auto const scratchClear = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE);
    auto const loadColorDepth = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::DEPTH);

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);

        // Pass 1: write green triangle at z=0.25 into color+depth RT.
        api.beginRenderPass(rt, clearColorDepth);
        drawTriangle(nearPs, triangle);
        api.endRenderPass();

        // Pass 2: sample depthTex in another RT to transition depth to DEPTH_SAMPLER layout.
        api.beginRenderPass(scratchRt, scratchClear);
        api.bindDescriptorSet(ds, 0, {});
        drawTriangle(samplePs, triangle);
        api.endRenderPass();

        // Pass 3: load color+depth after the depth-sampler round-trip and draw a fullscreen blue
        // triangle at z=0.75. Center must stay green; corner becomes blue.
        api.beginRenderPass(rt, loadColorDepth);
        drawTriangle(farPs, triangle);
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 0, 0, 0, 0, 255);
    expectPixel(pixels, kSize / 2, kSize / 2, 0, 255, 0);
}

// Runs a CLEAR pass followed by a LOAD + draw pass on a 4x MSAA auto-resolve render target and
// reads back the resolved texture. Verifies compatible-pass FBO reuse with MSAA and resolve
// attachments (samples > 1, needsResolveMask != 0).
TEST_F(VulkanFboCacheTest, MsaaAutoresolveAcrossCompatiblePasses) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makePipeline(shader, triangle);

    auto resolveTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, /* samples */ 4, 1, {{ resolveTex }}, {}, {}));

    auto const clearPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });
    auto const loadPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE);

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, clearPass);
        api.endRenderPass();

        api.beginRenderPass(rt, loadPass);
        drawTriangle(ps, triangle);
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 0, 0, 255, 0, 0);
    expectPixel(pixels, kSize / 2, kSize / 2, 0, 255, 0);
}

// Clears COLOR0 and COLOR1 to red, then runs a second pass that LOADs COLOR0 while CLEARing
// COLOR1 to blue and drawing distinct colors to both. Verifies per-attachment load/store ops
// remain accurate when an MRT render target reuses its framebuffer across compatible passes.
TEST_F(VulkanFboCacheTest, MrtMixedLoadStoreFlags) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kMrtFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makePipeline(shader, triangle);

    auto tex0 = createColorTexture();
    auto tex1 = createColorTexture();
    auto mrt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1,
            kSize, kSize, 1, 1, {{ tex0 }, { tex1 }}, {}, {}));
    auto rt0 = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ tex0 }}, {}, {}));
    auto rt1 = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ tex1 }}, {}, {}));

    auto const clearBoth = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1, TargetBufferFlags::NONE,
            { 1.0, 0.0, 0.0, 1.0 });
    auto const load0Clear1 = makePass(TargetBufferFlags::COLOR1, TargetBufferFlags::COLOR1,
            TargetBufferFlags::NONE, { 0.0, 0.0, 1.0, 1.0 });

    std::vector<uint8_t> pixels0;
    std::vector<uint8_t> pixels1;
    bool readDone0 = false;
    bool readDone1 = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(mrt, clearBoth);
        api.endRenderPass();

        api.beginRenderPass(mrt, load0Clear1);
        drawTriangle(ps, triangle);
        api.endRenderPass();

        queueReadback(rt0, pixels0, readDone0);
        queueReadback(rt1, pixels1, readDone1);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone0);
    ASSERT_TRUE(readDone1);
    expectPixel(pixels0, 0, 0, 255, 0, 0);
    expectPixel(pixels0, kSize / 2, kSize / 2, 0, 255, 0);
    expectPixel(pixels1, 0, 0, 0, 0, 255);
    expectPixel(pixels1, kSize / 2, kSize / 2, 255, 255, 0);
}

// Writes depth in pass 1, then runs two read-only depth passes that simultaneously depth-test and
// sample the same DEPTH32F texture via sampler2D. Verifies exact pixel readback, STORE_OP_NONE +
// DEPTH_STENCIL_READ_ONLY_OPTIMAL in VkRenderPass, and zero depth barriers on the read-only passes.
TEST_F(VulkanFboCacheTest, ReadOnlyDepthFeedbackLoop) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!getDriver().isWorkaroundNeeded(Workaround::ALLOW_READ_ONLY_ANCILLARY_FEEDBACK_LOOP)) {
        GTEST_SKIP() << "VK_ATTACHMENT_STORE_OP_NONE not supported by Vulkan device";
    }

    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader nearShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    SamplerInterfaceBlock::SamplerInfo const depthSamplerInfo{
            "backend_test", "test_tex", 0,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader sampleDepthShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenMidVertexShader,
            .fragmentShader = kSampleDepthAtFragCoordFragmentShader,
            .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, depthSamplerInfo }},
    });

    auto color1 = createColorTexture();
    auto color2 = createColorTexture();
    auto color3 = createColorTexture();
    auto depthTex = createDepthTexture();

    auto rt1 = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            kSize, kSize, 1, 1, {{ color1 }}, { depthTex }, {}));
    auto rt2 = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            kSize, kSize, 1, 1, {{ color2 }}, { depthTex }, {}));
    auto rt3 = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            kSize, kSize, 1, 1, {{ color3 }}, { depthTex }, {}));

    PipelineState writeDepthPs = makePipeline(nearShader, triangle);
    writeDepthPs.rasterState.depthWrite = true;
    writeDepthPs.rasterState.depthFunc = RasterState::DepthFunc::L;

    PipelineState sampleGreaterPs = makePipeline(sampleDepthShader, triangle);
    sampleGreaterPs.rasterState.depthWrite = false;
    sampleGreaterPs.rasterState.depthFunc = RasterState::DepthFunc::G;

    PipelineState sampleLessPs = makePipeline(sampleDepthShader, triangle);
    sampleLessPs.rasterState.depthWrite = false;
    sampleLessPs.rasterState.depthFunc = RasterState::DepthFunc::L;

    DescriptorSetHandle const ds = sampleDepthShader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, depthTex, SamplerParams{
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST,
    });

    auto pass1 = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
            { 0.0, 0.0, 0.0, 1.0 });

    // Set discardEnd=DEPTH as well to verify READONLY_DEPTH takes precedence (STORE_OP_NONE).
    auto pass2 = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::DEPTH, { 0.0, 0.0, 1.0, 1.0 });
    pass2.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;

    auto pass3 = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 0.0, 1.0, 0.0, 1.0 });
    pass3.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;

    flushAndWait();

    ScopedRenderPassRecorder recorder;

    std::vector<uint8_t> pixels2;
    std::vector<uint8_t> pixels3;
    bool readDone2 = false;
    bool readDone3 = false;
    {
        RenderFrame frame(api);

        // Pass 1 (epoch 0 -> 1): writes depth=0.25 at center, depth=1.0 at corners.
        api.beginRenderPass(rt1, pass1);
        drawTriangle(writeDepthPs, triangle);
        api.endRenderPass();

        // Pass 2 (epoch 1 -> 2): z=0.5 with depthFunc=G passes ONLY at center (0.5 > 0.25) and
        // samples depth=0.25 from depthTex simultaneously.
        api.beginRenderPass(rt2, pass2);
        api.bindDescriptorSet(ds, 0, {});
        drawTriangle(sampleGreaterPs, triangle);
        api.endRenderPass();

        // Pass 3 (epoch 2 -> 3): z=0.5 with depthFunc=L passes ONLY at corners (0.5 < 1.0) and
        // samples depth=1.0, proving depth remained preserved across pass 2.
        api.beginRenderPass(rt3, pass3);
        api.bindDescriptorSet(ds, 0, {});
        drawTriangle(sampleLessPs, triangle);
        api.endRenderPass();

        queueReadback(rt2, pixels2, readDone2);
        queueReadback(rt3, pixels3, readDone3);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone2);
    ASSERT_TRUE(readDone3);

    // Pass 2: corner stays clear blue; center samples depth 0.25 (~64) into R.
    expectPixel(pixels2, 0, 0, 0, 0, 255);
    {
        size_t const centerOff = (size_t(kSize / 2) * kSize + (kSize / 2)) * 4;
        uint8_t const expectedDepth = static_cast<uint8_t>(std::lround(0.25 * 255.0));
        EXPECT_NEAR(pixels2[centerOff + 0], expectedDepth, 2);
        EXPECT_EQ(pixels2[centerOff + 1], 0);
        EXPECT_EQ(pixels2[centerOff + 2], 0);
    }

    // Pass 3: center stays clear green; corner samples depth 1.0 (255) into R.
    expectPixel(pixels3, kSize / 2, kSize / 2, 0, 255, 0);
    expectPixel(pixels3, 0, 0, 255, 0, 0);

    // Verify VkRenderPass creation for the read-only passes used STORE_OP_NONE and
    // DEPTH_STENCIL_READ_ONLY_OPTIMAL.
    bool sawReadOnlyRenderPass = false;
    for (auto const& rp : recorder.depthRenderPasses()) {
        if (rp.subpassLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
            sawReadOnlyRenderPass = true;
            EXPECT_EQ(rp.initialLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
            EXPECT_EQ(rp.finalLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
            EXPECT_EQ(rp.loadOp, VK_ATTACHMENT_LOAD_OP_LOAD);
            EXPECT_EQ(rp.storeOp, VK_ATTACHMENT_STORE_OP_NONE);
        }
    }
    EXPECT_TRUE(sawReadOnlyRenderPass);

    // Verify ZERO depth barriers occurred for pass 2 or pass 3 (pass 1 end at epoch 1 leaves
    // depthTex in DEPTH_STENCIL_READ_ONLY_OPTIMAL, so epochs 2 and 3 must have zero depth barriers,
    // and epoch 1 must have only pass 1's single end-of-pass transition).
    uint32_t epoch1Barriers = 0;
    uint32_t epoch2Or3Barriers = 0;
    for (auto const& b : recorder.depthBarriers()) {
        if (b.endRenderPassEpoch == 1u) {
            epoch1Barriers++;
            EXPECT_EQ(b.oldLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
            EXPECT_EQ(b.newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        } else if (b.endRenderPassEpoch >= 2u) {
            epoch2Or3Barriers++;
        }
    }
    EXPECT_EQ(epoch1Barriers, 1u);
    EXPECT_EQ(epoch2Or3Barriers, 0u);
}

// Attaches a combined depth-stencil texture with READONLY_DEPTH only, tests depth while
// incrementing stencil, and verifies both depth and updated stencil in a subsequent pass.
TEST_F(VulkanFboCacheTest, PartialReadOnlyDepthWritableStencil) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!getDriver().isWorkaroundNeeded(Workaround::ALLOW_READ_ONLY_ANCILLARY_FEEDBACK_LOOP)) {
        GTEST_SKIP() << "VK_ATTACHMENT_STORE_OP_NONE not supported by Vulkan device";
    }
    TextureFormat dsFormat = TextureFormat::DEPTH32F_STENCIL8;
    if (!getDriver().isRenderTargetFormatSupported(dsFormat)) {
        dsFormat = TextureFormat::DEPTH24_STENCIL8;
        if (!getDriver().isRenderTargetFormatSupported(dsFormat)) {
            GTEST_SKIP() << "No combined depth-stencil render target format supported";
        }
    }

    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader centerNearShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    Shader midGreenShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenMidVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    Shader frontBlueShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenFrontVertexShader,
            .fragmentShader = kBlueFragmentShader,
            .uniforms = {},
    });

    auto colorTex = createColorTexture();
    auto dsTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, dsFormat, 1, kSize, kSize,
            1, TextureUsage::DEPTH_ATTACHMENT | TextureUsage::STENCIL_ATTACHMENT));
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL,
            kSize, kSize, 1, 1, {{ colorTex }}, { dsTex }, { dsTex }));

    // Pass 1: clear depth=1.0, stencil=1; write center depth=0.25.
    PipelineState pass1Ps = makePipeline(centerNearShader, triangle);
    pass1Ps.rasterState.depthWrite = true;
    pass1Ps.rasterState.depthFunc = RasterState::DepthFunc::L;

    // Pass 2 (READONLY_DEPTH): z=0.5 with depthFunc=L passes at corners (incrementing stencil
    // 1 -> 2) and fails at center (leaving stencil = 1).
    PipelineState pass2Ps = makePipeline(midGreenShader, triangle);
    pass2Ps.rasterState.colorWrite = false;
    pass2Ps.rasterState.depthWrite = false;
    pass2Ps.rasterState.depthFunc = RasterState::DepthFunc::L;
    pass2Ps.stencilState.stencilWrite = true;
    pass2Ps.stencilState.front.stencilFunc = SamplerCompareFunc::A;
    pass2Ps.stencilState.front.stencilOpDepthStencilPass = StencilOperation::INCR;
    pass2Ps.stencilState.back = pass2Ps.stencilState.front;

    // Pass 3a: green at z=0.5 where depth < 1.0 AND stencil == 2 (corners only).
    PipelineState pass3CornerPs = makePipeline(midGreenShader, triangle);
    pass3CornerPs.rasterState.depthWrite = false;
    pass3CornerPs.rasterState.depthFunc = RasterState::DepthFunc::L;
    pass3CornerPs.stencilState.stencilWrite = false;
    pass3CornerPs.stencilState.front.stencilFunc = SamplerCompareFunc::E;
    pass3CornerPs.stencilState.front.ref = 2;
    pass3CornerPs.stencilState.back = pass3CornerPs.stencilState.front;

    // Pass 3b: blue at z=0.1 where depth < 0.25 AND stencil == 1 (center only).
    PipelineState pass3CenterPs = makePipeline(frontBlueShader, triangle);
    pass3CenterPs.rasterState.depthWrite = false;
    pass3CenterPs.rasterState.depthFunc = RasterState::DepthFunc::L;
    pass3CenterPs.stencilState.stencilWrite = false;
    pass3CenterPs.stencilState.front.stencilFunc = SamplerCompareFunc::E;
    pass3CenterPs.stencilState.front.ref = 1;
    pass3CenterPs.stencilState.back = pass3CenterPs.stencilState.front;

    auto pass1 = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL,
            TargetBufferFlags::NONE);
    pass1.clearStencil = 1;

    auto pass2 = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE);
    pass2.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;

    auto pass3 = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });

    flushAndWait();
    ScopedRenderPassRecorder recorder;

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);

        api.beginRenderPass(rt, pass1);
        drawTriangle(pass1Ps, triangle);
        api.endRenderPass();

        api.beginRenderPass(rt, pass2);
        drawTriangle(pass2Ps, triangle);
        api.endRenderPass();

        api.beginRenderPass(rt, pass3);
        drawTriangle(pass3CornerPs, triangle);
        drawTriangle(pass3CenterPs, triangle);
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 0, 0, 0, 255, 0);
    expectPixel(pixels, kSize / 2, kSize / 2, 0, 0, 255);

    bool sawPartialRoDepthPass = false;
    for (auto const& rp : recorder.depthRenderPasses()) {
        if (rp.subpassLayout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL) {
            sawPartialRoDepthPass = true;
            EXPECT_EQ(rp.initialLayout, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);
            EXPECT_EQ(rp.finalLayout, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);
            EXPECT_EQ(rp.storeOp, VK_ATTACHMENT_STORE_OP_NONE);
            EXPECT_EQ(rp.stencilStoreOp, VK_ATTACHMENT_STORE_OP_STORE);
        }
    }
    EXPECT_TRUE(sawPartialRoDepthPass);
}

// Attaches a combined depth-stencil texture with READONLY_STENCIL only, tests stencil while
// writing depth, and verifies both updated depth and preserved stencil in a subsequent pass.
TEST_F(VulkanFboCacheTest, PartialWritableDepthReadOnlyStencil) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!getDriver().isWorkaroundNeeded(Workaround::ALLOW_READ_ONLY_ANCILLARY_FEEDBACK_LOOP)) {
        GTEST_SKIP() << "VK_ATTACHMENT_STORE_OP_NONE not supported by Vulkan device";
    }
    TextureFormat dsFormat = TextureFormat::DEPTH32F_STENCIL8;
    if (!getDriver().isRenderTargetFormatSupported(dsFormat)) {
        dsFormat = TextureFormat::DEPTH24_STENCIL8;
        if (!getDriver().isRenderTargetFormatSupported(dsFormat)) {
            GTEST_SKIP() << "No combined depth-stencil render target format supported";
        }
    }

    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader centerShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    Shader nearShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenNearVertexShader,
            .fragmentShader = kBlueFragmentShader,
            .uniforms = {},
    });
    Shader midGreenShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenMidVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });

    auto colorTex = createColorTexture();
    auto dsTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, dsFormat, 1, kSize, kSize,
            1, TextureUsage::DEPTH_ATTACHMENT | TextureUsage::STENCIL_ATTACHMENT));
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL,
            kSize, kSize, 1, 1, {{ colorTex }}, { dsTex }, { dsTex }));

    // Pass 1: clear depth=1.0, stencil=0; write stencil=1 at center only (depth untouched).
    PipelineState pass1Ps = makePipeline(centerShader, triangle);
    pass1Ps.rasterState.colorWrite = false;
    pass1Ps.rasterState.depthWrite = false;
    pass1Ps.rasterState.depthFunc = RasterState::DepthFunc::A;
    pass1Ps.stencilState.stencilWrite = true;
    pass1Ps.stencilState.front.stencilFunc = SamplerCompareFunc::A;
    pass1Ps.stencilState.front.ref = 1;
    pass1Ps.stencilState.front.stencilOpDepthStencilPass = StencilOperation::REPLACE;
    pass1Ps.stencilState.back = pass1Ps.stencilState.front;

    // Pass 2 (READONLY_STENCIL): fullscreen z=0.25 writes depth ONLY where stencil == 1 (center).
    PipelineState pass2Ps = makePipeline(nearShader, triangle);
    pass2Ps.rasterState.colorWrite = false;
    pass2Ps.rasterState.depthWrite = true;
    pass2Ps.rasterState.depthFunc = RasterState::DepthFunc::L;
    pass2Ps.stencilState.stencilWrite = false;
    pass2Ps.stencilState.front.stencilFunc = SamplerCompareFunc::E;
    pass2Ps.stencilState.front.ref = 1;
    pass2Ps.stencilState.back = pass2Ps.stencilState.front;

    // Pass 3: clear red; draw green at z=0.5 with depthFunc=G and stencil==1 -> center only.
    PipelineState pass3Ps = makePipeline(midGreenShader, triangle);
    pass3Ps.rasterState.depthWrite = false;
    pass3Ps.rasterState.depthFunc = RasterState::DepthFunc::G;
    pass3Ps.stencilState.stencilWrite = false;
    pass3Ps.stencilState.front.stencilFunc = SamplerCompareFunc::E;
    pass3Ps.stencilState.front.ref = 1;
    pass3Ps.stencilState.back = pass3Ps.stencilState.front;

    auto pass1 = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL,
            TargetBufferFlags::NONE);
    auto pass2 = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE);
    pass2.readOnlyDepthStencil = RenderPassParams::READONLY_STENCIL;
    auto pass3 = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });

    flushAndWait();
    ScopedRenderPassRecorder recorder;

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);

        api.beginRenderPass(rt, pass1);
        drawTriangle(pass1Ps, triangle);
        api.endRenderPass();

        api.beginRenderPass(rt, pass2);
        drawTriangle(pass2Ps, triangle);
        api.endRenderPass();

        api.beginRenderPass(rt, pass3);
        drawTriangle(pass3Ps, triangle);
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 0, 0, 255, 0, 0);
    expectPixel(pixels, kSize / 2, kSize / 2, 0, 255, 0);

    bool sawPartialRoStencilPass = false;
    for (auto const& rp : recorder.depthRenderPasses()) {
        if (rp.subpassLayout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL) {
            sawPartialRoStencilPass = true;
            EXPECT_EQ(rp.initialLayout, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL);
            EXPECT_EQ(rp.finalLayout, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL);
            EXPECT_EQ(rp.storeOp, VK_ATTACHMENT_STORE_OP_STORE);
            EXPECT_EQ(rp.stencilStoreOp, VK_ATTACHMENT_STORE_OP_NONE);
        }
    }
    EXPECT_TRUE(sawPartialRoStencilPass);
}

// Verifies two consecutive READONLY_DEPTH passes on a non-sampleable combined depth-stencil
// texture emit a same-layout DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL begin barrier before the
// second pass to synchronize writable stencil updates (and zero end-of-pass transitions).
TEST_F(VulkanFboCacheTest, BackToBackNonSampleablePartialReadOnlyDepthEmitsBeginBarrier) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    TextureFormat dsFormat = TextureFormat::DEPTH32F_STENCIL8;
    if (!getDriver().isRenderTargetFormatSupported(dsFormat)) {
        dsFormat = TextureFormat::DEPTH24_STENCIL8;
        if (!getDriver().isRenderTargetFormatSupported(dsFormat)) {
            GTEST_SKIP() << "No combined depth-stencil render target format supported";
        }
    }

    auto swapChain = createHeadless();
    auto colorTex = createColorTexture();
    // Non-sampleable combined depth-stencil texture stays in its subpass layout at pass end.
    auto dsTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, dsFormat, 1, kSize, kSize,
            1, TextureUsage::DEPTH_ATTACHMENT | TextureUsage::STENCIL_ATTACHMENT));
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL,
            kSize, kSize, 1, 1, {{ colorTex }}, { dsTex }, { dsTex }));

    auto roDepthPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE);
    roDepthPass.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;

    flushAndWait();
    ScopedRenderPassRecorder recorder;

    {
        RenderFrame frame(api);

        // Pass 1 (epoch 0 -> 1): transitions into DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL and
        // stays there at pass end (non-sampleable).
        api.beginRenderPass(rt, roDepthPass);
        api.endRenderPass();

        // Pass 2 (epoch 1 -> 2): already in DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL; must emit
        // a same-layout attachment barrier before pass 2 to synchronize writable stencil.
        api.beginRenderPass(rt, roDepthPass);
        api.endRenderPass();

        api.commit(swapChain);
    }
    flushAndWait();

    constexpr VkPipelineStageFlags kDepthAttachStages =
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    uint32_t epoch1SamePartialBarriers = 0;
    uint32_t epoch2Barriers = 0;
    for (auto const& b : recorder.depthBarriers()) {
        if (b.endRenderPassEpoch == 1u) {
            EXPECT_EQ(b.oldLayout, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);
            EXPECT_EQ(b.newLayout, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);
            EXPECT_EQ(b.srcStageMask, kDepthAttachStages);
            EXPECT_EQ(b.dstStageMask, kDepthAttachStages);
            EXPECT_EQ(b.srcAccessMask, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            EXPECT_EQ(b.dstAccessMask,
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            epoch1SamePartialBarriers++;
        } else if (b.endRenderPassEpoch >= 2u) {
            epoch2Barriers++;
        }
    }
    EXPECT_EQ(epoch1SamePartialBarriers, 1u);
    EXPECT_EQ(epoch2Barriers, 0u);
}

} // namespace test

#endif // FILAMENT_DRIVER_SUPPORTS_VULKAN
