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

#include "VulkanFboCache.h"

#include "VulkanConstants.h"
#include "VulkanHandles.h"

#include "vulkan/utils/Image.h"

#include <utils/compiler.h>
#include <utils/debug.h>
#include <utils/Panic.h>

#include <cstring>

// If any VkRenderPass or VkFramebuffer is unused for more than TIME_BEFORE_EVICTION frames, it
// is evicted from the cache.
static constexpr uint32_t TIME_BEFORE_EVICTION = FVK_MAX_COMMAND_BUFFERS;

using namespace bluevk;

namespace filament::backend {

bool VulkanFboCache::RenderPassEq::operator()(const RenderPassKey& k1,
        const RenderPassKey& k2) const {
    if (std::memcmp(&k1.base, &k2.base, sizeof(k1.base)) != 0) return false;
    if (k1.clear != k2.clear) return false;
    if (k1.discardStart != k2.discardStart) return false;
    if (k1.discardEnd != k2.discardEnd) return false;
    if (k1.finalDepthStencilLayout != k2.finalDepthStencilLayout) return false;
    if (k1.usesLazilyAllocatedMemory != k2.usesLazilyAllocatedMemory) return false;
    if (k1.sampleableColorMask != k2.sampleableColorMask) return false;
    if (k1.partialCoverage != k2.partialCoverage) return false;
    return true;
}

VulkanFboCache::AttachmentLayouts VulkanFboCache::getColorLayouts(RenderPassKey const& key,
        uint32_t const index) noexcept {
    TargetBufferFlags const flag = getTargetBufferFlagsAt(index);
    // Shaders sample the resolved attachment instead, if there is one.
    bool const sampleable =
            (key.sampleableColorMask & ~key.base.needsResolveMask & (1u << index)) != 0;
    bool const discard = !key.partialCoverage && any((key.clear | key.discardStart) & flag);
    VulkanLayout const layout =
            sampleable ? VulkanLayout::FRAG_READ : VulkanLayout::COLOR_ATTACHMENT;
    return { discard ? VulkanLayout::UNDEFINED : layout, layout };
}

VulkanFboCache::AttachmentLayouts VulkanFboCache::getResolveLayouts(RenderPassKey const& key,
        uint32_t const index) noexcept {
    bool const sampleable = (key.sampleableColorMask & (1u << index)) != 0;
    VulkanLayout const layout =
            sampleable ? VulkanLayout::FRAG_READ : VulkanLayout::COLOR_ATTACHMENT;
    // Resolve attachments are never loaded.
    return { key.partialCoverage ? layout : VulkanLayout::UNDEFINED, layout };
}

VulkanFboCache::AttachmentLayouts VulkanFboCache::getDepthStencilLayouts(
        RenderPassKey const& key) noexcept {
    bool const hasDepth = fvkutils::isVkDepthFormat(key.base.depthStencilFormat);
    bool const hasStencil = fvkutils::isVkStencilFormat(key.base.depthStencilFormat);
    TargetBufferFlags const discarded = key.clear | key.discardStart;
    // Depth and stencil share the same layout, so one can only be discarded with the other.
    bool const discard = !key.partialCoverage &&
            (!hasDepth || any(discarded & TargetBufferFlags::DEPTH)) &&
            (!hasStencil || any(discarded & TargetBufferFlags::STENCIL));
    VulkanLayout const layout = key.finalDepthStencilLayout;
    return { discard ? VulkanLayout::UNDEFINED : layout, layout };
}

bool VulkanFboCache::FboKeyEqualFn::operator()(const FboKey& k1, const FboKey& k2) const {
    return std::memcmp(&k1, &k2, sizeof(k1)) == 0;
}

VulkanFboCache::VulkanFboCache(VkDevice device, uint32_t timeBeforeEvictionFbo)
        : mDevice(device),
          mTimeBeforeEvictionFbo(timeBeforeEvictionFbo) {}

VulkanFboCache::~VulkanFboCache() {
    FILAMENT_CHECK_POSTCONDITION(mFramebufferCache.empty() && mRenderPassCache.empty())
            << "Please explicitly call terminate() while the VkDevice is still alive.";
}

fvkmemory::resource_ptr<VulkanFramebuffer> VulkanFboCache::getFramebuffer(
        fvkmemory::resource_ptr<VulkanRenderTarget> const& renderTarget,
        fvkmemory::resource_ptr<VulkanRenderPass> const& renderPass,
        fvkmemory::ResourceManager* resManager) noexcept {
    FboAttachments const& attachments = renderTarget->getFboAttachments();
    FboKey const key{
        .compatibleRenderPassHash = renderPass->getCompatibleHash(),
        .attachments = attachments,
    };
    FboMap::iterator iter = mFramebufferCache.find(key);
    if (UTILS_LIKELY(iter != mFramebufferCache.end())) {
        iter.value().timestamp = mCurrentTime;
        return iter->second.handle;
    }

    fvkmemory::resource_ptr<VulkanFramebuffer> fbh =
            createFramebuffer(attachments, renderPass, resManager, renderTarget);
    mFramebufferCache[key] = { fbh, mCurrentTime };
    return fbh;
}

fvkmemory::resource_ptr<VulkanFramebuffer> VulkanFboCache::createFramebuffer(
        FboAttachments const& fboAttachments,
        fvkmemory::resource_ptr<VulkanRenderPass> const& renderPass,
        fvkmemory::ResourceManager* resManager,
        fvkmemory::resource_ptr<VulkanRenderTarget> renderTarget) const {
    // The attachment list contains: Color Attachments, Resolve Attachments, and Depth Attachment.
    // For simplicity, create an array that can hold the maximum possible number of attachments.
    // Note that this needs to have the same ordering as the corollary array in getRenderPass.
    VkImageView attachments[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT + MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT + 1];
    uint32_t attachmentCount = 0;
    for (VkImageView attachment : fboAttachments.color) {
        if (attachment) {
            attachments[attachmentCount++] = attachment;
        }
    }
    for (VkImageView attachment : fboAttachments.resolve) {
        if (attachment) {
            attachments[attachmentCount++] = attachment;
        }
    }
    if (fboAttachments.depthStencil) {
        attachments[attachmentCount++] = fboAttachments.depthStencil;
    }

    #if FVK_ENABLED(FVK_DEBUG_FBO_CACHE)
    FVK_LOGD << "Creating framebuffer " << fboAttachments.width << "x" << fboAttachments.height << " "
        << "for render pass " << renderPass->getVkRenderPass() << ", "
        << "depth = " << (fboAttachments.depthStencil ? 1 : 0) << ", "
        << "attachmentCount = " << attachmentCount;
    #endif

    VkFramebufferCreateInfo info {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = renderPass->getVkRenderPass(),
        .attachmentCount = attachmentCount,
        .pAttachments = attachments,
        .width = fboAttachments.width,
        .height = fboAttachments.height,
        .layers = fboAttachments.layers,
    };
    VkFramebuffer framebuffer;
    VkResult error = vkCreateFramebuffer(mDevice, &info, VKALLOC, &framebuffer);
    FILAMENT_CHECK_POSTCONDITION(error == VK_SUCCESS) << "Unable to create framebuffer."
                                                     << " error=" << static_cast<int32_t>(error);
    return fvkmemory::resource_ptr<VulkanFramebuffer>::construct(resManager, mDevice, framebuffer,
            renderTarget);
}

fvkmemory::resource_ptr<VulkanRenderPass> VulkanFboCache::getRenderPass(
        RenderPassKey const& config, fvkmemory::ResourceManager* resManager) noexcept {
    auto iter = mRenderPassCache.find(config);
    if (UTILS_LIKELY(iter != mRenderPassCache.end())) {
        iter.value().timestamp = mRenderPassTime;
        return iter->second.handle;
    }
    const bool hasSubpasses = config.base.subpassMask != 0;

    // Set up some const aliases for terseness.
    const VkAttachmentLoadOp kClear = VK_ATTACHMENT_LOAD_OP_CLEAR;
    const VkAttachmentLoadOp kDontCare = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    const VkAttachmentLoadOp kKeep = VK_ATTACHMENT_LOAD_OP_LOAD;
    const VkAttachmentStoreOp kDisableStore = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    const VkAttachmentStoreOp kEnableStore = VK_ATTACHMENT_STORE_OP_STORE;

    // In Vulkan, the subpass desc specifies the layout to transition to at the start of the render
    // pass, and the attachment description specifies the layout to transition from at the start and
    // the layout to transition to at the end.

    VkAttachmentReference inputAttachmentRef[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT] = {};
    VkAttachmentReference colorAttachmentRefs[2][MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT] = {};
    VkAttachmentReference resolveAttachmentRef[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT] = {};
    VkAttachmentReference depthStencilAttachmentRef = {};

    const bool hasDepth = fvkutils::isVkDepthFormat(config.base.depthStencilFormat);
    const bool hasStencil = fvkutils::isVkStencilFormat(config.base.depthStencilFormat);
    const bool hasDepthOrStencil = hasDepth || hasStencil;

    VkSubpassDescription subpasses[2] = {{
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .pInputAttachments = nullptr,
        .pColorAttachments = colorAttachmentRefs[0],
        .pResolveAttachments = resolveAttachmentRef,
        .pDepthStencilAttachment = hasDepthOrStencil ? &depthStencilAttachmentRef : nullptr
    },
    {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .pInputAttachments = inputAttachmentRef,
        .pColorAttachments = colorAttachmentRefs[1],
        .pResolveAttachments = resolveAttachmentRef,
        .pDepthStencilAttachment = hasDepthOrStencil ? &depthStencilAttachmentRef : nullptr
    }};

    // The attachment list contains: Color Attachments, Resolve Attachments, and Depth/Stencil Attachment.
    // For simplicity, create an array that can hold the maximum possible number of attachments.
    // Note that this needs to have the same ordering as the corollary array in getFramebuffer.
    VkAttachmentDescription attachments[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT + MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT + 1] = {};

    // The external dependencies synchronize the layout transitions, and therefore replace barriers
    // around the render pass. Dependencies are part of what makes render passes compatible, which
    // VkFramebuffers and VkPipelines rely on, so they must be derived from `config.base` only. In
    // particular, they can't depend on whether the attachments are sampleable.
    VkPipelineStageFlags attachmentStages = 0;
    VkAccessFlags attachmentWrites = 0;
    VkAccessFlags attachmentReads = 0;
    for (VkFormat const format: config.base.colorFormat) {
        if (format != VK_FORMAT_UNDEFINED) {
            attachmentStages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            attachmentWrites |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            attachmentReads |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
        }
    }
    if (hasDepthOrStencil) {
        attachmentStages |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        attachmentWrites |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        attachmentReads |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    }

    // Material vertex shaders can sample render targets too.
    constexpr VkPipelineStageFlags samplingStages =
            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;

    // Waits for earlier passes that wrote to the attachments, or sampled them.
    auto const makeIncomingDependency = [&](uint32_t subpass) -> VkSubpassDependency {
        return {
            .srcSubpass = VK_SUBPASS_EXTERNAL,
            .dstSubpass = subpass,
            .srcStageMask = attachmentStages | samplingStages,
            .dstStageMask = attachmentStages,
            .srcAccessMask = attachmentWrites,
            .dstAccessMask = attachmentWrites | attachmentReads,
        };
    };

    VkSubpassDependency dependencies[4];
    uint32_t dependencyCount = 0;
    if (attachmentStages != 0) {
        dependencies[dependencyCount++] = makeIncomingDependency(0);
        if (hasSubpasses) {
            // Attachments that are only used by the second subpass are transitioned right before
            // it.
            dependencies[dependencyCount++] = makeIncomingDependency(1);
        }
        // Makes the attachments available to later passes that sample them.
        dependencies[dependencyCount++] = {
            .srcSubpass = hasSubpasses ? 1u : 0u,
            .dstSubpass = VK_SUBPASS_EXTERNAL,
            .srcStageMask = attachmentStages,
            .dstStageMask = samplingStages,
            .srcAccessMask = attachmentWrites,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        };
    }
    if (hasSubpasses) {
        dependencies[dependencyCount++] = {
            .srcSubpass = 0,
            .dstSubpass = 1,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
        };
    }

    VkRenderPassCreateInfo renderPassInfo {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 0u,
        .pAttachments = attachments,
        .subpassCount = hasSubpasses ? 2u : 1u,
        .pSubpasses = subpasses,
        .dependencyCount = dependencyCount,
        .pDependencies = dependencies
    };

    VkRenderPassMultiviewCreateInfo multiviewCreateInfo = {};
    uint32_t const subpassViewMask = (1 << config.base.viewCount) - 1;
    // Prepare a view mask array for the maximum number of subpasses. All subpasses have all views
    // activated.
    uint32_t const viewMasks[2] = {subpassViewMask, subpassViewMask};
    if (config.base.viewCount > 1) {
        // Fill the multiview create info.
        multiviewCreateInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO;
        multiviewCreateInfo.pNext = nullptr;
        multiviewCreateInfo.subpassCount = hasSubpasses ? 2u : 1u;
        multiviewCreateInfo.pViewMasks = viewMasks;
        multiviewCreateInfo.dependencyCount = 0;
        multiviewCreateInfo.pViewOffsets = nullptr;
        multiviewCreateInfo.correlationMaskCount = 1;
        multiviewCreateInfo.pCorrelationMasks = &subpassViewMask;

        renderPassInfo.pNext = &multiviewCreateInfo;
    }

    int attachmentIndex = 0;

    // Populate the Color Attachments.
    for (int i = 0; i < MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT; i++) {
        if (config.base.colorFormat[i] == VK_FORMAT_UNDEFINED) {
            continue;
        }
        const VkImageLayout subpassLayout = fvkutils::getVkLayout(VulkanLayout::COLOR_ATTACHMENT);
        uint32_t index;

        if (!hasSubpasses) {
            index = subpasses[0].colorAttachmentCount++;
            colorAttachmentRefs[0][index].layout = subpassLayout;
            colorAttachmentRefs[0][index].attachment = attachmentIndex;
        } else {

            // The Driver API consolidates all color attachments from the first and second subpasses
            // into a single list, and uses a bitmask to mark attachments that belong only to the
            // second subpass and should be available as inputs. All color attachments in the first
            // subpass are automatically made available to the second subpass.

            // If there are subpasses, we require the input attachment to be the first attachment.
            // Breaking this assumption would likely require enhancements to the Driver API in order
            // to supply Vulkan with all the information needed.
            assert_invariant(config.base.subpassMask == 1);

            if (config.base.subpassMask & (1 << i)) {
                index = subpasses[0].colorAttachmentCount++;
                colorAttachmentRefs[0][index].layout = subpassLayout;
                colorAttachmentRefs[0][index].attachment = attachmentIndex;

                index = subpasses[1].inputAttachmentCount++;
                inputAttachmentRef[index].layout = subpassLayout;
                inputAttachmentRef[index].attachment = attachmentIndex;
            }

            index = subpasses[1].colorAttachmentCount++;
            colorAttachmentRefs[1][index].layout = subpassLayout;
            colorAttachmentRefs[1][index].attachment = attachmentIndex;
        }

        TargetBufferFlags const flag = TargetBufferFlags(int(TargetBufferFlags::COLOR0) << i);
        bool const clear = any(config.clear & flag);
        bool const discardStart = any(config.discardStart & flag);
        bool const discardEnd = any(config.discardEnd & flag);
        AttachmentLayouts const layouts = getColorLayouts(config, i);

        attachments[attachmentIndex++] = {
            .format = config.base.colorFormat[i],
            .samples = (VkSampleCountFlagBits) config.base.samples,
            .loadOp = clear ? kClear : (discardStart ? kDontCare : kKeep),
            .storeOp = (discardEnd || (config.usesLazilyAllocatedMemory & (1 << i))) ? kDisableStore
                                                                                     : kEnableStore,
            .stencilLoadOp = kDontCare,
            .stencilStoreOp = kDisableStore,
            .initialLayout = fvkutils::getVkLayout(layouts.initialLayout),
            .finalLayout = fvkutils::getVkLayout(layouts.finalLayout),
        };
    }

    // Nulling out the zero-sized lists is necessary to avoid VK_ERROR_OUT_OF_HOST_MEMORY on Adreno.
    if (subpasses[0].colorAttachmentCount == 0) {
        subpasses[0].pColorAttachments = nullptr;
        subpasses[0].pResolveAttachments = nullptr;
        subpasses[1].pColorAttachments = nullptr;
        subpasses[1].pResolveAttachments = nullptr;
    }

    // Populate the Resolve Attachments.
    VkAttachmentReference* pResolveAttachment = resolveAttachmentRef;
    for (int i = 0; i < MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT; i++) {
        if (config.base.colorFormat[i] == VK_FORMAT_UNDEFINED) {
            continue;
        }

        if (!(config.base.needsResolveMask & (1 << i))) {
            pResolveAttachment->attachment = VK_ATTACHMENT_UNUSED;
            ++pResolveAttachment;
            continue;
        }

        pResolveAttachment->attachment = attachmentIndex;
        pResolveAttachment->layout
                = fvkutils::getVkLayout(VulkanLayout::COLOR_ATTACHMENT_RESOLVE);
        ++pResolveAttachment;

        AttachmentLayouts const layouts = getResolveLayouts(config, i);

        attachments[attachmentIndex++] = {
            .format = config.base.colorFormat[i],
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = kDontCare,
            .storeOp = kEnableStore,
            .stencilLoadOp = kDontCare,
            .stencilStoreOp = kDisableStore,
            .initialLayout = fvkutils::getVkLayout(layouts.initialLayout),
            .finalLayout = fvkutils::getVkLayout(layouts.finalLayout),
        };
    }

    // Populate the Depth/Stencil Attachment.
    if (hasDepthOrStencil) {
        const bool clearDepth = any(config.clear & TargetBufferFlags::DEPTH);
        const bool discardStartDepth = any(config.discardStart & TargetBufferFlags::DEPTH);
        const bool discardEndDepth = any(config.discardEnd & TargetBufferFlags::DEPTH);
        const bool clearStencil = any(config.clear & TargetBufferFlags::STENCIL);
        const bool discardStartStencil = any(config.discardStart & TargetBufferFlags::STENCIL);
        const bool discardEndStencil = any(config.discardEnd & TargetBufferFlags::STENCIL);

        AttachmentLayouts const layouts = getDepthStencilLayouts(config);

        depthStencilAttachmentRef.layout = fvkutils::getVkLayout(VulkanLayout::DEPTH_STENCIL_ATTACHMENT);
        depthStencilAttachmentRef.attachment = attachmentIndex;
        attachments[attachmentIndex++] = {
            .format = config.base.depthStencilFormat,
            .samples = (VkSampleCountFlagBits) config.base.samples,
            .loadOp = hasDepth ? (clearDepth ? kClear : (discardStartDepth ? kDontCare : kKeep)) : kDontCare,
            .storeOp = hasDepth ? (discardEndDepth ? kDisableStore : kEnableStore) : kDisableStore,
            .stencilLoadOp = hasStencil ? (clearStencil ? kClear : (discardStartStencil ? kDontCare : kKeep)) : kDontCare,
            .stencilStoreOp = hasStencil ? (discardEndStencil ? kDisableStore : kEnableStore) : kDisableStore,
            .initialLayout = fvkutils::getVkLayout(layouts.initialLayout),
            .finalLayout = fvkutils::getVkLayout(layouts.finalLayout),
        };
    }
    renderPassInfo.attachmentCount = attachmentIndex;

    // Finally, create the VkRenderPass.
    VkRenderPass renderPass;
    VkResult error = vkCreateRenderPass(mDevice, &renderPassInfo, VKALLOC, &renderPass);
    FILAMENT_CHECK_POSTCONDITION(error == VK_SUCCESS) << "Unable to create render pass."
                                                      << " error=" << error;
    uint64_t const compatibleHash = hashCompatibleRenderPass(config.base);
    fvkmemory::resource_ptr<VulkanRenderPass> rph =
            fvkmemory::resource_ptr<VulkanRenderPass>::construct(resManager, mDevice, renderPass,
                    compatibleHash);
    mRenderPassCache[config] = {rph, mRenderPassTime};

#if FVK_ENABLED(FVK_DEBUG_FBO_CACHE)
    FVK_LOGD << "Created render pass " << renderPass << " with ";
    for (int i = 0; i < MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT; ++i) {
        FVK_LOGD << (int) config.base.colorFormat[i] << " ";
    }
    FVK_LOGD << ", "
             << "depth = " << config.base.depthStencilFormat << ", "
             << "finalDepthLayout = " << (int) config.finalDepthStencilLayout << ", "
             << "samples = " << int(config.base.samples) << ", "
             << "needsResolveMask = " << int(config.base.needsResolveMask) << ", "
             << "usesLazilyAllocatedMemory = " << int(config.usesLazilyAllocatedMemory) << ", "
             << "sampleableColorMask = " << int(config.sampleableColorMask) << ", "
             << "partialCoverage = " << int(config.partialCoverage) << ", "
             << "viewCount = " << int(config.base.viewCount) << ", "
             << "colorAttachmentCount[0] = " << subpasses[0].colorAttachmentCount;
#endif

    return rph;
}

void VulkanFboCache::evictAll() noexcept {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("fbocache::evictAll");

    // Only framebuffers are evicted, because they hold references to render targets and their
    // textures. Render passes consume no GPU memory and are left to age out through gc().
    // VulkanPipelineCache keys pipelines on the raw VkRenderPass handle, and gc() expires both on
    // the same schedule. Destroying a render pass here would let the driver reuse its handle for
    // an incompatible render pass while pipelines keyed on the old one are still cached.
    mFramebufferCache.clear();

    FVK_SYSTRACE_END();
}

void VulkanFboCache::terminate() noexcept {
    mFramebufferCache.clear();
    mRenderPassCache.clear();
}

void VulkanFboCache::gcFramebuffers() noexcept {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("fbocache::gcFramebuffers");

    // If this is one of the first few frames, return early to avoid wrapping unsigned integers.
    ++mCurrentTime;

    if (UTILS_UNLIKELY(mCurrentTime > mTimeBeforeEvictionFbo)) {
        const uint32_t evictTimeFbo = mCurrentTime - mTimeBeforeEvictionFbo;
        for (FboMap::iterator iter = mFramebufferCache.begin(); iter != mFramebufferCache.end();) {
            const FboVal fbo = iter->second;
            if (fbo.timestamp < evictTimeFbo && fbo.handle) {
                // erase(iterator) returns the iterator to the next element.
                iter = mFramebufferCache.erase(iter);
            } else {
                ++iter;
            }
        }
    }

    FVK_SYSTRACE_END();
}

// Frees up old framebuffers and render passes, then nulls out their key.  Doesn't bother removing
// the actual map entry since it is fairly small.
void VulkanFboCache::gc() noexcept {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("fbocache::gc");

    gcFramebuffers();

    ++mRenderPassTime;

    if (UTILS_UNLIKELY(mRenderPassTime > TIME_BEFORE_EVICTION)) {
        const uint32_t evictTimeRp = mRenderPassTime - TIME_BEFORE_EVICTION;
        for (RenderPassMap::iterator iter = mRenderPassCache.begin();
                iter != mRenderPassCache.end();) {
            if (iter->second.timestamp < evictTimeRp && iter->second.handle) {
                // erase(iterator) returns the iterator to the next element.
                iter = mRenderPassCache.erase(iter);
            } else {
                ++iter;
            }
        }
    }

    FVK_SYSTRACE_END();
}

} // namespace filament::backend
