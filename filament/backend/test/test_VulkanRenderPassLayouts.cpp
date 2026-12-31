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

#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/Image.h"
#include "vulkan/VulkanCommands.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanFboCache.h"
#include "vulkan/VulkanSwapChain.h"
#include "vulkan/VulkanTexture.h"

#include <private/filament/SamplerInterfaceBlock.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>

#include <bluevk/BlueVK.h>

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

struct VulkanRenderPassLayoutTestPeer {
    static VulkanDriver& driver(Driver& driver) noexcept {
        return static_cast<VulkanDriver&>(driver);
    }

    static fvkmemory::resource_ptr<VulkanTexture> texture(Driver& d, Handle<HwTexture> handle) {
        return fvkmemory::resource_ptr<VulkanTexture>::cast(&driver(d).mResourceManager, handle);
    }

    static VulkanCommandBuffer& commands(Driver& d) { return driver(d).mCommands.get(); }

    static VulkanContext const& context(Driver& d) noexcept { return driver(d).mContext; }

    static VulkanSwapChain const& swapChain(Driver& d) {
        return *driver(d).mCurrentSwapChain.operator->();
    }
};

namespace {

using Peer = VulkanRenderPassLayoutTestPeer;
using RenderPassKey = VulkanFboCache::RenderPassKey;

constexpr VkImageLayout UNDEFINED = VK_IMAGE_LAYOUT_UNDEFINED;
constexpr VkImageLayout SHADER_READ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
constexpr VkImageLayout COLOR = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
constexpr VkImageLayout DEPTH_STENCIL = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
constexpr VkImageLayout DEPTH_SAMPLER = fvkutils::getVkLayout(VulkanLayout::DEPTH_SAMPLER);

constexpr VkPipelineStageFlags FRAGMENT_SHADER_STAGE = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
constexpr VkPipelineStageFlags SAMPLING_STAGES =
        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
constexpr VkPipelineStageFlags COLOR_STAGE = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
constexpr VkPipelineStageFlags DEPTH_STAGES =
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;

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

struct BarrierCall {
    VkPipelineStageFlags srcStages = 0;
    VkPipelineStageFlags dstStages = 0;
    std::vector<VkImageMemoryBarrier> images;
};

struct RenderPassInfo {
    std::vector<VkAttachmentDescription> attachments;
    std::vector<VkSubpassDependency> dependencies;

    explicit RenderPassInfo(VkRenderPassCreateInfo const& info)
            : attachments(info.pAttachments, info.pAttachments + info.attachmentCount),
              dependencies(info.pDependencies, info.pDependencies + info.dependencyCount) {}
    RenderPassInfo() = default;
};

// Follows the layout of every image created during its lifetime. Commands that expect an image to
// be in another layout than the one it is in make the test fail, as validation layers would do.
class LayoutTracker {
public:
    // Calls to vkCmdPipelineBarrier() that have image barriers.
    std::vector<BarrierCall> barrierCalls;
    // Render passes in the order they were begun.
    std::vector<RenderPassInfo> passes;
    // The number of subresources whose contents were lost because of an UNDEFINED layout.
    size_t discardCount = 0;

    void reset() {
        barrierCalls.clear();
        passes.clear();
        discardCount = 0;
    }

    VkImageLayout getLayout(VkImage image, uint32_t layer, uint32_t level) {
        return find(image, layer, level).layout;
    }

private:
    struct Subresource {
        VkImageLayout layout = UNDEFINED;
        bool hasContents = false;
    };

    struct Image {
        uint32_t levels = 0;
        uint32_t layers = 0;
        bool is3D = false;
        std::vector<Subresource> subresources;
    };

    struct View {
        VkImage image = VK_NULL_HANDLE;
        VkImageSubresourceRange range = {};
    };

    Subresource& find(VkImage image, uint32_t layer, uint32_t level) {
        static Subresource sInvalid;
        auto const iter = mImages.find(image);
        if (iter == mImages.end() || layer >= iter->second.layers || level >= iter->second.levels) {
            ADD_FAILURE() << "No such subresource: layer=" << layer << " level=" << level;
            return sInvalid;
        }
        return iter->second.subresources[layer * iter->second.levels + level];
    }

    template<typename F>
    void forEach(VkImage image, VkImageSubresourceRange const& range, F func) {
        for (uint32_t i = 0; i < range.layerCount; i++) {
            for (uint32_t j = 0; j < range.levelCount; j++) {
                func(find(image, range.baseArrayLayer + i, range.baseMipLevel + j));
            }
        }
    }

    void transition(VkImage image, VkImageSubresourceRange const& range, VkImageLayout oldLayout,
            VkImageLayout newLayout) {
        EXPECT_GT(range.layerCount, 0u);
        EXPECT_NE(newLayout, UNDEFINED);
        forEach(image, range, [&](Subresource& subresource) {
            if (oldLayout == UNDEFINED) {
                discardCount += subresource.hasContents ? 1 : 0;
                subresource.hasContents = false;
            } else {
                EXPECT_EQ(subresource.layout, oldLayout);
            }
            subresource.layout = newLayout;
        });
    }

    void use(VkImage image, VkImageSubresourceLayers const& layers, VkImageLayout layout,
            bool isWrite) {
        VkImageSubresourceRange const range = { layers.aspectMask, layers.mipLevel, 1,
            layers.baseArrayLayer, layers.layerCount };
        forEach(image, range, [&](Subresource& subresource) {
            EXPECT_EQ(subresource.layout, layout);
            subresource.hasContents |= isWrite;
        });
    }

