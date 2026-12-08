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

#include "UirEmitCommon.h"

#include <filair/EncoderHelpers.h>
#include <filair/Format.h>
#include <filair/Reader.h>

#include <spirv/unified1/spirv.hpp11>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <variant>

namespace filair {

#if defined(FILAIR_RUNTIME_ONLY)
static
#endif
bool isSupportedSpecOp(uint16_t spvOp, uint8_t arity) noexcept {
    static constexpr uint32_t kBase = uint32_t(spv::Op::OpUConvert);
    static constexpr uint32_t kSpan = uint32_t(spv::Op::OpNot) - kBase + 1u;
    struct SpecArityTable { uint8_t a[kSpan]; };
    static constexpr SpecArityTable kArity = []() constexpr {
        SpecArityTable t{};
        auto set = [&](spv::Op op, uint8_t n) { t.a[uint32_t(op) - kBase] = n; };
        set(spv::Op::OpUConvert, 1u);
        set(spv::Op::OpSConvert, 1u);
        set(spv::Op::OpFConvert, 1u);
        set(spv::Op::OpSNegate, 1u);
        set(spv::Op::OpLogicalNot, 1u);
        set(spv::Op::OpNot, 1u);
        set(spv::Op::OpIAdd, 2u);
        set(spv::Op::OpISub, 2u);
        set(spv::Op::OpIMul, 2u);
        set(spv::Op::OpUDiv, 2u);
        set(spv::Op::OpSDiv, 2u);
        set(spv::Op::OpUMod, 2u);
        set(spv::Op::OpSRem, 2u);
        set(spv::Op::OpSMod, 2u);
        set(spv::Op::OpLogicalEqual, 2u);
        set(spv::Op::OpLogicalNotEqual, 2u);
        set(spv::Op::OpLogicalOr, 2u);
        set(spv::Op::OpLogicalAnd, 2u);
        set(spv::Op::OpIEqual, 2u);
        set(spv::Op::OpINotEqual, 2u);
        set(spv::Op::OpUGreaterThan, 2u);
        set(spv::Op::OpSGreaterThan, 2u);
        set(spv::Op::OpUGreaterThanEqual, 2u);
        set(spv::Op::OpSGreaterThanEqual, 2u);
        set(spv::Op::OpULessThan, 2u);
        set(spv::Op::OpSLessThan, 2u);
        set(spv::Op::OpULessThanEqual, 2u);
        set(spv::Op::OpSLessThanEqual, 2u);
        set(spv::Op::OpShiftRightLogical, 2u);
        set(spv::Op::OpShiftRightArithmetic, 2u);
        set(spv::Op::OpShiftLeftLogical, 2u);
        set(spv::Op::OpBitwiseOr, 2u);
        set(spv::Op::OpBitwiseXor, 2u);
        set(spv::Op::OpBitwiseAnd, 2u);
        set(spv::Op::OpSelect, 3u);
        return t;
    }();
    const uint32_t off = uint32_t(spvOp) - kBase;
    return arity != 0u && off < kSpan && kArity.a[off] == arity;
}

static bool alignZeroPad(const uint8_t*& ptr, size_t& sz, uintptr_t alignMask,
        size_t minSz) noexcept {
    if (ptr == nullptr || sz < minSz) {
        return false;
    }
    size_t skip = 0u;
    while (skip < alignMask && sz - skip > minSz &&
            (reinterpret_cast<uintptr_t>(ptr + skip) & alignMask) != 0u &&
            ptr[skip] == 0u) {
        ++skip;
    }
    ptr += skip;
    sz -= skip;
    return sz >= minSz && (reinterpret_cast<uintptr_t>(ptr) & alignMask) == 0u;
}

static bool isValidPtrType(const UirPackageView& pkg, uint16_t vt, uint16_t pt, uint8_t sc,
        bool rejectVoid) noexcept {
    const TypeRecord* vtr = tryGetType(pkg, vt);
    const TypeRecord* ptr = tryGetType(pkg, pt);
    return vtr != nullptr && ptr != nullptr &&
            (!rejectVoid || TypeKind(vtr->kind) != TypeKind::Void) &&
            TypeKind(ptr->kind) == TypeKind::Pointer &&
            ptr->widthOrDim == sc && ptr->subTypeId == vt;
}

bool UirPackageView::parse(const uint8_t* data, size_t size,
        const uint8_t* sidebandData, size_t sidebandSize) noexcept {
    *this = UirPackageView{};
    {

    // Skip up to 7 leading zero alignment-padding bytes until 8-byte aligned (EIFF container).
    if (!alignZeroPad(data, size, 7u, sizeof(UirHeader))) {
        return false;
    }

    const auto* hdr = reinterpret_cast<const UirHeader*>(data);
    if (hdr->magic != UIR_MAGIC || hdr->irVersion != UIR_VERSION ||
            (uint32_t(hdr->flags) & ~uint32_t(HDR_HAS_FUNC_EXT)) != 0u) {
        return false;
    }
    if (hdr->uniqueFuncCount > 0xFFFFu ||
            hdr->typeCount < kMaterialTypeBase || hdr->typeCount > 0xFFFFu ||
            hdr->constCount < kBuiltinConstCount || hdr->constCount > 0xFFFFu ||
            hdr->globalCount < kMaterialGlobalBase || hdr->globalCount > 0xFFFFu) {
        return false;
    }
    static constexpr uint8_t kSecAlignMask[SEC_COUNT] = { 0, 3, 3, 3, 7, 3, 3, 0, 0, 0 };
    for (uint32_t i = 0; i < SEC_COUNT; ++i) {
        const uint64_t end =
                uint64_t(hdr->sections[i].byteOffset) + uint64_t(hdr->sections[i].countOrByteLen);
        if (end > size || (hdr->sections[i].byteOffset & kSecAlignMask[i]) != 0u) {
            return false;
        }
    }

    mStrings = data + hdr->sections[SEC_STRINGS].byteOffset;
    mStringsLen = hdr->sections[SEC_STRINGS].countOrByteLen;
    if (mStringsLen > 0u && mStrings[mStringsLen - 1u] != 0u) {
        goto fail;
    }

    // SEC_TYPES: [uint32_t sharedTypeMask, uint32_t storedTypeCount] +
    //            TypeRecord[storedTypeCount] + StructFieldRecord[]
    {
        const uint32_t typesBytes = hdr->sections[SEC_TYPES].countOrByteLen;
        if (typesBytes < 8u) {
            goto fail;
        }
        const uint8_t* tbase = data + hdr->sections[SEC_TYPES].byteOffset;
        uint32_t mask = 0;
        uint32_t storedCnt = 0;
        std::memcpy(&mask, tbase, 4);
        std::memcpy(&storedCnt, tbase + 4, 4);
        uint32_t present = 0;
        for (uint32_t b = 0; b < kSharedTypeCount; ++b) {
            if (mask & (1u << b)) {
                mSharedTypeMap[b] = uint8_t(present++);
            } else {
                mSharedTypeMap[b] = 0xFFu;
            }
        }
        const uint32_t expectedStored = present + (hdr->typeCount - kMaterialTypeBase);
        if (storedCnt != expectedStored) {
            goto fail;
        }
        const uint64_t typeRecBytes = 8ull + uint64_t(storedCnt) * sizeof(TypeRecord);
        if (typeRecBytes > typesBytes) {
            goto fail;
        }
        mSharedTypePresentCount = present;
        mStoredTypeCount = storedCnt;
        mStoredTypes = reinterpret_cast<const TypeRecord*>(tbase + 8);
        mFieldCount = uint32_t((typesBytes - uint32_t(typeRecBytes)) / sizeof(StructFieldRecord));
        mFields = reinterpret_cast<const StructFieldRecord*>(mStoredTypes + storedCnt);
    }

    // SEC_CONSTS: [uint32_t lit32Count, uint32_t childCount] +
    //             ConstRecord[constCount - 32] + uint32_t[] + uint16_t[]
    {
        const uint32_t constBytes = hdr->sections[SEC_CONSTS].countOrByteLen;
        const uint32_t storedConstCnt = hdr->constCount - kBuiltinConstCount;
        if (uint64_t(constBytes) < 8ull + uint64_t(storedConstCnt) * sizeof(ConstRecord)) {
            goto fail;
        }
        const uint8_t* cbase = data + hdr->sections[SEC_CONSTS].byteOffset;
        const auto* chdr = reinterpret_cast<const uint32_t*>(cbase);
        mConstLitCount = chdr[0];
        mConstChildCount = chdr[1];
        const uint64_t expectedConstBytes = 8ull + uint64_t(storedConstCnt) * sizeof(ConstRecord) +
                uint64_t(mConstLitCount) * 4ull + uint64_t(mConstChildCount) * 2ull;
        if (expectedConstBytes > constBytes) {
            goto fail;
        }
        mStoredConstCount = storedConstCnt;
        mStoredConsts = reinterpret_cast<const ConstRecord*>(cbase + 8);
        mConstLit32 = reinterpret_cast<const uint32_t*>(mStoredConsts + storedConstCnt);
        mConstChildren = reinterpret_cast<const uint16_t*>(mConstLit32 + mConstLitCount);
    }

    // SEC_GLOBALS: [uint64_t sharedGlobalMask, uint32_t storedGlobalCount] +
    //              GlobalRecord[storedGlobalCount] + uint16_t ifaceGlobals[]
    {
        const uint32_t globBytes = hdr->sections[SEC_GLOBALS].countOrByteLen;
        if (globBytes < 12u) {
            goto fail;
        }
        const uint8_t* gbase = data + hdr->sections[SEC_GLOBALS].byteOffset;
        uint64_t mask = 0;
        uint32_t storedCnt = 0;
        std::memcpy(&mask, gbase, 8);
        std::memcpy(&storedCnt, gbase + 8, 4);
        uint32_t present = 0;
        for (uint32_t b = 0; b < kSharedGlobalCount; ++b) {
            if (mask & (1ull << b)) {
                mSharedGlobalMap[b] = uint8_t(present++);
            } else {
                mSharedGlobalMap[b] = 0xFFu;
            }
        }
        const uint32_t expectedStored = present + (hdr->globalCount - kMaterialGlobalBase);
        if (storedCnt != expectedStored) {
            goto fail;
        }
        const uint64_t globRecBytes = 12ull + uint64_t(storedCnt) * sizeof(GlobalRecord);
        if (globRecBytes > globBytes) {
            goto fail;
        }
        mSharedGlobalPresentCount = present;
        mStoredGlobalCount = storedCnt;
        mStoredGlobals = reinterpret_cast<const GlobalRecord*>(gbase + 12);
        mIfaceGlobalCount = (globBytes - uint32_t(globRecBytes)) / 2u;
        mIfaceGlobals = reinterpret_cast<const uint16_t*>(mStoredGlobals + storedCnt);
    }

    // SEC_ENTRIES: EntryRecord[entryCount] + optional trailing ComputeEntryMeta[] (0 B on graphics!)
    {
        const uint64_t entriesBytes = uint64_t(hdr->entryCount) * sizeof(EntryRecord);
        const uint32_t secBytes = hdr->sections[SEC_ENTRIES].countOrByteLen;
        if (entriesBytes > secBytes) {
            goto fail;
        }
        mEntries = reinterpret_cast<const EntryRecord*>(data + hdr->sections[SEC_ENTRIES].byteOffset);
        const uint32_t remEntries = secBytes - uint32_t(entriesBytes);
        mComputeMetaCount = uint32_t(remEntries / sizeof(ComputeEntryMeta));
        mComputeMeta = mComputeMetaCount
                ? reinterpret_cast<const ComputeEntryMeta*>(mEntries + hdr->entryCount)
                : nullptr;
    }

    // SEC_FUNCS: FuncRecord[uniqueFuncCount] + LocalVarDecl[] (or when HDR_HAS_FUNC_EXT is set,
    //            [uint32_t lvCnt] + FuncRecord[] + LocalVarDecl[] + FuncExtMeta[]).
    const bool hasExt = (hdr->flags & HDR_HAS_FUNC_EXT) != 0u;
    {
        const uint32_t funcBytes = hdr->sections[SEC_FUNCS].countOrByteLen;
        const uint8_t* const fbase = data + hdr->sections[SEC_FUNCS].byteOffset;
        if (hasExt) {
            if (funcBytes < 4u) {
                goto fail;
            }
            uint32_t lvCnt = 0u;
            std::memcpy(&lvCnt, fbase, 4);
            const uint64_t need = 4ull +
                    uint64_t(hdr->uniqueFuncCount) *
                            (sizeof(FuncRecord) + sizeof(FuncExtMeta)) +
                    uint64_t(lvCnt) * sizeof(LocalVarDecl);
            if (need > funcBytes) {
                goto fail;
            }
            mFuncs = reinterpret_cast<const FuncRecord*>(fbase + 4);
            mLocalVarCount = lvCnt;
            mLocalVars = reinterpret_cast<const LocalVarDecl*>(mFuncs + hdr->uniqueFuncCount);
            mFuncExt = hdr->uniqueFuncCount
                    ? reinterpret_cast<const FuncExtMeta*>(mLocalVars + lvCnt)
                    : nullptr;
        } else {
            const uint64_t funcRecBytes = uint64_t(hdr->uniqueFuncCount) * sizeof(FuncRecord);
            if (funcRecBytes > funcBytes) {
                goto fail;
            }
            mFuncs = reinterpret_cast<const FuncRecord*>(fbase);
            mLocalVarCount = uint32_t(
                    (funcBytes - uint32_t(funcRecBytes)) / sizeof(LocalVarDecl));
            mLocalVars = reinterpret_cast<const LocalVarDecl*>(mFuncs + hdr->uniqueFuncCount);
        }
    }

    // SEC_BLOCKS
    mBlockCount = uint32_t(hdr->sections[SEC_BLOCKS].countOrByteLen / sizeof(RawBlockRecord));
    mBlocks = reinterpret_cast<const RawBlockRecord*>(data + hdr->sections[SEC_BLOCKS].byteOffset);

    // SEC_OPCODES, SEC_TYPETAGS, SEC_OPERANDS
    mOpcodes = data + hdr->sections[SEC_OPCODES].byteOffset;
    mOpcodesLen = hdr->sections[SEC_OPCODES].countOrByteLen;
    mTags = data + hdr->sections[SEC_TYPETAGS].byteOffset;
    mTagsLen = hdr->sections[SEC_TYPETAGS].countOrByteLen;
    mOperands = data + hdr->sections[SEC_OPERANDS].byteOffset;
    mOperandsLen = hdr->sections[SEC_OPERANDS].countOrByteLen;

    // Optional MAT_UIRS Metal sideband
    if (sidebandData == nullptr && sidebandSize > 0u) {
        goto fail;
    }
    if (sidebandData != nullptr && sidebandSize > 0u) {
        // Skip up to 3 leading zero alignment-padding bytes until 4-byte aligned (EIFF container).
        const uint8_t* sb = sidebandData;
        size_t sbSz = sidebandSize;
        if (!alignZeroPad(sb, sbSz, 3u, 4u)) {
            goto fail;
        }
        uint16_t pCnt = 0;
        uint16_t dCnt = 0;
        std::memcpy(&pCnt, sb, 2);
        std::memcpy(&dCnt, sb + 2, 2);
        const uint64_t need = 4ull + uint64_t(pCnt) * sizeof(MslProfileSlice) +
                uint64_t(dCnt) * sizeof(MslSidebandDesc);
        if (need > sbSz) {
            goto fail;
        }
        mMslProfileCount = pCnt;
        mMslDescCount = dCnt;
        mMslProfiles = reinterpret_cast<const MslProfileSlice*>(sb + 4);
        mMslDescs = reinterpret_cast<const MslSidebandDesc*>(
                sb + 4 + uint64_t(pCnt) * sizeof(MslProfileSlice));
        for (uint32_t i = 0; i < mMslProfileCount; ++i) {
            if (uint64_t(mMslProfiles[i].start) + mMslProfiles[i].count > mMslDescCount) {
                goto fail;
            }
        }
        for (uint32_t i = 0; i < mMslDescCount; ++i) {
            if (mMslDescs[i].nameStrId != 0u && mMslDescs[i].nameStrId >= mStringsLen) {
                goto fail;
            }
            if (mMslDescs[i].typeNameStrId != 0u && mMslDescs[i].typeNameStrId >= mStringsLen) {
                goto fail;
            }
        }
    }

    mHeader = hdr;

    // Cross-section index, bounds, and DAG-acyclicity validation
    static constexpr uint32_t kMaxTotalStructFieldRefs = 131072u;
    static constexpr uint32_t kWrapperKinds = (1u << uint32_t(TypeKind::Vector)) |
            (1u << uint32_t(TypeKind::Matrix)) | (1u << uint32_t(TypeKind::Array)) |
            (1u << uint32_t(TypeKind::SampledImage)) | (1u << uint32_t(TypeKind::Pointer)) |
            (1u << uint32_t(TypeKind::RuntimeArray));
    static constexpr uint32_t kScalarElemKinds = (1u << uint32_t(TypeKind::Bool)) |
            (1u << uint32_t(TypeKind::Int)) | (1u << uint32_t(TypeKind::UInt)) |
            (1u << uint32_t(TypeKind::Float));
    static constexpr uint32_t kNumScalarKinds = (1u << uint32_t(TypeKind::Int)) |
            (1u << uint32_t(TypeKind::UInt)) | (1u << uint32_t(TypeKind::Float));
    static constexpr uint32_t kCompositeKinds = (1u << uint32_t(TypeKind::Vector)) |
            (1u << uint32_t(TypeKind::Matrix)) | (1u << uint32_t(TypeKind::Array)) |
            (1u << uint32_t(TypeKind::Struct));
    static constexpr uint32_t kNullValidKinds = kScalarElemKinds | kCompositeKinds;

    uint32_t totalStructFieldRefs = 0u;
    for (uint32_t i = 0; i < mStoredTypeCount; ++i) {
        const TypeRecord& tr = mStoredTypes[i];
        if (tr.kind > uint8_t(TypeKind::RuntimeArray)) {
            goto fail;
        }
        const uint32_t km = 1u << tr.kind;
        if ((km & kWrapperKinds) != 0u &&
                !isTypePresent(tr.subTypeId)) {
            goto fail;
        }
        switch (TypeKind(tr.kind)) {
            case TypeKind::Struct:
                if (uint64_t(tr.subTypeId) + tr.rowsOrFmt > mFieldCount ||
                        tr.rowsOrFmt > kMaxTotalStructFieldRefs - totalStructFieldRefs ||
                        (tr.countOrNameId != 0u && tr.countOrNameId >= mStringsLen)) {
                    goto fail;
                }
                totalStructFieldRefs += tr.rowsOrFmt;
                for (uint32_t f = 0; f < tr.rowsOrFmt; ++f) {
                    const uint16_t ft = mFields[tr.subTypeId + f].fieldTypeId;
                    if (!isTypePresent(ft) ||
                            TypeKind(type(ft).kind) == TypeKind::Void) {
                        goto fail;
                    }
                }
                break;
            case TypeKind::Array:
                if (!isConstPresent(tr.countOrNameId)) {
                    goto fail;
                }
                [[fallthrough]];
            case TypeKind::RuntimeArray:
                if (TypeKind(type(tr.subTypeId).kind) == TypeKind::Void) {
                    goto fail;
                }
                if (tr.flags & TF_ARRAY_STRIDE_LIT32) {
                    const uint16_t litIdx = tr.arrayStrideRaw16();
                    if (litIdx >= mConstLitCount || mConstLit32[litIdx] == 0u ||
                            mConstLit32[litIdx] > kMaxArrayStrideBytes) {
                        goto fail;
                    }
                }
                break;
            case TypeKind::Vector:
                if (tr.widthOrDim < 2u || tr.widthOrDim > 4u ||
                        ((1u << type(tr.subTypeId).kind) & kScalarElemKinds) == 0u) {
                    goto fail;
                }
                break;
            case TypeKind::Matrix: {
                const TypeRecord& colTr = type(tr.subTypeId);
                if (tr.widthOrDim < 2u || tr.widthOrDim > 4u ||
                        tr.rowsOrFmt < 2u || tr.rowsOrFmt > 4u ||
                        TypeKind(colTr.kind) != TypeKind::Vector ||
                        colTr.widthOrDim != tr.rowsOrFmt ||
                        !isTypePresent(colTr.subTypeId) ||
                        TypeKind(type(colTr.subTypeId).kind) != TypeKind::Float) {
                    goto fail;
                }
                break;
            }
            case TypeKind::SampledImage:
                if (TypeKind(type(tr.subTypeId).kind) != TypeKind::Image) {
                    goto fail;
                }
                break;
            case TypeKind::Pointer:
                break;
            case TypeKind::Image:
                if (tr.widthOrDim > uint8_t(spv::Dim::SubpassData) || tr.rowsOrFmt > 2u ||
                        ((tr.flags & TF_IMAGE_STORAGE) != 0u
                                ? (tr.subTypeId > uint16_t(spv::ImageFormat::R64i))
                                : (tr.subTypeId != 0u))) {
                    goto fail;
                }
                break;
            case TypeKind::Int:
            case TypeKind::UInt:
            case TypeKind::Float:
                if (tr.widthOrDim != 0u && tr.widthOrDim != 16u && tr.widthOrDim != 32u) {
                    goto fail;
                }
                [[fallthrough]];
            default:
                if (tr.subTypeId != 0u) {
                    goto fail;
                }
                break;
        }
    }

    // Multi-hop type-graph cycle and excessive-nesting rejection (zero heap allocations).
    // Accepts valid non-cyclic out-of-order DAGs, including shared <-> material references.
    {
        auto typeIdToStoredIdx = [&](uint16_t tid) noexcept -> uint32_t {
            if (tid < kMaterialTypeBase) {
                return mSharedTypeMap[tid - kSharedTypeBase];
            }
            return mSharedTypePresentCount + uint32_t(tid - kMaterialTypeBase);
        };
        if (mStoredTypeCount <= 2048u) {
            // Exact O(V + E) 3-color + longest-chain-depth iterative DFS:
            //   0     = unvisited
            //   0xFF  = visiting (on current DFS stack -> back-edge means cycle)
            //   1..32 = done, value = longest stored-type chain length rooted at this node
            static constexpr uint32_t kMaxTypeNesting = 32u;
            uint8_t state[2048] = {};
            struct TypeDfsFrame {
                uint16_t idx;
                uint16_t nextChild;
                uint8_t  maxChildDepth;
            };
            TypeDfsFrame stack[kMaxTypeNesting];
            for (uint32_t startIdx = 0; startIdx < mStoredTypeCount; ++startIdx) {
                if (state[startIdx] != 0u) {
                    continue;
                }
                uint32_t sp = 0;
                state[startIdx] = 0xFFu;
                stack[sp++] = { uint16_t(startIdx), 0u, 0u };
                while (sp > 0u) {
                    TypeDfsFrame& frame = stack[sp - 1u];
                    const TypeRecord& tr = mStoredTypes[frame.idx];
                    uint16_t childTid = 0u;
                    bool hasChild = false;
                    if (TypeKind(tr.kind) == TypeKind::Struct) {
                        if (frame.nextChild < tr.rowsOrFmt) {
                            childTid = mFields[uint32_t(tr.subTypeId) +
                                    uint32_t(frame.nextChild++)].fieldTypeId;
                            hasChild = true;
                        }
                    } else if (((1u << tr.kind) & kWrapperKinds) != 0u && frame.nextChild == 0u) {
                        childTid = tr.subTypeId;
                        frame.nextChild = 1u;
                        hasChild = true;
                    }
                    if (hasChild) {
                        if (childTid < kBuiltinTypeCount) {
                            continue;
                        }
                        const uint32_t cIdx = typeIdToStoredIdx(childTid);
                        const uint8_t cState = state[cIdx];
                        if (cState == 0xFFu) {
                            goto fail;
                        }
                        if (cState == 0u) {
                            if (sp >= kMaxTypeNesting) {
                                goto fail;
                            }
                            state[cIdx] = 0xFFu;
                            stack[sp++] = { uint16_t(cIdx), 0u, 0u };
                        } else {
                            if (sp + uint32_t(cState) > kMaxTypeNesting) {
                                goto fail;
                            }
                            if (cState > frame.maxChildDepth) {
                                frame.maxChildDepth = cState;
                            }
                        }
                    } else {
                        const uint32_t myDepth = uint32_t(frame.maxChildDepth) + 1u;
                        if (myDepth > kMaxTypeNesting) {
                            goto fail;
                        }
                        state[frame.idx] = uint8_t(myDepth);
                        sp--;
                        if (sp > 0u && uint8_t(myDepth) > stack[sp - 1u].maxChildDepth) {
                            stack[sp - 1u].maxChildDepth = uint8_t(myDepth);
                        }
                    }
                }
            }
        } else {
            // Fallback for > 2048 stored types (0 heap allocs): bounded walk on single-edge
            // wrapper types rejects any cycle or chain > 64 hops.
            for (uint32_t i = 0; i < mStoredTypeCount; ++i) {
                uint32_t cur = i;
                for (uint32_t hop = 0u; ; ++hop) {
                    const TypeRecord& tr = mStoredTypes[cur];
                    if (((1u << tr.kind) & kWrapperKinds) == 0u ||
                            tr.subTypeId < kBuiltinTypeCount) {
                        break;
                    }
                    if (hop >= 64u) {
                        goto fail;
                    }
                    cur = typeIdToStoredIdx(tr.subTypeId);
                }
            }
        }
    }

    static constexpr uint32_t kMaxTotalConstChildRefs = 262144u;
    uint32_t totalConstChildRefs = 0u;
    for (uint32_t i = 0; i < mStoredConstCount; ++i) {
        const uint32_t curCid = kBuiltinConstCount + i;
        const ConstRecord& cr = mStoredConsts[i];
        if (!isTypePresent(cr.typeId)) {
            goto fail;
        }
        const uint32_t tkm = 1u << type(cr.typeId).kind;
        switch (ConstKind(cr.kind)) {
            case ConstKind::Bool:
            case ConstKind::SpecBool:
                if (tkm != (1u << uint32_t(TypeKind::Bool))) {
                    goto fail;
                }
                break;
            case ConstKind::Null:
                if ((tkm & kNullValidKinds) == 0u) {
                    goto fail;
                }
                break;
            case ConstKind::Scalar32:
            case ConstKind::SpecScalar:
                if ((tkm & kNumScalarKinds) == 0u || cr.payloadIdx >= mConstLitCount) {
                    goto fail;
                }
                break;
            case ConstKind::SpecOp:
                if ((tkm & kScalarElemKinds) == 0u || !isSupportedSpecOp(cr.specIdOrOp, cr.arity)) {
                    goto fail;
                }
                [[fallthrough]];
            case ConstKind::Composite: {
                if (ConstKind(cr.kind) == ConstKind::Composite && (tkm & kCompositeKinds) == 0u) {
                    goto fail;
                }
                const uint16_t ar = constArity(cr);
                if (uint64_t(cr.payloadIdx) + ar > mConstChildCount ||
                        ar > kMaxTotalConstChildRefs - totalConstChildRefs) {
                    goto fail;
                }
                totalConstChildRefs += ar;
                for (uint16_t k = 0; k < ar; ++k) {
                    const uint16_t ch = mConstChildren[cr.payloadIdx + k];
                    if (ch >= curCid || !isConstPresent(ch)) {
                        goto fail;
                    }
                }
                break;
            }
            default:
                goto fail;
        }
    }

    for (uint32_t i = 0; i < mStoredGlobalCount; ++i) {
        const GlobalRecord& gr = mStoredGlobals[i];
        if (!isValidPtrType(*this, gr.valueTypeId, gr.ptrTypeId, gr.storageClass, false) ||
                (gr.abiNameStrId != 0u && gr.abiNameStrId >= mStringsLen)) {
            goto fail;
        }
    }

    for (uint32_t i = 0; i < mIfaceGlobalCount; ++i) {
        if (!isGlobalPresent(mIfaceGlobals[i])) {
            goto fail;
        }
    }

    for (uint32_t i = 0; i < hdr->entryCount; ++i) {
        const EntryRecord& e = mEntries[i];
        if (e.rootFuncId >= hdr->uniqueFuncCount ||
                uint64_t(e.ifaceStart) + e.ifaceCount > mIfaceGlobalCount) {
            goto fail;
        }
        if (e.stage == 2u && e.auxMetaIdx != 0xFFFFu) {
            if (e.auxMetaIdx >= mComputeMetaCount) {
                goto fail;
            }
            const ComputeEntryMeta& cm = mComputeMeta[e.auxMetaIdx];
            for (int d = 0; d < 3; ++d) {
                if ((cm.isSpecConstMask & (1u << d)) != 0u &&
                        (cm.localSizeOrConstId[d] >= hdr->constCount ||
                                !isConstPresent(uint16_t(cm.localSizeOrConstId[d])))) {
                    goto fail;
                }
            }
        }
    }

    static constexpr uint32_t kMaxTotalFuncParamRefs = 131072u;
    static constexpr uint32_t kNonValueKinds =
            (1u << uint32_t(TypeKind::Pointer)) |
            (1u << uint32_t(TypeKind::Image)) |
            (1u << uint32_t(TypeKind::Sampler)) |
            (1u << uint32_t(TypeKind::SampledImage)) |
            (1u << uint32_t(TypeKind::RuntimeArray));
    static constexpr uint32_t kNonValueOrVoidKinds =
            kNonValueKinds | (1u << uint32_t(TypeKind::Void));

    uint32_t totalParamRefs = 0u;
    for (uint32_t i = 0; i < hdr->uniqueFuncCount; ++i) {
        const FuncRecord& fr = mFuncs[i];
        if (!isTypePresent(fr.retTypeId) || (fr.funcFlags & 0xE0u) != 0u) {
            goto fail;
        }
        if (fr.retTypeId != TYPE_VOID &&
                ((1u << type(fr.retTypeId).kind) & kNonValueOrVoidKinds) != 0u) {
            goto fail;
        }
        if (!hasExt && (fr.paramCount != 0u ||
                (fr.funcFlags & (FUNC_NOINLINE | FUNC_EXTERNAL_IMPORT |
                        FUNC_RET_PREC_MASK)) != 0u)) {
            goto fail;
        }
        if ((fr.funcFlags & FUNC_ENTRY) != 0u) {
            if (fr.retTypeId != TYPE_VOID || fr.paramCount != 0u ||
                    fr.retPrec() != PrecisionClass::High32 ||
                    (fr.funcFlags & (FUNC_NOINLINE | FUNC_EXTERNAL_IMPORT)) != 0u) {
                goto fail;
            }
        }
        if ((fr.funcFlags & FUNC_EXTERNAL_IMPORT) != 0u) {
            if (fr.localVarCount != fr.paramCount) {
                goto fail;
            }
        } else if (fr.rootBlockId >= mBlockCount || fr.paramCount > fr.localVarCount) {
            goto fail;
        }
        const uint32_t lvStart = funcLocalVarStart(uint16_t(i));
        if (uint64_t(lvStart) + fr.localVarCount > mLocalVarCount) {
            goto fail;
        }
        if (mFuncExt != nullptr &&
                uint64_t(mFuncExt[i].ifaceStart) + mFuncExt[i].ifaceCount > mIfaceGlobalCount) {
            goto fail;
        }
        if (fr.paramCount > 0u) {
            if (fr.paramCount > kMaxTotalFuncParamRefs - totalParamRefs) {
                goto fail;
            }
            totalParamRefs += fr.paramCount;
            for (uint32_t p = 0u; p < fr.paramCount; ++p) {
                if (mLocalVars[lvStart + p].flags < LVF_PARAM_VAL) {
                    goto fail;
                }
            }
        }
    }

    for (uint32_t i = 0; i < mLocalVarCount; ++i) {
        const LocalVarDecl& lvd = mLocalVars[i];
        if (!hasExt && lvd.flags != LVF_LOCAL) {
            goto fail;
        }
        if (lvd.flags != LVF_LOCAL && lvd.precClass > uint8_t(PrecisionClass::Explicit16)) {
            goto fail;
        }
        switch (lvd.flags) {
            case LVF_LOCAL:
                if (!isValidPtrType(*this, lvd.valueTypeId, lvd.ptrTypeId,
                        uint8_t(spv::StorageClass::Function), true)) {
                    goto fail;
                }
                break;
            case LVF_PARAM_VAL: {
                const TypeRecord* const vtr = tryGetType(*this, lvd.valueTypeId);
                if (lvd.ptrTypeId != 0u || vtr == nullptr ||
                        ((1u << vtr->kind) & kNonValueOrVoidKinds) != 0u) {
                    goto fail;
                }
                break;
            }
            case LVF_PARAM_IN:
            case LVF_PARAM_OUT:
            case LVF_PARAM_INOUT:
                if (!isValidPtrType(*this, lvd.valueTypeId, lvd.ptrTypeId,
                        uint8_t(spv::StorageClass::Function), true) ||
                        ((1u << type(lvd.valueTypeId).kind) & kNonValueKinds) != 0u) {
                    goto fail;
                }
                break;
            case LVF_PARAM_UC:
            case LVF_PARAM_UC_EXT: {
                if (!isValidPtrType(*this, lvd.valueTypeId, lvd.ptrTypeId,
                        uint8_t(spv::StorageClass::UniformConstant), true)) {
                    goto fail;
                }
                const TypeRecord& vtr = type(lvd.valueTypeId);
                const TypeKind vk = TypeKind(vtr.kind);
                if (vk == TypeKind::Sampler) {
                    if (lvd.flags == LVF_PARAM_UC_EXT) {
                        goto fail;
                    }
                } else if (vk == TypeKind::SampledImage || vk == TypeKind::Image) {
                    const TypeRecord* const img = (vk == TypeKind::SampledImage)
                            ? tryGetType(*this, vtr.subTypeId) : &vtr;
                    if (img == nullptr || TypeKind(img->kind) != TypeKind::Image ||
                            (img->flags & (TF_IMAGE_SUBPASS | TF_IMAGE_STORAGE)) != 0u ||
                            spv::Dim(img->widthOrDim) == spv::Dim::SubpassData) {
                        goto fail;
                    }
                    if (lvd.flags == LVF_PARAM_UC_EXT &&
                            (spv::Dim(img->widthOrDim) != spv::Dim::Dim2D ||
                                    img->rowsOrFmt != 0u || img->flags != TF_NONE)) {
                        goto fail;
                    }
                } else {
                    goto fail;
                }
                break;
            }
            default:
                goto fail;
        }
    }

    for (uint32_t i = 0; i < mBlockCount; ++i) {
        const RawBlockRecord& b = mBlocks[i];
        if (uint64_t(b.opStart) + b.opCount > mOpcodesLen) {
            goto fail;
        }
        if (b.tagStart > mTagsLen || b.opndStart > mOperandsLen) {
            goto fail;
        }
        if (i > 0u &&
                (mBlocks[i - 1u].tagStart > b.tagStart ||
                        mBlocks[i - 1u].opndStart > b.opndStart)) {
            goto fail;
        }
    }

    return true;
    }
fail:
    *this = UirPackageView{};
    return false;
}

uint32_t UirPackageView::arrayStride(const TypeRecord& tr) const noexcept {
    const TypeKind kind = TypeKind(tr.kind);
    if (kind != TypeKind::Array && kind != TypeKind::RuntimeArray) {
        return 0u;
    }
    if ((tr.flags & TF_ARRAY_STRIDE_LIT32) != 0u) {
        const uint16_t litIdx = tr.arrayStrideRaw16();
        return (mConstLit32 && litIdx < mConstLitCount) ? mConstLit32[litIdx] : 0u;
    }
    return (kind == TypeKind::Array)
            ? (uint32_t(tr.arrayStrideRaw16()) * 4u) : uint32_t(tr.countOrNameId);
}

int32_t UirPackageView::findEntry(uint8_t model, uint8_t variant, uint8_t stage) const noexcept {
    if (!mHeader) {
        return -1;
    }
    const uint32_t key = (uint32_t(model) << 16u) | (uint32_t(variant) << 8u) | uint32_t(stage);
    int32_t lo = 0;
    int32_t hi = int32_t(mHeader->entryCount) - 1;
    while (lo <= hi) {
        const int32_t mid = lo + ((hi - lo) >> 1);
        const EntryRecord& e = mEntries[mid];
        const uint32_t ek = (uint32_t(e.shaderModel) << 16u) |
                (uint32_t(e.variant) << 8u) | uint32_t(e.stage);
        if (ek == key) {
            return mid;
        }
        if (ek < key) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return -1;
}

static uint32_t evalSpecOpWord(uint16_t spvOp, uint32_t a, uint32_t b, uint32_t c3) noexcept {
    const int32_t sa = int32_t(a);
    const int32_t sb = int32_t(b);
    const bool safeSdiv = (sb != 0) && !(sa == INT32_MIN && sb == -1);
    switch (spv::Op(spvOp)) {
        case spv::Op::OpUConvert:
        case spv::Op::OpSConvert:
        case spv::Op::OpFConvert:             return a;
        case spv::Op::OpSNegate:              return 0u - a;
        case spv::Op::OpIAdd:                 return a + b;
        case spv::Op::OpISub:                 return a - b;
        case spv::Op::OpIMul:                 return a * b;
        case spv::Op::OpUDiv:                 return b ? (a / b) : 0u;
        case spv::Op::OpSDiv:                 return safeSdiv ? uint32_t(sa / sb) : (sb == 0 ? 0u : a);
        case spv::Op::OpUMod:                 return b ? (a % b) : 0u;
        case spv::Op::OpSRem:                 return safeSdiv ? uint32_t(sa % sb) : 0u;
        case spv::Op::OpSMod: {
            int32_t r = safeSdiv ? (sa % sb) : 0;
            if (r != 0 && (sa >= 0) != (sb >= 0)) {
                r = int32_t(uint32_t(r) + b);
            }
            return uint32_t(r);
        }
        case spv::Op::OpLogicalEqual:
        case spv::Op::OpIEqual:               return (a == b) ? 1u : 0u;
        case spv::Op::OpLogicalNotEqual:
        case spv::Op::OpINotEqual:            return (a != b) ? 1u : 0u;
        case spv::Op::OpLogicalOr:            return (a || b) ? 1u : 0u;
        case spv::Op::OpLogicalAnd:           return (a && b) ? 1u : 0u;
        case spv::Op::OpLogicalNot:           return !a ? 1u : 0u;
        case spv::Op::OpSelect:               return a ? b : c3;
        case spv::Op::OpUGreaterThan:         return (a > b) ? 1u : 0u;
        case spv::Op::OpSGreaterThan:         return (sa > sb) ? 1u : 0u;
        case spv::Op::OpUGreaterThanEqual:    return (a >= b) ? 1u : 0u;
        case spv::Op::OpSGreaterThanEqual:    return (sa >= sb) ? 1u : 0u;
        case spv::Op::OpULessThan:            return (a < b) ? 1u : 0u;
        case spv::Op::OpSLessThan:            return (sa < sb) ? 1u : 0u;
        case spv::Op::OpULessThanEqual:       return (a <= b) ? 1u : 0u;
        case spv::Op::OpSLessThanEqual:       return (sa <= sb) ? 1u : 0u;
        case spv::Op::OpShiftRightLogical:    return a >> (b & 31u);
        case spv::Op::OpShiftRightArithmetic: return uint32_t(sa >> (b & 31u));
        case spv::Op::OpShiftLeftLogical:     return a << (b & 31u);
        case spv::Op::OpBitwiseOr:            return a | b;
        case spv::Op::OpBitwiseXor:           return a ^ b;
        case spv::Op::OpBitwiseAnd:           return a & b;
        case spv::Op::OpNot:                  return ~a;
        default:
            FILAIR_ASSERT(false && "Unsupported OpSpecConstantOp opcode");
            return 0u;
    }
}

static void applySpecOverrideWord(const RehydrateOptions& opts, uint16_t specId,
        TypeKind targetKind, uint32_t& val) noexcept {
    if (opts.specOverrides == nullptr) {
        return;
    }
    for (size_t k = 0; k < opts.specOverrideCount; ++k) {
        if (opts.specOverrides[k].specId != specId) {
            continue;
        }
        const auto& ov = opts.specOverrides[k].value;
        uint32_t bits = 0u;
        bool ok = false;
        if (const bool* bv = std::get_if<bool>(&ov)) {
            bits = *bv ? 1u : 0u;
            ok = (targetKind == TypeKind::Bool);
        } else if (const float* fv = std::get_if<float>(&ov)) {
            std::memcpy(&bits, fv, 4);
            ok = (targetKind == TypeKind::Float);
        } else if (const int32_t* iv = std::get_if<int32_t>(&ov)) {
            bits = uint32_t(*iv);
            ok = (targetKind == TypeKind::Int || targetKind == TypeKind::UInt ||
                    targetKind == TypeKind::Bool);
        } else if (const uint32_t* uv = std::get_if<uint32_t>(&ov)) {
            bits = *uv;
            ok = (targetKind == TypeKind::Int || targetKind == TypeKind::UInt ||
                    targetKind == TypeKind::Bool);
        }
        if (ok) {
            val = (targetKind == TypeKind::Bool) ? (bits != 0u ? 1u : 0u) : bits;
        }
        break;
    }
}

static uint32_t evalComputeConstScalar(const UirPackageView& pkg, const RehydrateOptions& opts,
        uint16_t cid, uint32_t depth, uint32_t& budget) noexcept {
    if (budget == 0u || depth > 16u || !pkg.isConstPresent(cid)) {
        return 1u;
    }
    --budget;
    if (cid < kBuiltinConstCount) {
        return kBuiltinConstLit32[cid];
    }
    const ConstRecord& cr = pkg.constant(cid);
    const ConstKind ck = ConstKind(cr.kind);
    if (ck == ConstKind::Null) {
        return 0u;
    }
    if (ck == ConstKind::Bool || ck == ConstKind::Scalar32 ||
            ck == ConstKind::SpecBool || ck == ConstKind::SpecScalar) {
        uint32_t val = (ck == ConstKind::Bool || ck == ConstKind::SpecBool)
                ? (cr.payloadIdx ? 1u : 0u) : pkg.constLiteral32(cr.payloadIdx);
        if (ck == ConstKind::SpecBool || ck == ConstKind::SpecScalar) {
            applySpecOverrideWord(opts, cr.specIdOrOp, TypeKind(pkg.type(cr.typeId).kind), val);
        }
        return val;
    }
    if (ck == ConstKind::SpecOp && cr.arity >= 1u) {
        const uint32_t a = evalComputeConstScalar(
                pkg, opts, pkg.constChildOf(cid, 0u), depth + 1u, budget);
        if (spv::Op(cr.specIdOrOp) == spv::Op::OpSelect && cr.arity == 3u) {
            return evalComputeConstScalar(
                    pkg, opts, pkg.constChildOf(cid, a != 0u ? 1u : 2u), depth + 1u, budget);
        }
        const uint32_t b = (cr.arity >= 2u)
                ? evalComputeConstScalar(pkg, opts, pkg.constChildOf(cid, 1u), depth + 1u, budget)
                : 0u;
        const uint32_t c3 = (cr.arity >= 3u)
                ? evalComputeConstScalar(pkg, opts, pkg.constChildOf(cid, 2u), depth + 1u, budget)
                : 0u;
        return evalSpecOpWord(cr.specIdOrOp, a, b, c3);
    }
    return 1u;
}

bool UirPackageView::getComputeGroupSize(uint32_t entryIdx, const RehydrateOptions& opts,
        uint32_t outSize[3]) const noexcept {
    if (!mHeader || !outSize || entryIdx >= mHeader->entryCount) {
        return false;
    }
    const EntryRecord& e = mEntries[entryIdx];
    if (e.stage != 2u || e.auxMetaIdx == 0xFFFFu || e.auxMetaIdx >= mComputeMetaCount) {
        return false;
    }
    const ComputeEntryMeta& cm = mComputeMeta[e.auxMetaIdx];
    for (int d = 0; d < 3; ++d) {
        if ((cm.isSpecConstMask & (1u << d)) == 0u) {
            outSize[d] = cm.localSizeOrConstId[d];
        } else {
            if (cm.localSizeOrConstId[d] > 0xFFFFu ||
                    !isConstPresent(uint16_t(cm.localSizeOrConstId[d]))) {
                return false;
            }
            uint32_t budget = 256u;
            outSize[d] = evalComputeConstScalar(
                    *this, opts, uint16_t(cm.localSizeOrConstId[d]), 0u, budget);
        }
    }
    return true;
}

void UirPackageView::evaluateConstants(const RehydrateOptions& opts, bool flipRenderTargetY,
        uint32_t* outWords, uint8_t* outIsSpec,
        bool forceEmulateGather) const noexcept {
    if (!mHeader || !outWords || !outIsSpec) {
        return;
    }
    // 0..31: Implicit built-in constants (copy precomputed literal words, never spec)
    std::memcpy(outWords, kBuiltinConstLit32, sizeof(kBuiltinConstLit32));
    std::memset(outIsSpec, 0, kBuiltinConstCount);

    const uint32_t n = mHeader->constCount;
    for (uint32_t i = kBuiltinConstCount; i < n; ++i) {
        const ConstRecord& c = mStoredConsts[i - kBuiltinConstCount];
        outIsSpec[i] = 0u;
        switch (ConstKind(c.kind)) {
            case ConstKind::Bool:
                outWords[i] = c.payloadIdx ? 1u : 0u;
                break;
            case ConstKind::Scalar32:
                outWords[i] = mConstLit32[c.payloadIdx];
                break;
            case ConstKind::Null:
                outWords[i] = 0u;
                break;
            case ConstKind::Composite: {
                outWords[i] = 0u;
                if (opts.specMode == SpecConstMode::NATIVE) {
                    const uint16_t ar = constArity(c);
                    for (uint16_t k = 0; k < ar; ++k) {
                        if (outIsSpec[mConstChildren[c.payloadIdx + k]]) {
                            outIsSpec[i] = 1u;
                            break;
                        }
                    }
                }
                break;
            }
            case ConstKind::SpecBool:
            case ConstKind::SpecScalar: {
                if (c.specIdOrOp == SPEC_ID_FLIP_RT_Y) {
                    outWords[i] = flipRenderTargetY ? 1u : 0u;
                    outIsSpec[i] = 0u;
                    break;
                }
                if (c.specIdOrOp == SPEC_ID_EMULATE_TEXTURE_GATHER) {
                    outWords[i] = (forceEmulateGather || opts.workaroundPowerVr) ? 1u : 0u;
                    outIsSpec[i] = 0u;
                    break;
                }
                uint32_t val = (ConstKind(c.kind) == ConstKind::SpecBool)
                        ? (c.payloadIdx ? 1u : 0u) : mConstLit32[c.payloadIdx];
                applySpecOverrideWord(opts, c.specIdOrOp, TypeKind(type(c.typeId).kind), val);
                outWords[i] = val;
                outIsSpec[i] = (opts.specMode == SpecConstMode::NATIVE) ? 1u : 0u;
                break;
            }
            case ConstKind::SpecOp: {
                const uint16_t aIdx = mConstChildren[c.payloadIdx];
                const uint16_t bIdx = (c.arity >= 2u) ? mConstChildren[c.payloadIdx + 1u] : 0u;
                const uint16_t cIdx3 = (c.arity >= 3u) ? mConstChildren[c.payloadIdx + 2u] : 0u;
                const uint32_t a = outWords[aIdx];
                const uint32_t b = (c.arity >= 2u) ? outWords[bIdx] : 0u;
                const uint32_t c3 = (c.arity >= 3u) ? outWords[cIdx3] : 0u;
                uint32_t res = evalSpecOpWord(c.specIdOrOp, a, b, c3);
                const bool aSpec = outIsSpec[aIdx] != 0u;
                const bool bSpec = (c.arity >= 2u) && (outIsSpec[bIdx] != 0u);
                const bool cSpec = (c.arity >= 3u) && (outIsSpec[cIdx3] != 0u);
                bool resSpec = aSpec || bSpec || cSpec;
                if (resSpec) {
                    const auto sop = spv::Op(c.specIdOrOp);
                    if (sop == spv::Op::OpLogicalOr &&
                            ((!aSpec && a != 0u) || (!bSpec && b != 0u))) {
                        res = 1u;
                        resSpec = false;
                    } else if (sop == spv::Op::OpLogicalAnd &&
                            ((!aSpec && a == 0u) || (!bSpec && b == 0u))) {
                        res = 0u;
                        resSpec = false;
                    } else if (sop == spv::Op::OpSelect && !aSpec) {
                        res = a ? b : c3;
                        resSpec = a ? bSpec : cSpec;
                    }
                }
                outWords[i] = res;
                outIsSpec[i] = (opts.specMode == SpecConstMode::NATIVE && resSpec) ? 1u : 0u;
                break;
            }
            default:
                FILAIR_ASSERT(false && "Unknown ConstKind");
                break;
        }
    }
}

static uint32_t skipUlebs(const uint8_t*& p, const uint8_t* end, uint32_t count,
        bool& failed) noexcept {
    uint32_t last = 0u;
    for (uint32_t i = 0u; i < count && !failed; ++i) {
        last = readUlebChecked(p, end, failed);
    }
    return last;
}

bool skipExprSubtreeChecked(const uint8_t*& opP, const uint8_t* opEnd,
        const uint8_t*& tagP, const uint8_t* tagEnd,
        const uint8_t*& opndP, const uint8_t* opndEnd) noexcept {
    if (FILAIR_UNLIKELY(opP >= opEnd)) {
        return false;
    }
    bool lebFail = false;
    uint64_t rem = 1u;
    while (rem > 0u) {
        if (FILAIR_UNLIKELY(opP >= opEnd)) {
            return false;
        }
        rem--;
        const IrOp op = IrOp(*opP++);
        uint64_t add = 0u;
        switch (op) {
            case IrOp::ExprLocalLet:
            case IrOp::ExprConst:
            case IrOp::ExprLoadLocal:
            case IrOp::ExprLoadGlobal:
                (void)skipUlebs(opndP, opndEnd, 1u, lebFail);
                break;
            case IrOp::ExprLoadChainLocal:
            case IrOp::ExprLoadChainGlobal:
                add = skipUlebs(opndP, opndEnd, 2u, lebFail) >> 2u;
                break;
            case IrOp::ExprWidthCast:
                (void)skipUlebs(tagP, tagEnd, 1u, lebFail);
                add = 1u;
                break;
            case IrOp::ExprConstruct:
                (void)skipUlebs(tagP, tagEnd, 1u, lebFail);
                add = skipUlebs(opndP, opndEnd, 1u, lebFail);
                break;
            case IrOp::ExprExtract:
            case IrOp::ExprInsert: {
                const bool isIns = (op == IrOp::ExprInsert);
                if (isIns) {
                    (void)skipUlebs(tagP, tagEnd, 1u, lebFail);
                }
                const uint32_t w = skipUlebs(opndP, opndEnd, 1u, lebFail);
                if (FILAIR_UNLIKELY(lebFail)) {
                    return false;
                }
                const uint32_t n = isIns ? w : (w >> 2u);
                if (FILAIR_UNLIKELY(n < 1u || n > 8u)) {
                    opP = opEnd;
                    return false;
                }
                (void)skipUlebs(opndP, opndEnd, n, lebFail);
                add = isIns ? 2u : 1u;
                break;
            }
            case IrOp::ExprSwizzle: {
                const uint32_t lf = skipUlebs(opndP, opndEnd, 1u, lebFail);
                if (FILAIR_UNLIKELY(lebFail)) {
                    return false;
                }
                const uint32_t maskLen = lf & 0x07u;
                const bool sameVec = (lf & 0x20u) != 0u;
                if (FILAIR_UNLIKELY(maskLen < 1u || maskLen > 4u)) {
                    opP = opEnd;
                    return false;
                }
                (void)skipUlebs(opndP, opndEnd, sameVec ? 1u : maskLen, lebFail);
                add = sameVec ? 1u : 2u;
                break;
            }
            case IrOp::ExprVecDynExtract:
            case IrOp::ExprVecDynInsert:
                (void)skipUlebs(opndP, opndEnd, 1u, lebFail);
                add = (op == IrOp::ExprVecDynExtract) ? 2u : 3u;
                break;
            case IrOp::ExprSelect:
                (void)skipUlebs(tagP, tagEnd, 1u, lebFail);
                add = 3u;
                break;
            case IrOp::ExprSpvUnary:
            case IrOp::ExprSpvBinary:
            case IrOp::ExprExtInst: {
                const uint32_t subOp = skipUlebs(opndP, opndEnd, 1u, lebFail) >> 2u;
                if (FILAIR_UNLIKELY(lebFail)) {
                    return false;
                }
                const uint32_t lim = (op == IrOp::ExprSpvUnary) ? uint32_t(UOP_COUNT)
                        : ((op == IrOp::ExprSpvBinary) ? uint32_t(BOP_COUNT)
                                                       : uint32_t(EOP_COUNT));
                if (FILAIR_UNLIKELY(subOp >= lim)) {
                    opP = opEnd;
                    return false;
                }
                if (opNeedsExplicitTag(op, subOp)) {
                    (void)skipUlebs(tagP, tagEnd, 1u, lebFail);
                }
                add = (op == IrOp::ExprSpvUnary) ? 1u
                        : ((op == IrOp::ExprSpvBinary) ? 2u : uint64_t(kExtOpTable[subOp].arity));
                break;
            }
            case IrOp::ExprTexOp: {
                (void)skipUlebs(tagP, tagEnd, 1u, lebFail);
                const uint32_t imgOp = skipUlebs(opndP, opndEnd, 1u, lebFail);
                const uint32_t extraCnt = skipUlebs(opndP, opndEnd, 4u, lebFail);
                add = 1ull + (texOpHasDrefOrGather(imgOp) ? 1ull : 0ull) + uint64_t(extraCnt);
                break;
            }
            case IrOp::ExprImageQuery:
            case IrOp::ExprSubgroupOp:
                (void)skipUlebs(tagP, tagEnd, 1u, lebFail);
                add = skipUlebs(opndP, opndEnd, 4u, lebFail);
                if (FILAIR_UNLIKELY(lebFail)) {
                    return false;
                }
                if (op == IrOp::ExprImageQuery && FILAIR_UNLIKELY(add > 1u)) {
                    opP = opEnd;
                    return false;
                }
                break;
            case IrOp::ExprClipSpaceFixup:
                (void)skipUlebs(opndP, opndEnd, 2u, lebFail);
                add = 1u;
                break;
            case IrOp::ExprAtomicChainGlobal: {
                (void)skipUlebs(tagP, tagEnd, 1u, lebFail);
                const uint32_t nChain = skipUlebs(opndP, opndEnd, 5u, lebFail);
                const uint32_t nVals = skipUlebs(opndP, opndEnd, 1u, lebFail);
                add = uint64_t(nChain) + uint64_t(nVals);
                break;
            }
            case IrOp::ExprAtomicImage:
                (void)skipUlebs(tagP, tagEnd, 1u, lebFail);
                add = 2ull + uint64_t(skipUlebs(opndP, opndEnd, 5u, lebFail));
                break;
            case IrOp::ExprArrayLength:
                (void)skipUlebs(opndP, opndEnd, 2u, lebFail);
                break;
            case IrOp::ExprCall: {
                (void)skipUlebs(opndP, opndEnd, 1u, lebFail); // funcId
                const uint32_t ptrCnt = skipUlebs(opndP, opndEnd, 1u, lebFail);
                const uint32_t valCnt = skipUlebs(opndP, opndEnd, 1u, lebFail);
                if (FILAIR_UNLIKELY(lebFail)) {
                    return false;
                }
                if (FILAIR_UNLIKELY(ptrCnt > 255u || valCnt > 255u)) {
                    opP = opEnd;
                    return false;
                }
                (void)skipUlebs(opndP, opndEnd, ptrCnt, lebFail);
                add = valCnt;
                break;
            }
            default:
                opP = opEnd;
                return false;
        }
        if (FILAIR_UNLIKELY(lebFail)) {
            return false;
        }
        if (add > 0u) {
            const uint64_t avail = (opP < opEnd) ? uint64_t(opEnd - opP) : 0ull;
            if (FILAIR_UNLIKELY(add > avail || rem > avail - add)) {
                opP = opEnd;
                return false;
            }
            rem += add;
        }
    }
    return true;
}

void skipExprSubtree(const uint8_t*& opP, const uint8_t* opEnd,
        const uint8_t*& tagP, const uint8_t* tagEnd,
        const uint8_t*& opndP, const uint8_t* opndEnd) noexcept {
    (void)skipExprSubtreeChecked(opP, opEnd, tagP, tagEnd, opndP, opndEnd);
}

} // namespace filair
