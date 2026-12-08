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

#include <filair/EncoderHelpers.h>
#include <filair/Format.h>
#include <filair/Reader.h>
#include <filair/Rehydrate.h>

#include <cstdint>
#include <vector>

namespace filair {

// ============================================================================
// Private Runtime Opcode Table (UirEmitCommon.cpp)
// ============================================================================

struct UnaryOpInfo {
    uint16_t    spvOp;
    const char* glslName; // nullptr if handled specially (prefix/bitcast/convert/etc.)
    const char* mslName;  // nullptr if same as glslName or handled specially
};

extern const UnaryOpInfo kUnaryOpTable[UOP_COUNT];

// Type derivation helpers (O(1))
uint16_t makeBoolLikeType(const UirPackageView& pkg, uint16_t tyId) noexcept;
bool isUnsignedIntOrVec(const UirPackageView& pkg, uint16_t tyId) noexcept;
bool isSignedIntOrVec(const UirPackageView& pkg, uint16_t tyId) noexcept;

// Adreno workaround (b) predicate: strictly non-explicit-LOD texture sampling ops
bool isImplicitLodTexOp(uint32_t spvOp) noexcept;

// True for the 6 SPIR-V texture opcodes carrying an extra dref or gather component child.
bool texOpHasDrefOrGather(uint32_t spvOp) noexcept;

inline constexpr bool isHalfPrec(PrecisionClass pc) noexcept {
    return pc == PrecisionClass::RelaxedHalf16 || pc == PrecisionClass::Explicit16;
}

// LocalVarDecl::flags access predicates (reject LVF_PARAM_UC*, invalid flags >= 7, etc.)
inline constexpr bool isReadableLocalFlag(uint8_t flags) noexcept {
    return flags <= uint8_t(LVF_PARAM_INOUT);
}
inline constexpr bool isChainLoadableLocalFlag(uint8_t flags) noexcept {
    return flags == uint8_t(LVF_LOCAL) ||
            (flags >= uint8_t(LVF_PARAM_IN) && flags <= uint8_t(LVF_PARAM_INOUT));
}
inline constexpr bool isWritableLocalFlag(uint8_t flags) noexcept {
    return flags == uint8_t(LVF_LOCAL) ||
            flags == uint8_t(LVF_PARAM_OUT) ||
            flags == uint8_t(LVF_PARAM_INOUT);
}

// Single lvalue push_back wrapper avoids duplicate rvalue/lvalue vector slow-paths in -Oz.
void pushU32(std::vector<uint32_t>& v, uint32_t w);

// Combined presence + lookup helper (saves repeated 2-call sequences in -Oz).
const TypeRecord* tryGetType(const UirPackageView& pkg, uint16_t id) noexcept;

// Bounded checked LEB128 decoders (shared by UirEmitCommon, UirToGlsl, UirToMsl, UirToSpirv)
uint32_t readLebChecked(const uint8_t*& p, const uint8_t* end, bool& failed,
        bool isSigned = false) noexcept;
uint32_t readUlebChecked(const uint8_t*& p, const uint8_t* end, bool& failed) noexcept;

// Checked variant of skipExprSubtree(): returns false on truncated/malformed stream or invalid op.
bool skipExprSubtreeChecked(const uint8_t*& opP, const uint8_t* opEnd,
        const uint8_t*& tagP, const uint8_t* tagEnd,
        const uint8_t*& opndP, const uint8_t* opndEnd) noexcept;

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

// Fast zero-allocation text formatters (locale-safe, zero Ryu float tables)
void appendU32(TextBuffer& out, uint32_t v);
void appendI32(TextBuffer& out, int32_t v, bool safeMin = true);
void appendPrefixedU32(TextBuffer& out, const char* pfx, uint32_t v);
uint32_t fp16ToFp32Bits(uint16_t h) noexcept;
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

// Multi-function call-graph & call-site validation helpers (header stays <spirv/...>-free)
inline constexpr uint32_t kMaxCallDepth      = 64u;
inline constexpr uint32_t kMaxReachableFuncs = 4096u;

// All fields strictly default/zero-initialized to keep filair-owned __emutls_t at 0 B.
struct CallGraphScratch {
    std::vector<uint8_t>  funcState;     // 0=unvisited, 1=visiting, 2=done (3=temp frame dedup)
    std::vector<uint8_t>  subtreeHeight; // longest call-edge path from fn (leaf=0, max 64)
    std::vector<uint16_t> topoOrder;     // reachable non-entry callees in strict post-order
    std::vector<uint16_t> calleeEdges;   // contiguous per-active-frame deduped callee IDs
    std::vector<uint32_t> dfsFrames;     // packed triples: [funcId, edgeBase, edgeCursor]
    std::vector<uint32_t> blockStack;    // tagged frames: 2 u32 fresh, 4 u32 resumed parent
    std::vector<uint8_t>  exprStack;     // pending expr modes: 0=scan, 1=skip
    std::vector<uint32_t> callPtrArgs;   // backing store for 17-bit ptrArg[] across nested calls

    CallGraphScratch() = default;
    ~CallGraphScratch() = default;
    CallGraphScratch(const CallGraphScratch&) = delete;
    CallGraphScratch& operator=(const CallGraphScratch&) = delete;
    CallGraphScratch(CallGraphScratch&&) = delete;
    CallGraphScratch& operator=(CallGraphScratch&&) = delete;

    void reset(uint32_t funcCount) noexcept;
    void trim() noexcept;
};

bool collectReachableFuncs(const UirPackageView& pkg, uint16_t entryRootFuncId,
        const uint32_t* evalWords, const uint8_t* isSpecConst,
        CallGraphScratch& scratch, uint32_t maxBlockVisits = 65536u) noexcept;

struct CallHeader {
    uint16_t calleeId;
    uint8_t  ptrCnt;
    uint8_t  valCnt;
    uint32_t ptrArgsBase;
};

bool readAndValidateCallHeader(const UirPackageView& pkg, const FuncRecord& callerFn,
        uint32_t callerLvStart, bool isExpr, const CallGraphScratch& scratch,
        const uint8_t*& opndP, const uint8_t* opndEnd,
        std::vector<uint32_t>& ptrArgsBuf, CallHeader& out) noexcept;

struct ResolvedSamplerRef {
    uint16_t valueTypeId;
    uint16_t idx;
    bool     isParam;
    bool     isExternal;
    bool     isRelaxed;
};

bool resolveSamplerRef(const UirPackageView& pkg, const FuncRecord& fn,
        uint32_t fnLvStart, uint32_t rawRef, ResolvedSamplerRef& out) noexcept;

// Validate that rawImgTy matches an LVF_PARAM_UC* parameter's underlying non-subpass,
// non-storage Image type (shared across GLSL, MSL, and SPIR-V emitters).
bool isValidParamImageType(const UirPackageView& pkg, const ResolvedSamplerRef& sref,
        uint32_t rawImgTy) noexcept;

} // namespace filair

#endif // TNT_FILAIR_UIR_EMIT_COMMON_H
