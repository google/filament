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

#include "VulkanYcbcrConversionCache.h"

#include "vulkan/utils/Conversion.h"
#include "vulkan/VulkanConstants.h"

#if defined(__ANDROID__)
#include <vulkan/vulkan_android.h>  // for VkExternalFormatANDROID
#endif

#include <vector>

using namespace bluevk;

namespace filament::backend {

using namespace fvkutils;

VulkanYcbcrConversionCache::VulkanYcbcrConversionCache(VkDevice device)
    : mDevice(device) {}

VkSamplerYcbcrConversion VulkanYcbcrConversionCache::getConversion(
        VulkanYcbcrConversionCache::Params params) {
    if (auto iter = mCache.find(params); UTILS_LIKELY(iter != mCache.end())) {
        mRefs.touch(toHandleKey(iter->second));
        return iter->second;
    }

    auto const& chroma = params.conversion;
    TextureSwizzle const swizzleArray[] = { chroma.r, chroma.g, chroma.b, chroma.a };
    VkSamplerYcbcrConversionCreateInfo conversionInfo = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO,
        .format = params.format,
        .ycbcrModel = fvkutils::getYcbcrModelConversion(chroma.ycbcrModel),
        .ycbcrRange = fvkutils::getYcbcrRange(chroma.ycbcrRange),
        .components = fvkutils::getSwizzleMap(swizzleArray),
        .xChromaOffset = fvkutils::getChromaLocation(chroma.xChromaOffset),
        .yChromaOffset = fvkutils::getChromaLocation(chroma.yChromaOffset),
        .chromaFilter = fvkutils::getFilter(chroma.chromaFilter),
    };

    // We could put this in the platform class, but that seems like a bit of an overkill
#if defined(__ANDROID__)
    VkExternalFormatANDROID externalFormat = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID,
        .externalFormat = params.externalFormat,
    };
    if (params.externalFormat) {
        conversionInfo.pNext = &externalFormat;
        conversionInfo.format = VK_FORMAT_UNDEFINED;
    }
#endif

    VkSamplerYcbcrConversion conversion = VK_NULL_HANDLE;
    VkResult const result =
            vkCreateSamplerYcbcrConversion(mDevice, &conversionInfo, VKALLOC, &conversion);
    if (result != VK_SUCCESS) {
        FVK_LOGE << "Unable to create Ycbcr Conversion. error=" << static_cast<int32_t>(result);
        return VK_NULL_HANDLE;
    }

    mCache.insert({ params, conversion });
    mRefs.registerHandle(toHandleKey(conversion));
    return conversion;
}

void VulkanYcbcrConversionCache::evict(bool checkFrameAge) noexcept {
    std::vector<uint64_t> evicted;
    mRefs.collectEvictable(TIME_BEFORE_EVICTION, checkFrameAge, /*ageCounter=*/nullptr, evicted);
    if (UTILS_LIKELY(evicted.empty())) {
        return;
    }
    for (auto iter = mCache.begin(); iter != mCache.end();) {
        if (HandleRefTable::contains(evicted, toHandleKey(iter->second))) {
            vkDestroySamplerYcbcrConversion(mDevice, iter->second, VKALLOC);
            iter = mCache.erase(iter);
        } else {
            ++iter;
        }
    }
}

void VulkanYcbcrConversionCache::gc() noexcept {
    evict(/*checkFrameAge=*/true);
}

void VulkanYcbcrConversionCache::evictAll() noexcept {
    evict(/*checkFrameAge=*/false);
}

void VulkanYcbcrConversionCache::terminate() noexcept {
    for (auto const& [param, conversion]: mCache) {
        vkDestroySamplerYcbcrConversion(mDevice, conversion, VKALLOC);
    }
    mCache.clear();
    mRefs.clear();
}

} // namespace filament::backend
