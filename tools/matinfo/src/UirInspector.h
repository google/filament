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

#ifndef TNT_MATINFO_UIR_INSPECTOR_H
#define TNT_MATINFO_UIR_INSPECTOR_H

#include <filair/Format.h>
#include <filair/Reader.h>

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

namespace filaflat {
class ChunkContainer;
} // namespace filaflat

namespace matinfo {

enum class GlslTarget : uint8_t {
    DEFAULT = 0,
    ES_300,
    ES_310,
    GL_410,
    GL_430,
};

enum class RehydrateTarget : uint8_t {
    GLSL = 0,
    SPIRV,
    MSL,
};

struct UirOptions {
    bool fromIr = false;
    bool printIr = false;
    bool hasIrEntryIndex = false;
    uint32_t irEntryIndex = 0;
    bool printIrStats = false;
    bool hasRehydrateOption = false;
    bool hasMultiviewViews = false;
    GlslTarget glslTarget = GlslTarget::DEFAULT;
    filair::SpecConstMode specMode = filair::SpecConstMode::FOLD_AND_PRUNE;
    bool emulateDesktopPacking = false;
    bool useFramebufferFetch = false;
    bool omitVaryingLocations = false;
    bool workaroundPowerVr = false;
    bool stripTextureBiasOffset = false;
    uint8_t multiviewViewCount = 2;
    std::vector<filair::SpecConstOverride> specOverrides;
};

struct UirPackageInfo {
    bool present = false;
    bool hasSideband = false;
    size_t rawUirSize = 0;
    size_t alignedUirSize = 0;
    size_t uirPaddingBytes = 0;
    size_t rawSidebandSize = 0;
    size_t sidebandPaddingBytes = 0;
    filair::UirPackageView view;
};

bool parseUint64Strict(const char* str, uint64_t& out) noexcept;
bool parseUint32Strict(const char* str, uint32_t& out) noexcept;
bool parseMultiviewCountStrict(const char* str, uint8_t& out, std::string& error);
bool parseSpecModeStrict(const char* str, filair::SpecConstMode& out, std::string& error);
bool parseSpecConstOverride(const char* str, std::vector<filair::SpecConstOverride>& overrides,
        std::string& error);

// Parses MAT_UIR (and optional MAT_UIRS) from an 8-byte-aligned ChunkContainer buffer.
// Returns true iff MAT_UIR is present and valid. If absent, out.present is false and error is set.
bool parseUirPackage(const filaflat::ChunkContainer& container, UirPackageInfo& out,
        std::string& error);

// Builds filair::RehydrateOptions for a specific entry and validates compatibility with target
// flags and the entry's specialization constant slice. Warnings (e.g. intrinsic spec IDs) are
// written to errOut.
bool buildRehydrateOptions(const filair::UirPackageView& pkg, uint32_t entryIndex,
        const UirOptions& uirOpts, RehydrateTarget target, filair::RehydrateOptions& out,
        std::ostream& errOut, std::string& error);

void printUirSummary(std::ostream& out, const filaflat::ChunkContainer& container,
        const UirPackageInfo& info);

void printUirStats(std::ostream& out, const UirPackageInfo& info);

bool printUir(std::ostream& out, std::ostream& errOut, const filaflat::ChunkContainer& container,
        const UirPackageInfo& info, bool singleEntry, uint32_t entryIndex);

bool validateUirEntryForApi(const UirPackageInfo& info, uint32_t entryIndex,
        uint16_t requiredApiBit, const char* targetName, std::string& error);
bool validateMslSidebandForEntry(const UirPackageInfo& info, uint32_t entryIndex,
        std::string& error);

std::string formatUirApiMask(uint16_t mask);
const char* uirShaderModelName(uint8_t shaderModel) noexcept;
const char* uirStageName(uint8_t stage) noexcept;

} // namespace matinfo

#endif // TNT_MATINFO_UIR_INSPECTOR_H