    // Returns the subresources that are transitioned along with an attachment.
    VkImageSubresourceRange getAttachmentRange(View const& view) const {
        VkImageSubresourceRange range = view.range;
        auto const iter = mImages.find(view.image);
        if (iter != mImages.end() && iter->second.is3D) {
            range.baseArrayLayer = 0;
            range.layerCount = 1;
        }
        return range;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createImage(VkDevice device,
            VkImageCreateInfo const* info, VkAllocationCallbacks const* allocator, VkImage* image) {
        if (info->samples > VK_SAMPLE_COUNT_1_BIT) {
            EXPECT_EQ(info->mipLevels, 1u);
        }
        VkResult const result = sInstance->mCreateImage.original(device, info, allocator, image);
        sInstance->mImages[*image] = {
            .levels = info->mipLevels,
            .layers = info->arrayLayers,
            .is3D = info->imageType == VK_IMAGE_TYPE_3D,
            .subresources = std::vector<Subresource>(info->mipLevels * info->arrayLayers),
        };
        return result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createImageView(VkDevice device,
            VkImageViewCreateInfo const* info, VkAllocationCallbacks const* allocator,
            VkImageView* view) {
        VkResult const result = sInstance->mCreateImageView.original(device, info, allocator, view);
        sInstance->mViews[*view] = { info->image, info->subresourceRange };
        return result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createFramebuffer(VkDevice device,
            VkFramebufferCreateInfo const* info, VkAllocationCallbacks const* allocator,
            VkFramebuffer* framebuffer) {
        VkResult const result =
                sInstance->mCreateFramebuffer.original(device, info, allocator, framebuffer);
        std::vector<View>& views = sInstance->mFramebuffers[*framebuffer];
        views.clear();
        for (uint32_t i = 0; i < info->attachmentCount; i++) {
            views.push_back(sInstance->mViews[info->pAttachments[i]]);
        }
        return result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createRenderPass(VkDevice device,
            VkRenderPassCreateInfo const* info, VkAllocationCallbacks const* allocator,
            VkRenderPass* renderPass) {
        VkResult const result =
                sInstance->mCreateRenderPass.original(device, info, allocator, renderPass);
        sInstance->mRenderPasses[*renderPass] = RenderPassInfo(*info);
        return result;
    }

    static VKAPI_ATTR void VKAPI_CALL beginRenderPass(VkCommandBuffer cmdbuffer,
            VkRenderPassBeginInfo const* info, VkSubpassContents contents) {
        LayoutTracker& self = *sInstance;
        RenderPassInfo const& pass = self.mRenderPasses[info->renderPass];
        std::vector<View> const& views = self.mFramebuffers[info->framebuffer];
        EXPECT_EQ(views.size(), pass.attachments.size());
        for (size_t i = 0; i < views.size(); i++) {
            VkAttachmentDescription const& attachment = pass.attachments[i];
            // The final layout is set right away because nothing can use the image in between.
            self.transition(views[i].image, self.getAttachmentRange(views[i]),
                    attachment.initialLayout, attachment.finalLayout);
            self.forEach(views[i].image, self.getAttachmentRange(views[i]),
                    [](Subresource& subresource) { subresource.hasContents = true; });
        }
        self.passes.push_back(pass);
        self.mBeginRenderPass.original(cmdbuffer, info, contents);
    }

    static VKAPI_ATTR void VKAPI_CALL pipelineBarrier(VkCommandBuffer cmdbuffer,
            VkPipelineStageFlags srcStages, VkPipelineStageFlags dstStages,
            VkDependencyFlags flags, uint32_t memoryCount, VkMemoryBarrier const* memory,
            uint32_t bufferCount, VkBufferMemoryBarrier const* buffers, uint32_t imageCount,
            VkImageMemoryBarrier const* images) {
        LayoutTracker& self = *sInstance;
        EXPECT_NE(srcStages, 0u);
        EXPECT_NE(dstStages, 0u);
        if (imageCount > 0) {
            self.barrierCalls.push_back({ srcStages, dstStages, { images, images + imageCount } });
        }
        for (uint32_t i = 0; i < imageCount; i++) {
            self.transition(images[i].image, images[i].subresourceRange, images[i].oldLayout,
                    images[i].newLayout);
        }
        self.mPipelineBarrier.original(cmdbuffer, srcStages, dstStages, flags, memoryCount, memory,
                bufferCount, buffers, imageCount, images);
    }

    static VKAPI_ATTR void VKAPI_CALL copyImageToBuffer(VkCommandBuffer cmdbuffer, VkImage src,
            VkImageLayout layout, VkBuffer dst, uint32_t count, VkBufferImageCopy const* regions) {
        for (uint32_t i = 0; i < count; i++) {
            sInstance->use(src, regions[i].imageSubresource, layout, false);
        }
        sInstance->mCopyImageToBuffer.original(cmdbuffer, src, layout, dst, count, regions);
    }

    static inline LayoutTracker* sInstance = nullptr;

    // Declared before the hooks so that they can only be called while the instance is set.
    struct Registration {
        explicit Registration(LayoutTracker* tracker) { sInstance = tracker; }
        ~Registration() { sInstance = nullptr; }
    } mRegistration{ this };

    // Handles can be reused after they are destroyed, in which case they are overwritten here.
    std::map<VkImage, Image> mImages;
    std::map<VkImageView, View> mViews;
    std::map<VkFramebuffer, std::vector<View>> mFramebuffers;
    std::map<VkRenderPass, RenderPassInfo> mRenderPasses;

    ScopedHook<PFN_vkCreateImage> mCreateImage{ bluevk::vkCreateImage, createImage };
    ScopedHook<PFN_vkCreateImageView> mCreateImageView{ bluevk::vkCreateImageView,
        createImageView };
    ScopedHook<PFN_vkCreateFramebuffer> mCreateFramebuffer{ bluevk::vkCreateFramebuffer,
        createFramebuffer };
    ScopedHook<PFN_vkCreateRenderPass> mCreateRenderPass{ bluevk::vkCreateRenderPass,
        createRenderPass };
    ScopedHook<PFN_vkCmdBeginRenderPass> mBeginRenderPass{ bluevk::vkCmdBeginRenderPass,
        beginRenderPass };
    ScopedHook<PFN_vkCmdPipelineBarrier> mPipelineBarrier{ bluevk::vkCmdPipelineBarrier,
        pipelineBarrier };
    ScopedHook<PFN_vkCmdCopyImageToBuffer> mCopyImageToBuffer{ bluevk::vkCmdCopyImageToBuffer,
        copyImageToBuffer };
};

void expectLayouts(VkAttachmentDescription const& attachment, VkImageLayout initialLayout,
        VkImageLayout finalLayout) {
    EXPECT_EQ(attachment.initialLayout, initialLayout);
    EXPECT_EQ(attachment.finalLayout, finalLayout);
}

// Covers the entire viewport at depth 0.5.
std::string const kFullscreenVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.5, 1.0);
}
)");

// Covers the center pixel while leaving the corners untouched.
std::string const kCenterVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 0.5 + vec2(0.25, 0.25), 0.5, 1.0);
}
)");

std::string const kGreenFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)");

// Outputs (level 2, layer 1) on the left, and (level 1, layer 2) on the right.
std::string const kSampleArrayFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2DArray test_tex;
void main() {
    fragColor = gl_FragCoord.x < 32.0 ? texelFetch(test_tex, ivec3(0, 0, 1), 2) :
            texelFetch(test_tex, ivec3(0, 0, 2), 1);
}
)");

// Outputs one column for each of the 4 slices.
std::string const kSampleSlicesFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler3D test_tex;
void main() {
    fragColor = texelFetch(test_tex, ivec3(0, 0, int(gl_FragCoord.x) / 16), 0);
}
)");

} // anonymous namespace

