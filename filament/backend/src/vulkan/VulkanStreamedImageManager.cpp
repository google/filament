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

#include "VulkanStreamedImageManager.h"

#include "VulkanDescriptorSetCache.h"
#include "VulkanDescriptorSetLayoutCache.h"
#include "VulkanExternalImageManager.h"
#include "VulkanSamplerCache.h"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace filament::backend {
VulkanStreamedImageManager::VulkanStreamedImageManager(VulkanExternalImageManager* manager)
        : mExternalImageManager(manager) {}

VulkanStreamedImageManager::~VulkanStreamedImageManager() = default;

void VulkanStreamedImageManager::terminate() {
    mStreamedTexturesBindings.clear();
    mStreamTextures.clear();
    mCurrentImages.clear();
    mAccessCounter = 0;
}

void VulkanStreamedImageManager::bindStreamedTexture(
        fvkmemory::resource_ptr<VulkanDescriptorSet> set,
        uint8_t bindingPoint, fvkmemory::resource_ptr<VulkanTexture> image,
        SamplerParams samplerParams) {
    auto const stream = image->getStream();
    if (stream->isDestroyed()) {
        // This stream will never provide an image, and it can't be removed from the set anymore.
        unbindStreamedTexture(set, bindingPoint);
        return;
    }

    auto const id = stream.id();
    auto const current = std::find_if(mCurrentImages.begin(), mCurrentImages.end(),
            [id](CurrentImage const& entry) { return entry.stream == id; });
    if (current != mCurrentImages.end()) {
        mExternalImageManager->bindExternallySampledTexture(set, bindingPoint, current->image,
                samplerParams);
    }

    auto iter = std::find_if(mStreamedTexturesBindings.begin(), mStreamedTexturesBindings.end(),
            [&set, bindingPoint](StreamedTextureBinding const& binding) {
                return binding.set == set && binding.binding == bindingPoint;
            });
    set->isStreamedTextureBound = true;
    if (iter != mStreamedTexturesBindings.end()) {
        iter->image = std::move(image);
        iter->samplerParams = samplerParams;
        return;
    }
    mStreamedTexturesBindings.push_back(
            { bindingPoint, std::move(image), std::move(set), samplerParams });
}

void VulkanStreamedImageManager::unbindStreamedTexture(
        fvkmemory::resource_ptr<VulkanDescriptorSet> set,
        uint8_t bindingPoint) {
    auto iter = std::remove_if(mStreamedTexturesBindings.begin(), mStreamedTexturesBindings.end(),
            [&](StreamedTextureBinding& binding) {
                return ((binding.set == set) && (binding.binding == bindingPoint));
            });
    mStreamedTexturesBindings.erase(iter, mStreamedTexturesBindings.end());
}

void VulkanStreamedImageManager::removeDescriptorSet(
        fvkmemory::resource_ptr<VulkanDescriptorSet> set) {
    auto iter = std::remove_if(mStreamedTexturesBindings.begin(), mStreamedTexturesBindings.end(),
            [&set](StreamedTextureBinding const& binding) {
                return binding.set == set;
            });
    mStreamedTexturesBindings.erase(iter, mStreamedTexturesBindings.end());
}

void VulkanStreamedImageManager::onStreamAcquireImage(fvkmemory::resource_ptr<VulkanTexture> image,
        fvkmemory::resource_ptr<VulkanStream> stream) {
    auto const id = stream.id();
    auto const current = std::find_if(mCurrentImages.begin(), mCurrentImages.end(),
            [id](CurrentImage const& entry) { return entry.stream == id; });
    if (current != mCurrentImages.end()) {
        current->image = image;
    } else {
        mCurrentImages.push_back({ id, image });
    }

    for (StreamedTextureBinding& data: mStreamedTexturesBindings) {
        // Find the right stream
        if (data.image->getStream() == stream) {
            mExternalImageManager->bindExternallySampledTexture(data.set, data.binding, image,
                    data.samplerParams);
        }
    }
}

fvkmemory::resource_ptr<VulkanTexture> VulkanStreamedImageManager::getTexture(
        fvkmemory::resource_ptr<VulkanStream> stream, void* ahb) {
    auto const id = stream.id();
    auto iter = std::find_if(mStreamTextures.begin(), mStreamTextures.end(),
            [id, ahb](StreamTexture const& entry) {
                return entry.matches(id, ahb);
            });
    if (iter == mStreamTextures.end()) {
        return {};
    }
    iter->lastUsed = ++mAccessCounter;
    return iter->texture;
}

void VulkanStreamedImageManager::pushImage(fvkmemory::resource_ptr<VulkanStream> stream, void* ahb,
        fvkmemory::resource_ptr<VulkanTexture> tex) {
    // removeStream() has already run for this stream and will never run again, so anything we
    // cache here would be retained until terminate(). Note that the entry would also be keyed on a
    // dead stream, which a future stream could alias.
    if (stream->isDestroyed()) {
        return;
    }
    auto const id = stream.id();
    size_t streamCount = 0;
    auto oldest = mStreamTextures.end();
    for (auto it = mStreamTextures.begin(); it != mStreamTextures.end(); ++it) {
        if (it->matches(id, ahb)) {
            it->texture = std::move(tex);
            it->lastUsed = ++mAccessCounter;
            return;
        }
        if (it->stream == id) {
            ++streamCount;
            if (oldest == mStreamTextures.end() || it->lastUsed < oldest->lastUsed) {
                oldest = it;
            }
        }
    }
    if (streamCount >= MAX_CACHED_TEXTURES_PER_STREAM) {
        mStreamTextures.erase(oldest);
    }
    mStreamTextures.push_back({ id, ahb, std::move(tex), ++mAccessCounter });
}

void VulkanStreamedImageManager::removeStream(fvkmemory::resource_ptr<VulkanStream> stream) {
    auto const id = stream.id();
    auto iter = std::remove_if(mStreamTextures.begin(), mStreamTextures.end(),
            [id](StreamTexture const& entry) {
                return entry.stream == id;
            });
    mStreamTextures.erase(iter, mStreamTextures.end());

    auto currentIter = std::remove_if(mCurrentImages.begin(), mCurrentImages.end(),
            [id](CurrentImage const& entry) { return entry.stream == id; });
    mCurrentImages.erase(currentIter, mCurrentImages.end());

    // The sets keep the last image of the stream until they are destroyed or the binding is
    // replaced: their layouts have its immutable sampler, and they could still be used for drawing.
    auto bindingIter = std::remove_if(mStreamedTexturesBindings.begin(),
            mStreamedTexturesBindings.end(),
            [&stream](StreamedTextureBinding const& binding) {
                return binding.image->getStream() == stream;
            });
    mStreamedTexturesBindings.erase(bindingIter, mStreamedTexturesBindings.end());
}

} // namespace filament::backend
