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

#include "vulkan/VulkanConstants.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanFboCache.h"
#include "vulkan/VulkanTexture.h"

#include <private/filament/SamplerInterfaceBlock.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>

#include <bluevk/BlueVK.h>

#include <utils/Panic.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

struct DepthStencilResolveTestPeer {
    static void configure(VulkanContext& ctx, bool depthSupported, bool stencilSupported,
            bool independentResolveNone) noexcept {
        ctx.mDepthStencilResolveSupported = depthSupported;
        ctx.mStencilResolveSupported = stencilSupported;
        ctx.mDepthStencilResolveProperties.supportedDepthResolveModes =
                depthSupported ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : 0;
        ctx.mDepthStencilResolveProperties.supportedStencilResolveModes =
                stencilSupported ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : 0;
        ctx.mDepthStencilResolveProperties.independentResolveNone =
                independentResolveNone ? VK_TRUE : VK_FALSE;
    }

    static VulkanTexture* getSidecar(Driver& driver, Handle<HwTexture> th) noexcept {
        auto& vkDriver = static_cast<VulkanDriver&>(driver);
        auto tex = fvkmemory::resource_ptr<VulkanTexture>::cast(&vkDriver.mResourceManager, th);
        auto sidecar = tex->getSidecar();
        return sidecar ? sidecar.get() : nullptr;
    }

    static VkPhysicalDeviceLimits const& getLimits(Driver const& driver) noexcept {
        return static_cast<VulkanDriver const&>(driver).mContext.getPhysicalDeviceLimits();
    }

    static VkImage getVkImage(Driver& driver, Handle<HwTexture> th) noexcept {
        auto& vkDriver = static_cast<VulkanDriver&>(driver);
        auto tex = fvkmemory::resource_ptr<VulkanTexture>::cast(&vkDriver.mResourceManager, th);
        return tex->getVkImage();
    }

    static bool isLlvmpipe(Driver const& driver) noexcept {
        auto const& props =
                static_cast<VulkanDriver const&>(driver).mContext.getPhysicalDeviceProperties();
        return props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && props.vendorID == 0x10005u;
    }

    static bool supportsIndependentResolveNone(Driver const& driver) noexcept {
        return static_cast<VulkanDriver const&>(driver)
                .mContext.isDepthStencilResolveIndependentNoneSupported();
    }
};

namespace {

struct RenderPass2HookState {
    PFN_vkCreateRenderPass2KHR realFn = nullptr;
    std::atomic<uint32_t> callCount{ 0 };
    VkResolveModeFlagBits lastDepthResolveMode = VK_RESOLVE_MODE_NONE;
    VkResolveModeFlagBits lastStencilResolveMode = VK_RESOLVE_MODE_NONE;
    VkAttachmentLoadOp lastMsaaDepthLoadOp = VK_ATTACHMENT_LOAD_OP_MAX_ENUM;
    VkAttachmentLoadOp lastMsaaStencilLoadOp = VK_ATTACHMENT_LOAD_OP_MAX_ENUM;
    VkAttachmentStoreOp lastMsaaDepthStoreOp = VK_ATTACHMENT_STORE_OP_MAX_ENUM;
    VkAttachmentStoreOp lastMsaaStencilStoreOp = VK_ATTACHMENT_STORE_OP_MAX_ENUM;
    VkSampleCountFlagBits lastMsaaDepthSamples = VK_SAMPLE_COUNT_1_BIT;
    VkAttachmentStoreOp lastResolveDepthStoreOp = VK_ATTACHMENT_STORE_OP_MAX_ENUM;
    VkAttachmentStoreOp lastResolveStencilStoreOp = VK_ATTACHMENT_STORE_OP_MAX_ENUM;
    VkSampleCountFlagBits lastResolveSamples = VK_SAMPLE_COUNT_1_BIT;
    uint32_t lastViewMask = 0;
    uint32_t lastCorrelatedViewMaskCount = 0;
    bool hadMultiviewPNext = false;
    bool hadDepthStencilResolve = false;
};

RenderPass2HookState* gRenderPass2HookState = nullptr;

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateRenderPass2KHR(VkDevice device,
        VkRenderPassCreateInfo2 const* pCreateInfo, VkAllocationCallbacks const* pAllocator,
        VkRenderPass* pRenderPass) {
    RenderPass2HookState* state = gRenderPass2HookState;
    state->callCount.fetch_add(1, std::memory_order_relaxed);
    state->hadMultiviewPNext = false;
    state->hadDepthStencilResolve = false;
    state->lastViewMask = 0;
    state->lastCorrelatedViewMaskCount = pCreateInfo->correlatedViewMaskCount;

    for (auto const* next = static_cast<VkBaseInStructure const*>(pCreateInfo->pNext);
            next != nullptr; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO) {
            state->hadMultiviewPNext = true;
        }
    }

    if (pCreateInfo->subpassCount > 0) {
        VkSubpassDescription2 const& lastSubpass =
                pCreateInfo->pSubpasses[pCreateInfo->subpassCount - 1];
        state->lastViewMask = lastSubpass.viewMask;
        if (lastSubpass.pDepthStencilAttachment != nullptr &&
                lastSubpass.pDepthStencilAttachment->attachment < pCreateInfo->attachmentCount) {
            auto const& msaaAtt =
                    pCreateInfo->pAttachments[lastSubpass.pDepthStencilAttachment->attachment];
            state->lastMsaaDepthLoadOp = msaaAtt.loadOp;
            state->lastMsaaStencilLoadOp = msaaAtt.stencilLoadOp;
            state->lastMsaaDepthStoreOp = msaaAtt.storeOp;
            state->lastMsaaStencilStoreOp = msaaAtt.stencilStoreOp;
            state->lastMsaaDepthSamples = msaaAtt.samples;
        }
        for (auto const* next = static_cast<VkBaseInStructure const*>(lastSubpass.pNext);
                next != nullptr; next = next->pNext) {
            if (next->sType == VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE) {
                auto const* dsResolve =
                        reinterpret_cast<VkSubpassDescriptionDepthStencilResolve const*>(next);
                state->hadDepthStencilResolve = true;
                state->lastDepthResolveMode = dsResolve->depthResolveMode;
                state->lastStencilResolveMode = dsResolve->stencilResolveMode;
                if (dsResolve->pDepthStencilResolveAttachment != nullptr &&
                        dsResolve->pDepthStencilResolveAttachment->attachment <
                                pCreateInfo->attachmentCount) {
                    auto const& resolveAtt = pCreateInfo->pAttachments[
                            dsResolve->pDepthStencilResolveAttachment->attachment];
                    state->lastResolveDepthStoreOp = resolveAtt.storeOp;
                    state->lastResolveStencilStoreOp = resolveAtt.stencilStoreOp;
                    state->lastResolveSamples = resolveAtt.samples;
                }
            }
        }
    }

    return state->realFn(device, pCreateInfo, pAllocator, pRenderPass);
}

class ScopedCreateRenderPass2Hook {
public:
    ScopedCreateRenderPass2Hook() {
        mState.realFn = bluevk::vkCreateRenderPass2KHR;
        gRenderPass2HookState = &mState;
        if (mState.realFn != nullptr) {
            bluevk::vkCreateRenderPass2KHR = hookedCreateRenderPass2KHR;
        }
    }

    ~ScopedCreateRenderPass2Hook() {
        bluevk::vkCreateRenderPass2KHR = mState.realFn;
        gRenderPass2HookState = nullptr;
    }

    RenderPass2HookState& state() noexcept { return mState; }

    void resetCount() noexcept {
        mState.callCount.store(0, std::memory_order_relaxed);
    }

private:
    RenderPass2HookState mState;
};

struct RecordedImageBarrier {
    uint32_t passIndex;
    VkPipelineStageFlags srcStageMask;
    VkPipelineStageFlags dstStageMask;
    VkAccessFlags srcAccessMask;
    VkAccessFlags dstAccessMask;
    VkImageLayout oldLayout;
    VkImageLayout newLayout;
    VkImageSubresourceRange subresourceRange;
};

struct BarrierHookState {
    PFN_vkCmdPipelineBarrier realBarrier = nullptr;
    PFN_vkCmdBeginRenderPass realBeginRp = nullptr;
    std::mutex lock;
    uint32_t passCount = 0;
    std::vector<RecordedImageBarrier> barriers;
};

