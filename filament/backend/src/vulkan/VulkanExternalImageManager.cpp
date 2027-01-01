/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "VulkanExternalImageManager.h"

#include "VulkanDescriptorSetCache.h"
#include "VulkanDescriptorSetLayoutCache.h"
#include "VulkanSamplerCache.h"
#include "VulkanYcbcrConversionCache.h"

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/Conversion.h"

#include <backend/platforms/VulkanPlatform.h>

#include <utils/bitset.h>
#include <utils/debug.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace filament::backend {

namespace {

// Returns whether anything was erased.
template<typename T, typename Predicate>
bool erasep(std::vector<T>& v, Predicate const& f) {
    auto const newEnd = std::remove_if(v.begin(), v.end(), f);
    bool const erased = newEnd != v.end();
    v.erase(newEnd, v.end());
    return erased;
}

}// namespace

VulkanExternalImageManager::VulkanExternalImageManager(VulkanSamplerCache* samplerCache,
        VulkanYcbcrConversionCache* ycbcrConversionCache, VulkanDescriptorSetCache* setCache,
        VulkanDescriptorSetLayoutCache* layoutCache)
        : mSamplerCache(samplerCache),
          mYcbcrConversionCache(ycbcrConversionCache),
          mDescriptorSetCache(setCache),
          mDescriptorSetLayoutCache(layoutCache) {}

VulkanExternalImageManager::~VulkanExternalImageManager() = default;

void VulkanExternalImageManager::terminate() {
    mSetBindings.clear();
}

VulkanExternalImageManager::SetBindings VulkanExternalImageManager::getSetBindings(
        fvkmemory::resource_ptr<VulkanDescriptorSet> const& set) const noexcept {
    auto const& externalSampler = set->getLayout()->bitmask.externalSampler;
    SetBindings result;
    for (auto const& bindingInfo: mSetBindings) {
        if (bindingInfo.set != set) {
            continue;
        }
        size_t const vertexIndex =
                bindingInfo.binding + fvkutils::getVertexStageShift<fvkutils::SamplerBitmask>();
        size_t const fragmentIndex =
                bindingInfo.binding + fvkutils::getFragmentStageShift<fvkutils::SamplerBitmask>();
        if (externalSampler.test(vertexIndex)) {
            result.externalSamplers.set(vertexIndex);
        }
        if (externalSampler.test(fragmentIndex)) {
            result.externalSamplers.set(fragmentIndex);
        }
        assert_invariant(result.count < result.bindings.size());
        result.bindings[result.count++] = &bindingInfo;
    }
    return result;
}

void VulkanExternalImageManager::writeSetBindings(
        fvkmemory::resource_ptr<VulkanDescriptorSet> const& set,
        SetBindings const& setBindings) const noexcept {
    for (size_t i = 0; i < setBindings.count; ++i) {
        auto const& [binding, image, _, sampler] = *setBindings.bindings[i];
        mDescriptorSetCache->updateExternalSampler(set, binding, image, sampler);
    }
}

void VulkanExternalImageManager::updateSetAndLayout(
        fvkmemory::resource_ptr<VulkanDescriptorSet> set, utils::bitset64 excludeBindings) {
    SetBindings setBindings = getSetBindings(set);

    // Sort by binding number, since the order of the samplers matters for the layout cache.
    std::sort(setBindings.bindings.begin(), setBindings.bindings.begin() + setBindings.count,
            [](auto const* a, auto const* b) { return a->binding < b->binding; });

    std::array<VulkanDescriptorSetLayoutCache::ImmutableSampler,
            VulkanDescriptorSetLayout::MAX_BINDINGS> samplers;
    for (size_t i = 0; i < setBindings.count; ++i) {
        samplers[i] = { setBindings.bindings[i]->binding, setBindings.bindings[i]->sampler };
    }

    set->boundLayout = mDescriptorSetLayoutCache->getVkLayout(set->getLayout()->bitmask,
            { samplers.data(), setBindings.count });

    fvkutils::SamplerBitmask skippedSamplers = setBindings.externalSamplers;
    excludeBindings.forEachSetBit([&](size_t binding) {
        skippedSamplers.set(binding + fvkutils::getVertexStageShift<fvkutils::SamplerBitmask>());
        skippedSamplers.set(binding + fvkutils::getFragmentStageShift<fvkutils::SamplerBitmask>());
    });
    mDescriptorSetCache->cloneSet(set, skippedSamplers);

    writeSetBindings(set, setBindings);
    set->isLayoutDirty = false;
    set->isExternalImageDirty = false;
}

void VulkanExternalImageManager::updateExternalImages(
        fvkmemory::resource_ptr<VulkanDescriptorSet> set) {
    assert_invariant(!set->isLayoutDirty);
    SetBindings const setBindings = getSetBindings(set);
    mDescriptorSetCache->ensureNotInFlight(set, setBindings.externalSamplers);
    writeSetBindings(set, setBindings);
    set->isExternalImageDirty = false;
}

