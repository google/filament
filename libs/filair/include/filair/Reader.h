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

#ifndef TNT_FILAIR_READER_H
#define TNT_FILAIR_READER_H

#include <filair/Format.h>

#include <cstddef>
#include <cstdint>
#include <variant>

namespace filair {

using SpecConstValue = std::variant<bool, int32_t, uint32_t, float>;

struct SpecConstOverride {
    uint16_t specId;
    SpecConstValue value;
};

// Optional hook for resolving human-readable struct/UBO field names during rehydration (e.g. from
// MAT_UDBG or matdbg). Returning nullptr or "" falls back to synthetic "_f<fieldIdx>" names.
// The callback runs in the middle of rehydration and must not call rehydrate*() on the same thread
// (the emitters use thread_local scratch storage). The returned string is copied verbatim.
struct SymbolResolver {
    using FieldNameFn = const char* (*)(void* user, uint16_t structTypeId,
            uint32_t fieldIdx) noexcept;
    FieldNameFn resolveFieldName = nullptr;
    void* user = nullptr;
};

struct RehydrateOptions {
    SpecConstMode specMode = SpecConstMode::FOLD_AND_PRUNE;
    bool es310 = false;                  // #version 310 es vs #version 300 es (or #version 430 vs #version 410)
    bool workaroundPowerVr = false;
    bool stripTextureBiasOffset = false; // Adreno workaround (b): strictly non-explicit-LOD texture calls
    bool scalarizeHighpStructs = false;  // Adreno workaround (a)
    const SpecConstOverride* specOverrides = nullptr;
    size_t specOverrideCount = 0;
    bool forceDesktopGlsl = false;       // Force desktop GLSL (#version 410/430) even on ShaderModel::MOBILE
    const SymbolResolver* symbolResolver = nullptr;
    uint8_t multiviewViewCount = 2;      // GLSL num_views for FEAT_USES_MULTIVIEW vertex entries
    bool emulateDesktopPacking = false;  // Desktop GL < 4.2 without ARB_shading_language_packing
    bool useFramebufferFetch = false;    // GLES GL_EXT_shader_framebuffer_fetch for subpasses
    bool omitVaryingLocations = false;   // Omit layout(location) on inter-stage varyings
};

// Built-in type/const tables (defined in UirEmitCommon.cpp)
extern const TypeRecord  kBuiltinTypes[kBuiltinTypeCount];
extern const ConstRecord kBuiltinConsts[kBuiltinConstCount];
extern const uint32_t    kBuiltinConstLit32[kBuiltinConstCount];
extern const uint16_t    kBuiltinConstChildren[16];

// Zero-copy view over MAT_UIR + optional MAT_UIRS (0 bytes heap allocated during parse()!)
class UirPackageView {
public:
    // Parse a MAT_UIR payload (and optional MAT_UIRS Metal sideband) with zero heap allocations.
    // Alignment contract: `data` must be 8-byte aligned (or preceded by 1..7 zero EIFF
    // alignment-padding bytes to an 8-byte boundary), and when `sidebandSize > 0`,
    // `sidebandData` must be 4-byte aligned (or preceded by 1..3 zero EIFF alignment-padding
    // bytes to a 4-byte boundary).
    bool parse(const uint8_t* data, size_t size,
            const uint8_t* sidebandData = nullptr, size_t sidebandSize = 0) noexcept;

    bool valid() const noexcept { return mHeader != nullptr; }
    const UirHeader* header() const noexcept { return mHeader; }
    uint32_t entryCount() const noexcept { return mHeader ? mHeader->entryCount : 0u; }
    uint32_t uniqueFuncCount() const noexcept { return mHeader ? mHeader->uniqueFuncCount : 0u; }
    bool hasFuncExt() const noexcept {
        return mHeader != nullptr && (mHeader->flags & HDR_HAS_FUNC_EXT) != 0u;
    }
    const EntryRecord& entry(uint32_t idx) const noexcept { return mEntries[idx]; }
    int32_t findEntry(uint8_t model, uint8_t variant, uint8_t stage) const noexcept;

    // Workstream 3 Hook #1: Resolve compute workgroup size (returns false for non-compute entries).
    bool getComputeGroupSize(uint32_t entryIdx, const RehydrateOptions& opts,
            uint32_t outSize[3]) const noexcept;

    // Decode exact ArrayStride in bytes for TypeKind::Array and TypeKind::RuntimeArray
    // (handles both 16-bit inline 4B-word strides and TF_ARRAY_STRIDE_LIT32 escaped strides).
    uint32_t arrayStride(const TypeRecord& tr) const noexcept;

    const char* getString(uint16_t strOff) const noexcept {
        if (strOff >= mStringsLen) {
            return "";
        }
        return reinterpret_cast<const char*>(mStrings + strOff);
    }