BarrierHookState* gBarrierHookState = nullptr;

VKAPI_ATTR void VKAPI_CALL hookedCmdBeginRenderPass(VkCommandBuffer commandBuffer,
        VkRenderPassBeginInfo const* pRenderPassBegin, VkSubpassContents contents) {
    BarrierHookState* state = gBarrierHookState;
    {
        std::lock_guard<std::mutex> guard(state->lock);
        state->passCount++;
    }
    state->realBeginRp(commandBuffer, pRenderPassBegin, contents);
}

VKAPI_ATTR void VKAPI_CALL hookedCmdPipelineBarrier(VkCommandBuffer commandBuffer,
        VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
        VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount,
        VkMemoryBarrier const* pMemoryBarriers, uint32_t bufferMemoryBarrierCount,
        VkBufferMemoryBarrier const* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount,
        VkImageMemoryBarrier const* pImageMemoryBarriers) {
    BarrierHookState* state = gBarrierHookState;
    if (imageMemoryBarrierCount > 0 && pImageMemoryBarriers != nullptr) {
        std::lock_guard<std::mutex> guard(state->lock);
        for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
            auto const& b = pImageMemoryBarriers[i];
            state->barriers.push_back({
                .passIndex = state->passCount,
                .srcStageMask = srcStageMask,
                .dstStageMask = dstStageMask,
                .srcAccessMask = b.srcAccessMask,
                .dstAccessMask = b.dstAccessMask,
                .oldLayout = b.oldLayout,
                .newLayout = b.newLayout,
                .subresourceRange = b.subresourceRange,
            });
        }
    }
    state->realBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
            memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount, pBufferMemoryBarriers,
            imageMemoryBarrierCount, pImageMemoryBarriers);
}

class ScopedBarrierHook {
public:
    ScopedBarrierHook() {
        mState.realBarrier = bluevk::vkCmdPipelineBarrier;
        mState.realBeginRp = bluevk::vkCmdBeginRenderPass;
        gBarrierHookState = &mState;
        bluevk::vkCmdPipelineBarrier = hookedCmdPipelineBarrier;
        bluevk::vkCmdBeginRenderPass = hookedCmdBeginRenderPass;
    }

    ~ScopedBarrierHook() {
        bluevk::vkCmdPipelineBarrier = mState.realBarrier;
        bluevk::vkCmdBeginRenderPass = mState.realBeginRp;
        gBarrierHookState = nullptr;
    }

    std::vector<RecordedImageBarrier> takeBarriers() {
        std::lock_guard<std::mutex> guard(mState.lock);
        mState.passCount = 0;
        std::vector<RecordedImageBarrier> out = std::move(mState.barriers);
        mState.barriers.clear();
        return out;
    }

private:
    BarrierHookState mState;
};

struct CopyImageToBufferHookState {
    PFN_vkCmdCopyImageToBuffer realFn = nullptr;
    std::mutex lock;
    std::vector<VkImage> copiedImages;
};

CopyImageToBufferHookState* gCopyImageToBufferHookState = nullptr;

VKAPI_ATTR void VKAPI_CALL hookedCmdCopyImageToBuffer(VkCommandBuffer commandBuffer,
        VkImage srcImage, VkImageLayout srcImageLayout, VkBuffer dstBuffer, uint32_t regionCount,
        VkBufferImageCopy const* pRegions) {
    CopyImageToBufferHookState* state = gCopyImageToBufferHookState;
    {
        std::lock_guard<std::mutex> guard(state->lock);
        state->copiedImages.push_back(srcImage);
    }
    state->realFn(commandBuffer, srcImage, srcImageLayout, dstBuffer, regionCount, pRegions);
}

class ScopedCopyImageToBufferHook {
public:
    ScopedCopyImageToBufferHook() {
        mState.realFn = bluevk::vkCmdCopyImageToBuffer;
        gCopyImageToBufferHookState = &mState;
        bluevk::vkCmdCopyImageToBuffer = hookedCmdCopyImageToBuffer;
    }

    ~ScopedCopyImageToBufferHook() {
        bluevk::vkCmdCopyImageToBuffer = mState.realFn;
        gCopyImageToBufferHookState = nullptr;
    }

    std::vector<VkImage> copiedImages() {
        std::lock_guard<std::mutex> guard(mState.lock);
        return mState.copiedImages;
    }

private:
    CopyImageToBufferHookState mState;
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

// Covers the entire viewport at depth 0.5.
std::string const kFullscreenVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.5, 1.0);
}
)");

// Fullscreen multiview shader: writes depth 0.25 to view 0 and depth 0.75 to view 1.
std::string const kMultiviewDepthVertexShader(R"(#version 450 core
#extension GL_EXT_multiview : enable
layout(location = 0) in vec4 mesh_position;
void main() {
    float z = (gl_ViewIndex == 0) ? 0.25 : 0.75;
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), z, 1.0);
}
)");

std::string const kSampleDepthAtFragCoordFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D test_tex;
void main() {
    float d = texelFetch(test_tex, ivec2(gl_FragCoord.xy), 0).r;
    fragColor = vec4(d, d, d, 1.0);
}
)");

// Encodes layer 0 depth in R and layer 1 depth in G.
std::string const kSampleDepthArrayFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2DArray test_tex;
void main() {
    ivec2 coord = ivec2(gl_FragCoord.xy);
    float d0 = texelFetch(test_tex, ivec3(coord, 0), 0).r;
    float d1 = texelFetch(test_tex, ivec3(coord, 1), 0).r;
    fragColor = vec4(d0, d1, 0.0, 1.0);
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
    k2.depthStencilUsesLazilyAllocatedMemory = 1;

    VulkanFboCache::RenderPassEq rpEq;
    EXPECT_FALSE(rpEq(k1, k2));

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
    {
        auto k = ref;
        k.base.needsDepthStencilResolve = VulkanFboCache::DEPTH_RESOLVE_BIT;
        expectDifferent(k);

        auto kBoth = k;
        kBoth.base.needsDepthStencilResolve =
                VulkanFboCache::DEPTH_RESOLVE_BIT | VulkanFboCache::STENCIL_RESOLVE_BIT;
        EXPECT_FALSE(rpEq(k, kBoth));
        EXPECT_NE(VulkanFboCache::hashCompatibleRenderPass(k.base),
                VulkanFboCache::hashCompatibleRenderPass(kBoth.base));
    }
}

TEST(VulkanFboCacheKeyTest, FboKeyDistinguishesDepthStencilResolve) {
    VulkanFboCache::FboKey fb1 = {};
    fb1.compatibleRenderPassHash = 0x123456789abcdef0ull;
    fb1.attachments.width = 64;
    fb1.attachments.height = 64;
    fb1.attachments.layers = 1;
    fb1.attachments.depthStencil = reinterpret_cast<VkImageView>(0x1001);

    VulkanFboCache::FboKey fb2 = fb1;
    fb2.attachments.depthStencilResolve = reinterpret_cast<VkImageView>(0x1002);

    VulkanFboCache::FboKeyEqualFn fbEq;
    VulkanFboCache::FboKeyHashFn fbHash;
    EXPECT_FALSE(fbEq(fb1, fb2));
    EXPECT_NE(fbHash(fb1), fbHash(fb2));
}

