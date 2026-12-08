/*
 * Copyright (C) 2023 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_OPENGLBLOBCACHE_H
#define TNT_FILAMENT_BACKEND_OPENGLBLOBCACHE_H

#include "BlobCacheKey.h"
#include "gl_headers.h"

#include <backend/Program.h>

#include <stdint.h>

namespace filament::backend {

class Platform;
class OpenGLContext;

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
// Returns true when a mixed-stage (UIR + legacy GLSL) graphics program requires UIR inter-stage
// varyings to omit `layout(location = N)` so they match the companion legacy stage by name.
// Returns false immediately with zero byte scanning for pure-UIR and pure-legacy programs.
bool shouldOmitVaryingLocationsForMixedStage(bool isDesktopGl, bool useModernVer,
        Program::ShaderSource const& shadersSource,
        Program::ShaderIrSources const& shadersIr) noexcept;
#endif

class OpenGLBlobCache {
public:
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
    // Shared UIR GLSL target-flag layout (used by both OpenGLBlobCache and
    // ShaderCompilerService to guarantee cache-key / rehydration parity).
    static constexpr uint64_t kUirFlagDesktopGl             = 1ull << 0;
    static constexpr uint64_t kUirFlagModernVer             = 1ull << 1;
    static constexpr uint64_t kUirFlagEmulateDesktopPacking = 1ull << 2;
    static constexpr uint64_t kUirFlagUseFramebufferFetch   = 1ull << 3;
    static constexpr uint64_t kUirFlagWorkaroundPowerVr     = 1ull << 4;
    static constexpr uint64_t kUirFlagStripTexBiasOffset    = 1ull << 5; // reserved
    static constexpr uint64_t kUirFlagScalarizeHighpStructs = 1ull << 6; // reserved
    static constexpr uint64_t kUirFlagOmitVaryingLocations  = 1ull << 7;
    static constexpr unsigned kUirMultiviewShift            = 8u;
    static constexpr unsigned kUirSchemaVersionShift        = 56u;
    static constexpr uint8_t  kUirGlslSchemaVersion         = 1u;

    static uint64_t computeStaticTargetFlags(OpenGLContext const& gl) noexcept;
    static bool extractPowerVrWorkaround(
            BlobCacheKey::SpecializationConstants const& specConstants) noexcept;
    static bool usesMultiview(bool isMultiview,
            Program::ShaderIrSources const& shadersIr) noexcept;
#endif
    static uint8_t extractMultiviewViewCount(
            BlobCacheKey::SpecializationConstants const& specConstants) noexcept;
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
    static bool shouldOmitVaryingLocations(bool isDesktopGl, bool useModernVer,
            Program::ShaderSource const& shadersSource,
            Program::ShaderIrSources const& shadersIr) noexcept;
#endif

    explicit OpenGLBlobCache(OpenGLContext& gl) noexcept;

    GLuint retrieve(BlobCacheKey* key, Platform& platform,
            Program const& program) const noexcept;

    void insert(Platform& platform,
            BlobCacheKey const& key, GLuint program) noexcept;

private:
    struct Blob;
    bool mCachingSupported = false;
#if FILAMENT_SUPPORTS_UNIVERSAL_IR && !defined(FILAMENT_SILENCE_NOT_SUPPORTED_BY_ES2)
    uint64_t mGlTargetFlags = 0;
#endif
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_OPENGLBLOBCACHE_H
