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

#ifndef TNT_FILAMAT_UIR_DUAL_PRECISION_PASS_H
#define TNT_FILAMAT_UIR_DUAL_PRECISION_PASS_H

#include <filair/Format.h>

#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace spvtools::opt {
class IRContext;
class Instruction;
} // namespace spvtools::opt

namespace filamat::uir {

// Largest finite IEEE-754 binary16 magnitude: (2 - 2^-10) * 2^15 = 65504.0f (0x477FE000u).
inline constexpr float kMaxHalfFinite = 65504.0f;

// Diagnostic counters populated by computeStageBPrecision() for apples-to-apples fp16 parity
// audits against SPIRV-Tools' ConvertRelaxedToHalfPass on identical Stage A SPIR-V input.
struct DualPrecisionStats {
    uint32_t totalInstCount = 0;               // All instructions in function basic blocks
    uint32_t halfOpCountAll = 0;               // f32-based in halfIds excl. Load/Phi/Variable
    uint32_t halfOpCountNoFConvert = 0;        // halfOpCountAll also excl. OpFConvert
    uint32_t float32OpCount = 0;               // f32-based not in halfIds excl. Load/Phi/Var/FCvt
    uint32_t explicit16OpCount = 0;            // f16-based in explicit16Ids excl. Load/Phi/Var/FCvt
    uint32_t promotedUnpackHalf2x16Count = 0;  // GLSLstd450UnpackHalf2x16 promoted to halfIds
    uint32_t relaxedFConvertCount = 0;         // Relaxed f32-result OpFConvert placed in halfIds
    uint32_t relaxedFConvertToCopyCount = 0;   // Subset of above with f16 operand (-> OpCopyObject)
    uint32_t halfCompareCount = 0;             // Relaxed f32 OpFOrd*/OpFUnord* in closedRelaxed
    // 0-DefUseManager-user closure ops not vacuously relaxed (matches ConvertRelaxedToHalfPass;
    // ops carrying OpName/OpDecorate have a DefUse user and are not counted).
    uint32_t zeroUserClosureSkippedCount = 0;
    uint32_t unsafeHalfConstCount = 0;         // unsafeHalfConstIds.size()
    uint32_t demotedUnsafeConstOpCount = 0;    // Half-eligible ops & float compares demoted by A7
};

struct DualPrecisionInfo {
    std::unordered_set<uint32_t> decoratedRelaxed;
    std::unordered_set<uint32_t> closedRelaxed;
    std::unordered_set<uint32_t> halfIds;
    std::unordered_set<uint32_t> explicit16Ids;
    std::unordered_set<uint32_t> unsafeHalfConstIds;
    std::unordered_set<uint32_t> glsl450ImportIds;
    uint32_t glsl450ImportId = 0; // First "GLSL.std.450" OpExtInstImport ID, or 0 if absent.
    DualPrecisionStats stats;

    filair::PrecisionClass precOf(uint32_t id) const noexcept {
        if (explicit16Ids.count(id) != 0u) {
            return filair::PrecisionClass::Explicit16;
        }
        if (halfIds.count(id) != 0u) {
            return filair::PrecisionClass::RelaxedHalf16;
        }
        if (decoratedRelaxed.count(id) != 0u) {
            return filair::PrecisionClass::RelaxedKeep32OnMsl;
        }
        return filair::PrecisionClass::High32;
    }

    bool isGlsl450Import(uint32_t id) const noexcept {
        return id != 0u && glsl450ImportIds.count(id) != 0u;
    }

    bool isUnsafeHalfConst(uint32_t id) const noexcept {
        return id != 0u && unsafeHalfConstIds.count(id) != 0u;
    }
};

// Runs Stage B read-only RelaxedPrecision closure on an existing SPIRV-Tools IRContext (non-const
// because IRContext::get_def_use_mgr() lazily builds analyses). Resets outInfo and outError on
// entry; clears outInfo and populates outError on failure.
bool computeStageBPrecision(spvtools::opt::IRContext* ctx, DualPrecisionInfo& outInfo,
        std::string& outError);

// Convenience overload that parses a SPIR-V 1.3 binary without exposing SPIRV-Tools optimizer
// headers to callers (e.g. unit tests and audit tools).
bool computeStageBPrecision(const std::vector<uint32_t>& spirv, DualPrecisionInfo& outInfo,
        std::string& outError);

// Returns true iff an IEEE-754 binary32 value does not overflow finite binary16 range
// (i.e. !(std::isfinite(value) && std::fabs(value) > kMaxHalfFinite); +/-inf and NaNs return true).
bool isHalfFloatLiteralSafe(float value) noexcept;
bool isHalfFloatBitsSafe(uint32_t f32Bits) noexcept;

// Recursively validates that a SPIR-V constant ID contains no finite float32 literal exceeding
// kMaxHalfFinite, no non-16/32-bit float literal (e.g. f64), and no runtime-overridable float32/f64
// OpSpecConstant / OpSpecConstantOp. Guards cycles and recursion depth; fails closed on invalid ID.
bool isHalfFloatConstantSafe(spvtools::opt::IRContext* ctx, uint32_t constId);

// Shared Stage B / Stage D type and opcode predicates (uint32_t opcodes avoid SPIR-V headers here).
bool isFloat32Based(spvtools::opt::IRContext* ctx, uint32_t typeId) noexcept;
bool isFloat16Based(spvtools::opt::IRContext* ctx, uint32_t typeId) noexcept;
bool isStructBased(spvtools::opt::IRContext* ctx, uint32_t typeId) noexcept;
bool isHalfArithOp(const spvtools::opt::Instruction* inst,
        const DualPrecisionInfo& info) noexcept;
bool isCoreHalfArithOp(uint32_t spvOp) noexcept;
bool isGlsl450HalfArithOp(uint32_t extOp) noexcept;
bool isImageOp(uint32_t spvOp) noexcept;
bool isDerivativeOrImplicitLodOp(uint32_t spvOp) noexcept;

} // namespace filamat::uir

#endif // TNT_FILAMAT_UIR_DUAL_PRECISION_PASS_H
