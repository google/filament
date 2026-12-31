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

#include "VulkanSamplerCache.h"

#include "VulkanConstants.h"
#include "VulkanYcbcrConversionCache.h"

#include "vulkan/utils/Conversion.h"

#include <utils/compiler.h>
#include <utils/Panic.h>

#include <vector>

using namespace bluevk;

namespace filament::backend {

VulkanSamplerCache::VulkanSamplerCache(VkDevice device,
        VulkanYcbcrConversionCache* ycbcrConversionCache,
        fvkutils::CommandBufferAgeCounter const& ageCounter)
    : mDevice(device),
      mYcbcrConversionCache(ycbcrConversionCache),
      mAgeCounter(ageCounter) {}

VkSampler VulkanSamplerCache::getSampler(Params params) {
    auto iter = mCache.find(params);
    if (UTILS_LIKELY(iter != mCache.end())) {
        if (UTILS_UNLIKELY(params.conversion != VK_NULL_HANDLE)) {
            mExternalRefs.touch(fvkutils::toHandleKey(iter->second));
        }
        return iter->second;
    }

    VkSamplerYcbcrConversionInfo ycbcrConversion = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
        .conversion = params.conversion,
    };

    auto const& samplerParams = params.sampler;
    VkSamplerCreateInfo samplerInfo{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = params.conversion != VK_NULL_HANDLE ? &ycbcrConversion : VK_NULL_HANDLE,
        .magFilter = fvkutils::getFilter(samplerParams.filterMag),
        .minFilter = fvkutils::getFilter(samplerParams.filterMin),
        .mipmapMode = fvkutils::getMipmapMode(samplerParams.filterMin),
        .addressModeU = fvkutils::getWrapMode(samplerParams.wrapS),
        .addressModeV = fvkutils::getWrapMode(samplerParams.wrapT),
        .addressModeW = fvkutils::getWrapMode(samplerParams.wrapR),
        .anisotropyEnable = samplerParams.anisotropyLog2 == 0 ? VK_FALSE : VK_TRUE,
        .maxAnisotropy = (float) (1u << samplerParams.anisotropyLog2),
        .compareEnable = fvkutils::getCompareEnable(samplerParams.compareMode),
        .compareOp = fvkutils::getCompareOp(samplerParams.compareFunc),
        .minLod = 0.0f,
        .maxLod = fvkutils::getMaxLod(samplerParams.filterMin),
        .borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK,
        .unnormalizedCoordinates = VK_FALSE,
    };
    VkSampler sampler;
    VkResult result = vkCreateSampler(mDevice, &samplerInfo, VKALLOC, &sampler);
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS) << "Unable to create sampler."
                                                       << " error=" << static_cast<int32_t>(result);
    mCache.insert({ params, sampler });
    if (UTILS_UNLIKELY(params.conversion != VK_NULL_HANDLE)) {
        if (mYcbcrConversionCache) {
            mYcbcrConversionCache->acquire(params.conversion);
        }
        mExternalRefs.registerHandle(fvkutils::toHandleKey(sampler));
    }
    return sampler;
}

void VulkanSamplerCache::evict(bool checkFrameAge) noexcept {
    std::vector<uint64_t> evicted;
    mExternalRefs.collectEvictable(TIME_BEFORE_EVICTION, checkFrameAge, &mAgeCounter, evicted);
    if (UTILS_LIKELY(evicted.empty())) {
        return;
    }
    for (auto iter = mCache.begin(); iter != mCache.end();) {
        if (iter->first.conversion != VK_NULL_HANDLE &&
                fvkutils::HandleRefTable::contains(evicted, fvkutils::toHandleKey(iter->second))) {
            VkSamplerYcbcrConversion const conversion = iter->first.conversion;
            vkDestroySampler(mDevice, iter->second, VKALLOC);
            if (mYcbcrConversionCache) {
                mYcbcrConversionCache->release(conversion);
            }
            iter = mCache.erase(iter);
        } else {
            ++iter;
        }
    }
}

void VulkanSamplerCache::gc() noexcept {
    evict(/*checkFrameAge=*/true);
}

void VulkanSamplerCache::evictAll() noexcept {
    evict(/*checkFrameAge=*/false);
}

void VulkanSamplerCache::terminate() noexcept {
    for (auto const& [params, sampler]: mCache) {
        vkDestroySampler(mDevice, sampler, VKALLOC);
        if (params.conversion != VK_NULL_HANDLE && mYcbcrConversionCache) {
            mYcbcrConversionCache->release(params.conversion);
        }
    }
    mCache.clear();
    mExternalRefs.clear();
}

} // namespace filament::backend
