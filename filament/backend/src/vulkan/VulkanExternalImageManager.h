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

#ifndef TNT_FILAMENT_BACKEND_CACHING_VULKANEXTERNALIMAGEMANAGER_H
#define TNT_FILAMENT_BACKEND_CACHING_VULKANEXTERNALIMAGEMANAGER_H

#include "VulkanHandles.h"

#include <backend/DriverEnums.h>

#include <utils/bitset.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace test {
struct VulkanExternalImageTestPeer;
} // namespace test

namespace filament::backend {

class VulkanYcbcrConversionCache;
class VulkanSamplerCache;
class VulkanDescriptorSetLayoutCache;
class VulkanDescriptorSetCache;

// Manages the logic of external images and their quirks wrt Vulkan.
class VulkanExternalImageManager {
public:

    VulkanExternalImageManager(
            VulkanSamplerCache* samplerCache,
            VulkanYcbcrConversionCache* ycbcrConversionCache,
            VulkanDescriptorSetCache* setCache,
            VulkanDescriptorSetLayoutCache* layoutCache);

    ~VulkanExternalImageManager();

    void terminate();

    using SetArray = std::array<fvkmemory::resource_ptr<VulkanDescriptorSet>,
            VulkanDescriptorSetLayout::UNIQUE_DESCRIPTOR_SET_COUNT>;

    using LayoutArray = std::array<fvkmemory::resource_ptr<VulkanDescriptorSetLayout>,
            VulkanDescriptorSetLayout::UNIQUE_DESCRIPTOR_SET_COUNT>;

    using VkLayoutArray = VulkanDescriptorSetLayout::DescriptorSetLayoutArray;

    void removeDescriptorSet(fvkmemory::resource_ptr<VulkanDescriptorSet> set);

    // Associates `image` with a binding of `set`, and flags `set` with the minimum amount of work
    // that bindDescriptorSet() needs to do: isLayoutDirty if the immutable sampler of the binding
    // is new or has changed, or isExternalImageDirty if only the image has.
    void bindExternallySampledTexture(fvkmemory::resource_ptr<VulkanDescriptorSet> set,
            uint8_t bindingPoint, fvkmemory::resource_ptr<VulkanTexture> image,
            SamplerParams samplerParams);

    // Returns true if there was an externally sampled image at `bindingPoint`, in which case the
    // layout of `set` must be updated.
    bool clearTextureBinding(fvkmemory::resource_ptr<VulkanDescriptorSet> set,
                             uint8_t bindingPoint);

    // Whether any descriptor set currently has an externally sampled image.
    bool hasBindings() const noexcept { return !mSetBindings.empty(); }

    VkSamplerYcbcrConversion getVkSamplerYcbcrConversion(
            VulkanPlatform::ExternalImageMetadata const& metadata);

    // - Update the descriptor set layout with the external samplers. This layout will be assign the
    // respective immutable samplers to the layout.
    // - Switch from binding the base layout to the new one.
    // - Create a new descriptor set based on the new layout and copy the old descriptor set
    // bindings that don't use external samplers.
    // - Update the bindings that use external samplers.
    // The bindings in `excludeBindings` are not copied from the old descriptor set; the caller must
    // update them.
    void updateSetAndLayout(fvkmemory::resource_ptr<VulkanDescriptorSet> set,
            utils::bitset64 excludeBindings = {});

    // Update the bindings that use external samplers, without changing the descriptor set layout.
    // This is only valid if none of the immutable samplers have changed. A new descriptor set is
    // only created if the current one is still in use by the GPU.
    void updateExternalImages(fvkmemory::resource_ptr<VulkanDescriptorSet> set);

private:
    friend struct ::test::VulkanExternalImageTestPeer;

    VulkanSamplerCache* mSamplerCache;
    VulkanYcbcrConversionCache* mYcbcrConversionCache;
    VulkanDescriptorSetCache* mDescriptorSetCache;
    VulkanDescriptorSetLayoutCache* mDescriptorSetLayoutCache;

    using SetAndLayout = std::pair<fvkmemory::resource_ptr<VulkanDescriptorSet>,
            fvkmemory::resource_ptr<VulkanDescriptorSetLayout>>;

    struct SetBindingInfo {
        uint8_t binding = 0;
        fvkmemory::resource_ptr<VulkanTexture> image;
        fvkmemory::resource_ptr<VulkanDescriptorSet> set;
        VkSampler sampler = VK_NULL_HANDLE;
    };

    // A descriptor set has at most one entry per binding point.
    struct SetBindings {
        std::array<SetBindingInfo const*, VulkanDescriptorSetLayout::MAX_BINDINGS> bindings;
        size_t count = 0;
        // The bindings that are declared as external samplers in the layout.
        fvkutils::SamplerBitmask externalSamplers;
    };

    // Gathers the bindings of `set`. The result points into mSetBindings.
    SetBindings getSetBindings(
            fvkmemory::resource_ptr<VulkanDescriptorSet> const& set) const noexcept;

    void writeSetBindings(fvkmemory::resource_ptr<VulkanDescriptorSet> const& set,
            SetBindings const& setBindings) const noexcept;

    // Use vectors instead of hash maps because we only expect small number of entries.
    std::vector<SetBindingInfo> mSetBindings;
};

} // filament::backend

#endif // TNT_FILAMENT_BACKEND_CACHING_VULKANEXTERNALIMAGEMANAGER_H