// Verifies that a batch records its barriers with a single call that waits for all of their source
// stages, and that it ignores transitions that do not change the VkImageLayout.
TEST(VulkanImageBarrierBatchTest, RecordsBarriersWithOneCall) {
    // Barriers are recorded here instead of in a command buffer.
    static std::vector<BarrierCall> sCalls;
    sCalls.clear();
    struct Recorder {
        static VKAPI_ATTR void VKAPI_CALL pipelineBarrier(VkCommandBuffer,
                VkPipelineStageFlags srcStages, VkPipelineStageFlags dstStages, VkDependencyFlags,
                uint32_t, VkMemoryBarrier const*, uint32_t, VkBufferMemoryBarrier const*,
                uint32_t count, VkImageMemoryBarrier const* images) {
            sCalls.push_back({ srcStages, dstStages, { images, images + count } });
        }
    };
    ScopedHook<PFN_vkCmdPipelineBarrier> const hook(bluevk::vkCmdPipelineBarrier,
            Recorder::pipelineBarrier);

    auto const makeTransition = [](uint32_t image, VulkanLayout oldLayout, VulkanLayout newLayout) {
        return VulkanLayoutTransition{
            .image = (VkImage) (uintptr_t) (image + 1),
            .oldLayout = oldLayout,
            .newLayout = newLayout,
            .subresources = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
    };

    fvkutils::ImageBarrierBatch batch;
    batch.flush(VK_NULL_HANDLE);
    EXPECT_TRUE(sCalls.empty());

    EXPECT_FALSE(batch.addTransition(
            makeTransition(0, VulkanLayout::TRANSFER_DST, VulkanLayout::TRANSFER_DST)));
    EXPECT_FALSE(batch.addTransition(
            makeTransition(0, VulkanLayout::VERT_READ, VulkanLayout::FRAG_READ)));
    batch.flush(VK_NULL_HANDLE);
    EXPECT_TRUE(sCalls.empty());

    EXPECT_TRUE(batch.addTransition(
            makeTransition(0, VulkanLayout::TRANSFER_DST, VulkanLayout::COLOR_ATTACHMENT)));
    EXPECT_TRUE(batch.addTransition(
            makeTransition(1, VulkanLayout::DEPTH_SAMPLER,
                    VulkanLayout::DEPTH_STENCIL_ATTACHMENT)));
    EXPECT_TRUE(sCalls.empty());
    batch.flush(VK_NULL_HANDLE);
    ASSERT_EQ(sCalls.size(), 1u);
    EXPECT_EQ(sCalls[0].srcStages, VK_PIPELINE_STAGE_TRANSFER_BIT | FRAGMENT_SHADER_STAGE);
    EXPECT_EQ(sCalls[0].dstStages, COLOR_STAGE | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT);
    ASSERT_EQ(sCalls[0].images.size(), 2u);
    EXPECT_EQ(sCalls[0].images[0].oldLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    EXPECT_EQ(sCalls[0].images[0].newLayout, COLOR);
    EXPECT_EQ(sCalls[0].images[0].srcAccessMask, VkAccessFlags(VK_ACCESS_TRANSFER_WRITE_BIT));
    EXPECT_EQ(sCalls[0].images[1].oldLayout, DEPTH_SAMPLER);
    EXPECT_EQ(sCalls[0].images[1].newLayout, DEPTH_STENCIL);

    // The stages of a flushed batch must not leak into the next one, which exceeds the capacity.
    sCalls.clear();
    constexpr uint32_t COUNT = fvkutils::ImageBarrierBatch::INLINE_CAPACITY + 2;
    for (uint32_t i = 0; i < COUNT; i++) {
        EXPECT_TRUE(batch.addTransition(
                makeTransition(i, VulkanLayout::FRAG_READ, VulkanLayout::COLOR_ATTACHMENT)));
    }
    batch.flush(VK_NULL_HANDLE);
    ASSERT_EQ(sCalls.size(), 1u);
    EXPECT_EQ(sCalls[0].srcStages, FRAGMENT_SHADER_STAGE);
    EXPECT_EQ(sCalls[0].dstStages, COLOR_STAGE);
    ASSERT_EQ(sCalls[0].images.size(), COUNT);
    for (uint32_t i = 0; i < COUNT; i++) {
        EXPECT_EQ(sCalls[0].images[i].image, (VkImage) (uintptr_t) (i + 1));
    }

    // None of the previous barriers must be recorded again.
    batch.flush(VK_NULL_HANDLE);
    EXPECT_EQ(sCalls.size(), 1u);
    for (uint32_t i = 0; i < COUNT; i++) {
        EXPECT_TRUE(batch.addTransition(
                makeTransition(i, VulkanLayout::FRAG_READ, VulkanLayout::COLOR_ATTACHMENT)));
    }
    batch.flush(VK_NULL_HANDLE);
    ASSERT_EQ(sCalls.size(), 2u);
    EXPECT_EQ(sCalls[1].images.size(), COUNT);
}

// Tests the VkRenderPassCreateInfo that VulkanFboCache derives from a key, without a device.
class VulkanRenderPassInfoTest : public ::testing::Test {
protected:
    VulkanRenderPassInfoTest() { sInfos.clear(); }
    ~VulkanRenderPassInfoTest() override {
        mCache.terminate();
        mResourceManager.terminate();
    }

    static RenderPassKey makeKey(VkFormat color, VkFormat depthStencil) {
        RenderPassKey key = {};
        key.base.colorFormat[0] = color;
        key.base.depthStencilFormat = depthStencil;
        key.base.samples = 1;
        key.base.viewCount = 1;
        key.finalDepthStencilLayout = VulkanLayout::DEPTH_STENCIL_ATTACHMENT;
        return key;
    }

    RenderPassInfo createRenderPass(RenderPassKey const& key) {
        size_t const count = sInfos.size();
        mCache.getRenderPass(key, &mResourceManager);
        EXPECT_EQ(sInfos.size(), count + 1);
        return sInfos.back();
    }

private:
    static VKAPI_ATTR VkResult VKAPI_CALL create(VkDevice, VkRenderPassCreateInfo const* info,
            VkAllocationCallbacks const*, VkRenderPass* renderPass) {
        sInfos.emplace_back(*info);
        *renderPass = (VkRenderPass) (uintptr_t) sInfos.size();
        return VK_SUCCESS;
    }

    static VKAPI_ATTR void VKAPI_CALL destroy(VkDevice, VkRenderPass,
            VkAllocationCallbacks const*) {}

    static inline std::vector<RenderPassInfo> sInfos;

    ScopedHook<PFN_vkCreateRenderPass> mCreate{ bluevk::vkCreateRenderPass, create };
    ScopedHook<PFN_vkDestroyRenderPass> mDestroy{ bluevk::vkDestroyRenderPass, destroy };
    fvkmemory::ResourceManager mResourceManager{ 1024 * 1024, false, true };
    VulkanFboCache mCache{ VK_NULL_HANDLE, 1 };
};

// Color attachments are discarded if they are cleared or invalidated, and are otherwise expected in
// the layout in which the previous pass left them.
TEST_F(VulkanRenderPassInfoTest, ColorLayouts) {
    struct Case {
        TargetBufferFlags clear;
        TargetBufferFlags discardStart;
        bool sampleable;
        bool partialCoverage;
        VkImageLayout initialLayout;
        VkImageLayout finalLayout;
    };
    constexpr TargetBufferFlags NONE = TargetBufferFlags::NONE;
    constexpr TargetBufferFlags COLOR0 = TargetBufferFlags::COLOR0;
    constexpr TargetBufferFlags COLOR1 = TargetBufferFlags::COLOR1;
    Case const cases[] = {
        { NONE,   NONE,   true,  false, SHADER_READ, SHADER_READ },
        { COLOR0, NONE,   true,  false, UNDEFINED,   SHADER_READ },
        { NONE,   COLOR0, true,  false, UNDEFINED,   SHADER_READ },
        { COLOR1, COLOR1, true,  false, SHADER_READ, SHADER_READ },
        { NONE,   NONE,   false, false, COLOR,       COLOR },
        { COLOR0, COLOR0, false, false, UNDEFINED,   COLOR },
        { COLOR0, COLOR0, true,  true,  SHADER_READ, SHADER_READ },
    };
    for (uint32_t const slot : { 0u, 2u }) {
        auto const toSlot = [slot](TargetBufferFlags flags) {
            return TargetBufferFlags(uint32_t(flags) << slot);
        };
        for (Case const& c : cases) {
            RenderPassKey key = makeKey(VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED);
            key.base.colorFormat[slot] = VK_FORMAT_R8G8B8A8_UNORM;
            key.clear = toSlot(c.clear);
            key.discardStart = toSlot(c.discardStart);
            // The other attachments must have no influence.
            uint8_t const mask = uint8_t(1u << slot);
            key.sampleableColorMask = c.sampleable ? mask : uint8_t(~mask);
            key.partialCoverage = c.partialCoverage ? 1 : 0;
            RenderPassInfo const info = createRenderPass(key);
            ASSERT_EQ(info.attachments.size(), 1u);
            expectLayouts(info.attachments[0], c.initialLayout, c.finalLayout);
        }
    }
}

// Shaders sample the resolved texture rather than the multisampled one, and the former is always
// overwritten.
TEST_F(VulkanRenderPassInfoTest, ResolveLayouts) {
    for (bool const partialCoverage : { false, true }) {
        for (bool const sampleable : { false, true }) {
            RenderPassKey key = makeKey(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED);
            key.base.samples = 4;
            key.base.needsResolveMask = 1;
            key.sampleableColorMask = sampleable ? 1 : 0;
            key.partialCoverage = partialCoverage ? 1 : 0;
            RenderPassInfo const info = createRenderPass(key);
            VkImageLayout const layout = sampleable ? SHADER_READ : COLOR;
            ASSERT_EQ(info.attachments.size(), 2u);
            expectLayouts(info.attachments[0], COLOR, COLOR);
            expectLayouts(info.attachments[1], partialCoverage ? layout : UNDEFINED, layout);
        }
    }
}

// Depth and stencil share a layout, so neither can be discarded if the other must be preserved.
TEST_F(VulkanRenderPassInfoTest, DepthStencilLayouts) {
    struct Case {
        VkFormat format;
        TargetBufferFlags clear;
        TargetBufferFlags discardStart;
        bool partialCoverage;
        bool isDiscarded;
    };
    constexpr VkFormat D = VK_FORMAT_D32_SFLOAT;
    constexpr VkFormat S = VK_FORMAT_S8_UINT;
    constexpr VkFormat DS = VK_FORMAT_D24_UNORM_S8_UINT;
    constexpr TargetBufferFlags NONE = TargetBufferFlags::NONE;
    constexpr TargetBufferFlags DEPTH = TargetBufferFlags::DEPTH;
    constexpr TargetBufferFlags STENCIL = TargetBufferFlags::STENCIL;
    constexpr TargetBufferFlags BOTH = TargetBufferFlags::DEPTH_AND_STENCIL;
    Case const cases[] = {
        { D,  NONE,    NONE,    false, false },
        { D,  DEPTH,   NONE,    false, true },
        { D,  NONE,    DEPTH,   false, true },
        { D,  STENCIL, STENCIL, false, false },
        { S,  STENCIL, NONE,    false, true },
        { S,  DEPTH,   DEPTH,   false, false },
        { DS, DEPTH,   DEPTH,   false, false },
        { DS, STENCIL, STENCIL, false, false },
        { DS, BOTH,    NONE,    false, true },
        { DS, DEPTH,   STENCIL, false, true },
        { DS, BOTH,    BOTH,    true,  false },
    };
    for (VulkanLayout const layout :
            { VulkanLayout::DEPTH_STENCIL_ATTACHMENT, VulkanLayout::DEPTH_SAMPLER }) {
        for (Case const& c : cases) {
            RenderPassKey key = makeKey(VK_FORMAT_UNDEFINED, c.format);
            key.clear = c.clear;
            key.discardStart = c.discardStart;
            key.finalDepthStencilLayout = layout;
            key.partialCoverage = c.partialCoverage ? 1 : 0;
            RenderPassInfo const info = createRenderPass(key);
            VkImageLayout const vkLayout = fvkutils::getVkLayout(layout);
            ASSERT_EQ(info.attachments.size(), 1u);
            expectLayouts(info.attachments[0], c.isDiscarded ? UNDEFINED : vkLayout, vkLayout);
        }
    }
}

// The render pass waits for earlier uses of its attachments, and makes them available to vertex and
// fragment shaders. It only involves the stages of the attachments that it has.
TEST_F(VulkanRenderPassInfoTest, ExternalDependencies) {
    struct Case {
        VkFormat color;
        VkFormat depthStencil;
        VkPipelineStageFlags stages;
        VkAccessFlags writes;
        VkAccessFlags reads;
    };
    constexpr VkAccessFlags COLOR_WRITE = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    constexpr VkAccessFlags COLOR_READ = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
    constexpr VkAccessFlags DEPTH_WRITE = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    constexpr VkAccessFlags DEPTH_READ = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    Case const cases[] = {
        { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED, COLOR_STAGE, COLOR_WRITE, COLOR_READ },
        { VK_FORMAT_UNDEFINED, VK_FORMAT_D32_SFLOAT, DEPTH_STAGES, DEPTH_WRITE, DEPTH_READ },
        { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_S8_UINT, COLOR_STAGE | DEPTH_STAGES,
            COLOR_WRITE | DEPTH_WRITE, COLOR_READ | DEPTH_READ },
    };
    for (Case const& c : cases) {
        for (uint8_t const subpassMask : { 0, 1 }) {
            RenderPassKey key = makeKey(c.color, c.depthStencil);
            if (subpassMask && c.color == VK_FORMAT_UNDEFINED) {
                continue;
            }
            key.base.subpassMask = subpassMask;
            RenderPassInfo const info = createRenderPass(key);

            uint32_t const lastSubpass = subpassMask ? 1 : 0;
            std::array<uint32_t, 2> incomingCount = {};
            uint32_t outgoingCount = 0;
            for (VkSubpassDependency const& dependency : info.dependencies) {
                if (dependency.srcSubpass == VK_SUBPASS_EXTERNAL) {
                    ASSERT_LE(dependency.dstSubpass, lastSubpass);
                    incomingCount[dependency.dstSubpass]++;
                    EXPECT_EQ(dependency.srcStageMask, c.stages | SAMPLING_STAGES);
                    EXPECT_EQ(dependency.srcAccessMask, c.writes);
                    EXPECT_EQ(dependency.dstStageMask, c.stages);
                    EXPECT_EQ(dependency.dstAccessMask, c.writes | c.reads);
                    EXPECT_EQ(dependency.dependencyFlags, 0u);
                } else if (dependency.dstSubpass == VK_SUBPASS_EXTERNAL) {
                    outgoingCount++;
                    EXPECT_EQ(dependency.srcSubpass, lastSubpass);
                    EXPECT_EQ(dependency.srcStageMask, c.stages);
                    EXPECT_EQ(dependency.srcAccessMask, c.writes);
                    EXPECT_EQ(dependency.dstStageMask, SAMPLING_STAGES);
                    EXPECT_EQ(dependency.dstAccessMask, VkAccessFlags(VK_ACCESS_SHADER_READ_BIT));
                    EXPECT_EQ(dependency.dependencyFlags, 0u);
                } else {
                    EXPECT_EQ(dependency.srcSubpass, 0u);
                    EXPECT_EQ(dependency.dstSubpass, 1u);
                }
            }
            EXPECT_EQ(incomingCount[0], 1u);
            EXPECT_EQ(incomingCount[1], lastSubpass);
            EXPECT_EQ(outgoingCount, 1u);
            EXPECT_EQ(info.dependencies.size(), subpassMask ? 4u : 2u);
        }
    }
}

// Stage masks can't be empty, so there is nothing to synchronize without attachments.
TEST_F(VulkanRenderPassInfoTest, NoAttachmentsNoDependencies) {
    RenderPassInfo const info =
            createRenderPass(makeKey(VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED));
    EXPECT_TRUE(info.attachments.empty());
    EXPECT_TRUE(info.dependencies.empty());
}

// Render passes are only compatible if their dependencies are identical, and framebuffers and
// pipelines are shared between render passes that have the same CompatibleRenderPassKey.
TEST_F(VulkanRenderPassInfoTest, CompatibleRenderPassesHaveIdenticalDependencies) {
    RenderPassKey key = makeKey(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT);
    std::vector<VkSubpassDependency> const expected = createRenderPass(key).dependencies;

    std::vector<RenderPassKey> keys(5, key);
    keys[0].sampleableColorMask = 1;
    keys[1].finalDepthStencilLayout = VulkanLayout::DEPTH_SAMPLER;
    keys[2].clear = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
    keys[3].discardEnd = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
    keys[4].partialCoverage = 1;
    for (RenderPassKey const& k : keys) {
        std::vector<VkSubpassDependency> const actual = createRenderPass(k).dependencies;
        ASSERT_EQ(actual.size(), expected.size());
        for (size_t i = 0; i < actual.size(); i++) {
            EXPECT_EQ(actual[i].srcSubpass, expected[i].srcSubpass);
            EXPECT_EQ(actual[i].dstSubpass, expected[i].dstSubpass);
            EXPECT_EQ(actual[i].srcStageMask, expected[i].srcStageMask);
            EXPECT_EQ(actual[i].dstStageMask, expected[i].dstStageMask);
            EXPECT_EQ(actual[i].srcAccessMask, expected[i].srcAccessMask);
            EXPECT_EQ(actual[i].dstAccessMask, expected[i].dstAccessMask);
            EXPECT_EQ(actual[i].dependencyFlags, expected[i].dependencyFlags);
        }
    }
}

class VulkanRenderPassLayoutTest : public BackendTest {
protected:
    static constexpr uint32_t kSize = 64;

    void SetUp() override {
        SKIP_IF_NOT(Backend::VULKAN, "Image layouts are specific to Vulkan");
        mTracker.emplace();
        DriverApi& api = getDriverApi();
        mSwapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, 0));
        api.makeCurrent(mSwapChain, mSwapChain);
    }

    void TearDown() override {
        flushAndWait();
        mTracker.reset();
    }

    LayoutTracker& tracker() { return *mTracker; }

    Handle<HwTexture> createTexture(TextureFormat format, TextureUsage usage,
            SamplerType target = SamplerType::SAMPLER_2D, uint8_t levels = 1, uint32_t depth = 1,
            uint8_t samples = 1) {
        return addCleanup(getDriverApi().createTexture(target, levels, format, samples, kSize,
                kSize, depth, usage));
    }

    Handle<HwTexture> createColorTexture(SamplerType target = SamplerType::SAMPLER_2D,
            uint8_t levels = 1, uint32_t depth = 1) {
        return createTexture(TextureFormat::RGBA8, TextureUsage::COLOR_ATTACHMENT |
                TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC, target, levels, depth);
    }

    Handle<HwRenderTarget> createRenderTarget(TargetBufferFlags targets, MRT color,
            TargetBufferInfo depth = {}, TargetBufferInfo stencil = {}, uint8_t samples = 1,
            uint32_t size = kSize) {
        return addCleanup(getDriverApi().createRenderTarget(targets, size, size, samples, 1, color,
                depth, stencil));
    }

    static RenderPassParams makePass(TargetBufferFlags clear,
            math::double4 clearColor = { 0.0, 0.0, 0.0, 1.0 }, uint32_t size = kSize) {
        RenderPassParams params = {};
        params.flags.clear = clear;
        params.flags.discardStart = clear;
        params.clearColor = clearColor;
        params.clearDepth = 1.0;
        params.viewport = { 0, 0, size, size };
        return params;
    }

    // Runs a render pass, optionally with a draw call.
    void renderPass(Handle<HwRenderTarget> rt, RenderPassParams const& params,
            PipelineState const* pipeline = nullptr, TrianglePrimitive const* triangle = nullptr) {
        DriverApi& api = getDriverApi();
        api.beginRenderPass(rt, params);
        if (pipeline) {
            api.bindPipeline(*pipeline);
            api.bindRenderPrimitive(triangle->getRenderPrimitive());
            api.draw2(0, 3, 1);
        }
        api.endRenderPass();
    }

    Shader makeShader(std::string const& vertexShader, std::string const& fragmentShader) {
        return Shader(getDriverApi(), *mCleanup, ShaderConfig{
                .vertexShader = vertexShader,
                .fragmentShader = fragmentShader,
                .uniforms = {},
        });
    }

    Shader makeSamplingShader(std::string const& fragmentShader, SamplerType samplerType,
            DescriptorType descriptorType) {
        SamplerInterfaceBlock::SamplerInfo const samplerInfo{ "backend_test", "test_tex", 0,
            samplerType, SamplerFormat::FLOAT, Precision::HIGH, false };
        return Shader(getDriverApi(), *mCleanup, ShaderConfig{
                .vertexShader = kFullscreenVertexShader,
                .fragmentShader = fragmentShader,
                .uniforms = {{ "test_tex", descriptorType, samplerInfo }},
        });
    }

    // Draws a full screen triangle that samples the given texture.
    void sample(Handle<HwTexture> texture, Shader const& shader, Handle<HwRenderTarget> dst,
            TrianglePrimitive const& triangle) {
        DriverApi& api = getDriverApi();
        DescriptorSetHandle const ds = shader.createDescriptorSet(api);
        api.updateDescriptorSetTexture(ds, 0, texture, SamplerParams{
                .filterMag = SamplerMagFilter::NEAREST,
                .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST,
        });
        api.bindDescriptorSet(ds, 0, {});
        PipelineState const ps = makePipeline(shader, triangle);
        renderPass(dst, makePass(TargetBufferFlags::COLOR0), &ps, &triangle);
    }

    static PipelineState makePipeline(Shader const& shader, TrianglePrimitive const& triangle) {
        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        shader.addProgramToPipelineState(ps);
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();
        return ps;
    }

    struct Readback {
        std::vector<uint8_t> pixels;
        bool done = false;

        void expect(uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b) const {
            ASSERT_TRUE(done);
            uint8_t const* p = pixels.data() + (y * kSize + x) * 4;
            EXPECT_EQ(p[0], r) << "x=" << x << " y=" << y;
            EXPECT_EQ(p[1], g) << "x=" << x << " y=" << y;
            EXPECT_EQ(p[2], b) << "x=" << x << " y=" << y;
        }
    };

    void read(Handle<HwRenderTarget> rt, Readback& readback) {
        readback.pixels.assign(kSize * kSize * 4, 0);
        PixelBufferDescriptor descriptor(readback.pixels.data(), readback.pixels.size(),
                PixelDataFormat::RGBA, PixelDataType::UBYTE,
                [](void*, size_t, void* user) { static_cast<Readback*>(user)->done = true; },
                &readback);
        getDriverApi().readPixels(rt, 0, 0, kSize, kSize, std::move(descriptor));
    }

    void runCommands() {
        // executeCommands() blocks if there are no commands.
        getDriverApi().tick();
        executeCommands();
    }

    // Leaves some subresources of a texture in the given layout, as a transfer would.
    void setLayout(Handle<HwTexture> texture, VulkanLayout layout, uint32_t level = 0,
            uint32_t layer = 0) {
        runCommands();
        auto vkTexture = Peer::texture(getDriver(), texture);
        vkTexture->transitionLayout(&Peer::commands(getDriver()),
                { vkTexture->getImageAspect(), level, 1, layer, 1 }, layout);
    }

    // Runs the pending commands, and then forgets about the ones recorded so far.
    void resetTracker() {
        runCommands();
        tracker().reset();
    }

    VkImage getImage(Handle<HwTexture> texture) {
        runCommands();
        return Peer::texture(getDriver(), texture)->getVkImage();
    }

    Handle<HwSwapChain> mSwapChain;

private:
    std::optional<LayoutTracker> mTracker;
};

