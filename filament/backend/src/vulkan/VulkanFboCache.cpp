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
    if (k1.initialDepthStencilLayout != k2.initialDepthStencilLayout) return false;
    if (k1.usesLazilyAllocatedMemory != k2.usesLazilyAllocatedMemory) return false;
    return true;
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
    // pass, and the attachment description specifies the layout to transition to at the end.

    VkAttachmentReference inputAttachmentRef[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT] = {};
    VkAttachmentReference colorAttachmentRefs[2][MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT] = {};
    VkAttachmentReference resolveAttachmentRef[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT] = {};
    VkAttachmentReference depthStencilAttachmentRef = {};

    const bool hasDepth = fvkutils::isVkDepthFormat(config.base.depthStencilFormat);
    const bool hasStencil = fvkutils::isVkStencilFormat(config.base.depthStencilFormat);
    const bool hasDepthOrStencil = hasDepth || hasStencil;
    const bool needsResolve = config.base.needsResolveMask != 0;

    VkSubpassDescription subpasses[2] = {{
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .pInputAttachments = nullptr,
        .pColorAttachments = colorAttachmentRefs[0],
        // The attachments are resolved once, at the end of the last subpass.
        .pResolveAttachments = needsResolve && !hasSubpasses ? resolveAttachmentRef : nullptr,
        .pDepthStencilAttachment = hasDepthOrStencil ? &depthStencilAttachmentRef : nullptr
    },
    {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .pInputAttachments = inputAttachmentRef,
        .pColorAttachments = colorAttachmentRefs[1],
        .pResolveAttachments = needsResolve ? resolveAttachmentRef : nullptr,
        .pDepthStencilAttachment = hasDepthOrStencil ? &depthStencilAttachmentRef : nullptr
    }};

    // The attachment list contains: Color Attachments, Resolve Attachments, and Depth/Stencil Attachment.
    // For simplicity, create an array that can hold the maximum possible number of attachments.
    // Note that this needs to have the same ordering as the corollary array in getFramebuffer.
    VkAttachmentDescription attachments[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT + MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT + 1] = {};

    // We support 2 subpasses, the second one reads the output of the first one as an input
    // attachment. All the dependencies between them are framebuffer-local, so that tile-based GPUs
    // can keep the attachments in tile memory.
    constexpr VkPipelineStageFlags DEPTH_STENCIL_STAGES =
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    VkDependencyFlags const localDependencyFlags = VK_DEPENDENCY_BY_REGION_BIT |
            (config.base.viewCount > 1 ? VK_DEPENDENCY_VIEW_LOCAL_BIT : 0);
    VkSubpassDependency dependencies[3] = {{
        .srcSubpass = 0,
        .dstSubpass = 1,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dependencyFlags = localDependencyFlags,
    },
    // The input attachment is also a color attachment of the second subpass.
    {
        .srcSubpass = 1,
        .dstSubpass = 1,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT,
        .dependencyFlags = localDependencyFlags,
    },
    // The input attachment goes back from GENERAL to its final layout at the end of the render
    // pass. The implicit dependency doesn't make that transition visible to later commands. This
    // also covers the next render pass that writes to the same attachment: if it isn't sampleable,
    // there is no barrier in between (see VulkanRenderTarget::emitBarriersEndRenderPass()).
    {
        .srcSubpass = 1,
        .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    }};
    if (hasDepthOrStencil) {
        // Both subpasses use the same depth/stencil attachment.
        dependencies[0].srcStageMask |= DEPTH_STENCIL_STAGES;
        dependencies[0].dstStageMask |= DEPTH_STENCIL_STAGES;
        dependencies[0].srcAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dependencies[0].dstAccessMask |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }

    VkRenderPassCreateInfo renderPassInfo {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 0u,
        .pAttachments = attachments,
        .subpassCount = hasSubpasses ? 2u : 1u,
        .pSubpasses = subpasses,
        .dependencyCount = hasSubpasses ? 3u : 0u,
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

            VkImageLayout secondSubpassLayout = subpassLayout;
            if (config.base.subpassMask & (1 << i)) {
                index = subpasses[0].colorAttachmentCount++;
                colorAttachmentRefs[0][index].layout = subpassLayout;
                colorAttachmentRefs[0][index].attachment = attachmentIndex;

                // GENERAL is the only layout that allows an attachment to be both read as an input
                // and written as a color attachment in the same subpass.
                secondSubpassLayout = VK_IMAGE_LAYOUT_GENERAL;

                index = subpasses[1].inputAttachmentCount++;
                inputAttachmentRef[index].layout = secondSubpassLayout;
                inputAttachmentRef[index].attachment = attachmentIndex;
            }

            index = subpasses[1].colorAttachmentCount++;
            colorAttachmentRefs[1][index].layout = secondSubpassLayout;
            colorAttachmentRefs[1][index].attachment = attachmentIndex;
        }

        TargetBufferFlags const flag = TargetBufferFlags(int(TargetBufferFlags::COLOR0) << i);
        bool const clear = any(config.clear & flag);
        bool const discardStart = any(config.discardStart & flag);
        bool const discardEnd = any(config.discardEnd & flag);

        attachments[attachmentIndex++] = {
            .format = config.base.colorFormat[i],
            .samples = (VkSampleCountFlagBits) config.base.samples,
            .loadOp = clear ? kClear : (discardStart ? kDontCare : kKeep),
            .storeOp = (discardEnd || (config.usesLazilyAllocatedMemory & (1 << i))) ? kDisableStore
                                                                                     : kEnableStore,
            .stencilLoadOp = kDontCare,
            .stencilStoreOp = kDisableStore,
            .initialLayout = fvkutils::getVkLayout(VulkanLayout::COLOR_ATTACHMENT),
            .finalLayout = fvkutils::getVkLayout(VulkanLayout::COLOR_ATTACHMENT),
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

        attachments[attachmentIndex++] = {
            .format = config.base.colorFormat[i],
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = kDontCare,
            .storeOp = kEnableStore,
            .stencilLoadOp = kDontCare,
            .stencilStoreOp = kDisableStore,
            .initialLayout = fvkutils::getVkLayout(VulkanLayout::COLOR_ATTACHMENT),
            .finalLayout = fvkutils::getVkLayout(VulkanLayout::COLOR_ATTACHMENT),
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

        depthStencilAttachmentRef.layout = fvkutils::getVkLayout(VulkanLayout::DEPTH_STENCIL_ATTACHMENT);
        depthStencilAttachmentRef.attachment = attachmentIndex;
        attachments[attachmentIndex++] = {
            .format = config.base.depthStencilFormat,
            .samples = (VkSampleCountFlagBits) config.base.samples,
            .loadOp = hasDepth ? (clearDepth ? kClear : (discardStartDepth ? kDontCare : kKeep)) : kDontCare,
            .storeOp = hasDepth ? (discardEndDepth ? kDisableStore : kEnableStore) : kDisableStore,
            .stencilLoadOp = hasStencil ? (clearStencil ? kClear : (discardStartStencil ? kDontCare : kKeep)) : kDontCare,
            .stencilStoreOp = hasStencil ? (discardEndStencil ? kDisableStore : kEnableStore) : kDisableStore,
            .initialLayout = fvkutils::getVkLayout(config.initialDepthStencilLayout),
            .finalLayout = fvkutils::getVkLayout(VulkanLayout::DEPTH_STENCIL_ATTACHMENT),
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
             << "initialDepthLayout = " << (int) config.initialDepthStencilLayout << ", "
             << "samples = " << int(config.base.samples) << ", "
             << "needsResolveMask = " << int(config.base.needsResolveMask) << ", "
             << "usesLazilyAllocatedMemory = " << int(config.usesLazilyAllocatedMemory) << ", "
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