    uint32_t typeCount() const noexcept { return mHeader ? mHeader->typeCount : 0u; }
    bool isTypePresent(uint16_t id) const noexcept {
        if (id < kBuiltinTypeCount) {
            return id == 0u || kBuiltinTypes[id].kind != 0u;
        }
        if (!mHeader) {
            return false;
        }
        if (id < kMaterialTypeBase) {
            return mSharedTypeMap[id - kSharedTypeBase] != 0xFFu;
        }
        return id < mHeader->typeCount;
    }
    const TypeRecord& type(uint16_t id) const noexcept {
        if (id < kBuiltinTypeCount) {
            return kBuiltinTypes[id];
        }
        if (id < kMaterialTypeBase) {
            const uint8_t slot = mSharedTypeMap[id - kSharedTypeBase];
            FILAIR_ASSERT(slot != 0xFFu && "Unpopulated shared TypeId");
            return mStoredTypes[slot];
        }
        const uint32_t idx = mSharedTypePresentCount + uint32_t(id - kMaterialTypeBase);
        FILAIR_ASSERT(idx < mStoredTypeCount);
        return mStoredTypes[idx];
    }
    const StructFieldRecord& field(uint32_t idx) const noexcept { return mFields[idx]; }

    uint32_t constCount() const noexcept { return mHeader ? mHeader->constCount : 0u; }
    bool isConstPresent(uint16_t id) const noexcept {
        if (id < kBuiltinConstCount) {
            return id < 28u;
        }
        return mHeader != nullptr && id < mHeader->constCount;
    }
    const ConstRecord& constant(uint16_t id) const noexcept {
        if (id < kBuiltinConstCount) {
            return kBuiltinConsts[id];
        }
        const uint32_t idx = uint32_t(id - kBuiltinConstCount);
        FILAIR_ASSERT(idx < mStoredConstCount);
        return mStoredConsts[idx];
    }
    uint32_t constLiteral32(uint16_t idx) const noexcept { return mConstLit32[idx]; }
    uint16_t constChildOf(uint16_t constId, uint16_t elemIdx) const noexcept {
        const ConstRecord& cr = constant(constId);
        if (constId < kBuiltinConstCount) {
            return kBuiltinConstChildren[cr.payloadIdx + elemIdx];
        }
        return mConstChildren[cr.payloadIdx + elemIdx];
    }
    uint16_t constArity(const ConstRecord& c) const noexcept {
        return c.arity == 255u ? c.specIdOrOp : uint16_t(c.arity);
    }

    uint32_t globalCount() const noexcept { return mHeader ? mHeader->globalCount : 0u; }
    bool isGlobalPresent(uint16_t id) const noexcept {
        if (!mHeader) {
            return false;
        }
        if (id < kSharedGlobalCount) {
            return mSharedGlobalMap[id] != 0xFFu;
        }
        return id < mHeader->globalCount;
    }
    const GlobalRecord& global(uint16_t id) const noexcept {
        if (id < kSharedGlobalCount) {
            const uint8_t slot = mSharedGlobalMap[id];
            FILAIR_ASSERT(slot != 0xFFu && "Unpopulated shared GlobalId");
            return mStoredGlobals[slot];
        }
        const uint32_t idx = mSharedGlobalPresentCount + uint32_t(id - kMaterialGlobalBase);
        FILAIR_ASSERT(idx < mStoredGlobalCount);
        return mStoredGlobals[idx];
    }
    uint16_t ifaceGlobalId(uint32_t idx) const noexcept { return mIfaceGlobals[idx]; }
    uint32_t ifaceGlobalCount() const noexcept { return mIfaceGlobalCount; }

    // i-th spec-constant ConstId of entry `e` (i < e.specConstCount). parse() does not inspect
    // the list; this accessor validates on read and returns kInvalidConstId if the element lies
    // outside the SEC_CONSTS child pool or is not a stored SpecBool / SpecScalar constant.
    uint16_t entrySpecConstId(const EntryRecord& e, uint32_t i) const noexcept {
        const uint64_t pos = uint64_t(e.specConstStart) + i;
        if (pos >= mConstChildCount) {
            return kInvalidConstId;
        }
        const uint16_t cid = mConstChildren[pos];
        const uint32_t idx = uint32_t(cid) - kBuiltinConstCount;
        // SpecBool = 4, SpecScalar = 5
        return (idx < mStoredConstCount && (mStoredConsts[idx].kind | 1u) == 5u)
                ? cid : kInvalidConstId;
    }

    const FuncRecord& func(uint16_t id) const noexcept { return mFuncs[id]; }
    uint32_t funcLocalVarStart(uint16_t funcId) const noexcept {
        return uint32_t(mFuncs[funcId].localVarStart) |
                (mFuncExt ? (uint32_t(mFuncExt[funcId].localVarStartHi) << 16u) : 0u);
    }
    const FuncExtMeta* funcExt(uint16_t funcId) const noexcept {
        return mFuncExt ? &mFuncExt[funcId] : nullptr;
    }
    uint32_t localVarCount() const noexcept { return mLocalVarCount; }
    const LocalVarDecl& localVar(uint32_t idx) const noexcept { return mLocalVars[idx]; }

