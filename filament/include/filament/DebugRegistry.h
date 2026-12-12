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

//! \file

#ifndef TNT_FILAMENT_DEBUGREGISTRY_H
#define TNT_FILAMENT_DEBUGREGISTRY_H

#include <filament/FilamentAPI.h>

#include <utils/compiler.h>

#include <math/mathfwd.h>

#include <atomic>

#include <stddef.h>
#include <stdint.h>

namespace filament {

class Texture;

/**
 * A registry of runtime properties used exclusively for debugging
 *
 * Filament exposes a few properties that can be queried and set, which control certain debugging
 * features of the engine. These properties can be set at runtime at anytime.
 *
 * Internally, boolean flags used by both the main thread (client side) and backend threads
 * are implemented using std::atomic<bool> to ensure safe cross-thread flipping without data races.
 *
 */
class UTILS_PUBLIC DebugRegistry : public FilamentAPI {
public:

    /**
     * Queries whether a property exists
     * @param name The name of the property to query
     * @return true if the property exists, false otherwise
     */
    bool hasProperty(const char* UTILS_NONNULL name) const noexcept;

    /**
     * Queries the address of a property's data from its name
     * @param name Name of the property we want the data address of
     * @return Address of the data of the \p name property
     * @{
     */
    void* UTILS_NULLABLE getPropertyAddress(const char* UTILS_NONNULL name);

    void const* UTILS_NULLABLE getPropertyAddress(const char* UTILS_NONNULL name) const noexcept;

    template<typename T>
    inline T* UTILS_NULLABLE getPropertyAddress(const char* UTILS_NONNULL name) {
        return static_cast<T*>(getPropertyAddress(name));
    }

    template<typename T>
    inline T const* UTILS_NULLABLE getPropertyAddress(const char* UTILS_NONNULL name) const noexcept {
        return static_cast<T const*>(getPropertyAddress(name));
    }

    template<typename T>
    inline bool getPropertyAddress(const char* UTILS_NONNULL name,
            T* UTILS_NULLABLE* UTILS_NONNULL p) {
        *p = getPropertyAddress<T>(name);
        return *p != nullptr;
    }

    template<typename T>
    inline bool getPropertyAddress(const char* UTILS_NONNULL name,
            T const* UTILS_NULLABLE* UTILS_NONNULL p) const noexcept {
        *p = getPropertyAddress<T>(name);
        return *p != nullptr;
    }
    /** @}*/

    /**
     * Set the value of a property
     * @param name Name of the property to set the value of
     * @param v Value to set
     * @return true if the operation was successful, false otherwise.
     * @{
     */
    bool setProperty(const char* UTILS_NONNULL name, bool v) noexcept;
    bool setProperty(const char* UTILS_NONNULL name, int v) noexcept;
    bool setProperty(const char* UTILS_NONNULL name, float v) noexcept;
    bool setProperty(const char* UTILS_NONNULL name, math::float2 v) noexcept;
    bool setProperty(const char* UTILS_NONNULL name, math::float3 v) noexcept;
    bool setProperty(const char* UTILS_NONNULL name, math::float4 v) noexcept;
    /** @}*/

    /**
     * Get the value of a property
     * @param name Name of the property to get the value of
     * @param v A pointer to a variable which will hold the result
     * @return true if the call was successful and \p v was updated
     * @{
     */
    bool getProperty(const char* UTILS_NONNULL name, bool* UTILS_NONNULL v) const noexcept;
    bool getProperty(const char* UTILS_NONNULL name, int* UTILS_NONNULL v) const noexcept;
    bool getProperty(const char* UTILS_NONNULL name, float* UTILS_NONNULL v) const noexcept;
    bool getProperty(const char* UTILS_NONNULL name, math::float2* UTILS_NONNULL v) const noexcept;
    bool getProperty(const char* UTILS_NONNULL name, math::float3* UTILS_NONNULL v) const noexcept;
    bool getProperty(const char* UTILS_NONNULL name, math::float4* UTILS_NONNULL v) const noexcept;
    /** @}*/

