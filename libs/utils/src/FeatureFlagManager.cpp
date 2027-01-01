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

#include <private/utils/FeatureFlagManager.h>

#include <utils/compiler.h>
#include <utils/debug.h>
#include <utils/Logger.h>
#include <utils/Panic.h>
#include <utils/Slice.h>

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include <stdio.h>
#include <stdlib.h>

namespace utils {

namespace {

#ifdef __ANDROID__
std::string_view getFeatureFlagFromEnvironment(char const* const name, std::array<char, 128>& storage) {
    // since API 26 there is no limit to the property name
    char propertyName[128];
    snprintf(propertyName, 128, "debug.%s", name);
    int const length = __system_property_get(propertyName, storage.data());
    if (length > 0) {
        return { storage.data(), size_t(length) };
    }
    return {};
}
#else
std::string_view getFeatureFlagFromEnvironment(char const* const name, std::array<char, 128>&) {
    char const* const env = getenv(name);
    // ReSharper disable once CppDFALocalValueEscapesFunction
    return env ? std::string_view{env} : std::string_view{};
}
#endif

void overrideFeatureDefaults(Slice<FeatureFlagManager::FeatureFlag> const& features) {
    std::array<char, 128> storage;
    UTILS_NOUNROLL
    for (auto const& feature : features) {
        std::string_view const value = getFeatureFlagFromEnvironment(feature.name, storage);
        if (!value.empty()) {
            if (value == "1" || value == "true") {
                *const_cast<bool*>(feature.value) = true;
            } else if (value == "0" || value == "false") {
                *const_cast<bool*>(feature.value) = false;
            }
            LOG(INFO) << "FeatureFlagManager: overriding " << feature.name << " to " << *feature.value;
        }
    }
}

using Features = decltype(FeatureFlagManager::features);

struct FeatureDesc {
    char const* name;
    char const* description;
    uint16_t offset;
    bool constant = true;
};

constexpr std::array<FeatureDesc, sizeof(Features)> kFeatureDescriptors{{
        { "backend.disable_parallel_shader_compile",
          "Disable parallel shader compilation in GL and Metal backends.",
          offsetof(Features, backend.disable_parallel_shader_compile) },
        { "backend.disable_amortized_shader_compile",
          "Disable amortized shader compilation in GL backend.",
          offsetof(Features, backend.disable_amortized_shader_compile) },
        { "backend.disable_handle_use_after_free_check",
          "Disable Handle<> use-after-free checks.",
          offsetof(Features, backend.disable_handle_use_after_free_check) },
        { "backend.disable_heap_handle_tags",
          "Disable Handle<> tags for heap-allocated handles.",
          offsetof(Features, backend.disable_heap_handle_tags) },
        { "backend.enable_asynchronous_operation",
          "Enable asynchronous operation for resource management.",
          offsetof(Features, backend.enable_asynchronous_operation) },
        { "backend.enable_priority_override_mitigation",
          "Enable thread priority elevation to mitigate priority inversion during shader compilation.",
          offsetof(Features, backend.enable_priority_override_mitigation) },
        { "backend.opengl.assert_native_window_is_valid",
          "Asserts that the ANativeWindow is valid when rendering starts.",
          offsetof(Features, backend.opengl.assert_native_window_is_valid) },
        { "engine.color_grading.use_1d_lut",
          "Uses a 1D LUT for color grading.",
          offsetof(Features, engine.color_grading.use_1d_lut), false },
        { "engine.color_grading.use_optimized_default_builder",
          "Uses NEON fast math for color grading LUT generation.",
          offsetof(Features, engine.color_grading.use_optimized_default_builder), false },
        { "engine.shadows.use_shadow_atlas",
          "Uses an array of atlases to store shadow maps.",
          offsetof(Features, engine.shadows.use_shadow_atlas), false },
        { "engine.debug.assert_material_instance_in_use",
          "Assert when a MaterialInstance is destroyed while it is in use by RenderableManager.",
          offsetof(Features, engine.debug.assert_material_instance_in_use), false },
        { "engine.debug.assert_destroy_material_before_material_instance",
          "Assert when a Material is destroyed but its instances are still alive.",
          offsetof(Features, engine.debug.assert_destroy_material_before_material_instance), false },
        { "engine.debug.assert_vertex_buffer_count_exceeds_8",
          "Assert when a client's number of buffers for a VertexBuffer exceeds 8.",
          offsetof(Features, engine.debug.assert_vertex_buffer_count_exceeds_8), false },
        { "engine.debug.assert_vertex_buffer_attribute_stride_mult_of_4",
          "Assert that the attribute stride of a vertex buffer is a multiple of 4.",
          offsetof(Features, engine.debug.assert_vertex_buffer_attribute_stride_mult_of_4), false },
        { "backend.vulkan.enable_pipeline_cache_prewarming",
          "Enables an experimental approach to parallel shader compilation on Vulkan.",
          offsetof(Features, backend.vulkan.enable_pipeline_cache_prewarming), false },
        { "engine.enable_program_cache",
          "Enable the shader program cache.",
          offsetof(Features, engine.enable_program_cache) },
        { "backend.vulkan.enable_staging_buffer_bypass",
          "vulkan: enable a staging bypass logic for unified memory architecture.",
          offsetof(Features, backend.vulkan.enable_staging_buffer_bypass), false },
        { "backend.vulkan.enable_acquire_swapchain_in_make_current",
          "vulkan: acquire the swapchain in makeCurrent() instead of beginRenderPass().",
          offsetof(Features, backend.vulkan.enable_acquire_swapchain_in_make_current), false },
        { "backend.vulkan.enable_pipeline_dynamic_state",
          "vulkan: allow the usage of dynamic state when creating pipelines.",
          offsetof(Features, backend.vulkan.enable_pipeline_dynamic_state), false },
        { "backend.vulkan.enable_pipeline_cache_persistence",
          "vulkan: persist the pipeline cache through the platform's blob cache.",
          offsetof(Features, backend.vulkan.enable_pipeline_cache_persistence), false },
        { "backend.vulkan.enable_swapchain_pre_transform",
          "vulkan: match swapchain preTransform to surface currentTransform for hardware composition.",
          offsetof(Features, backend.vulkan.enable_swapchain_pre_transform), false },
        { "engine.debug.assert_material_instance_texture_descriptor_set_compatible",
          "Assert that the textures in a material instance are compatible with descriptor set.",
          offsetof(Features, engine.debug.assert_material_instance_texture_descriptor_set_compatible), false },
        { "engine.debug.assert_texture_can_generate_mipmap",
          "Assert if a texture has the correct usage set for generating mipmaps.",
          offsetof(Features, engine.debug.assert_texture_can_generate_mipmap), false },
        { "material.check_crc32_after_loading",
          "Verify the checksum of package data when a material is loaded.",
          offsetof(Features, material.check_crc32_after_loading), false },
        { "material.enable_material_instance_uniform_batching",
          "Make all MaterialInstances share a common large uniform buffer and use sub-allocations within it.",
          offsetof(Features, material.enable_material_instance_uniform_batching) },
        { "engine.frame_info.disable_gpu_complete_metric",
          "Disable Renderer::FrameInfo::gpuFrameComplete reporting",
          offsetof(Features, engine.frame_info.disable_gpu_complete_metric) },
        { "engine.skip_frame_when_cpu_ahead_of_display",
          "Automatically skip frames when the CPU gets ahead of the display.",
          offsetof(Features, engine.skip_frame_when_cpu_ahead_of_display) },
        { "material.enable_fog_as_postprocess",
          "Fog is applied as a separate pass for opaque objects.",
          offsetof(Features, material.enable_fog_as_postprocess) },
        { "material.check_device_sampler_limits",
          "Validate the samplers of a material against the device's per-stage limits when it is loaded.",
          offsetof(Features, material.check_device_sampler_limits) },
        { "view.enable_grid_based_world_origin",
          "Enable grid-based world origin snapping to improve precision and avoid per-frame transform updates.",
          offsetof(Features, view.enable_grid_based_world_origin) },
}};

} // anonymous

FeatureFlagManager::FeatureFlagManager() {
    auto const* const base = reinterpret_cast<bool const*>(&features);
    UTILS_NOUNROLL
    for (size_t i = 0; i < mFeatures.size(); ++i) {
        auto const& desc = kFeatureDescriptors[i];
        mFeatures[i] = { desc.name, desc.description, base + desc.offset, desc.constant };
    }
    overrideFeatureDefaults({ mFeatures.data(), mFeatures.size() });
}

FeatureFlagManager::~FeatureFlagManager() noexcept = default;

bool FeatureFlagManager::setFeatureFlag(char const* name, bool const value) noexcept {
    auto* const p = getFeatureFlagPtr(name);
    if (p) {
        *p = value;
    }
    return p != nullptr;
}

std::optional<bool> FeatureFlagManager::getFeatureFlag(char const* name) const noexcept {
    if (auto* const p = getFeatureFlagPtr(name, true)) {
        return *p;
    }
    return std::nullopt;
}

bool* FeatureFlagManager::getFeatureFlagPtr(std::string_view name, bool const allowConstant) const noexcept {
    auto const pos = std::find_if(mFeatures.begin(), mFeatures.end(),
            [name](FeatureFlag const& entry) {
                return name == entry.name;
            });

    return (pos != mFeatures.end() && (!pos->constant || allowConstant)) ?
           const_cast<bool*>(pos->value) : nullptr;
}

} // namespace filament