    struct BlockView {
        const uint8_t* opPtr;
        uint32_t       opCount;
        const uint8_t* tagPtr;
        const uint8_t* tagEnd;
        const uint8_t* opndPtr;
        const uint8_t* opndEnd;
    };
    BlockView block(uint32_t blockId) const noexcept {
        const RawBlockRecord& b = mBlocks[blockId];
        const uint32_t nextTag =
                (blockId + 1u < mBlockCount) ? mBlocks[blockId + 1u].tagStart : mTagsLen;
        const uint32_t nextOpnd =
                (blockId + 1u < mBlockCount) ? mBlocks[blockId + 1u].opndStart : mOperandsLen;
        return {
            mOpcodes + b.opStart,
            b.opCount,
            mTags + b.tagStart,
            mTags + nextTag,
            mOperands + b.opndStart,
            mOperands + nextOpnd,
        };
    }
    uint32_t blockCount() const noexcept { return mBlockCount; }

    uint32_t mslProfileCount() const noexcept { return mMslProfileCount; }
    MslProfileSlice mslProfile(uint32_t profIdx) const noexcept {
        if (profIdx < mMslProfileCount) {
            return mMslProfiles[profIdx];
        }
        return { 0, uint16_t(mMslDescCount) };
    }
    uint32_t mslDescCount() const noexcept { return mMslDescCount; }
    const MslSidebandDesc* mslDescs() const noexcept { return mMslDescs; }

    uint32_t constLitCount() const noexcept { return mConstLitCount; }

    // Evaluate specialization constants into stack/caller arrays (32-bit value per constId).
    // `flipRenderTargetY` resolves SPEC_ID_FLIP_RT_Y (false on OpenGL, true on VK/MSL/WGSL).
    // `forceEmulateGather` forces SPEC_ID_EMULATE_TEXTURE_GATHER = true (ES 3.00 / PowerVR) even
    // in NATIVE mode.
    void evaluateConstants(const RehydrateOptions& opts, bool flipRenderTargetY,
            uint32_t* outWords, uint8_t* outIsSpec,
            bool forceEmulateGather = false) const noexcept;

private:
    const UirHeader*         mHeader = nullptr;
    const uint8_t*           mStrings = nullptr;
    uint32_t                 mStringsLen = 0;

    // Sparse shared TypeId -> stored index map (0xFF = absent; 32 bytes inline, 0 heap allocs)
    uint8_t                  mSharedTypeMap[kSharedTypeCount] = {};
    uint32_t                 mSharedTypePresentCount = 0;
    const TypeRecord*        mStoredTypes = nullptr;
    uint32_t                 mStoredTypeCount = 0;
    const StructFieldRecord* mFields = nullptr;
    uint32_t                 mFieldCount = 0;

    const ConstRecord*       mStoredConsts = nullptr;
    uint32_t                 mStoredConstCount = 0;
    const uint32_t*          mConstLit32 = nullptr;
    uint32_t                 mConstLitCount = 0;
    const uint16_t*          mConstChildren = nullptr;
    uint32_t                 mConstChildCount = 0;

    // Sparse shared GlobalId -> stored index map (0xFF = absent; 64 bytes inline, 0 heap allocs)
    uint8_t                  mSharedGlobalMap[kSharedGlobalCount] = {};
    uint32_t                 mSharedGlobalPresentCount = 0;
    const GlobalRecord*      mStoredGlobals = nullptr;
    uint32_t                 mStoredGlobalCount = 0;
    const uint16_t*          mIfaceGlobals = nullptr;
    uint32_t                 mIfaceGlobalCount = 0;

    const EntryRecord*       mEntries = nullptr;
    const ComputeEntryMeta*  mComputeMeta = nullptr;
    uint32_t                 mComputeMetaCount = 0;

    const FuncRecord*        mFuncs = nullptr;
    const LocalVarDecl*      mLocalVars = nullptr;
    uint32_t                 mLocalVarCount = 0;
    const FuncExtMeta*       mFuncExt = nullptr;
    const RawBlockRecord*    mBlocks = nullptr;
    uint32_t                 mBlockCount = 0;
    const uint8_t*           mOpcodes = nullptr;
    uint32_t                 mOpcodesLen = 0;
    const uint8_t*           mTags = nullptr;
    uint32_t                 mTagsLen = 0;
    const uint8_t*           mOperands = nullptr;
    uint32_t                 mOperandsLen = 0;

    const MslProfileSlice*   mMslProfiles = nullptr;
    uint32_t                 mMslProfileCount = 0;
    const MslSidebandDesc*   mMslDescs = nullptr;
    uint32_t                 mMslDescCount = 0;
};

// Advance SoA cursors past one expression subtree without side effects (used for dead-branch
// pruning & type inference).
void skipExprSubtree(const uint8_t*& opP, const uint8_t* opEnd,
        const uint8_t*& tagP, const uint8_t* tagEnd,
        const uint8_t*& opndP, const uint8_t* opndEnd) noexcept;

} // namespace filair

#endif // TNT_FILAIR_READER_H