    struct DataSource {
        void const* UTILS_NULLABLE data;
        size_t count;
    };

    /**
     * Queries a data source, i.e. an array of debugging data published by Filament.
     *
     * Some data sources are created by the first query. The data is owned by Filament and is
     * only valid while the data source exists; e.g. "d.view.frame_info", an array of
     * FrameHistory available in debug builds, is removed when its View is destroyed. The data is
     * updated on the main thread, so it must only be read from that thread.
     *
     * @param name Name of the data source to query
     * @return The data source, or {nullptr, 0} if it doesn't exist
     */
    DataSource getDataSource(const char* UTILS_NONNULL name) const noexcept;

    struct FrameHistory {
        using duration_ms = float;
        duration_ms target{};
        duration_ms targetWithHeadroom{};
        duration_ms frameTime{};
        duration_ms frameTimeDenoised{};
        float scale = 1.0f;
        float pid_e = 0.0f;
        float pid_i = 0.0f;
        float pid_d = 0.0f;
    };

    /**
     * Caller-owned render-target textures populated by a zero-perturbation side-tap pass inside
     * PostProcessManager::taa() when enabled. Each texture must be a 2D texture created with
     * Texture::Usage::COLOR_ATTACHMENT | Texture::Usage::BLIT_SRC so the caller can read it back
     * via Renderer::readPixels(). Null targets are skipped.
     */
    struct TaaDebugCaptureTargets {
        Texture* UTILS_NULLABLE colorInput = nullptr;
        Texture* UTILS_NULLABLE depthInput = nullptr;
        Texture* UTILS_NULLABLE motionVectorsInput = nullptr;
        Texture* UTILS_NULLABLE colorOutput = nullptr;
        bool enabled = false;
    };

    /**
     * Per-frame TAA dispatch metadata published through the "d.taa.last_frame_metadata" data
     * source on the main thread when TAA debug capture is enabled.
     */
    struct TaaDebugFrameMetadata {
        uint32_t valid = 0;
        uint32_t sequenceIndex = 0;
        uint32_t sourceTextureWidth = 0;
        uint32_t sourceTextureHeight = 0;
        uint32_t outputTextureWidth = 0;
        uint32_t outputTextureHeight = 0;
        uint32_t colorFormat = 0;
        uint32_t depthFormat = 0;
        uint32_t motionVectorsFormat = 0;
        uint32_t outputFormat = 0;
        uint32_t hasMotionVectors = 0;
        uint32_t hasDepthHistory = 0;
        int32_t sourceViewport[4] = {};     // left, bottom, width, height
        int32_t targetViewport[4] = {};     // left, bottom, width, height
        int32_t vkSourceViewOffset[2] = {}; // top-left x, y inside source texture
        int32_t vkTargetViewOffset[2] = {}; // top-left x, y inside output texture
        float jitter[2] = {};               // sample jitter offset (-current.jitter)
        float previousJitter[2] = {};
        float motionVectorScale[2] = {};
        float motionVectorOffset[2] = {};
        float upscaling = 1.0f;
        float sharpness = 0.0f;
        float feedback = 0.0f;
        float varianceGamma = 0.0f;
        float motionHoldAmount = 0.0f;
        float ev100 = 0.0f;
        float rawExposure = 1.0f;
        float minDepth = 0.0f;
        float maxDepth = 1.0f;
        float projection[16] = {};          // OpenGL/Filament unpadded clip-from-view (column-major)
        float vulkanProjection[16] = {};    // Vulkan Y-flipped clip-from-view (column-major)
        float view[16] = {};                // view-from-world (column-major)
        float reprojection[16] = {};        // built-in taa.mat reprojection matrix (column-major)
    };

    /**
     * Configures the optional zero-perturbation TAA debug capture targets. Pass a
     * default-constructed struct to disable and clear all texture references before destroying
     * the textures.
     */
    void setTaaDebugCapture(TaaDebugCaptureTargets const& targets) noexcept;

protected:
    // prevent heap allocation
    ~DebugRegistry() = default;
};


} // namespace filament

#endif /* TNT_FILAMENT_DEBUGREGISTRY_H */
