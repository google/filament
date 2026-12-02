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

#ifndef TNT_FILAIR_UIR_EMIT_COMMON_H
#define TNT_FILAIR_UIR_EMIT_COMMON_H

#include <filair/Format.h>
#include <filair/Reader.h>
#include <filair/Rehydrate.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace filair {

// ============================================================================
// Shared Runtime & Encoder Metadata Tables (UirEmitCommon.cpp)
// ============================================================================

struct UnaryOpInfo {
    uint16_t    spvOp;
    const char* glslName; // nullptr if handled specially (prefix/bitcast/convert/etc.)
    const char* mslName;  // nullptr if same as glslName or handled specially
};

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

extern const UnaryOpInfo  kUnaryOpTable[UOP_COUNT];
extern const BinaryOpInfo kBinaryOpTable[BOP_COUNT];
extern const ExtOpInfo    kExtOpTable[EOP_COUNT];

// Runtime + encoder mapping helper (used at runtime by emitSpecConstOpExpr)
int spvToUirBinaryOp(uint32_t spvOp) noexcept;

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
#endif // !defined(FILAIR_RUNTIME_ONLY)

// Type derivation helpers (O(1))
uint16_t makeBoolLikeType(const UirPackageView& pkg, uint16_t tyId) noexcept;
uint16_t makeVectorType(uint16_t scalarTyId, uint8_t dim) noexcept;
uint16_t makeTransposedMatType(const TypeRecord& mtr) noexcept;
bool isUnsignedIntOrVec(const UirPackageView& pkg, uint16_t tyId) noexcept;
bool isSignedIntOrVec(const UirPackageView& pkg, uint16_t tyId) noexcept;

// Adreno workaround (b) predicate: strictly non-explicit-LOD texture sampling ops
bool isImplicitLodTexOp(uint32_t spvOp) noexcept;

// Single lvalue push_back wrapper avoids duplicate rvalue/lvalue vector slow-paths in -Oz.
void pushU32(std::vector<uint32_t>& v, uint32_t w);

// Combined presence + lookup helper (saves repeated 2-call sequences in -Oz).
const TypeRecord* tryGetType(const UirPackageView& pkg, uint16_t id) noexcept;

// Bounded checked LEB128 decoders (shared by UirEmitCommon, UirToGlsl, UirToMsl, UirToSpirv)
uint32_t readLebChecked(const uint8_t*& p, const uint8_t* end, bool& failed,
        bool isSigned = false) noexcept;
uint32_t readUlebChecked(const uint8_t*& p, const uint8_t* end, bool& failed) noexcept;

// Evaluate a non-spec scalar Bool ExprConst peeked at (opP, opndP); advances cursors on match.
bool tryEvalConstBool(const UirPackageView& pkg, const uint32_t* evalWords,
        const uint8_t* isSpecConst, const uint8_t*& opP, const uint8_t* opEnd,
        const uint8_t*& opndP, const uint8_t* opndEnd, bool& failed, bool& outVal) noexcept;

// Validate & step one literal index into a composite (Struct/Vector/Matrix/Array).
// Returns next TypeId, or TYPE_VOID on out-of-bounds / non-composite.
uint16_t stepCompositeLitIndex(const UirPackageView& pkg, uint16_t curTy, uint32_t lit,
        const uint32_t* evalWords, const uint8_t* isSpecConst = nullptr,
        uint32_t structFieldLimit = 0xFFFFFFFFu) noexcept;

// Validate ExprSwizzle operands & mask bounds (shared across GLSL, MSL, SPIR-V).
bool validateSwizzle(const UirPackageView& pkg, uint16_t v1Ty, uint16_t v2Ty, bool sameVec,
        const uint32_t* mask, uint32_t maskLen, uint16_t* outElemTy = nullptr,
        uint32_t* outV1Len = nullptr) noexcept;

// Validate non-spec integer constant struct field index operand (raw = (cid << 1) | halfBit).
bool readValidatedStructFieldIdx(const UirPackageView& pkg, const uint32_t* evalWords,
        const uint8_t* isSpecConst, uint32_t rawConstOpnd, uint32_t fieldLimit,
        uint32_t& outFIdx) noexcept;

// O(1)/bounded runtime expression (TypeId, PrecisionClass) inference (0 heap allocs!)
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
        const InferBudget* budget = nullptr) noexcept;

// Fast zero-allocation text formatters (locale-safe, zero Ryu float tables)
void appendU32(TextBuffer& out, uint32_t v);
void appendI32(TextBuffer& out, int32_t v, bool safeMin = true);
void appendPrefixedU32(TextBuffer& out, const char* pfx, uint32_t v);
void appendFloatLit(TextBuffer& out, uint32_t bits, bool isMsl, bool asHalf = false);
void appendIndent(TextBuffer& out, uint32_t indent);

// Optional struct/UBO field name lookup via SymbolResolver (0-overhead when nullptr)
inline const char* resolveStructFieldName(const RehydrateOptions& opts,
        uint16_t structTypeId, uint32_t fieldIdx) noexcept {
    if (FILAIR_UNLIKELY(opts.symbolResolver != nullptr &&
            opts.symbolResolver->resolveFieldName != nullptr)) {
        const char* name = opts.symbolResolver->resolveFieldName(
                opts.symbolResolver->user, structTypeId, fieldIdx);
        if (name != nullptr && name[0] != '\0') {
            return name;
        }
    }
    return nullptr;
}

inline void appendStructFieldName(const RehydrateOptions& opts, uint16_t structTypeId,
        uint32_t fieldIdx, TextBuffer& out) {
    if (const char* name = resolveStructFieldName(opts, structTypeId, fieldIdx)) {
        out.append(name);
        return;
    }
    appendPrefixedU32(out, "_f", fieldIdx);
}

// Shared SpecConstOp text emission for GLSL & MSL
void emitSpecConstOpExpr(uint16_t spvOp, const TextBuffer& aS,
        const TextBuffer& bS, const TextBuffer& cS,
        TextBuffer& out, TypeKind resKind = TypeKind::Int);

} // namespace filair

#endif // TNT_FILAIR_UIR_EMIT_COMMON_H