TEST(VulkanFboCacheKeyTest, DepthStencilResolveModeSelection) {
    // Full depth + stencil support with independentResolveNone = true.
    {
        VulkanContext ctx;
        DepthStencilResolveTestPeer::configure(ctx, true, true, true);

        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT, true, false),
                std::make_pair(VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, VK_RESOLVE_MODE_NONE));
        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT, false, false),
                std::make_pair(VK_RESOLVE_MODE_NONE, VK_RESOLVE_MODE_NONE));
        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_S8_UINT, false, true),
                std::make_pair(VK_RESOLVE_MODE_NONE, VK_RESOLVE_MODE_SAMPLE_ZERO_BIT));
        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT_S8_UINT, true, true),
                std::make_pair(VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, VK_RESOLVE_MODE_SAMPLE_ZERO_BIT));
        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT_S8_UINT, true, false),
                std::make_pair(VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, VK_RESOLVE_MODE_NONE));
        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT_S8_UINT, false, true),
                std::make_pair(VK_RESOLVE_MODE_NONE, VK_RESOLVE_MODE_SAMPLE_ZERO_BIT));
        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT_S8_UINT, false, false),
                std::make_pair(VK_RESOLVE_MODE_NONE, VK_RESOLVE_MODE_NONE));
    }

    // independentResolveNone = false: combined depth-stencil modes must match.
    {
        VulkanContext ctx;
        DepthStencilResolveTestPeer::configure(ctx, true, true, false);

        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT, true, false),
                std::make_pair(VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, VK_RESOLVE_MODE_NONE));
        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT_S8_UINT, true, false),
                std::make_pair(VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, VK_RESOLVE_MODE_SAMPLE_ZERO_BIT));
        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT_S8_UINT, false, true),
                std::make_pair(VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, VK_RESOLVE_MODE_SAMPLE_ZERO_BIT));
    }

    // Depth resolve supported, stencil resolve unsupported, independentResolveNone = true.
    {
        VulkanContext ctx;
        DepthStencilResolveTestPeer::configure(ctx, true, false, true);

        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT, true, false),
                std::make_pair(VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, VK_RESOLVE_MODE_NONE));
        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_S8_UINT, false, true),
                std::make_pair(VK_RESOLVE_MODE_NONE, VK_RESOLVE_MODE_NONE));
        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT_S8_UINT, true, true),
                std::make_pair(VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, VK_RESOLVE_MODE_NONE));
        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT_S8_UINT, false, true),
                std::make_pair(VK_RESOLVE_MODE_NONE, VK_RESOLVE_MODE_NONE));
    }

    // Depth resolve supported, stencil resolve unsupported, independentResolveNone = false:
    // combined depth-stencil cannot resolve without violating VUID, depth-only still works.
    {
        VulkanContext ctx;
        DepthStencilResolveTestPeer::configure(ctx, true, false, false);

        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT, true, false),
                std::make_pair(VK_RESOLVE_MODE_SAMPLE_ZERO_BIT, VK_RESOLVE_MODE_NONE));
        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT_S8_UINT, true, false),
                std::make_pair(VK_RESOLVE_MODE_NONE, VK_RESOLVE_MODE_NONE));
        EXPECT_EQ(ctx.getDepthStencilResolveModes(VK_FORMAT_D32_SFLOAT_S8_UINT, true, true),
                std::make_pair(VK_RESOLVE_MODE_NONE, VK_RESOLVE_MODE_NONE));
    }
}

class VulkanFboCacheTest : public BackendTest {
protected:
    VulkanFboCacheTest() = default;
    explicit VulkanFboCacheTest(Platform::DriverConfig const& config) : BackendTest(config) {}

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

// Renders geometry at depth 0.25 into a 4x MSAA render target with a 1x sampleable DEPTH32F
// attachment, verifies vkCreateRenderPass2KHR was invoked with SAMPLE_ZERO depth resolve and
// DONT_CARE store on the MSAA sidecar, then samples the resolved 1x depth texture in pass 2.
TEST_F(VulkanFboCacheTest, MsaaDepthAutoResolve) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!api.isAutoDepthResolveSupported()) {
        GTEST_SKIP() << "Device does not support VK_KHR_depth_stencil_resolve";
    }

    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader depthWriteShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    SamplerInterfaceBlock::SamplerInfo const depthSamplerInfo{
            "backend_test", "test_tex", 0,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader sampleDepthShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kSampleDepthAtFragCoordFragmentShader,
            .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, depthSamplerInfo }},
    });

    auto colorTex = createColorTexture();
    auto depthTex = createDepthTexture();
    auto msaaRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, /* samples */ 4, 1,
            {{ colorTex }}, { depthTex }, {}));

    auto visualizeColor = createColorTexture();
    auto visualizeRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ visualizeColor }}, {}, {}));

    PipelineState writePs = makePipeline(depthWriteShader, triangle);
    writePs.rasterState.depthWrite = true;
    writePs.rasterState.depthFunc = RasterState::DepthFunc::A;

    PipelineState const samplePs = makePipeline(sampleDepthShader, triangle);
    DescriptorSetHandle const ds = sampleDepthShader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, depthTex, SamplerParams{
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST,
    });

    auto const msaaPass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE);
    auto const visPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE);

    std::vector<uint8_t> pixels;
    bool readDone = false;
    ScopedCreateRenderPass2Hook hook;
    {
        RenderFrame frame(api);

        api.beginRenderPass(msaaRt, msaaPass);
        drawTriangle(writePs, triangle);
        api.endRenderPass();

        api.beginRenderPass(visualizeRt, visPass);
        api.bindDescriptorSet(ds, 0, {});
        drawTriangle(samplePs, triangle);
        api.endRenderPass();

        queueReadback(visualizeRt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    EXPECT_GE(hook.state().callCount.load(std::memory_order_relaxed), 1u);
    EXPECT_TRUE(hook.state().hadDepthStencilResolve);
    EXPECT_EQ(hook.state().lastDepthResolveMode, VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
    EXPECT_EQ(hook.state().lastStencilResolveMode, VK_RESOLVE_MODE_NONE);
    EXPECT_EQ(hook.state().lastMsaaDepthStoreOp, VK_ATTACHMENT_STORE_OP_DONT_CARE);
    EXPECT_EQ(hook.state().lastResolveDepthStoreOp, VK_ATTACHMENT_STORE_OP_STORE);
    EXPECT_EQ(hook.state().lastResolveSamples, VK_SAMPLE_COUNT_1_BIT);

    ASSERT_TRUE(readDone);
    size_t const cornerOffset = 0;
    size_t const centerOffset = ((kSize / 2) * kSize + (kSize / 2)) * 4;
    EXPECT_NEAR(pixels[cornerOffset], 255, 2);
    EXPECT_NEAR(pixels[centerOffset], 64, 2);
}

// Exercises combined DEPTH32F_STENCIL8 auto-resolve with both discardEnd=NONE (verifying resolved
// depth via sampling and resolved stencil via a subsequent stencil-tested pass) and
// discardEnd=STENCIL (exercising independentResolveNone and stencilStoreOp=DONT_CARE).
TEST_F(VulkanFboCacheTest, MsaaDepthStencilAutoResolve) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!api.isAutoDepthResolveSupported()) {
        GTEST_SKIP() << "Device does not support VK_KHR_depth_stencil_resolve";
    }

    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader centerShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    Shader fullscreenGreenShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    SamplerInterfaceBlock::SamplerInfo const depthSamplerInfo{
            "backend_test", "test_tex", 0,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader sampleDepthShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kSampleDepthAtFragCoordFragmentShader,
            .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, depthSamplerInfo }},
    });

    auto colorTex = createColorTexture();
    auto dsTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::DEPTH32F_STENCIL8, 1, kSize, kSize, 1,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::STENCIL_ATTACHMENT |
                    TextureUsage::SAMPLEABLE));
    auto msaaRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL, kSize, kSize,
            /* samples */ 4, 1, {{ colorTex }}, { dsTex }, { dsTex }));

    auto stencilVerifyColor = createColorTexture();
    auto stencilVerifyRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL, kSize, kSize, 1, 1,
            {{ stencilVerifyColor }}, { dsTex }, { dsTex }));

    auto visColor = createColorTexture();
    auto visRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ visColor }}, {}, {}));

    PipelineState writePs = makePipeline(centerShader, triangle);
    writePs.rasterState.depthWrite = true;
    writePs.rasterState.depthFunc = RasterState::DepthFunc::A;
    writePs.stencilState.stencilWrite = true;
    writePs.stencilState.front.stencilFunc = StencilState::StencilFunction::A;
    writePs.stencilState.front.stencilOpDepthStencilPass = StencilOperation::INCR;
    writePs.stencilState.back = writePs.stencilState.front;

    PipelineState stencilTestPs = makePipeline(fullscreenGreenShader, triangle);
    stencilTestPs.rasterState.depthWrite = false;
    stencilTestPs.rasterState.depthFunc = RasterState::DepthFunc::A;
    stencilTestPs.stencilState.stencilWrite = false;
    stencilTestPs.stencilState.front.stencilFunc = StencilState::StencilFunction::E;
    stencilTestPs.stencilState.front.ref = 1u;
    stencilTestPs.stencilState.back = stencilTestPs.stencilState.front;

    PipelineState const samplePs = makePipeline(sampleDepthShader, triangle);
    DescriptorSetHandle const ds = sampleDepthShader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, dsTex, SamplerParams{
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST,
    });

    // Sub-test 1: discardEnd = NONE resolves both depth and stencil.
    std::vector<uint8_t> depthPixels;
    std::vector<uint8_t> stencilPixels;
    bool depthReadDone = false;
    bool stencilReadDone = false;
    ScopedCreateRenderPass2Hook hook;
    {
        auto msaaPass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL,
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL,
                TargetBufferFlags::NONE);
        msaaPass.clearStencil = 0u;

        auto const visPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
                TargetBufferFlags::NONE);
        auto const stencilPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
                TargetBufferFlags::DEPTH_AND_STENCIL, { 0.0, 0.0, 1.0, 1.0 });

        RenderFrame frame(api);
        api.beginRenderPass(msaaRt, msaaPass);
        drawTriangle(writePs, triangle);
        api.endRenderPass();

        api.beginRenderPass(visRt, visPass);
        api.bindDescriptorSet(ds, 0, {});
        drawTriangle(samplePs, triangle);
        api.endRenderPass();

        api.beginRenderPass(stencilVerifyRt, stencilPass);
        drawTriangle(stencilTestPs, triangle);
        api.endRenderPass();

        queueReadback(visRt, depthPixels, depthReadDone);
        queueReadback(stencilVerifyRt, stencilPixels, stencilReadDone);
        api.commit(swapChain);
    }
    flushAndWait();

    EXPECT_GE(hook.state().callCount.load(std::memory_order_relaxed), 1u);
    EXPECT_TRUE(hook.state().hadDepthStencilResolve);
    EXPECT_EQ(hook.state().lastDepthResolveMode, VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
    EXPECT_EQ(hook.state().lastMsaaDepthStoreOp, VK_ATTACHMENT_STORE_OP_DONT_CARE);
    EXPECT_EQ(hook.state().lastMsaaStencilStoreOp, VK_ATTACHMENT_STORE_OP_DONT_CARE);
    EXPECT_EQ(hook.state().lastResolveDepthStoreOp, VK_ATTACHMENT_STORE_OP_STORE);
    bool const resolvedStencil =
            hook.state().lastStencilResolveMode == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;

    ASSERT_TRUE(depthReadDone);
    ASSERT_TRUE(stencilReadDone);
    size_t const cornerOffset = 0;
    size_t const centerOffset = ((kSize / 2) * kSize + (kSize / 2)) * 4;
    EXPECT_NEAR(depthPixels[cornerOffset], 255, 2);
    EXPECT_NEAR(depthPixels[centerOffset], 64, 2);
    if (resolvedStencil) {
        EXPECT_EQ(hook.state().lastResolveStencilStoreOp, VK_ATTACHMENT_STORE_OP_STORE);
        expectPixel(stencilPixels, 0, 0, 0, 0, 255);
        expectPixel(stencilPixels, kSize / 2, kSize / 2, 0, 255, 0);
    }

    // Sub-test 2: discardEnd = STENCIL preserves depth while discarding stencil store.
    hook.resetCount();
    depthPixels.clear();
    depthReadDone = false;
    {
        auto msaaPassDiscardStencil = makePass(
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL,
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL,
                TargetBufferFlags::STENCIL);
        msaaPassDiscardStencil.clearStencil = 0u;

        auto const visPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
                TargetBufferFlags::NONE);

        RenderFrame frame(api);
        api.beginRenderPass(msaaRt, msaaPassDiscardStencil);
        drawTriangle(writePs, triangle);
        api.endRenderPass();

        api.beginRenderPass(visRt, visPass);
        api.bindDescriptorSet(ds, 0, {});
        drawTriangle(samplePs, triangle);
        api.endRenderPass();

        queueReadback(visRt, depthPixels, depthReadDone);
        api.commit(swapChain);
    }
    flushAndWait();

    EXPECT_GE(hook.state().callCount.load(std::memory_order_relaxed), 1u);
    EXPECT_TRUE(hook.state().hadDepthStencilResolve);
    EXPECT_EQ(hook.state().lastDepthResolveMode, VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
    EXPECT_EQ(hook.state().lastResolveDepthStoreOp, VK_ATTACHMENT_STORE_OP_STORE);
    EXPECT_EQ(hook.state().lastResolveStencilStoreOp, VK_ATTACHMENT_STORE_OP_DONT_CARE);

    ASSERT_TRUE(depthReadDone);
    EXPECT_NEAR(depthPixels[cornerOffset], 255, 2);
    EXPECT_NEAR(depthPixels[centerOffset], 64, 2);
}