// Renders to sampleable color and depth textures, then loads both. The render passes must do all
// the transitions, without any barrier.
TEST_F(VulkanRenderPassLayoutTest, SampleableTargetsNeedNoBarrier) {
    DriverApi& api = getDriverApi();
    TrianglePrimitive triangle(api);
    Shader const shader = makeShader(kCenterVertexShader, kGreenFragmentShader);
    PipelineState const ps = makePipeline(shader, triangle);

    auto const color = createColorTexture();
    auto const depth = createTexture(TextureFormat::DEPTH32F,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE);
    constexpr TargetBufferFlags COLOR_DEPTH = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
    auto const rt = createRenderTarget(COLOR_DEPTH, {{ color }}, { depth });
    resetTracker();

    Readback readback;
    {
        RenderFrame const frame(api);
        renderPass(rt, makePass(COLOR_DEPTH, { 1.0, 0.0, 0.0, 1.0 }));
        renderPass(rt, makePass(TargetBufferFlags::NONE), &ps, &triangle);
        runCommands();
        EXPECT_TRUE(tracker().barrierCalls.empty());
        EXPECT_EQ(tracker().getLayout(getImage(color), 0, 0), SHADER_READ);
        EXPECT_EQ(tracker().getLayout(getImage(depth), 0, 0), DEPTH_SAMPLER);

        read(rt, readback);
        api.commit(mSwapChain);
    }
    flushAndWait();

    ASSERT_EQ(tracker().passes.size(), 2u);
    ASSERT_EQ(tracker().passes[0].attachments.size(), 2u);
    expectLayouts(tracker().passes[0].attachments[0], UNDEFINED, SHADER_READ);
    expectLayouts(tracker().passes[0].attachments[1], UNDEFINED, DEPTH_SAMPLER);
    ASSERT_EQ(tracker().passes[1].attachments.size(), 2u);
    expectLayouts(tracker().passes[1].attachments[0], SHADER_READ, SHADER_READ);
    expectLayouts(tracker().passes[1].attachments[1], DEPTH_SAMPLER, DEPTH_SAMPLER);

    readback.expect(0, 0, 255, 0, 0);
    readback.expect(kSize / 2, kSize / 2, 0, 255, 0);
}