VkSamplerYcbcrConversion VulkanExternalImageManager::getVkSamplerYcbcrConversion(
        VulkanPlatform::ExternalImageMetadata const& metadata) {
    // The platform now explicitly tells us if this image needs YCbCr conversion
    // This needs to be replaced by `if (!metadata.isChromaConversionRequired)` once it's in
    if (metadata.externalFormat == 0 && !fvkutils::isVKYcbcrConversionFormat(metadata.format)) {
        return VK_NULL_HANDLE;
    }
    VulkanYcbcrConversionCache::Params ycbcrParams = {
        .conversion = {
            .ycbcrModel = fvkutils::getYcbcrModelConversionFilament(metadata.ycbcrModel),
            .r = fvkutils::getSwizzleFilament(metadata.ycbcrConversionComponents.r, 0),
            .g = fvkutils::getSwizzleFilament(metadata.ycbcrConversionComponents.g, 1),
            .b = fvkutils::getSwizzleFilament(metadata.ycbcrConversionComponents.b, 2),
            .a = fvkutils::getSwizzleFilament(metadata.ycbcrConversionComponents.a, 3),
            .ycbcrRange = fvkutils::getYcbcrRangeFilament(metadata.ycbcrRange),
            .xChromaOffset = fvkutils::getChromaLocationFilament(metadata.xChromaOffset),
            .yChromaOffset = fvkutils::getChromaLocationFilament(metadata.yChromaOffset),

            // Unclear where to get the chromaFilter, we just assume it's linear.
            // @TODO: internal bug id:512818491
            .chromaFilter = SamplerMagFilter::LINEAR,
        },
        .format = metadata.format,
        .externalFormat = metadata.externalFormat,
    };
    return mYcbcrConversionCache->getConversion(ycbcrParams);
}

void VulkanExternalImageManager::removeDescriptorSet(
        fvkmemory::resource_ptr<VulkanDescriptorSet> inSet) {
    erasep(mSetBindings,
            [&](auto const& bindingInfo) { return (bindingInfo.set == inSet); });
}

void VulkanExternalImageManager::bindExternallySampledTexture(
        fvkmemory::resource_ptr<VulkanDescriptorSet> set, uint8_t bindingPoint,
        fvkmemory::resource_ptr<VulkanTexture> image, SamplerParams samplerParams) {
    // according to spec, these must match chromaFilter
    // https://registry.khronos.org/vulkan/specs/latest/man/html/VkSamplerCreateInfo.html#VUID-VkSamplerCreateInfo-minFilter-01645
    samplerParams.filterMag = SamplerMagFilter::LINEAR;
    samplerParams.filterMin = SamplerMinFilter::LINEAR;
    // If the sampler has a ycbcrConversion then anisotropic must be disabled and addressModeU,
    // addressModeV and addressModeW must be VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE.
    // https://docs.vulkan.org/spec/latest/chapters/samplers.html#VUID-VkSamplerCreateInfo-addressModeU-01646
    samplerParams.wrapS = SamplerWrapMode::CLAMP_TO_EDGE;
    samplerParams.wrapT = SamplerWrapMode::CLAMP_TO_EDGE;
    samplerParams.wrapR = SamplerWrapMode::CLAMP_TO_EDGE;
    samplerParams.anisotropyLog2 = 0;

    VkSampler const sampler = mSamplerCache->getSampler({
        .sampler = samplerParams,
        .conversion = image->getYcbcrConversion(),
    });

    // Do a replace if a binding+set already exists (i.e. streaming texture)
    auto itr = std::find_if(mSetBindings.begin(), mSetBindings.end(),
            [&set, bindingPoint](auto const& bindingInfo) {
                return (bindingInfo.set == set && bindingInfo.binding == bindingPoint);
            });

    set->isAnExternalSamplerBound = true;
    if (itr == mSetBindings.end()) {
        mSetBindings.push_back({ bindingPoint, image, set, sampler });
        set->isLayoutDirty = true;
        return;
    }
    if (itr->sampler != sampler) {
        itr->sampler = sampler;
        set->isLayoutDirty = true;
    }
    if (itr->image != image) {
        itr->image = image;
        set->isExternalImageDirty = true;
    }
}

bool VulkanExternalImageManager::clearTextureBinding(
        fvkmemory::resource_ptr<VulkanDescriptorSet> set, uint8_t bindingPoint) {
    return erasep(mSetBindings, [&set, bindingPoint](auto const& bindingInfo) {
        return (bindingInfo.set == set && bindingInfo.binding == bindingPoint);
    });
}

} // namesapce filament::backend