// Verifies that when discardEnd discards depth/stencil on an MSAA render target with a 1x depth
// texture, the backend skips depth resolve (does not invoke vkCreateRenderPass2KHR), while a
// subsequent pass on the same render target with discardEnd=NONE engages depth resolve cleanly.
TEST_F(VulkanFboCacheTest, MsaaDiscardedDepthSkipsResolve) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!api.isAutoDepthResolveSupported()) {
        GTEST_SKIP() << "Device does not support VK_KHR_depth_stencil_resolve";
    }

    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    PipelineState ps = makePipeline(shader, triangle);
    ps.rasterState.depthWrite = true;
    ps.rasterState.depthFunc = RasterState::DepthFunc::A;

    auto colorTex = createColorTexture();
    auto depthTex = createDepthTexture();
    auto msaaRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, /* samples */ 4, 1,
            {{ colorTex }}, { depthTex }, {}));

    ScopedCreateRenderPass2Hook hook;
    {
        auto const discardDepthPass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                TargetBufferFlags::DEPTH_AND_STENCIL);
        RenderFrame frame(api);
        api.beginRenderPass(msaaRt, discardDepthPass);
        drawTriangle(ps, triangle);
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    EXPECT_EQ(hook.state().callCount.load(std::memory_order_relaxed), 0u);

    // Reusing the same RT with discardEnd=NONE must engage depth resolve without FBO mismatch.
    {
        auto const keepDepthPass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE);
        RenderFrame frame(api);
        api.beginRenderPass(msaaRt, keepDepthPass);
        drawTriangle(ps, triangle);
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    EXPECT_EQ(hook.state().callCount.load(std::memory_order_relaxed), 1u);
    EXPECT_TRUE(hook.state().hadDepthStencilResolve);
}

