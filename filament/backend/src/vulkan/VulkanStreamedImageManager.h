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

#ifndef TNT_FILAMENT_BACKEND_CACHING_VULKANSTREAMEDIMAGEMANAGER_H
#define TNT_FILAMENT_BACKEND_CACHING_VULKANSTREAMEDIMAGEMANAGER_H

#include "VulkanHandles.h"

#include <backend/DriverEnums.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace test {
struct VulkanExternalImageTestPeer;
} // namespace test

namespace filament::backend {

class VulkanExternalImageManager;
class VulkanDescriptorSetCache;
class VulkanSamplerCache;

// Manages the logic of streamed images.
class VulkanStreamedImageManager {
public:
    // The number of imported images to keep per stream. Producers cycle through a small, fixed set
    // of buffers, but they reallocate them when e.g. the resolution of the video changes.
    static constexpr size_t MAX_CACHED_TEXTURES_PER_STREAM = 8;

    VulkanStreamedImageManager(
            VulkanExternalImageManager* manager);
    ~VulkanStreamedImageManager();
    void terminate();

public:
    void bindStreamedTexture(fvkmemory::resource_ptr<VulkanDescriptorSet> set, uint8_t bindingPoint,
            fvkmemory::resource_ptr<VulkanTexture> image, SamplerParams samplerParams);
    void unbindStreamedTexture(fvkmemory::resource_ptr<VulkanDescriptorSet> set,
            uint8_t bindingPoint);
    void removeDescriptorSet(fvkmemory::resource_ptr<VulkanDescriptorSet> set);
    void onStreamAcquireImage(fvkmemory::resource_ptr<VulkanTexture> image,
            fvkmemory::resource_ptr<VulkanStream> stream);

    // The following methods are only called from the backend thread.
    fvkmemory::resource_ptr<VulkanTexture> getTexture(
            fvkmemory::resource_ptr<VulkanStream> stream, void* ahb);
    // Caches the texture of an image. This evicts the least recently used texture of the stream if
    // it already has MAX_CACHED_TEXTURES_PER_STREAM of them.
    void pushImage(fvkmemory::resource_ptr<VulkanStream> stream, void* ahb,
            fvkmemory::resource_ptr<VulkanTexture> tex);
    void removeStream(fvkmemory::resource_ptr<VulkanStream> stream);

    // Whether any descriptor set currently has a streamed texture.
    bool hasBindings() const noexcept { return !mStreamedTexturesBindings.empty(); }

private:
    friend struct ::test::VulkanExternalImageTestPeer;

    struct StreamedTextureBinding {
        uint8_t binding = 0;
        fvkmemory::resource_ptr<VulkanTexture> image;
        fvkmemory::resource_ptr<VulkanDescriptorSet> set;
        SamplerParams samplerParams;
    };
    // keep track of all the stream bindings
    std::vector<StreamedTextureBinding> mStreamedTexturesBindings;

    struct StreamTexture {
        // We key on the handle id instead of the VulkanStream pointer: the pointer can be recycled
        // by the handle arena once the stream is destroyed, whereas the id carries an age.
        fvkmemory::HandleId stream = HandleBase::nullid;
        void* image = nullptr;
        fvkmemory::resource_ptr<VulkanTexture> texture;
        uint64_t lastUsed = 0;

        bool matches(fvkmemory::HandleId s, void* i) const { return stream == s && image == i; }
    };
    std::vector<StreamTexture> mStreamTextures;

    struct CurrentImage {
        fvkmemory::HandleId stream = HandleBase::nullid;
        fvkmemory::resource_ptr<VulkanTexture> image;
    };
    // The image that each stream has acquired last, if any. A stream usually acquires its image
    // before the descriptor sets of the frame are created.
    std::vector<CurrentImage> mCurrentImages;

    uint64_t mAccessCounter = 0;

    VulkanExternalImageManager* mExternalImageManager;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_CACHING_VULKANSTREAMEDIMAGEMANAGER_H