// Attachments that can't be sampled must stay in their attachment layout between render passes.
TEST_F(VulkanRenderPassLayoutTest, NonSampleableTargetsStayInAttachmentLayout) {
    DriverApi& api = getDriverApi();
    auto const color = createTexture(TextureFormat::RGBA8,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC);
    auto const depth = createTexture(TextureFormat::DEPTH32F, TextureUsage::DEPTH_ATTACHMENT);
    constexpr TargetBufferFlags COLOR_DEPTH = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
    auto const rt = createRenderTarget(COLOR_DEPTH, {{ color }}, { depth });
    resetTracker();
    {
        RenderFrame const frame(api);
        renderPass(rt, makePass(COLOR_DEPTH));
        renderPass(rt, makePass(TargetBufferFlags::NONE));
        api.commit(mSwapChain);
    }
    flushAndWait();

    EXPECT_TRUE(tracker().barrierCalls.empty());
    ASSERT_EQ(tracker().passes.size(), 2u);
    expectLayouts(tracker().passes[0].attachments[0], UNDEFINED, COLOR);
    expectLayouts(tracker().passes[0].attachments[1], UNDEFINED, DEPTH_STENCIL);
    expectLayouts(tracker().passes[1].attachments[0], COLOR, COLOR);
    expectLayouts(tracker().passes[1].attachments[1], DEPTH_STENCIL, DEPTH_STENCIL);
}

// Render targets created with a layer count of 0 still have one layer.
TEST_F(VulkanRenderPassLayoutTest, LayerCountOfZeroMeansOneLayer) {
    DriverApi& api = getDriverApi();
    auto const color = createColorTexture();
    auto const rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kSize, kSize, 1,
            /* layerCount */ 0, {{ color }}, {}, {}));
    {
        RenderFrame const frame(api);
        setLayout(color, VulkanLayout::TRANSFER_SRC);
        resetTracker();
        renderPass(rt, makePass(TargetBufferFlags::NONE));
        runCommands();
        ASSERT_EQ(tracker().barrierCalls.size(), 1u);
        EXPECT_EQ(tracker().barrierCalls[0].images[0].subresourceRange.layerCount, 1u);
        EXPECT_EQ(Peer::texture(getDriver(), color)->getLayout(0, 0), VulkanLayout::FRAG_READ);
        api.commit(mSwapChain);
    }
}

