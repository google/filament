/*
 * Copyright (C) 2018 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKANFBOCACHE_H
#define TNT_FILAMENT_BACKEND_VULKANFBOCACHE_H

#include "VulkanContext.h"

#include "vulkan/memory/Resource.h"
#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"

#include <backend/TargetBufferInfo.h>

#include <utils/Hash.h>

#include <tsl/robin_map.h>

#include <cstdint>
#include <type_traits>

namespace test {
struct SkipFrameTestPeer;
} // namespace test

namespace filament::backend {

struct VulkanFramebuffer;
struct VulkanRenderPass;

// Simple manager for VkFramebuffer and VkRenderPass objects.
//
// Note that a VkFramebuffer is just a binding between a render pass and a set of image views. So,
// this is NOT a cache of actual offscreen rendering surfaces. The Vulkan objects that it manages
// do not consume any GPU memory.
//
class VulkanFboCache {
public:
#if defined(__clang__)
    #pragma clang diagnostic push
    #pragma clang diagnostic warning "-Wpadded"
#endif

    // CompatibleRenderPassKey is the subset of RenderPassKey containing only the immutable state
    // that affects Vulkan render pass compatibility (attachment formats, sample count, resolve
    // presence, subpass structure, and multiview view count). Load/store ops and image layouts
    // do not affect compatibility.
    struct alignas(4) CompatibleRenderPassKey {
        VkFormat colorFormat[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT]; // 32 bytes
        VkFormat depthStencilFormat; // 4 bytes
        uint8_t samples; // 1 byte
        uint8_t needsResolveMask; // 1 byte
        uint8_t subpassMask; // 1 byte
        uint8_t viewCount; // 1 byte
    };
    static_assert(sizeof(CompatibleRenderPassKey) == 40,
            "CompatibleRenderPassKey has unexpected size.");
    static_assert(std::is_trivially_copyable_v<CompatibleRenderPassKey>,
            "CompatibleRenderPassKey must be trivially copyable for hashing.");

    static uint64_t hashCompatibleRenderPass(CompatibleRenderPassKey const& key) noexcept {
        static_assert(0 == (sizeof(CompatibleRenderPassKey) & 3u),
                "Hashing requires a size that is a multiple of 4.");
        auto const* words = reinterpret_cast<uint32_t const*>(&key);
        constexpr size_t wordCount = sizeof(CompatibleRenderPassKey) / 4;
        uint64_t const lo = utils::hash::murmur3(words, wordCount, 0);
        uint64_t const hi = utils::hash::murmur3(words, wordCount, 0x9e3779b9u);
        return (hi << 32) | lo;
    }

    // RenderPassKey is a small POD representing the immutable state that is used to construct
    // a VkRenderPass. It is hashed and used as a lookup key.
    struct alignas(8) RenderPassKey {
        CompatibleRenderPassKey base; // 40 bytes
        TargetBufferFlags clear; // 4 bytes
        TargetBufferFlags discardStart; // 4 bytes
        TargetBufferFlags discardEnd; // 4 bytes
        // The layout of the depth/stencil attachment between render passes.
        VulkanLayout finalDepthStencilLayout; // 1 byte
        uint8_t usesLazilyAllocatedMemory; // 1 byte
        // Bit `i` is set if shaders can sample color attachment `i`, or the texture that it
        // resolves into.
        uint8_t sampleableColorMask; // 1 byte
        // Non-zero if the render pass does not cover its attachments entirely. What it does not
        // cover must be preserved, even if the attachments are cleared.
        uint8_t partialCoverage; // 1 byte
    };
    static_assert(0 == MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT % 8);
    static_assert(sizeof(TargetBufferFlags) == 4, "TargetBufferFlags has unexpected size.");
    static_assert(sizeof(VkFormat) == 4, "VkFormat has unexpected size.");
    static_assert(sizeof(RenderPassKey) == 56, "RenderPassKey has unexpected size.");
    static_assert(std::is_trivially_copyable_v<RenderPassKey>,
            "RenderPassKey must be trivially copyable for hashing.");
    using RenderPassHash = utils::hash::MurmurHashFn<RenderPassKey>;
    struct RenderPassEq {
        bool operator()(const RenderPassKey& k1, const RenderPassKey& k2) const;
    };

    // The layouts that an attachment has right before and right after a render pass. If the initial
    // layout is UNDEFINED, the attachment can be in any layout and its contents are discarded.
    struct AttachmentLayouts {
        VulkanLayout initialLayout;
        VulkanLayout finalLayout;
    };

    // Returns the layouts of color attachment `index`.
    static AttachmentLayouts getColorLayouts(RenderPassKey const& key, uint32_t index) noexcept;

    // Returns the layouts of the attachment that color attachment `index` resolves into.
    static AttachmentLayouts getResolveLayouts(RenderPassKey const& key, uint32_t index) noexcept;

    static AttachmentLayouts getDepthStencilLayouts(RenderPassKey const& key) noexcept;

    // FboAttachments is a small POD representing the attachment geometry and image views owned
    // by a VulkanRenderTarget, independent of any render pass.
    struct alignas(8) FboAttachments {
        uint16_t width; // 2 bytes
        uint16_t height; // 2 bytes
        uint16_t layers; // 2 bytes
        uint16_t padding; // 2 bytes
        VkImageView color[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT]; // 64 bytes
        VkImageView resolve[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT]; // 64 bytes
        VkImageView depthStencil; // 8 bytes
    };
    static_assert(sizeof(VkImageView) == 8, "VkImageView has unexpected size.");
    static_assert(sizeof(FboAttachments) == 144, "FboAttachments has unexpected size.");
    static_assert(std::is_trivially_copyable_v<FboAttachments>,
            "FboAttachments must be trivially copyable for hashing.");

    // FboKey is a small POD representing the immutable state that we wish to configure
    // in VkFramebuffer. It is hashed and used as a lookup key. There are several attachments, but
    // rather than storing a count, we simply zero out the unused slots.
    struct alignas(8) FboKey {
        uint64_t compatibleRenderPassHash; // 8 bytes
        FboAttachments attachments; // 144 bytes
    };
    static_assert(sizeof(FboKey) == 152, "FboKey has unexpected size.");
    static_assert(std::is_trivially_copyable_v<FboKey>,
            "FboKey must be trivially copyable for hashing.");
    using FboKeyHashFn = utils::hash::MurmurHashFn<FboKey>;
    struct FboKeyEqualFn {
        bool operator()(const FboKey& k1, const FboKey& k2) const;
    };

#if defined(__clang__)
    #pragma clang diagnostic pop
#endif

    struct RenderPassVal {
        fvkmemory::resource_ptr<VulkanRenderPass> handle;
        uint32_t timestamp;
    };

    struct FboVal {
        fvkmemory::resource_ptr<VulkanFramebuffer> handle;
        uint32_t timestamp;
    };

    explicit VulkanFboCache(VkDevice device, uint32_t timeBeforeEvictionFbo);
    ~VulkanFboCache();

    // Retrieves or creates a VkFramebuffer handle. Note that renderPass only needs to be valid for
    // the duration of this call; afterwards the framebuffer can be used with any compatible render
    // pass.
    fvkmemory::resource_ptr<VulkanFramebuffer> getFramebuffer(
            fvkmemory::resource_ptr<VulkanRenderTarget> const& renderTarget,
            fvkmemory::resource_ptr<VulkanRenderPass> const& renderPass,
            fvkmemory::ResourceManager* resManager) noexcept;

    // Creates a VkFramebuffer handle without caching it. The caller owns the returned framebuffer
    // and is responsible for its lifetime. Note that renderPass only needs to be valid for the
    // duration of this call; afterwards the framebuffer can be used with any compatible render
    // pass.
    fvkmemory::resource_ptr<VulkanFramebuffer> createFramebuffer(
            FboAttachments const& fboAttachments,
            fvkmemory::resource_ptr<VulkanRenderPass> const& renderPass,
            fvkmemory::ResourceManager* resManager,
            fvkmemory::resource_ptr<VulkanRenderTarget> renderTarget) const;

    // Retrieves or creates a VkRenderPass handle.
    //
    // The render pass transitions its attachments according to the AttachmentLayouts above, and it
    // synchronizes them with earlier color/depth/stencil attachment accesses and vertex/fragment
    // shader reads, and with later vertex/fragment shader reads. Anything else needs a barrier.
    fvkmemory::resource_ptr<VulkanRenderPass> getRenderPass(
        RenderPassKey const& config, fvkmemory::ResourceManager* resManager) noexcept;

    // Evicts old unused Vulkan objects. Call this once per frame.
    void gc() noexcept;

    // Evicts old unused VkFramebuffer entries without aging VkRenderPass entries.
    void gcFramebuffers() noexcept;

    // Evicts all cached VkFramebuffer entries immediately. VkRenderPass entries are kept and age
    // out through gc().
    void evictAll() noexcept;

    // Frees all Vulkan objects. Call this during shutdown before the device is destroyed.
    void terminate() noexcept;

private:
    friend struct ::test::SkipFrameTestPeer;
    VkDevice mDevice;
    using FboMap = tsl::robin_map<FboKey, FboVal, FboKeyHashFn, FboKeyEqualFn>;
    FboMap mFramebufferCache;

    using RenderPassMap = tsl::robin_map<RenderPassKey, RenderPassVal, RenderPassHash, RenderPassEq>;
    RenderPassMap mRenderPassCache;
    uint32_t mCurrentTime = 0;
    uint32_t mRenderPassTime = 0;
    uint32_t mTimeBeforeEvictionFbo;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANFBOCACHE_H
