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

#include "VulkanHandles.h"

#include "VulkanDriver.h"
#include "VulkanMemory.h"

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/Conversion.h"
#include "vulkan/utils/Definitions.h"
#include "vulkan/utils/Image.h"

#include <backend/platforms/VulkanPlatform.h>

#include <utils/compiler.h> // UTILS_FALLTHROUGH
#include <utils/CString.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Panic.h>    // ASSERT_POSTCONDITION

#include <algorithm>

using namespace bluevk;

namespace filament::backend {

namespace {

// We don't have a good estimate for this magic number. This is used to remove empty
// slots from a descriptor set (a VulkanDescriptorset is backed by multiple
// VkDescriptorSet.
size_t DESCRIPTOR_SET_GC_LIMIT = 10;

inline VulkanBufferBinding getBufferObjectBinding(BufferObjectBinding bindingType) noexcept {
    switch (bindingType) {
        case BufferObjectBinding::VERTEX:
            return VulkanBufferBinding::VERTEX;
        case BufferObjectBinding::UNIFORM:
            return VulkanBufferBinding::UNIFORM;
        case BufferObjectBinding::SHADER_STORAGE:
            return VulkanBufferBinding::SHADER_STORAGE;
            // when adding more buffer-types here, make sure to update VulkanBuffer::loadFromCpu()
            // if necessary.
    }
    return VulkanBufferBinding::UNKNOWN;
}

void flipVertically(VkViewport* rect, uint32_t framebufferHeight) {
    rect->y = framebufferHeight - rect->y - rect->height;
}

void clampToFramebuffer(VkRect2D* rect, uint32_t fbWidth, uint32_t fbHeight) {
    rect->offset.y = fbHeight - rect->offset.y - rect->extent.height;
    int32_t x = std::max(rect->offset.x, 0);
    int32_t y = std::max(rect->offset.y, 0);
    int32_t right = std::min(rect->offset.x + (int32_t) rect->extent.width, (int32_t) fbWidth);
    int32_t top = std::min(rect->offset.y + (int32_t) rect->extent.height, (int32_t) fbHeight);
    rect->offset.x = std::min(x, (int32_t) fbWidth);
    rect->offset.y = std::min(y, (int32_t) fbHeight);
    rect->extent.width = std::max(right - x, 0);
    rect->extent.height = std::max(top - y, 0);
}

template<typename Bitmask>
inline void fromStageFlags(backend::ShaderStageFlags stage, descriptor_binding_t binding,
        Bitmask& mask) {
    if (UTILS_UNLIKELY(binding >= fvkutils::getFragmentStageShift<Bitmask>())) {
        return;
    }
    if ((bool) (stage & ShaderStageFlags::VERTEX)) {
        mask.set(binding + fvkutils::getVertexStageShift<Bitmask>());
    }
    if ((bool) (stage & ShaderStageFlags::FRAGMENT)) {
        mask.set(binding + fvkutils::getFragmentStageShift<Bitmask>());
    }
}

using BitmaskGroup = VulkanDescriptorSetLayout::Bitmask;
BitmaskGroup fromBackendLayout(DescriptorSetLayout const& layout) {
    BitmaskGroup mask;
    for (auto const& descriptor: layout.descriptors) {
        switch (descriptor.type) {
            case DescriptorType::UNIFORM_BUFFER: {
                if ((descriptor.flags & DescriptorFlags::DYNAMIC_OFFSET) != DescriptorFlags::NONE) {
                    fromStageFlags(descriptor.stageFlags, descriptor.binding, mask.dynamicUbo);
                } else {
                    fromStageFlags(descriptor.stageFlags, descriptor.binding, mask.ubo);
                }
                break;
            }
            case DescriptorType::SAMPLER_EXTERNAL:
                fromStageFlags(descriptor.stageFlags, descriptor.binding, mask.externalSampler);
                UTILS_FALLTHROUGH;

            case DescriptorType::SAMPLER_2D_FLOAT:
            case DescriptorType::SAMPLER_2D_INT:
            case DescriptorType::SAMPLER_2D_UINT:
            case DescriptorType::SAMPLER_2D_DEPTH:
            case DescriptorType::SAMPLER_2D_ARRAY_FLOAT:
            case DescriptorType::SAMPLER_2D_ARRAY_INT:
            case DescriptorType::SAMPLER_2D_ARRAY_UINT:
            case DescriptorType::SAMPLER_2D_ARRAY_DEPTH:
            case DescriptorType::SAMPLER_CUBE_FLOAT:
            case DescriptorType::SAMPLER_CUBE_INT:
            case DescriptorType::SAMPLER_CUBE_UINT:
            case DescriptorType::SAMPLER_CUBE_DEPTH:
            case DescriptorType::SAMPLER_CUBE_ARRAY_FLOAT:
            case DescriptorType::SAMPLER_CUBE_ARRAY_INT:
            case DescriptorType::SAMPLER_CUBE_ARRAY_UINT:
            case DescriptorType::SAMPLER_CUBE_ARRAY_DEPTH:
            case DescriptorType::SAMPLER_3D_FLOAT:
            case DescriptorType::SAMPLER_3D_INT:
            case DescriptorType::SAMPLER_3D_UINT:
            case DescriptorType::SAMPLER_2D_MS_FLOAT:
            case DescriptorType::SAMPLER_2D_MS_INT:
            case DescriptorType::SAMPLER_2D_MS_UINT:
            case DescriptorType::SAMPLER_2D_MS_ARRAY_FLOAT:
            case DescriptorType::SAMPLER_2D_MS_ARRAY_INT:
            case DescriptorType::SAMPLER_2D_MS_ARRAY_UINT: {
                fromStageFlags(descriptor.stageFlags, descriptor.binding, mask.sampler);
                break;
            }
            case DescriptorType::INPUT_ATTACHMENT: {
                fromStageFlags(descriptor.stageFlags, descriptor.binding, mask.inputAttachment);
                break;
            }
            case DescriptorType::SHADER_STORAGE_BUFFER:
                PANIC_POSTCONDITION("Shader storage is not supported");
                break;
        }
    }
    return mask;
}

fvkmemory::resource_ptr<VulkanTexture> initMsaaTexture(
        fvkmemory::resource_ptr<VulkanTexture> texture, VkDevice device,
        VkPhysicalDevice physicalDevice, VulkanContext const& context, VmaAllocator allocator,
        VulkanCommands* commands, fvkmemory::ResourceManager* resManager, uint8_t samples,
        VulkanStagePool& stagePool, VulkanSmallImagePool const& smallImagePool) {
    assert_invariant(texture);
    auto msTexture = texture->getSidecar();
    if (UTILS_UNLIKELY(!msTexture)) {
        // Clear all usage flags that are not related to attachments, so that we can
        // use the transient usage flag.
        const TextureUsage usage = texture->usage & TextureUsage::ALL_ATTACHMENTS;
        assert_invariant(static_cast<uint16_t>(usage) != 0U);

        // Multisampled images can only have one level.
        constexpr uint8_t levels = 1;
        msTexture = resource_ptr<VulkanTexture>::construct(resManager, device, physicalDevice,
                context, allocator, resManager, commands, texture->target, levels, texture->format,
                samples, texture->width, texture->height, texture->depth, usage, stagePool,
                smallImagePool);
        texture->setSidecar(msTexture);
    }
    return msTexture;
}

VulkanAttachment createSwapchainAttachment(const fvkmemory::resource_ptr<VulkanTexture> texture) {
    return VulkanAttachment {
        .texture = texture,
        .level = 0,
        .layerCount = static_cast<uint8_t>(texture ? texture->getPrimaryViewRange().layerCount : 1),
        .layer = 0,
    };
}

// Returns the subresources that change layout along with the given attachment.
VkImageSubresourceRange getTransitionRange(VulkanAttachment const& attachment) {
    VkImageSubresourceRange range = attachment.getSubresourceRange();
    if (attachment.texture->target == SamplerType::SAMPLER_3D) {
        // `layer` is a slice of the image, which only has one array layer.
        range.baseArrayLayer = 0;
        range.layerCount = 1;
    }
    range.layerCount = std::max(1u, range.layerCount);
    return range;
}

void setAttachmentLayout(VulkanAttachment const& attachment, VulkanLayout layout) {
    auto texture = attachment.texture;
    VkImageSubresourceRange range = getTransitionRange(attachment);
    if (texture->target == SamplerType::SAMPLER_3D) {
        // The slices of a 3D image are transitioned together, but are looked up as layers.
        range.layerCount = std::max(1u, texture->depth >> attachment.level);
    }
    texture->setLayout(range, layout);
}

// Returns true if a render pass that discards an attachment waits for the last access to it, given
// the layout in which that access left it. See VulkanFboCache::getRenderPass().
bool isSynchronizedByRenderPass(VulkanAttachment const& attachment) {
    VkImageSubresourceRange const range = getTransitionRange(attachment);
    for (uint32_t layer = range.baseArrayLayer, end = layer + range.layerCount; layer < end;
            ++layer) {
        switch (attachment.texture->getLayout(layer, range.baseMipLevel)) {
            case VulkanLayout::UNDEFINED:
            case VulkanLayout::FRAG_READ:
            case VulkanLayout::VERT_READ:
            case VulkanLayout::DEPTH_STENCIL_ATTACHMENT:
            case VulkanLayout::DEPTH_SAMPLER:
            case VulkanLayout::PRESENT:
            case VulkanLayout::COLOR_ATTACHMENT:
            case VulkanLayout::COLOR_ATTACHMENT_RESOLVE:
                break;
            case VulkanLayout::STAGING:
            case VulkanLayout::TRANSFER_SRC:
            case VulkanLayout::TRANSFER_DST:
                return false;
        }
    }
    return true;
}

// Returns true if rendering to the given area covers all the subresources of the attachment.
bool isCovered(VulkanAttachment const& attachment, uint32_t width, uint32_t height) {
    VkExtent2D const extent = attachment.getExtent2D();
    bool const isSlice = attachment.texture->target == SamplerType::SAMPLER_3D &&
            (attachment.texture->depth >> attachment.level) > 1;
    return !isSlice && extent.width == width && extent.height == height;
}

} // anonymous namespace

VulkanDescriptorSetLayout::VulkanDescriptorSetLayout(DescriptorSetLayout&& layout,
        VkDescriptorSetLayout vkLayout)
    : bitmask(fromBackendLayout(layout)),
      count(Count::fromLayoutBitmask(bitmask)),
      mVkLayout(vkLayout) {}

VulkanDescriptorSetLayout::Bitmask VulkanDescriptorSetLayout::Bitmask::fromLayoutDescription(
        DescriptorSetLayout const& layout) {
    return fromBackendLayout(layout);
}

VulkanDescriptorSet::~VulkanDescriptorSet() {
    for (auto const& setBundle: mSets) {
        // recycleRetiredSets() may have already returned this VkDescriptorSet to the pool (and
        // nulled out vkSet).
        if (setBundle.vkSet != VK_NULL_HANDLE && setBundle.onRecycleFn) {
            setBundle.onRecycleFn(this);
        }
    }
}

VulkanDescriptorSet::VulkanDescriptorSet(fvkmemory::resource_ptr<VulkanDescriptorSetLayout> layout,
        OnRecycle&& onRecycleFn, VkDescriptorSet vkSet)
    : boundLayout(layout->getVkLayout()),
      dynamicUboMask(layout->bitmask.dynamicUbo),
      uniqueDynamicUboCount(layout->count.dynamicUbo),
      mLayout(layout),
      mCurrentSetIndex(0) {
    // There are no older sets to recycle yet, so this does not go through addNewSet().
    mSets.push_back({ vkSet, std::move(onRecycleFn) });
}

void VulkanDescriptorSet::referencedBy(VulkanCommandBuffer& commands,
        fvkutils::CommandBufferAgeCounter const& ageCounter) {
    // This will store an age associated with this command buffer into the VulkanBuffer, which
    // will allow us to determine whether a barrier is necessary or not.
    mUboMask.forEachSetBit([this, &commands, &ageCounter](size_t index) {
        // delibrately not ref-counted to save some cycles.
        auto* bo = static_cast<VulkanBufferObject*>(mResources[index].get());
        bo->referencedBy(commands, ageCounter);
    });
    // The VkDescriptorSet cannot be recycled until this command buffer has completed.
    ageCounter.markInFlight(mSets[mCurrentSetIndex].ages, commands.age());
}


void VulkanDescriptorSet::recycleRetiredSets(
        fvkutils::CommandBufferAgeCounter const& ageCounter) {
    size_t empty = 0;
    for (auto& setBundle: mSets) {
        assert_invariant(setBundle.onRecycleFn);
        if (setBundle.vkSet == VK_NULL_HANDLE) {
            empty++;
            continue;
        }
        // The GPU may still be using the set if any command buffer that bound it is recording or
        // executing. A set that was never bound has no ages, so it is recycled right away. This is
        // only safe because the caller (addNewSet()) is about to replace the current set, see the
        // declaration.
        if (!ageCounter.isInFlight(setBundle.ages)) {
            setBundle.onRecycleFn(this);
            setBundle.vkSet = VK_NULL_HANDLE;
            setBundle.ages = {};
            empty++;
        }
    }

    if (empty > DESCRIPTOR_SET_GC_LIMIT) {
        std::vector<InternalVkSet> retainedSets;
        for (auto& setBundle: mSets) {
            if (setBundle.vkSet != VK_NULL_HANDLE) {
                retainedSets.push_back({
                    setBundle.vkSet,
                    std::move(setBundle.onRecycleFn),
                    setBundle.ages,
                });
            }
        }
        std::swap(mSets, retainedSets);
    }
}

void VulkanDescriptorSet::addNewSet(VkDescriptorSet vkSet, OnRecycle&& onRecycleFn,
        fvkutils::CommandBufferAgeCounter const& ageCounter) {
    recycleRetiredSets(ageCounter);
    mCurrentSetIndex = mSets.size();
    mSets.push_back({ vkSet, std::move(onRecycleFn) });
}

// Creates a special "default" render target (i.e. associated with the swap chain)
VulkanRenderTarget::VulkanRenderTarget()
    : HwRenderTarget(0, 0),
      mOffscreen(false),
      mProtected(false),
      mInfo(std::make_unique<Auxiliary>()) {
    mInfo->baseRpKey.samples = 1;
    mInfo->fboAttachments.layers = 1;
}

VulkanRenderTarget::~VulkanRenderTarget() = default;

void VulkanRenderTarget::bindSwapChain(fvkmemory::resource_ptr<VulkanSwapChain> swapchain) {
    assert_invariant(!mOffscreen);
    assert_invariant(!mInfo->colors[0]);

    VkExtent2D const extent = swapchain->getExtent();
    width = extent.width;
    height = extent.height;
    mProtected = swapchain->isProtected();

    VulkanAttachment color = createSwapchainAttachment(swapchain->getCurrentColor());
    assert_invariant(mInfo->attachments.size() == 0);
    mInfo->attachments.push_back(color);

    auto& fboAttachments = mInfo->fboAttachments;
    auto& baseRpKey = mInfo->baseRpKey;

    baseRpKey.colorFormat[0] = color.getFormat();
    baseRpKey.viewCount = color.layerCount;
    fboAttachments.width = width;
    fboAttachments.height = height;
    fboAttachments.color[0] = color.getImageView();
    fboAttachments.resolve[0] = VK_NULL_HANDLE;

    if (swapchain->getDepth()) {
        VulkanAttachment depth = createSwapchainAttachment(swapchain->getDepth());
        mInfo->attachments.push_back(depth);
        mInfo->depthStencilIndex = 1;

        baseRpKey.depthStencilFormat = depth.getFormat();
        fboAttachments.depthStencil = depth.getImageView();
    } else {
        baseRpKey.depthStencilFormat = VK_FORMAT_UNDEFINED;
        fboAttachments.depthStencil = VK_NULL_HANDLE;
    }
    mInfo->colors.set(0);
}

void VulkanRenderTarget::releaseSwapchain() {
    mInfo->colors = {};
    mInfo->attachments.clear();
}

VulkanRenderTarget::VulkanRenderTarget(VkDevice device, VkPhysicalDevice physicalDevice,
        VulkanContext const& context, fvkmemory::ResourceManager* resourceManager,
        VmaAllocator allocator, VulkanCommands* commands, uint32_t width, uint32_t height,
        uint8_t samples, VulkanAttachment color[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT],
        VulkanAttachment depthStencil, VulkanStagePool& stagePool,
        VulkanSmallImagePool const& smallImagePool, uint8_t layerCount)
    : HwRenderTarget(width, height),
      mOffscreen(true),
      mProtected(false),
      mInfo(std::make_unique<Auxiliary>()) {

    // Constrain the sample count according to both kinds of sample count masks obtained from
    // VkPhysicalDeviceProperties. This is consistent with the VulkanTexture constructor.
    auto const& limits = context.getPhysicalDeviceLimits();
    samples = fvkutils::reduceSampleCount(samples,
            limits.framebufferDepthSampleCounts & limits.framebufferColorSampleCounts);

    auto& baseRpKey = mInfo->baseRpKey;
    baseRpKey.samples = samples;
    baseRpKey.depthStencilFormat = depthStencil.getFormat();
    // TODO: This specifies the multiview view count, but we could have a case where the viewcount
    // and the layercount are not necessarily the same (imagine rendering to a layer of a 2D array
    // but not in the multiview context.)
    baseRpKey.viewCount = layerCount;

    auto& fboAttachments = mInfo->fboAttachments;
    fboAttachments.width = width;
    fboAttachments.height = height;
    fboAttachments.layers = 1;

    std::vector<VulkanAttachment>& attachments = mInfo->attachments;
    std::vector<VulkanAttachment> msaaAttachments;

    for (int index = 0; index < MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT; index++) {
        VulkanAttachment& attachment = color[index];
        auto texture = attachment.texture;
        if (!texture) {
            baseRpKey.colorFormat[index] = VK_FORMAT_UNDEFINED;
            continue;
        }

        mProtected |= texture->getIsProtected();

        size_t const compactIdx = attachments.size();
        attachments.push_back(attachment);
        mInfo->colors.set(index);

        TextureFormat const fmt = texture->format;
        mInfo->colorClearKinds[compactIdx] = isUnsignedIntFormat(fmt) ?
                VulkanRenderTarget::ColorClearKind::UnsignedInt : isSignedIntFormat(fmt) ?
                        VulkanRenderTarget::ColorClearKind::SignedInt :
                        VulkanRenderTarget::ColorClearKind::Float;

        if (texture->isSampleable()) {
            mInfo->sampleableColorMask |= (1 << index);
        }
        if (!isCovered(attachment, width, height)) {
            mInfo->partialCoverage = 1;
        }

        baseRpKey.colorFormat[index] = attachment.getFormat();
        fboAttachments.color[index] = attachment.getImageView();
        fboAttachments.resolve[index] = VK_NULL_HANDLE;

        if (samples > 1) {
            VulkanAttachment msaaAttachment = {};
            if (texture->samples == 1) {
                auto msaaTexture = initMsaaTexture(texture, device, physicalDevice, context,
                        allocator, commands, resourceManager, samples, stagePool, smallImagePool);
                if (msaaTexture && msaaTexture->isTransientAttachment()) {
                    mInfo->usesLazilyAllocatedMemory |= (1 << index);
                }
                if (attachment.texture->samples == 1) {
                    baseRpKey.needsResolveMask |= (1 << index);
                }
                msaaAttachment = {
                    .texture = msaaTexture,
                    .layerCount = layerCount,
                };

                fboAttachments.resolve[index] = attachment.getImageView();
            } else {
                msaaAttachment = {
                    .texture = texture,
                    .layerCount = layerCount,
                };
            }
            // The multisampled attachment is always the first level of its texture.
            if (!isCovered(msaaAttachment, width, height)) {
                mInfo->partialCoverage = 1;
            }
            fboAttachments.color[index] = msaaAttachment.getImageView();
            msaaAttachments.push_back(msaaAttachment);
        }
    }

    if (attachments.size() > 0 && samples > 1 && msaaAttachments.size() > 0) {
        mInfo->msaaIndex = (uint8_t) attachments.size();
        attachments.insert(attachments.end(), msaaAttachments.begin(), msaaAttachments.end());
    }

    if (depthStencil.texture) {
        auto depthStencilTexture = depthStencil.texture;
        mInfo->depthStencilIndex = (uint8_t) attachments.size();
        attachments.push_back(depthStencil);
        fboAttachments.depthStencil = depthStencil.getImageView();
        if (depthStencilTexture->isSampleable()) {
            mInfo->finalDepthStencilLayout = VulkanLayout::DEPTH_SAMPLER;
        }
        if (!isCovered(depthStencil, width, height)) {
            mInfo->partialCoverage = 1;
        }
        if (samples > 1) {
            mInfo->msaaDepthStencilIndex = mInfo->depthStencilIndex;
            if (depthStencilTexture->samples == 1) {
                // Create sidecar MSAA texture for the depth attachment if it does not already
                // exist.
                auto msaaTexture = initMsaaTexture(depthStencilTexture, device, physicalDevice, context,
                        allocator, commands, resourceManager, samples, stagePool, smallImagePool);
                mInfo->msaaDepthStencilIndex = (uint8_t) attachments.size();
                VulkanAttachment msaaAttachment = {
                    .texture = msaaTexture,
                    .layerCount = layerCount,
                };
                if (!isCovered(msaaAttachment, width, height)) {
                    mInfo->partialCoverage = 1;
                }
                attachments.push_back(msaaAttachment);
                fboAttachments.depthStencil = msaaAttachment.getImageView();
                // The sidecar is never sampled.
                mInfo->finalDepthStencilLayout = VulkanLayout::DEPTH_STENCIL_ATTACHMENT;
            }
        }
    }
}

void VulkanRenderTarget::transformClientRectToPlatform(VkRect2D* bounds) const {
    auto const& extent = getExtent();
    clampToFramebuffer(bounds, extent.width, extent.height);
}

void VulkanRenderTarget::transformViewportToPlatform(VkViewport* bounds) const {
    flipVertically(bounds, getExtent().height);
}

uint8_t VulkanRenderTarget::getColorTargetCount(const VulkanRenderPassContext& pass) const {
    if (!mOffscreen) {
        return 1;
    }
    if (pass.currentSubpass == 1) {
        return mInfo->colors.count();
    }
    uint8_t count = 0;
    mInfo->colors.forEachSetBit([&count, &pass](size_t index) {
        if (!(pass.params.subpassMask & (1 << index))) {
            count++;
        }
    });
    return count;
}

template<typename F>
void VulkanRenderTarget::forEachRenderPassAttachment(VulkanFboCache::RenderPassKey const& key,
        F func) const {
    std::vector<VulkanAttachment>& attachments = mInfo->attachments;
    size_t const firstColor =
            mInfo->msaaIndex != Auxiliary::UNDEFINED_INDEX ? size_t(mInfo->msaaIndex) : 0;
    size_t compactIdx = 0;
    mInfo->colors.forEachSetBit([&](size_t index) {
        func(attachments[firstColor + compactIdx], VulkanLayout::COLOR_ATTACHMENT,
                VulkanFboCache::getColorLayouts(key, index));
        if (key.base.needsResolveMask & (1u << index)) {
            func(attachments[compactIdx], VulkanLayout::COLOR_ATTACHMENT,
                    VulkanFboCache::getResolveLayouts(key, index));
        }
        compactIdx++;
    });
    if (hasDepthStencil()) {
        func(getDepthStencil(), VulkanLayout::DEPTH_STENCIL_ATTACHMENT,
                VulkanFboCache::getDepthStencilLayouts(key));
    }
}

void VulkanRenderTarget::emitBarriersBeginRenderPass(VulkanCommandBuffer& commands,
        VulkanFboCache::RenderPassKey const& key) {
    fvkutils::ImageBarrierBatch batch;
    forEachRenderPassAttachment(key, [&](VulkanAttachment const& attachment,
            VulkanLayout const layout, VulkanFboCache::AttachmentLayouts const& layouts) {
        auto texture = attachment.texture;
        VkImageSubresourceRange const range = getTransitionRange(attachment);
        if (layouts.initialLayout != VulkanLayout::UNDEFINED) {
            texture->collectTransition(batch, range, layouts.initialLayout);
        } else if (!isSynchronizedByRenderPass(attachment)) {
            // The contents are discarded, but the last access must complete first.
            texture->collectTransition(batch, range, layout);
        }

        // The command buffer retains this render target, and therefore its attachments, except for
        // those of the swap chain, which change.
        if (isSwapChain()) {
            commands.acquire(texture);
        }
    });
    batch.flush(commands.buffer());
}

void VulkanRenderTarget::updateLayoutsEndRenderPass() {
    // The final layouts do not depend on the subpasses.
    forEachRenderPassAttachment(getRenderPassKey(0), [](VulkanAttachment const& attachment,
            VulkanLayout, VulkanFboCache::AttachmentLayouts const& layouts) {
        setAttachmentLayout(attachment, layouts.finalLayout);
    });
}

VulkanVertexBufferInfo::VulkanVertexBufferInfo(
        uint8_t bufferCount, uint8_t attributeCount, AttributeArray const& attributes)
    : HwVertexBufferInfo(bufferCount, attributeCount),
      mInfo(attributeCount == 0 ? 0 : attributes.size()) {
    // Attribute-less rendering: when there are no declared attributes (and therefore no buffers),
    // skip the per-attribute setup entirely. Pipeline creation, VulkanPipelineCache::createPipeline,
    // will then have vertexAttributeDescriptionCount == 0 and vertexBindingDescriptionCount == 0,
    // which is what Vulkan wants for attribute-less draws.
    if (attributeCount == 0) {
        return;
    }

    auto attribDesc = mInfo.mSoa.data<PipelineInfo::ATTRIBUTE_DESCRIPTION>();
    auto bufferDesc = mInfo.mSoa.data<PipelineInfo::BUFFER_DESCRIPTION>();
    auto offsets = mInfo.mSoa.data<PipelineInfo::OFFSETS>();
    auto attribToBufferIndex = mInfo.mSoa.data<PipelineInfo::ATTRIBUTE_TO_BUFFER_INDEX>();
    std::fill(mInfo.mSoa.begin<PipelineInfo::ATTRIBUTE_TO_BUFFER_INDEX>(),
            mInfo.mSoa.end<PipelineInfo::ATTRIBUTE_TO_BUFFER_INDEX>(), -1);

    for (uint32_t attribIndex = 0; attribIndex < attributes.size(); attribIndex++) {
        Attribute attrib = attributes[attribIndex];
        bool const isInteger = attrib.flags & Attribute::FLAG_INTEGER_TARGET;
        bool const isNormalized = attrib.flags & Attribute::FLAG_NORMALIZED;
        VkFormat vkformat = fvkutils::getVkFormat(attrib.type, isNormalized, isInteger);

        // HACK: Re-use the positions buffer as a dummy buffer for disabled attributes. Filament's
        // vertex shaders declare all attributes as either vec4 or uvec4 (the latter for bone
        // indices), and positions are always at least 32 bits per element. Therefore we can assign
        // a dummy type of either R8G8B8A8_UINT or R8G8B8A8_SNORM, depending on whether the shader
        // expects to receive floats or ints.
        if (attrib.buffer == Attribute::BUFFER_UNUSED) {
            vkformat = isInteger ? VK_FORMAT_R8G8B8A8_UINT : VK_FORMAT_R8G8B8A8_SNORM;
            attrib = attributes[0];
        }
        offsets[attribIndex] = attrib.offset;
        attribDesc[attribIndex] = {
            .location = attribIndex,// matches the GLSL layout specifier
            .binding = attribIndex, // matches the position within vkCmdBindVertexBuffers
            .format = vkformat,
        };
        bufferDesc[attribIndex] = {
            .binding = attribIndex,
            .stride = attrib.stride,
        };
        attribToBufferIndex[attribIndex] = attrib.buffer;
        mAttributes.set(attribIndex);
    }
}

VulkanVertexBuffer::VulkanVertexBuffer(VulkanContext& context, VulkanStagePool& stagePool,
        uint32_t vertexCount, fvkmemory::resource_ptr<VulkanVertexBufferInfo> vbi)
    : HwVertexBuffer(vertexCount),
      vbi(vbi),
      // TODO: Seems a bit wasteful. can we do better here?
      mBuffers(MAX_VERTEX_BUFFER_COUNT) {
}

void VulkanVertexBuffer::setBuffer(fvkmemory::resource_ptr<VulkanBufferObject> bufferObject,
        uint32_t index) {
    assert_invariant(index < mResources.size());
    size_t const count = vbi->getAttributeCount();
    VkBuffer* const vkbuffers = getVkBuffers();
    int8_t const* const attribToBuffer = vbi->getAttributeToBuffer();
    for (size_t attribIndex = 0; attribIndex < count; attribIndex++) {
        if (attribToBuffer[attribIndex] == static_cast<int8_t>(index)) {
            vkbuffers[attribIndex] = bufferObject->getVkBuffer();
            mAttributes.set(attribIndex);
        }
    }
    mResources[index] = bufferObject;
}

void VulkanVertexBuffer::referencedBy(VulkanCommandBuffer& commands,
        fvkutils::CommandBufferAgeCounter const& ageCounter) {
    for (auto& bo: mResources) {
        if (bo) {
            bo->referencedBy(commands, ageCounter);
        }
    }
}

VulkanBufferObject::VulkanBufferObject(VulkanContext const& context, VmaAllocator allocator,
        VulkanStagePool& stagePool, VulkanBufferCache& bufferCache, uint32_t byteCount,
        BufferObjectBinding bindingType, BufferUsage usage)
    : HwBufferObject(byteCount, false),
      bindingType(bindingType),
      mBuffer(context, allocator, stagePool, bufferCache, getBufferObjectBinding(bindingType),
              usage, byteCount) {}

VulkanRenderPrimitive::VulkanRenderPrimitive(PrimitiveType pt,
        fvkmemory::resource_ptr<VulkanVertexBuffer> vb,
        fvkmemory::resource_ptr<VulkanIndexBuffer> ib)
    : HwRenderPrimitive{ .type = pt },
      vertexBuffer(vb),
      indexBuffer(ib) {}

VulkanFramebuffer::VulkanFramebuffer(VkDevice device, VkFramebuffer framebuffer,
        fvkmemory::resource_ptr<VulkanRenderTarget> renderTarget)
        : mDevice(device),
          mFramebuffer(framebuffer),
          mRenderTarget(renderTarget) {}

VulkanFramebuffer::~VulkanFramebuffer() {
    vkDestroyFramebuffer(mDevice, mFramebuffer, VKALLOC);
}

VulkanRenderPass::VulkanRenderPass(VkDevice device, VkRenderPass renderPass,
        uint64_t compatibleHash)
        : mDevice(device),
          mRenderPass(renderPass),
          mCompatibleHash(compatibleHash) {}

VulkanRenderPass::~VulkanRenderPass() { vkDestroyRenderPass(mDevice, mRenderPass, VKALLOC); }

} // namespace filament::backend