// Verifies inter-pass depth barriers and resolve pipeline-stage scopes:
//  (a) consecutive discarded MSAA depth sidecar passes emit a same-layout depth barrier including
//      COLOR_ATTACHMENT_OUTPUT / COLOR_ATTACHMENT_READ in the source scope;
//  (b) consecutive discarded non-sampleable 1x user depth passes emit a same-layout depth barrier;
//  (c) resolved sampleable 1x depth transitions to DEPTH_SAMPLER with COLOR_ATTACHMENT_OUTPUT /
//      COLOR_ATTACHMENT_WRITE in the source scope;
//  (d) non-cleared MSAA sidecar passes still use LOAD_OP_DONT_CARE.
TEST_F(VulkanFboCacheTest, InterPassDepthBarriersAndResolveScope) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!api.isAutoDepthResolveSupported()) {
        GTEST_SKIP() << "Device does not support VK_KHR_depth_stencil_resolve";
    }

    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    PipelineState ps = makePipeline(shader, triangle);
    ps.rasterState.depthWrite = true;
    ps.rasterState.depthFunc = RasterState::DepthFunc::A;

    // (a) Consecutive discarded MSAA depth sidecar passes on one 1x depth texture.
    {
        auto colorTex = createColorTexture();
        auto depthTex = createDepthTexture();
        auto msaaRt = addCleanup(api.createRenderTarget(
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, /* samples */ 4,
                1, {{ colorTex }}, { depthTex }, {}));

        auto const discardPass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                TargetBufferFlags::DEPTH_AND_STENCIL);

        ScopedBarrierHook barrierHook;
        {
            RenderFrame frame(api);
            api.beginRenderPass(msaaRt, discardPass);
            drawTriangle(ps, triangle);
            api.endRenderPass();

            api.beginRenderPass(msaaRt, discardPass);
            drawTriangle(ps, triangle);
            api.endRenderPass();

            api.commit(swapChain);
        }
        flushAndWait();

        auto const barriers = barrierHook.takeBarriers();
        bool foundInterPassSidecarBarrier = false;
        for (auto const& b : barriers) {
            if (b.passIndex == 1 &&
                    (b.subresourceRange.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) &&
                    b.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                    b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                    (b.srcStageMask & VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) &&
                    (b.srcStageMask & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) &&
                    (b.srcAccessMask & VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) &&
                    (b.srcAccessMask & VK_ACCESS_COLOR_ATTACHMENT_READ_BIT) &&
                    (b.dstStageMask & VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT) &&
                    (b.dstAccessMask & VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)) {
                foundInterPassSidecarBarrier = true;
            }
        }
        EXPECT_TRUE(foundInterPassSidecarBarrier);
    }

    // (b) Consecutive discarded non-sampleable 1x attachment-only user depth passes.
    {
        auto colorTex = createColorTexture();
        auto depthOnlyTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::DEPTH32F, 1, kSize, kSize, 1, TextureUsage::DEPTH_ATTACHMENT));
        auto rt = addCleanup(api.createRenderTarget(
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, 1, 1,
                {{ colorTex }}, { depthOnlyTex }, {}));

        auto const discardPass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                TargetBufferFlags::DEPTH_AND_STENCIL);

        ScopedBarrierHook barrierHook;
        {
            RenderFrame frame(api);
            api.beginRenderPass(rt, discardPass);
            drawTriangle(ps, triangle);
            api.endRenderPass();

            api.beginRenderPass(rt, discardPass);
            drawTriangle(ps, triangle);
            api.endRenderPass();

            api.commit(swapChain);
        }
        flushAndWait();

        auto const barriers = barrierHook.takeBarriers();
        bool foundInterPassUserDepthBarrier = false;
        for (auto const& b : barriers) {
            if (b.passIndex == 1 &&
                    (b.subresourceRange.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) &&
                    b.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                    b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                    (b.srcStageMask & VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) &&
                    (b.srcAccessMask & VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) &&
                    (b.dstStageMask & VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT) &&
                    (b.dstAccessMask & VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)) {
                foundInterPassUserDepthBarrier = true;
            }
        }
        EXPECT_TRUE(foundInterPassUserDepthBarrier);
    }

    // (c) & (d) Resolved sampleable 1x depth transition includes COLOR_ATTACHMENT_OUTPUT write
    // scope, and a non-cleared MSAA sidecar pass forces LOAD_OP_DONT_CARE.
    {
        auto colorTex = createColorTexture();
        auto depthTex = createDepthTexture();
        auto msaaRt = addCleanup(api.createRenderTarget(
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, /* samples */ 4,
                1, {{ colorTex }}, { depthTex }, {}));

        auto const noClearPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
                TargetBufferFlags::NONE);

        ScopedCreateRenderPass2Hook rp2Hook;
        ScopedBarrierHook barrierHook;
        {
            RenderFrame frame(api);
            api.beginRenderPass(msaaRt, noClearPass);
            drawTriangle(ps, triangle);
            api.endRenderPass();
            api.commit(swapChain);
        }
        flushAndWait();

        EXPECT_GE(rp2Hook.state().callCount.load(std::memory_order_relaxed), 1u);
        EXPECT_EQ(rp2Hook.state().lastMsaaDepthLoadOp, VK_ATTACHMENT_LOAD_OP_DONT_CARE);

        auto const barriers = barrierHook.takeBarriers();
        bool foundResolveToSamplerBarrier = false;
        for (auto const& b : barriers) {
            if (b.passIndex == 1 &&
                    (b.subresourceRange.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) &&
                    b.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                    b.newLayout == fvkutils::getVkLayout(VulkanLayout::DEPTH_SAMPLER) &&
                    (b.srcStageMask & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) &&
                    (b.srcAccessMask & VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT) &&
                    (b.dstStageMask & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) &&
                    (b.dstAccessMask & VK_ACCESS_SHADER_READ_BIT)) {
                foundResolveToSamplerBarrier = true;
            }
        }
        EXPECT_TRUE(foundResolveToSamplerBarrier);
    }
}

// Verifies that switching RT sample counts (e.g. 4x -> 2x or 8x -> 4x) while reusing the same 1x
// depth and color textures recreates the MSAA sidecar at the new sample count rather than reusing
// a mismatched sidecar. On drivers exposing only one MSAA sample count (such as llvmpipe 4x),
// also verifies initMsaaTexture() recreates a sidecar whose sample count differs from requested.
TEST_F(VulkanFboCacheTest, MsaaSidecarSampleCountChange) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!api.isAutoDepthResolveSupported()) {
        GTEST_SKIP() << "Device does not support VK_KHR_depth_stencil_resolve";
    }

    auto const& limits = DepthStencilResolveTestPeer::getLimits(getDriver());
    VkSampleCountFlags const mask =
            limits.framebufferColorSampleCounts & limits.framebufferDepthSampleCounts;
    uint8_t sHigh = 0;
    uint8_t sLow = 0;
    for (uint8_t s : { uint8_t(8), uint8_t(4), uint8_t(2) }) {
        if ((mask & s) != 0) {
            if (sHigh == 0) {
                sHigh = s;
            } else if (sLow == 0) {
                sLow = s;
            }
        }
    }
    if (sHigh == 0) {
        GTEST_SKIP() << "Device does not support MSAA framebuffer attachments";
    }

    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader nearShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    Shader farShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenFarVertexShader,
            .fragmentShader = kBlueFragmentShader,
            .uniforms = {},
    });
    SamplerInterfaceBlock::SamplerInfo const depthSamplerInfo{
            "backend_test", "test_tex", 0,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader sampleDepthShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kSampleDepthAtFragCoordFragmentShader,
            .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, depthSamplerInfo }},
    });

    auto colorTex = createColorTexture();
    auto depthTex = createDepthTexture();
    auto rtHigh = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, sHigh, 1,
            {{ colorTex }}, { depthTex }, {}));
    auto visColor = createColorTexture();
    auto visRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ visColor }}, {}, {}));

    PipelineState nearPs = makePipeline(nearShader, triangle);
    nearPs.rasterState.depthWrite = true;
    nearPs.rasterState.depthFunc = RasterState::DepthFunc::A;

    PipelineState farPs = makePipeline(farShader, triangle);
    farPs.rasterState.depthWrite = true;
    farPs.rasterState.depthFunc = RasterState::DepthFunc::A;

    PipelineState const samplePs = makePipeline(sampleDepthShader, triangle);
    DescriptorSetHandle const ds = sampleDepthShader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, depthTex, SamplerParams{
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST,
    });

    auto const msaaPass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE);
    auto const visPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE);

    std::vector<uint8_t> pixelsHigh;
    bool readDoneHigh = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rtHigh, msaaPass);
        drawTriangle(nearPs, triangle);
        api.endRenderPass();

        api.beginRenderPass(visRt, visPass);
        api.bindDescriptorSet(ds, 0, {});
        drawTriangle(samplePs, triangle);
        api.endRenderPass();

        queueReadback(visRt, pixelsHigh, readDoneHigh);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDoneHigh);
    size_t const centerOffset = ((kSize / 2) * kSize + (kSize / 2)) * 4;
    EXPECT_NEAR(pixelsHigh[centerOffset], 64, 2);

    VulkanTexture* const initialSidecar =
            DepthStencilResolveTestPeer::getSidecar(getDriver(), depthTex);
    ASSERT_NE(initialSidecar, nullptr);
    EXPECT_EQ(initialSidecar->samples, sHigh);

    uint8_t const secondSamples = sLow != 0 ? sLow : sHigh;
    if (sLow == 0) {
        // Device exposes only one MSAA sample count (e.g. llvmpipe 4x): simulate a cached sidecar
        // created at a different sample count to verify initMsaaTexture() recreates it.
        initialSidecar->samples = uint8_t(sHigh * 2);
    }

    auto rtSecond = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, secondSamples, 1,
            {{ colorTex }}, { depthTex }, {}));

    std::vector<uint8_t> pixelsSecond;
    bool readDoneSecond = false;
    ScopedCreateRenderPass2Hook rp2Hook;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rtSecond, msaaPass);
        drawTriangle(farPs, triangle);
        api.endRenderPass();

        api.beginRenderPass(visRt, visPass);
        api.bindDescriptorSet(ds, 0, {});
        drawTriangle(samplePs, triangle);
        api.endRenderPass();

        queueReadback(visRt, pixelsSecond, readDoneSecond);
        api.commit(swapChain);
    }
    flushAndWait();

    VulkanTexture* const recreatedSidecar =
            DepthStencilResolveTestPeer::getSidecar(getDriver(), depthTex);
    ASSERT_NE(recreatedSidecar, nullptr);
    EXPECT_NE(recreatedSidecar, initialSidecar);
    EXPECT_EQ(recreatedSidecar->samples, secondSamples);
    if (sLow != 0) {
        EXPECT_GE(rp2Hook.state().callCount.load(std::memory_order_relaxed), 1u);
        EXPECT_EQ(rp2Hook.state().lastMsaaDepthSamples,
                static_cast<VkSampleCountFlagBits>(sLow));
    }
    ASSERT_TRUE(readDoneSecond);
    EXPECT_NEAR(pixelsSecond[centerOffset], 191, 2);
}