// Renders with MSAA to single-sampled textures. The multisampled sidecars are attached instead of
// the textures, except for the color texture that is resolved into.
TEST_F(VulkanRenderPassLayoutTest, MsaaSidecars) {
    DriverApi& api = getDriverApi();
    TrianglePrimitive triangle(api);
    Shader const shader = makeShader(kFullscreenVertexShader, kGreenFragmentShader);
    PipelineState const ps = makePipeline(shader, triangle);

    auto const color = createColorTexture();
    auto const depth = createTexture(TextureFormat::DEPTH32F,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE);
    constexpr TargetBufferFlags COLOR_DEPTH = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
    auto const rt = createRenderTarget(COLOR_DEPTH, {{ color }}, { depth }, {}, /* samples */ 4);
    resetTracker();

    Readback readback;
    {
        RenderFrame const frame(api);

        // Nothing has been rendered yet, so loading the sidecars requires barriers.
        renderPass(rt, makePass(TargetBufferFlags::NONE));
        runCommands();
        ASSERT_EQ(tracker().barrierCalls.size(), 1u);
        ASSERT_EQ(tracker().barrierCalls[0].images.size(), 2u);
        EXPECT_EQ(tracker().barrierCalls[0].images[0].newLayout, COLOR);
        EXPECT_EQ(tracker().barrierCalls[0].images[1].newLayout, DEPTH_STENCIL);

        renderPass(rt, makePass(COLOR_DEPTH, { 1.0, 0.0, 0.0, 1.0 }), &ps, &triangle);
        runCommands();
        EXPECT_EQ(tracker().barrierCalls.size(), 1u);
        EXPECT_EQ(Peer::texture(getDriver(), color)->getLayout(0, 0), VulkanLayout::FRAG_READ);
        EXPECT_EQ(Peer::texture(getDriver(), depth)->getLayout(0, 0), VulkanLayout::DEPTH_SAMPLER);

        // The texture that is resolved into was last used by a transfer.
        setLayout(color, VulkanLayout::TRANSFER_SRC);
        tracker().barrierCalls.clear();
        renderPass(rt, makePass(COLOR_DEPTH), &ps, &triangle);
        runCommands();
        ASSERT_EQ(tracker().barrierCalls.size(), 1u);
        ASSERT_EQ(tracker().barrierCalls[0].images.size(), 1u);
        EXPECT_EQ(tracker().barrierCalls[0].images[0].image, getImage(color));

        read(rt, readback);
        api.commit(mSwapChain);
    }
    flushAndWait();

    ASSERT_EQ(tracker().passes.size(), 3u);
    ASSERT_EQ(tracker().passes[0].attachments.size(), 3u);
    expectLayouts(tracker().passes[0].attachments[0], COLOR, COLOR);
    expectLayouts(tracker().passes[0].attachments[1], UNDEFINED, SHADER_READ);
    expectLayouts(tracker().passes[0].attachments[2], DEPTH_STENCIL, DEPTH_STENCIL);
    ASSERT_EQ(tracker().passes[1].attachments.size(), 3u);
    expectLayouts(tracker().passes[1].attachments[0], UNDEFINED, COLOR);
    expectLayouts(tracker().passes[1].attachments[1], UNDEFINED, SHADER_READ);
    expectLayouts(tracker().passes[1].attachments[2], UNDEFINED, DEPTH_STENCIL);
    readback.expect(0, 0, 0, 255, 0);
}

// Renders to multisampled textures. They are attached directly, so each of them must be
// transitioned exactly once.
TEST_F(VulkanRenderPassLayoutTest, MsaaTextures) {
    DriverApi& api = getDriverApi();
    constexpr uint8_t SAMPLES = 4;
    auto const color = createTexture(TextureFormat::RGBA8,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC,
            SamplerType::SAMPLER_2D, 1, 1, SAMPLES);
    auto const depth = createTexture(TextureFormat::DEPTH32F,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC,
            SamplerType::SAMPLER_2D, 1, 1, SAMPLES);
    constexpr TargetBufferFlags COLOR_DEPTH = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
    auto const rt = createRenderTarget(COLOR_DEPTH, {{ color }}, { depth }, {}, SAMPLES);
    {
        RenderFrame const frame(api);
        setLayout(color, VulkanLayout::TRANSFER_SRC);
        setLayout(depth, VulkanLayout::TRANSFER_SRC);
        resetTracker();
        renderPass(rt, makePass(COLOR_DEPTH));
        runCommands();
        ASSERT_EQ(tracker().barrierCalls.size(), 1u);
        ASSERT_EQ(tracker().barrierCalls[0].images.size(), 2u);
        EXPECT_EQ(tracker().barrierCalls[0].images[0].image, getImage(color));
        EXPECT_EQ(tracker().barrierCalls[0].images[1].image, getImage(depth));

        renderPass(rt, makePass(TargetBufferFlags::NONE));
        runCommands();
        EXPECT_EQ(tracker().barrierCalls.size(), 1u);
        api.commit(mSwapChain);
    }

    ASSERT_EQ(tracker().passes.size(), 2u);
    ASSERT_EQ(tracker().passes[0].attachments.size(), 2u);
    expectLayouts(tracker().passes[0].attachments[0], UNDEFINED, SHADER_READ);
    expectLayouts(tracker().passes[0].attachments[1], UNDEFINED, DEPTH_SAMPLER);
    ASSERT_EQ(tracker().passes[1].attachments.size(), 2u);
    expectLayouts(tracker().passes[1].attachments[0], SHADER_READ, SHADER_READ);
    expectLayouts(tracker().passes[1].attachments[1], DEPTH_SAMPLER, DEPTH_SAMPLER);
}

// The levels of a texture share the first level of its multisampled sidecar, which smaller levels
// do not cover.
TEST_F(VulkanRenderPassLayoutTest, ClearingMsaaMipLevelPreservesRestOfSidecar) {
    DriverApi& api = getDriverApi();
    auto const color = createColorTexture(SamplerType::SAMPLER_2D, 2);
    auto const depth = createTexture(TextureFormat::DEPTH32F, TextureUsage::DEPTH_ATTACHMENT,
            SamplerType::SAMPLER_2D, 2);
    struct Case {
        TargetBufferFlags targets;
        MRT level0;
        MRT level1;
        TargetBufferInfo depth0;
        TargetBufferInfo depth1;
    };
    Case const cases[] = {
        { TargetBufferFlags::COLOR0, {{ color, 0 }}, {{ color, 1 }}, {}, {} },
        { TargetBufferFlags::DEPTH, {}, {}, { depth, 0 }, { depth, 1 } },
    };
    for (Case const& c : cases) {
        auto const rt0 = createRenderTarget(c.targets, c.level0, c.depth0, {}, /* samples */ 4);
        auto const rt1 = createRenderTarget(c.targets, c.level1, c.depth1, {}, /* samples */ 4,
                kSize >> 1);
        {
            RenderFrame const frame(api);
            renderPass(rt0, makePass(c.targets));
            resetTracker();
            renderPass(rt1, makePass(c.targets, {}, kSize >> 1));
            runCommands();
            EXPECT_EQ(tracker().discardCount, 0u);
            api.commit(mSwapChain);
        }
        ASSERT_EQ(tracker().passes.size(), 1u);
        VkAttachmentDescription const& sidecar = tracker().passes[0].attachments[0];
        EXPECT_EQ(sidecar.initialLayout, sidecar.finalLayout);
    }
}

