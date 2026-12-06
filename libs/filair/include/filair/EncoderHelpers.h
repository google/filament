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

#ifndef TNT_FILAIR_ENCODER_HELPERS_H
#define TNT_FILAIR_ENCODER_HELPERS_H

#include <filair/Format.h>
#include <filair/Reader.h>

#include <cstddef>
#include <cstdint>

namespace filair {

// ============================================================================
// Private Encoder & Runtime Metadata Tables (UirEmitCommon.cpp, UirReader.cpp)
//
// Private to Filament's offline encoder; not installed to the public SDK
// include/ directory.
// ============================================================================

enum BinOpFlags : uint8_t {
    BOF_NONE         = 0,
    BOF_CMP          = 1u << 0, // returns Bool / bvecN
    BOF_INT_RES_SIGN = 1u << 1, // IAdd/ISub/IMul/Bitwise*: cast operands to result sign
    BOF_OP_UNSIGNED  = 1u << 2, // UDiv/UMod/ULess*...: operands must be unsigned
    BOF_OP_SIGNED    = 1u << 3, // SDiv/SRem/SLess*...: operands must be signed
    BOF_SHIFT        = 1u << 4, // ShiftLeft/ShiftRightLogical/Arithmetic
    BOF_EQ_INT       = 1u << 5, // IEqual/INotEqual: match RHS sign to LHS sign
    BOF_UNORD        = 1u << 6, // FUnord*
    BOF_SPECIAL      = 1u << 7, // Dot/OuterProduct/FMod/FRem/SMod
};

struct BinaryOpInfo {
    uint16_t    spvOp;
    uint8_t     prec;       // C/GLSL/MSL operator precedence (1..14)
    uint8_t     flags;      // BinOpFlags
    const char* infix;      // e.g. " + ", or nullptr for BOF_SPECIAL
    const char* glslVecFn;  // e.g. "lessThan" for vector comparisons, or nullptr
};

enum ExtRetRule : uint8_t {
    ER_SAME   = 0, // return type == arg0 type
    ER_FLOAT  = 1, // TYPE_FLOAT (length, distance, determinant)
    ER_UINT   = 2, // TYPE_UINT (pack*)
    ER_VEC2   = 3, // TYPE_VEC2 (unpack*2x16)
    ER_VEC4   = 4, // TYPE_VEC4 (unpack*4x8)
    ER_TAGGED = 5, // explicitly tagged (integer ops, find*)
};

enum ExtSignMode : uint8_t {
    ESM_NONE          = 0,
    ESM_SIGNED_WRAP   = 1, // SMin/SMax/SClamp/SAbs/SSign
    ESM_UNSIGNED_WRAP = 2, // UMin/UMax/UClamp
    ESM_SIGNED_ARGS   = 3, // FindSMsb
    ESM_UNSIGNED_ARGS = 4, // FindUMsb
};

struct ExtOpInfo {
    uint8_t     glsl450Op;
    uint8_t     arity;
    uint8_t     retRule;    // ExtRetRule
    uint8_t     signMode;   // ExtSignMode
    const char* glslName;
    const char* mslName;    // nullptr => same as glslName (or custom handled)
};

extern const BinaryOpInfo kBinaryOpTable[BOP_COUNT];
extern const ExtOpInfo    kExtOpTable[EOP_COUNT];

// Runtime + encoder mapping helper (used at runtime by emitSpecConstOpExpr)
int spvToUirBinaryOp(uint32_t spvOp) noexcept;

// Type derivation helpers (O(1))
uint16_t makeVectorType(uint16_t scalarTyId, uint8_t dim) noexcept;
uint16_t makeTransposedMatType(const TypeRecord& mtr) noexcept;

// O(1)/bounded runtime expression (TypeId, PrecisionClass) inference (0 heap allocs!)
// Each entry of `letTypePrecs` packs `(uint32_t(typeId) << 2u) | uint32_t(precClass)`.
struct ExprTypePrec {
    uint16_t       typeId;
    PrecisionClass prec;
};

struct InferBudget {
    uint32_t* workUsed = nullptr;
    uint32_t  workLimit = 0u;
    size_t*   bytesScanned = nullptr;
    size_t    bytesLimit = 0u;
    uint32_t  startDepth = 0u;
    const uint8_t* isSpecConst = nullptr;
};

// `fnLocalVarStart == 0xFFFFFFFFu` selects `uint32_t(fn.localVarStart)` (valid indices are always
// <= 0x1FFFFFFEu because SEC_FUNCS is 32-bit byte-sized and sizeof(LocalVarDecl) == 8). Callers
// supporting HDR_HAS_FUNC_EXT with localVarStartHi != 0 pass `pkg.funcLocalVarStart(funcId)`.
ExprTypePrec inferExprTypeAndPrec(
        const UirPackageView& pkg,
        const FuncRecord& fn,
        const uint32_t* letTypePrecs,
        size_t letDepth,
        const uint32_t* evalWords,
        const uint8_t* opP, const uint8_t* opEnd,
        const uint8_t* tagP, const uint8_t* tagEnd,
        const uint8_t* opndP, const uint8_t* opndEnd,
        bool* outFailed = nullptr,
        const InferBudget* budget = nullptr,
        uint32_t fnLocalVarStart = 0xFFFFFFFFu) noexcept;

#if !defined(FILAIR_RUNTIME_ONLY)
// Encoder-only mapping & pool ID discovery helpers
int spvToUirUnaryOp(uint32_t spvOp) noexcept;
int glsl450ToUirExtOp(uint32_t extOp) noexcept;

int findBuiltinTypeId(const TypeRecord& tr) noexcept;
int findBuiltinConstId(const ConstRecord& cr, uint32_t lit32Word,
        const uint16_t* children, uint16_t childCnt) noexcept;

// Encoder-supplied dictionary that assigns shared TypeIds / GlobalIds. filair itself has no
// knowledge of any engine's blocks: the encoder builds this table (e.g. generated from the
// engine's uniform/sampler interface descriptions) so equal engine blocks get equal shared IDs
// across materials. Anything not in the dictionary is simply stored as material-local.
struct SharedIdDictionary {
    static constexpr uint8_t kAny = 0xFFu;
    enum Depth : uint8_t { DEPTH_ANY = 0, DEPTH_ONLY = 1, NON_DEPTH_ONLY = 2 };
    struct Resource {
        uint8_t storageClass;   // spv::StorageClass
        uint8_t set;            // descriptor set, or kAny
        uint8_t binding;        // binding, or kAny
        uint8_t depth;          // Depth (image depth-ness filter for UniformConstant)
        uint8_t globalSlot;     // shared GlobalId in [SGLOB_FIRST_RESOURCE, kSharedGlobalCount)
    };
    // structNames[i] is the struct assigned shared TypeId kSharedTypeBase + i (nullptr = unused).
    // Slot kSharedTypeSlotPerVertex is reserved for the gl_PerVertex block.
    const char* const* structNames = nullptr;
    uint32_t           structCount = 0;     // <= kSharedTypeCount
    // First match wins. Each matched global must get a distinct slot: a (kAny, kAny) entry must
    // therefore only be used for a storage class with at most one global (push constants).
    const Resource*    resources = nullptr;
    uint32_t           resourceCount = 0;
};

// Shared struct slot (TypeId - kSharedTypeBase) for `name`, or -1 if material-local.
int findSharedTypeSlot(const SharedIdDictionary& dict, const char* name,
        bool isPerVertex) noexcept;
// Shared GlobalId for `gr`, or -1 if material-local. Language built-ins follow the
// SharedGlobalSlot convention; resources are matched by (storage class, set, binding, depth),
// never by name, so renaming an engine resource does not change its shared ID.
int findSharedGlobalSlot(const SharedIdDictionary& dict, const GlobalRecord& gr,
        bool isPerVertex, bool isDepthImg) noexcept;

// Returns true if (spvOp, arity) is an OpSpecConstantOp supported by the reader and rehydrators.
bool isSupportedSpecOp(uint16_t spvOp, uint8_t arity) noexcept;
#endif // !defined(FILAIR_RUNTIME_ONLY)

} // namespace filair

#endif // TNT_FILAIR_ENCODER_HELPERS_H