// Verifies readPixels(DEPTH_COMPONENT) on a 4x MSAA render target with a 1x BLIT_SRC depth
// texture reads back the resolved 1x depth attachment rather than the multisampled sidecar.
TEST_F(VulkanFboCacheTest, MsaaDepthReadPixels) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!api.isAutoDepthResolveSupported()) {
        GTEST_SKIP() << "Device does not support VK_KHR_depth_stencil_resolve";
    }

    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader depthWriteShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    PipelineState writePs = makePipeline(depthWriteShader, triangle);
    writePs.rasterState.depthWrite = true;
    writePs.rasterState.depthFunc = RasterState::DepthFunc::A;

    auto colorTex = createColorTexture();
    auto depthTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::DEPTH32F, 1, kSize, kSize, 1,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::BLIT_SRC));
    auto msaaRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, /* samples */ 4, 1,
            {{ colorTex }}, { depthTex }, {}));

    auto const msaaPass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE);

    std::vector<float> depthValues(kSize * kSize, -1.0f);
    bool readDone = false;
    ScopedCopyImageToBufferHook copyHook;
    {
        RenderFrame frame(api);
        api.beginRenderPass(msaaRt, msaaPass);
        drawTriangle(writePs, triangle);
        api.endRenderPass();

        PixelBufferDescriptor descriptor(depthValues.data(), depthValues.size() * sizeof(float),
                PixelDataFormat::DEPTH_COMPONENT, PixelDataType::FLOAT,
                [](void*, size_t, void* user) {
                    *static_cast<bool*>(user) = true;
                },
                &readDone);
        api.readPixels(msaaRt, 0, 0, kSize, kSize, std::move(descriptor));
        api.commit(swapChain);
    }
    flushAndWait();

    auto const copiedImages = copyHook.copiedImages();
    VkImage const expectedUserDepthImage =
            DepthStencilResolveTestPeer::getVkImage(getDriver(), depthTex);
    ASSERT_FALSE(copiedImages.empty());
    EXPECT_EQ(copiedImages.back(), expectedUserDepthImage);

    ASSERT_TRUE(readDone);
    EXPECT_NEAR(depthValues[0], 1.0f, 1e-3f);
    EXPECT_NEAR(depthValues[(kSize / 2) * kSize + (kSize / 2)], 0.25f, 1e-3f);
}

// Verifies that single-view render targets created with layerCount=0 (as used by callers such as
// StencilBufferMSAA) normalize to layerCount=1 and still emit inter-pass depth barriers.
TEST_F(VulkanFboCacheTest, ZeroLayerCountInterPassDepthBarrier) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!api.isAutoDepthResolveSupported()) {
        GTEST_SKIP() << "Device does not support VK_KHR_depth_stencil_resolve";
    }

    auto swapChain = createHeadless();
    auto depthTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::DEPTH32F, 1, kSize, kSize, 2,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE));
    auto rt0 = addCleanup(api.createRenderTarget(TargetBufferFlags::DEPTH, kSize, kSize,
            /* samples */ 4, /* layerCount */ 0, {{}}, { depthTex }, {}));
    auto rt1 = addCleanup(api.createRenderTarget(TargetBufferFlags::DEPTH, kSize, kSize,
            /* samples */ 4, /* layerCount */ 0, {{}}, { depthTex }, {}));

    auto const discardPass = makePass(TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH,
            TargetBufferFlags::DEPTH_AND_STENCIL);

    ScopedBarrierHook barrierHook;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt0, discardPass);
        api.endRenderPass();

        api.beginRenderPass(rt1, discardPass);
        api.endRenderPass();

        api.commit(swapChain);
    }
    flushAndWait();

    auto const barriers = barrierHook.takeBarriers();
    bool foundInterPassBarrier = false;
    for (auto const& b : barriers) {
        if (b.passIndex == 1 &&
                (b.subresourceRange.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) &&
                b.subresourceRange.layerCount >= 1 &&
                b.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
            foundInterPassBarrier = true;
        }
    }
    EXPECT_TRUE(foundInterPassBarrier);
}

// Verifies that readOnlyDepthStencil=READONLY_DEPTH on an MSAA render target with a 1x depth
// sidecar skips depth resolve so an undefined sidecar is never resolved over the 1x depth buffer.
TEST_F(VulkanFboCacheTest, ReadOnlyDepthSidecarSkipsResolve) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!api.isAutoDepthResolveSupported()) {
        GTEST_SKIP() << "Device does not support VK_KHR_depth_stencil_resolve";
    }

    auto swapChain = createHeadless();
    auto colorTex = createColorTexture();
    auto depthTex = createDepthTexture();
    auto msaaRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, /* samples */ 4, 1,
            {{ colorTex }}, { depthTex }, {}));

    auto pass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::DEPTH);
    pass.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;

    ScopedCreateRenderPass2Hook hook;
    {
        RenderFrame frame(api);
        api.beginRenderPass(msaaRt, pass);
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    EXPECT_EQ(hook.state().callCount.load(std::memory_order_relaxed), 0u);
}