// Renders to (level 2, layer 1) and (level 1, layer 2) of a texture array. Only the former was last
// used by a transfer, which the render pass does not wait for.
TEST_F(VulkanRenderPassLayoutTest, MipLevelsAndLayersAreTrackedSeparately) {
    DriverApi& api = getDriverApi();
    TrianglePrimitive triangle(api);
    Shader const sampleShader = makeSamplingShader(kSampleArrayFragmentShader,
            SamplerType::SAMPLER_2D_ARRAY, DescriptorType::SAMPLER_2D_ARRAY_FLOAT);

    auto const array = createColorTexture(SamplerType::SAMPLER_2D_ARRAY, 4, 4);
    auto const rtLevel2 = createRenderTarget(TargetBufferFlags::COLOR0, {{ array, 2, 1 }}, {}, {},
            1, kSize >> 2);
    auto const rtLevel1 = createRenderTarget(TargetBufferFlags::COLOR0, {{ array, 1, 2 }}, {}, {},
            1, kSize >> 1);
    auto const dst = createColorTexture();
    auto const dstRt = createRenderTarget(TargetBufferFlags::COLOR0, {{ dst }});
    auto const clearLevel2 =
            makePass(TargetBufferFlags::COLOR0, { 1.0, 0.0, 0.0, 1.0 }, kSize >> 2);
    auto const clearLevel1 =
            makePass(TargetBufferFlags::COLOR0, { 0.0, 0.0, 1.0, 1.0 }, kSize >> 1);

    Readback readback;
    {
        RenderFrame const frame(api);
        setLayout(array, VulkanLayout::TRANSFER_DST, /* level */ 2, /* layer */ 1);
        resetTracker();

        renderPass(rtLevel1, clearLevel1);
        runCommands();
        EXPECT_TRUE(tracker().barrierCalls.empty());

        renderPass(rtLevel2, clearLevel2);
        runCommands();
        ASSERT_EQ(tracker().barrierCalls.size(), 1u);
        ASSERT_EQ(tracker().barrierCalls[0].images.size(), 1u);
        VkImageMemoryBarrier const& barrier = tracker().barrierCalls[0].images[0];
        EXPECT_EQ(barrier.oldLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        EXPECT_EQ(barrier.subresourceRange.baseMipLevel, 2u);
        EXPECT_EQ(barrier.subresourceRange.baseArrayLayer, 1u);

        // The render passes left both of them ready to be sampled or loaded.
        tracker().reset();
        renderPass(rtLevel2, makePass(TargetBufferFlags::NONE, {}, kSize >> 2));
        renderPass(rtLevel1, makePass(TargetBufferFlags::NONE, {}, kSize >> 1));
        sample(array, sampleShader, dstRt, triangle);
        runCommands();
        EXPECT_TRUE(tracker().barrierCalls.empty());
        VkImage const image = getImage(array);
        for (uint32_t layer = 0; layer < 4; layer++) {
            for (uint32_t level = 0; level < 4; level++) {
                EXPECT_EQ(tracker().getLayout(image, layer, level), SHADER_READ);
            }
        }

        read(dstRt, readback);
        api.commit(mSwapChain);
    }
    flushAndWait();

    readback.expect(0, 0, 255, 0, 0);
    readback.expect(kSize - 1, 0, 0, 0, 255);
}

// The external dependencies of a render pass do not wait for transfers, so attachments that were
// last used by one need a barrier even if they are discarded. All of them must share a single call.
// They do wait for shaders, so attachments that were last sampled need no barrier.
TEST_F(VulkanRenderPassLayoutTest, AttachmentsUsedByTransfersShareOneBarrierCall) {
    DriverApi& api = getDriverApi();
    std::array<Handle<HwTexture>, 3> const colors = { createColorTexture(), createColorTexture(),
        createColorTexture() };
    auto const depth = createTexture(TextureFormat::DEPTH32F,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC);
    constexpr TargetBufferFlags ALL = TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1 |
            TargetBufferFlags::COLOR2 | TargetBufferFlags::DEPTH;
    auto const rt = createRenderTarget(ALL, {{ colors[0] }, { colors[1] }, { colors[2] }},
            { depth });

    struct Case {
        TargetBufferFlags clear;
        VkImageLayout colorLayout;
        VkImageLayout depthLayout;
        VkPipelineStageFlags dstStages;
    };
    Case const cases[] = {
        { ALL, COLOR, DEPTH_STENCIL, COLOR_STAGE | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT },
        { TargetBufferFlags::NONE, SHADER_READ, DEPTH_SAMPLER, FRAGMENT_SHADER_STAGE },
    };
    for (Case const& c : cases) {
        RenderFrame const frame(api);
        setLayout(colors[0], VulkanLayout::TRANSFER_SRC);
        setLayout(colors[1], VulkanLayout::VERT_READ);
        setLayout(colors[2], VulkanLayout::TRANSFER_SRC);
        setLayout(depth, VulkanLayout::TRANSFER_SRC);
        resetTracker();

        renderPass(rt, makePass(c.clear));
        runCommands();
        ASSERT_EQ(tracker().barrierCalls.size(), 1u);
        BarrierCall const& call = tracker().barrierCalls[0];
        EXPECT_EQ(call.srcStages, VkPipelineStageFlags(VK_PIPELINE_STAGE_TRANSFER_BIT));
        EXPECT_EQ(call.dstStages, c.dstStages);
        ASSERT_EQ(call.images.size(), 3u);
        EXPECT_EQ(call.images[0].image, getImage(colors[0]));
        EXPECT_EQ(call.images[0].newLayout, c.colorLayout);
        EXPECT_EQ(call.images[1].image, getImage(colors[2]));
        EXPECT_EQ(call.images[1].newLayout, c.colorLayout);
        EXPECT_EQ(call.images[2].image, getImage(depth));
        EXPECT_EQ(call.images[2].newLayout, c.depthLayout);

        api.commit(mSwapChain);
    }
}

// Transitioning subresources that are in different layouts must transition all of them, and with a
// single call.
TEST_F(VulkanRenderPassLayoutTest, TransitionOfMixedLayoutsCoversEverySlice) {
    DriverApi& api = getDriverApi();
    auto const array = createColorTexture(SamplerType::SAMPLER_2D_ARRAY, 2, 4);
    {
        RenderFrame const frame(api);
        setLayout(array, VulkanLayout::COLOR_ATTACHMENT, /* level */ 1, /* layer */ 1);
        setLayout(array, VulkanLayout::TRANSFER_SRC, /* level */ 0, /* layer */ 2);
        resetTracker();

        auto texture = Peer::texture(getDriver(), array);
        EXPECT_TRUE(texture->transitionLayout(&Peer::commands(getDriver()),
                texture->getPrimaryViewRange(), VulkanLayout::TRANSFER_SRC));
        ASSERT_EQ(tracker().barrierCalls.size(), 1u);
        EXPECT_EQ(tracker().barrierCalls[0].images.size(), 7u);
        for (uint32_t layer = 0; layer < 4; layer++) {
            for (uint32_t level = 0; level < 2; level++) {
                EXPECT_EQ(tracker().getLayout(texture->getVkImage(), layer, level),
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                EXPECT_EQ(texture->getLayout(layer, level), VulkanLayout::TRANSFER_SRC);
            }
        }
        api.commit(mSwapChain);
    }
}

// Writes to the stencil, then clears the depth only. The layout must not discard the stencil, which
// masks the draw call of the second pass.
TEST_F(VulkanRenderPassLayoutTest, ClearingDepthPreservesStencil) {
    DriverApi& api = getDriverApi();
    TextureFormat const format = api.isRenderTargetFormatSupported(TextureFormat::DEPTH24_STENCIL8)
            ? TextureFormat::DEPTH24_STENCIL8
            : TextureFormat::DEPTH32F_STENCIL8;
    TrianglePrimitive triangle(api);
    Shader const centerShader = makeShader(kCenterVertexShader, kGreenFragmentShader);
    Shader const fullscreenShader = makeShader(kFullscreenVertexShader, kGreenFragmentShader);

    PipelineState writeStencil = makePipeline(centerShader, triangle);
    writeStencil.rasterState.colorWrite = false;
    writeStencil.stencilState.stencilWrite = true;
    writeStencil.stencilState.front.stencilOpDepthStencilPass = StencilOperation::INCR;
    writeStencil.stencilState.back.stencilOpDepthStencilPass = StencilOperation::INCR;
    PipelineState testStencil = makePipeline(fullscreenShader, triangle);
    testStencil.rasterState.depthFunc = RasterState::DepthFunc::L;
    testStencil.stencilState.front.stencilFunc = StencilState::StencilFunction::E;
    testStencil.stencilState.back.stencilFunc = StencilState::StencilFunction::E;

    auto const color = createColorTexture();
    // BLIT_SRC prevents the texture from being transient, in which case it would not be stored.
    auto const depthStencil = createTexture(format, TextureUsage::DEPTH_ATTACHMENT |
            TextureUsage::STENCIL_ATTACHMENT | TextureUsage::BLIT_SRC);
    constexpr TargetBufferFlags COLOR_DEPTH = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
    auto const rt = createRenderTarget(COLOR_DEPTH | TargetBufferFlags::STENCIL, {{ color }},
            { depthStencil }, { depthStencil });
    resetTracker();

    Readback readback;
    {
        RenderFrame const frame(api);
        renderPass(rt, makePass(COLOR_DEPTH | TargetBufferFlags::STENCIL), &writeStencil,
                &triangle);
        renderPass(rt, makePass(COLOR_DEPTH, { 1.0, 0.0, 0.0, 1.0 }), &testStencil, &triangle);
        read(rt, readback);
        api.commit(mSwapChain);
    }
    flushAndWait();

    ASSERT_EQ(tracker().passes.size(), 2u);
    expectLayouts(tracker().passes[0].attachments[1], UNDEFINED, DEPTH_STENCIL);
    EXPECT_EQ(tracker().passes[0].attachments[1].stencilStoreOp, VK_ATTACHMENT_STORE_OP_STORE);
    expectLayouts(tracker().passes[1].attachments[1], DEPTH_STENCIL, DEPTH_STENCIL);
    EXPECT_EQ(tracker().passes[1].attachments[1].loadOp, VK_ATTACHMENT_LOAD_OP_CLEAR);
    EXPECT_EQ(tracker().passes[1].attachments[1].stencilLoadOp, VK_ATTACHMENT_LOAD_OP_LOAD);

    readback.expect(0, 0, 0, 255, 0);
    readback.expect(kSize / 2, kSize / 2, 255, 0, 0);
}

// The slices of a 3D image are transitioned together, so clearing one must not discard the others.
TEST_F(VulkanRenderPassLayoutTest, ClearingSliceOf3DTexturePreservesOtherSlices) {
    if (!Peer::context(getDriver()).isImageView2DOn3DImageSupported()) {
        GTEST_SKIP() << "This device can't render to the slices of 3D images";
    }
    DriverApi& api = getDriverApi();
    constexpr uint16_t SLICE_COUNT = 4;
    TrianglePrimitive triangle(api);
    Shader const sampleShader = makeSamplingShader(kSampleSlicesFragmentShader,
            SamplerType::SAMPLER_3D, DescriptorType::SAMPLER_3D_FLOAT);

    auto const volume = createColorTexture(SamplerType::SAMPLER_3D, 1, SLICE_COUNT);
    auto const dst = createColorTexture();
    auto const dstRt = createRenderTarget(TargetBufferFlags::COLOR0, {{ dst }});
    resetTracker();

    Readback readback;
    {
        RenderFrame const frame(api);
        for (uint16_t i = 0; i < SLICE_COUNT; i++) {
            uint16_t const slice = SLICE_COUNT - 1 - i;
            auto const rt = createRenderTarget(TargetBufferFlags::COLOR0, {{ volume, 0, slice }});
            renderPass(rt, makePass(TargetBufferFlags::COLOR0,
                    { slice & 1 ? 1.0 : 0.0, slice & 2 ? 1.0 : 0.0, 1.0, 1.0 }));
        }
        runCommands();
        EXPECT_TRUE(tracker().barrierCalls.empty());
        EXPECT_EQ(tracker().discardCount, 0u);

        // Slices are looked up as if they were layers by the code that reads them back.
        auto texture = Peer::texture(getDriver(), volume);
        for (uint32_t slice = 0; slice < SLICE_COUNT; slice++) {
            EXPECT_EQ(texture->getLayout(slice, 0), VulkanLayout::FRAG_READ);
        }

        sample(volume, sampleShader, dstRt, triangle);
        read(dstRt, readback);
        api.commit(mSwapChain);
    }
    flushAndWait();

    for (uint32_t slice = 0; slice < SLICE_COUNT; slice++) {
        readback.expect(slice * (kSize / SLICE_COUNT), 0, slice & 1 ? 255 : 0, slice & 2 ? 255 : 0,
                255);
    }
}

// A render target can be smaller than its attachments, whose contents must then be preserved
// outside of it. This applies to the textures that are resolved into as well.
TEST_F(VulkanRenderPassLayoutTest, ClearingSmallRenderTargetPreservesRestOfAttachments) {
    DriverApi& api = getDriverApi();
    constexpr TargetBufferFlags COLOR_DEPTH = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
    for (uint8_t const samples : { 1, 4 }) {
        auto const color = createColorTexture();
        auto const depth = createTexture(TextureFormat::DEPTH32F, TextureUsage::DEPTH_ATTACHMENT);
        auto const fullRt = createRenderTarget(TargetBufferFlags::COLOR0, {{ color }});
        auto const smallRt = createRenderTarget(COLOR_DEPTH, {{ color }}, { depth }, {}, samples,
                kSize / 2);
        auto const smallDepthRt = createRenderTarget(TargetBufferFlags::DEPTH, {}, { depth }, {},
                samples, kSize / 2);
        Readback readback;
        {
            RenderFrame const frame(api);
            renderPass(fullRt, makePass(TargetBufferFlags::COLOR0, { 0.0, 1.0, 0.0, 1.0 }));
            resetTracker();
            renderPass(smallRt, makePass(COLOR_DEPTH, { 1.0, 0.0, 0.0, 1.0 }, kSize / 2));
            renderPass(smallDepthRt, makePass(TargetBufferFlags::DEPTH, {}, kSize / 2));
            runCommands();
            EXPECT_EQ(tracker().discardCount, 0u);
            read(fullRt, readback);
            api.commit(mSwapChain);
        }
        flushAndWait();

        ASSERT_EQ(tracker().passes.size(), 2u);
        for (RenderPassInfo const& pass : tracker().passes) {
            for (VkAttachmentDescription const& attachment : pass.attachments) {
                EXPECT_EQ(attachment.initialLayout, attachment.finalLayout);
            }
        }
        // The last column is outside of the small render target.
        readback.expect(kSize - 1, 0, 0, 255, 0);
        readback.expect(kSize - 1, kSize - 1, 0, 255, 0);
        size_t redCount = 0;
        for (size_t i = 0; i < readback.pixels.size(); i += 4) {
            redCount += readback.pixels[i] == 255 ? 1 : 0;
        }
        EXPECT_EQ(redCount, (kSize / 2) * (kSize / 2));
    }
}

// Several views can render to the swap chain, which must stay in its attachment layout until it is
// presented. Command buffers must retain its images, since they can be replaced at any time.
TEST_F(VulkanRenderPassLayoutTest, SwapChainStaysInAttachmentLayout) {
    DriverApi& api = getDriverApi();
    TrianglePrimitive triangle(api);
    Shader const shader = makeShader(kCenterVertexShader, kGreenFragmentShader);
    PipelineState const ps = makePipeline(shader, triangle);
    auto const rt = addCleanup(api.createDefaultRenderTarget());
    constexpr TargetBufferFlags COLOR_DEPTH = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;

    // Render enough frames to use every image of the swap chain more than once.
    for (int i = 0; i < 8; i++) {
        Readback readback;
        {
            RenderFrame const frame(api);
            api.makeCurrent(mSwapChain, mSwapChain);
            resetTracker();

            renderPass(rt, makePass(COLOR_DEPTH, { 1.0, 0.0, 0.0, 1.0 }));
            runCommands();
            VulkanSwapChain const& swapChain = Peer::swapChain(getDriver());
            uint32_t const colorCount = swapChain.getCurrentColor()->getCount();
            uint32_t const depthCount = swapChain.getDepth()->getCount();

            renderPass(rt, makePass(TargetBufferFlags::DEPTH), &ps, &triangle);
            runCommands();
            EXPECT_GT(swapChain.getCurrentColor()->getCount(), colorCount);
            EXPECT_GT(swapChain.getDepth()->getCount(), depthCount);

            EXPECT_TRUE(tracker().barrierCalls.empty());
            ASSERT_EQ(tracker().passes.size(), 2u);
            ASSERT_EQ(tracker().passes[0].attachments.size(), 2u);
            expectLayouts(tracker().passes[0].attachments[0], UNDEFINED, COLOR);
            expectLayouts(tracker().passes[0].attachments[1], UNDEFINED, DEPTH_STENCIL);
            expectLayouts(tracker().passes[1].attachments[0], COLOR, COLOR);
            expectLayouts(tracker().passes[1].attachments[1], UNDEFINED, DEPTH_STENCIL);

            read(rt, readback);
            api.commit(mSwapChain);
        }
        flushAndWait();
        readback.expect(0, 0, 255, 0, 0);
        readback.expect(kSize / 2, kSize / 2, 0, 255, 0);
    }
}

} // namespace test