// Verifies mixed-aspect read-only handling on a combined DEPTH32F_STENCIL8 attachment:
// - When independentResolveNone is supported: verifies READONLY_DEPTH preserves 1x depth (0.75)
//   while resolving writable stencil, and READONLY_STENCIL resolves writable depth (0.25) while
//   preserving 1x stencil (no silent drop).
// - When independentResolveNone is NOT supported: verifies discarding the writable aspect or
//   marking both aspects read-only skips resolve and preserves 1x depth, and that an unsupported
//   mixed read-only + preserved writable pass is explicitly rejected by precondition.
TEST_F(VulkanFboCacheTest, MsaaReadOnlyDepthPreservedWithStencilResolve) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!api.isAutoDepthResolveSupported()) {
        GTEST_SKIP() << "Device does not support VK_KHR_depth_stencil_resolve";
    }

    auto swapChain = createHeadless();
    auto ds = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::DEPTH32F_STENCIL8, 1, kSize, kSize, 1,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::STENCIL_ATTACHMENT |
                    TextureUsage::BLIT_SRC));
    auto const both = TargetBufferFlags::DEPTH_AND_STENCIL;
    auto rt = addCleanup(api.createRenderTarget(both, kSize, kSize, 1, 1, {{}}, { ds }, { ds }));
    auto ms = addCleanup(api.createRenderTarget(both, kSize, kSize, 4, 1, {{}}, { ds }, { ds }));

    auto initial = makePass(both, both, TargetBufferFlags::NONE);
    initial.clearDepth = 0.75;

    if (DepthStencilResolveTestPeer::supportsIndependentResolveNone(getDriver())) {
        // (1) READONLY_DEPTH + writable preserved stencil -> preserves 1x depth at 0.75.
        auto roDepthPass = makePass(TargetBufferFlags::STENCIL, TargetBufferFlags::STENCIL,
                TargetBufferFlags::NONE);
        roDepthPass.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;

        ScopedCreateRenderPass2Hook hook;
        std::vector<float> pixels(kSize * kSize, -1.0f);
        bool readDone = false;
        {
            RenderFrame frame(api);
            api.beginRenderPass(rt, initial);
            api.endRenderPass();

            api.beginRenderPass(ms, roDepthPass);
            api.endRenderPass();

            api.readPixels(ms, 0, 0, kSize, kSize, PixelBufferDescriptor(
                    pixels.data(), pixels.size() * sizeof(float),
                    PixelDataFormat::DEPTH_COMPONENT, PixelDataType::FLOAT,
                    [](void*, size_t, void* user) {
                        *static_cast<bool*>(user) = true;
                    },
                    &readDone));
            api.commit(swapChain);
        }
        flushAndWait();

        EXPECT_GE(hook.state().callCount.load(std::memory_order_relaxed), 1u);
        EXPECT_EQ(hook.state().lastDepthResolveMode, VK_RESOLVE_MODE_NONE);
        EXPECT_EQ(hook.state().lastStencilResolveMode, VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
        EXPECT_EQ(hook.state().lastResolveDepthStoreOp, VK_ATTACHMENT_STORE_OP_STORE);
        EXPECT_EQ(hook.state().lastResolveStencilStoreOp, VK_ATTACHMENT_STORE_OP_STORE);
        ASSERT_TRUE(readDone);
        EXPECT_NEAR(pixels[0], 0.75f, 1e-3f);

        // (2) READONLY_STENCIL + writable preserved depth (0.25) -> resolves depth to 0.25.
        hook.resetCount();
        auto roStencilPass = makePass(TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH,
                TargetBufferFlags::NONE);
        roStencilPass.clearDepth = 0.25;
        roStencilPass.readOnlyDepthStencil = RenderPassParams::READONLY_STENCIL;
        pixels.assign(kSize * kSize, -1.0f);
        readDone = false;
        {
            RenderFrame frame(api);
            api.beginRenderPass(ms, roStencilPass);
            api.endRenderPass();

            api.readPixels(ms, 0, 0, kSize, kSize, PixelBufferDescriptor(
                    pixels.data(), pixels.size() * sizeof(float),
                    PixelDataFormat::DEPTH_COMPONENT, PixelDataType::FLOAT,
                    [](void*, size_t, void* user) {
                        *static_cast<bool*>(user) = true;
                    },
                    &readDone));
            api.commit(swapChain);
        }
        flushAndWait();

        EXPECT_GE(hook.state().callCount.load(std::memory_order_relaxed), 1u);
        EXPECT_EQ(hook.state().lastDepthResolveMode, VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
        EXPECT_EQ(hook.state().lastStencilResolveMode, VK_RESOLVE_MODE_NONE);
        EXPECT_EQ(hook.state().lastResolveDepthStoreOp, VK_ATTACHMENT_STORE_OP_STORE);
        EXPECT_EQ(hook.state().lastResolveStencilStoreOp, VK_ATTACHMENT_STORE_OP_STORE);
        ASSERT_TRUE(readDone);
        EXPECT_NEAR(pixels[0], 0.25f, 1e-3f);
    } else {
        // Without independentResolveNone: READONLY_DEPTH with discarded stencil and
        // READONLY_DEPTH|READONLY_STENCIL both skip resolve and preserve 1x depth (0.75).
        auto roDepthDiscardStencil = makePass(TargetBufferFlags::STENCIL,
                TargetBufferFlags::STENCIL, TargetBufferFlags::STENCIL);
        roDepthDiscardStencil.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;

        auto roBothPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
                TargetBufferFlags::NONE);
        roBothPass.readOnlyDepthStencil =
                RenderPassParams::READONLY_DEPTH | RenderPassParams::READONLY_STENCIL;

        ScopedCreateRenderPass2Hook hook;
        std::vector<float> pixels(kSize * kSize, -1.0f);
        bool readDone = false;
        {
            RenderFrame frame(api);
            api.beginRenderPass(rt, initial);
            api.endRenderPass();

            api.beginRenderPass(ms, roDepthDiscardStencil);
            api.endRenderPass();

            api.beginRenderPass(ms, roBothPass);
            api.endRenderPass();

            api.readPixels(ms, 0, 0, kSize, kSize, PixelBufferDescriptor(
                    pixels.data(), pixels.size() * sizeof(float),
                    PixelDataFormat::DEPTH_COMPONENT, PixelDataType::FLOAT,
                    [](void*, size_t, void* user) {
                        *static_cast<bool*>(user) = true;
                    },
                    &readDone));
            api.commit(swapChain);
        }
        flushAndWait();

        EXPECT_EQ(hook.state().callCount.load(std::memory_order_relaxed), 0u);
        ASSERT_TRUE(readDone);
        EXPECT_NEAR(pixels[0], 0.75f, 1e-3f);

        // Mixed read-only + preserved writable aspect without independentResolveNone must fail
        // precondition explicitly rather than silently dropping the writable resolve.
        auto unsupportedMixedPass = makePass(TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH,
                TargetBufferFlags::NONE);
        unsupportedMixedPass.clearDepth = 0.25;
        unsupportedMixedPass.readOnlyDepthStencil = RenderPassParams::READONLY_STENCIL;
#if defined(__EXCEPTIONS)
        EXPECT_THROW({
            api.beginRenderPass(ms, unsupportedMixedPass);
            executeCommands();
        }, utils::PreconditionPanic);
        // Reset VulkanDriver::debugCommandBegin's process-wide debug inRenderPass tracker.
        api.endRenderPass();
        executeCommands();
#else
        EXPECT_DEATH({
            api.beginRenderPass(ms, unsupportedMixedPass);
            executeCommands();
        }, "");
#endif
    }
}

// Verifies 4x MSAA depth resolve and readPixels on a non-zero array layer (layer 1 of a 2-layer
// DEPTH32F array) never emits an UNDEFINED layout restore and resolves layer 1 accurately.
TEST_F(VulkanFboCacheTest, MsaaDepthArrayLayer1Readback) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!api.isAutoDepthResolveSupported()) {
        GTEST_SKIP() << "Device does not support VK_KHR_depth_stencil_resolve";
    }

    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader depthWriteShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    PipelineState writePs = makePipeline(depthWriteShader, triangle);
    writePs.rasterState.depthWrite = true;
    writePs.rasterState.depthFunc = RasterState::DepthFunc::A;

    auto colorTex = createColorTexture();
    auto depthTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::DEPTH32F, 1, kSize, kSize, 2,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::BLIT_SRC));
    auto msaaRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, /* samples */ 4, 1,
            {{ colorTex }}, { depthTex, 0, 1 }, {}));

    auto const msaaPass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE);

    std::vector<float> depthValues(kSize * kSize, -1.0f);
    bool readDone = false;
    ScopedCopyImageToBufferHook copyHook;
    ScopedBarrierHook barrierHook;
    {
        RenderFrame frame(api);
        api.beginRenderPass(msaaRt, msaaPass);
        drawTriangle(writePs, triangle);
        api.endRenderPass();

        PixelBufferDescriptor descriptor(depthValues.data(), depthValues.size() * sizeof(float),
                PixelDataFormat::DEPTH_COMPONENT, PixelDataType::FLOAT,
                [](void*, size_t, void* user) {
                    *static_cast<bool*>(user) = true;
                },
                &readDone);
        api.readPixels(msaaRt, 0, 0, kSize, kSize, std::move(descriptor));
        api.commit(swapChain);
    }
    flushAndWait();

    for (auto const& b : barrierHook.takeBarriers()) {
        EXPECT_NE(b.newLayout, VK_IMAGE_LAYOUT_UNDEFINED);
    }
    auto const copiedImages = copyHook.copiedImages();
    VkImage const expectedUserDepthImage =
            DepthStencilResolveTestPeer::getVkImage(getDriver(), depthTex);
    ASSERT_FALSE(copiedImages.empty());
    EXPECT_EQ(copiedImages.back(), expectedUserDepthImage);

    ASSERT_TRUE(readDone);
    if (!DepthStencilResolveTestPeer::isLlvmpipe(getDriver())) {
        // Mesa lavapipe (CPU, vendor 0x10005) silently skips non-multiview (viewMask == 0)
        // depth-stencil resolves when the attachment view has baseArrayLayer > 0.
        EXPECT_NEAR(depthValues[0], 1.0f, 1e-3f);
        EXPECT_NEAR(depthValues[(kSize / 2) * kSize + (kSize / 2)], 0.25f, 1e-3f);
    }
}

class VulkanFboCacheMultiviewTest : public VulkanFboCacheTest {
protected:
    VulkanFboCacheMultiviewTest() : VulkanFboCacheTest(makeMultiviewDriverConfig()) {}

private:
    static Platform::DriverConfig makeMultiviewDriverConfig() {
        Platform::DriverConfig config = getDriverConfig();
        config.stereoscopicType = StereoscopicType::MULTIVIEW;
        config.stereoscopicEyeCount = 2;
        return config;
    }
};

// Verifies multiview (layerCount=2) MSAA depth auto-resolve populates VkSubpassDescription2::
// viewMask and correlatedViewMaskCount directly without chaining VkRenderPassMultiviewCreateInfo,
// and resolves per-layer depths (0.25 for layer 0, 0.75 for layer 1) into the 1x 2D array depth.
TEST_F(VulkanFboCacheMultiviewTest, MsaaMultiviewDepthAutoResolve) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!api.isAutoDepthResolveSupported() || !api.isStereoSupported()) {
        GTEST_SKIP() << "Device does not support both depth resolve and multiview";
    }

    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader multiviewWriteShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kMultiviewDepthVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    SamplerInterfaceBlock::SamplerInfo const depthArraySamplerInfo{
            "backend_test", "test_tex", 0,
            SamplerType::SAMPLER_2D_ARRAY, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader sampleDepthArrayShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kSampleDepthArrayFragmentShader,
            .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_ARRAY_FLOAT,
                    depthArraySamplerInfo }},
    });

    auto colorArray = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 2,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE));
    auto depthArray = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::DEPTH32F, 1, kSize, kSize, 2,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE));
    auto msaaMultiviewRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, /* samples */ 4,
            /* layerCount */ 2, {{ colorArray }}, { depthArray }, {}));

    auto visColor = createColorTexture();
    auto visRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ visColor }}, {}, {}));

    PipelineState writePs = makePipeline(multiviewWriteShader, triangle);
    writePs.rasterState.depthWrite = true;
    writePs.rasterState.depthFunc = RasterState::DepthFunc::A;

    PipelineState const samplePs = makePipeline(sampleDepthArrayShader, triangle);
    DescriptorSetHandle const ds = sampleDepthArrayShader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, depthArray, SamplerParams{
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST,
    });

    auto const msaaPass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE);
    auto const visPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE);

    std::vector<uint8_t> pixels;
    bool readDone = false;
    ScopedCreateRenderPass2Hook hook;
    {
        RenderFrame frame(api);

        api.beginRenderPass(msaaMultiviewRt, msaaPass);
        drawTriangle(writePs, triangle);
        api.endRenderPass();

        api.beginRenderPass(visRt, visPass);
        api.bindDescriptorSet(ds, 0, {});
        drawTriangle(samplePs, triangle);
        api.endRenderPass();

        queueReadback(visRt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    EXPECT_EQ(hook.state().callCount.load(std::memory_order_relaxed), 1u);
    EXPECT_TRUE(hook.state().hadDepthStencilResolve);
    EXPECT_FALSE(hook.state().hadMultiviewPNext);
    EXPECT_EQ(hook.state().lastViewMask, 0x3u);
    EXPECT_EQ(hook.state().lastCorrelatedViewMaskCount, 1u);
    EXPECT_EQ(hook.state().lastDepthResolveMode, VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);

    ASSERT_TRUE(readDone);
    size_t const centerOffset = ((kSize / 2) * kSize + (kSize / 2)) * 4;
    EXPECT_NEAR(pixels[centerOffset + 0], 64, 2);  // layer 0 depth = 0.25
    EXPECT_NEAR(pixels[centerOffset + 1], 191, 2); // layer 1 depth = 0.75
}

// Runs a 1-layer pass on layer 0 of a 2-layer depth array followed by a 2-view multiview pass on
// the same 2-layer array. Verifies that beginRenderPass transitions layer 1 out of UNDEFINED while
// emitting a same-layout depth barrier for layer 0, and resolves both layers accurately.
TEST_F(VulkanFboCacheMultiviewTest, MultiviewPartialLayerTransitionFromUndefined) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    if (!api.isAutoDepthResolveSupported() || !api.isStereoSupported()) {
        GTEST_SKIP() << "Device does not support both depth resolve and multiview";
    }

    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader singleViewShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    Shader multiviewWriteShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kMultiviewDepthVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    SamplerInterfaceBlock::SamplerInfo const depthArraySamplerInfo{
            "backend_test", "test_tex", 0,
            SamplerType::SAMPLER_2D_ARRAY, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader sampleDepthArrayShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kSampleDepthArrayFragmentShader,
            .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_ARRAY_FLOAT,
                    depthArraySamplerInfo }},
    });

    auto colorArray = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 2,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE));
    auto depthArray = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::DEPTH32F, 1, kSize, kSize, 2,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE));

    auto rtLayer0 = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, /* samples */ 4,
            /* layerCount */ 1, {{ colorArray, 0, 0 }}, { depthArray, 0, 0 }, {}));
    auto rtBothLayers = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, /* samples */ 4,
            /* layerCount */ 2, {{ colorArray, 0, 0 }}, { depthArray, 0, 0 }, {}));

    auto visColor = createColorTexture();
    auto visRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ visColor }}, {}, {}));

    PipelineState singlePs = makePipeline(singleViewShader, triangle);
    singlePs.rasterState.depthWrite = true;
    singlePs.rasterState.depthFunc = RasterState::DepthFunc::A;

    PipelineState multiviewPs = makePipeline(multiviewWriteShader, triangle);
    multiviewPs.rasterState.depthWrite = true;
    multiviewPs.rasterState.depthFunc = RasterState::DepthFunc::A;

    PipelineState const samplePs = makePipeline(sampleDepthArrayShader, triangle);
    DescriptorSetHandle const ds = sampleDepthArrayShader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, depthArray, SamplerParams{
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST,
    });

    auto const discardPass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::DEPTH_AND_STENCIL);
    auto const resolvePass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE);
    auto const visPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE);

    std::vector<uint8_t> pixels;
    bool readDone = false;
    ScopedBarrierHook barrierHook;
    {
        RenderFrame frame(api);

        // Pass 1: 1-layer pass leaves sidecar layer 0 in DEPTH_STENCIL_ATTACHMENT and layer 1 in
        // UNDEFINED.
        api.beginRenderPass(rtLayer0, discardPass);
        drawTriangle(singlePs, triangle);
        api.endRenderPass();

        // Pass 2: 2-layer multiview pass must transition layer 1 out of UNDEFINED AND emit a
        // same-layout depth barrier for layer 0.
        api.beginRenderPass(rtBothLayers, resolvePass);
        drawTriangle(multiviewPs, triangle);
        api.endRenderPass();

        api.beginRenderPass(visRt, visPass);
        api.bindDescriptorSet(ds, 0, {});
        drawTriangle(samplePs, triangle);
        api.endRenderPass();

        queueReadback(visRt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    auto const barriers = barrierHook.takeBarriers();
    bool transitionedLayer1FromUndefined = false;
    bool emittedSameLayoutDepthBarrier = false;
    for (auto const& b : barriers) {
        if (b.passIndex == 1 && (b.subresourceRange.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)) {
            bool const coversLayer1 = b.subresourceRange.baseArrayLayer <= 1 &&
                    (b.subresourceRange.baseArrayLayer + b.subresourceRange.layerCount) >= 2;
            if (coversLayer1 && b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                    b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
                transitionedLayer1FromUndefined = true;
            }
            if (b.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                    b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
                emittedSameLayoutDepthBarrier = true;
            }
        }
    }
    EXPECT_TRUE(transitionedLayer1FromUndefined);
    EXPECT_TRUE(emittedSameLayoutDepthBarrier);

    ASSERT_TRUE(readDone);
    size_t const centerOffset = ((kSize / 2) * kSize + (kSize / 2)) * 4;
    EXPECT_NEAR(pixels[centerOffset + 0], 64, 2);  // layer 0 depth = 0.25
    EXPECT_NEAR(pixels[centerOffset + 1], 191, 2); // layer 1 depth = 0.75
}

} // namespace test
