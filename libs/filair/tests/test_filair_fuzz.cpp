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

#include <filair/Format.h>
#include <filair/Reader.h>
#include <filair/Rehydrate.h>

#include <gtest/gtest.h>
#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp11>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

using namespace filair;

struct FuzzSeed {
    std::vector<uint8_t> mainBytes;
    std::vector<uint8_t> sidebandBytes;
    size_t mainPadZeros = 0u;
    size_t sidebandPadZeros = 0u;
    bool hasComputeOnly = false;
};

struct AlignedSlice {
    std::vector<uint8_t> storage;
    size_t offset = 0u;
    size_t length = 0u;

    const uint8_t* data() const noexcept {
        return storage.empty() ? nullptr : (storage.data() + offset);
    }
    size_t size() const noexcept { return length; }
};

void buildAlignedSlice(const std::vector<uint8_t>& src, size_t align,
        size_t prefixLen, uint8_t prefixByte, AlignedSlice& out) {
    out.storage.assign(src.size() + align * 2u + prefixLen + 16u, prefixByte);
    const uintptr_t base = reinterpret_cast<uintptr_t>(out.storage.data());
    const size_t alignedOff = (align - (base % align)) % align;
    const size_t payloadOff = alignedOff + align;
    if (!src.empty()) {
        std::memcpy(out.storage.data() + payloadOff, src.data(), src.size());
    }
    out.offset = payloadOff - prefixLen;
    out.length = src.size() + prefixLen;
}

uint32_t floatBits(float f) noexcept {
    uint32_t w = 0u;
    std::memcpy(&w, &f, 4);
    return w;
}

class FuzzSeedBuilder {
public:
    FuzzSeedBuilder() { mStrings.push_back(0u); }

    uint16_t addString(const char* s) {
        if (!s || s[0] == '\0') {
            return 0u;
        }
        const uint16_t off = uint16_t(mStrings.size());
        const size_t len = std::strlen(s);
        mStrings.insert(mStrings.end(), reinterpret_cast<const uint8_t*>(s),
                reinterpret_cast<const uint8_t*>(s) + len + 1u);
        return off;
    }

    uint16_t addSharedStruct(uint8_t slot, uint8_t flags,
            uint16_t fStart, uint8_t fCount, uint16_t nmId = 0u) {
        const uint8_t b = uint8_t(slot);
        mSharedTypeMask |= (1u << b);
        mSharedTypes[b] = { uint8_t(TypeKind::Struct), 0u, fCount, flags, fStart, nmId };
        return uint16_t(kSharedTypeBase + b);
    }

    uint16_t addType(const TypeRecord& tr) {
        const uint16_t id = uint16_t(kMaterialTypeBase + mMatTypes.size());
        mMatTypes.push_back(tr);
        return id;
    }

    uint16_t addPtr(spv::StorageClass sc, uint16_t pointee) {
        return addType({ uint8_t(TypeKind::Pointer), uint8_t(sc), 0u, 0u, pointee, 0u });
    }

    uint16_t addStruct(uint8_t flags, uint16_t fStart, uint8_t fCount, uint16_t nmId = 0u) {
        return addType({ uint8_t(TypeKind::Struct), 0u, fCount, flags, fStart, nmId });
    }

    uint16_t addArrayInline(uint16_t elem, uint16_t lenCid, uint32_t stride) {
        TypeRecord tr{ uint8_t(TypeKind::Array), 0u, 0u, 0u, elem, lenCid };
        if (stride > 0u) {
            tr.setInlineArrayStride(stride);
        }
        return addType(tr);
    }

    uint16_t addArrayEscaped(uint16_t elem, uint16_t lenCid, uint32_t stride) {
        TypeRecord tr{ uint8_t(TypeKind::Array), 0u, 0u, 0u, elem, lenCid };
        tr.setEscapedArrayStride(addLit32(stride));
        return addType(tr);
    }

    uint16_t addRuntimeArray(uint16_t elem, uint32_t stride, bool forceEscape = false) {
        TypeRecord tr{ uint8_t(TypeKind::RuntimeArray), 0u, 0u, TF_STD430, elem, 0u };
        if (!forceEscape && stride <= 0xFFFFu) {
            tr.countOrNameId = uint16_t(stride);
        } else {
            tr.setEscapedArrayStride(addLit32(stride));
        }
        return addType(tr);
    }

    uint16_t addField(uint16_t ty, uint16_t off = 0xFFFFu, uint16_t stride = 0u,
            uint16_t flags = FF_NONE) {
        const uint16_t idx = uint16_t(mFields.size());
        mFields.push_back({ ty, off, stride, flags });
        return idx;
    }

    uint16_t addLit32(uint32_t w) {
        const uint16_t idx = uint16_t(mLit32.size());
        mLit32.push_back(w);
        return idx;
    }

    uint16_t addConst(const ConstRecord& cr) {
        const uint16_t id = uint16_t(kBuiltinConstCount + mConsts.size());
        mConsts.push_back(cr);
        return id;
    }

    uint16_t addConstScalar(uint16_t ty, uint32_t w) {
        return addConst({ uint8_t(ConstKind::Scalar32), 0u, ty, 0u, addLit32(w) });
    }

    uint16_t addSpecBool(uint16_t specId, bool def) {
        return addConst({ uint8_t(ConstKind::SpecBool), 0u, TYPE_BOOL, specId, uint16_t(def) });
    }

    uint16_t addSpecScalar(uint16_t ty, uint16_t specId, uint32_t w) {
        return addConst({ uint8_t(ConstKind::SpecScalar), 0u, ty, specId, addLit32(w) });
    }

    uint16_t addSpecOp(uint16_t ty, spv::Op op, std::initializer_list<uint16_t> kids) {
        const uint16_t st = uint16_t(mChildren.size());
        mChildren.insert(mChildren.end(), kids.begin(), kids.end());
        return addConst({ uint8_t(ConstKind::SpecOp), uint8_t(kids.size()), ty, uint16_t(op), st });
    }

    uint16_t addComposite(uint16_t ty, std::initializer_list<uint16_t> kids) {
        const uint16_t st = uint16_t(mChildren.size());
        mChildren.insert(mChildren.end(), kids.begin(), kids.end());
        return addConst({ uint8_t(ConstKind::Composite), uint8_t(kids.size()), ty, 0u, st });
    }

    uint16_t addSharedGlobal(uint8_t slot, const GlobalRecord& gr) {
        const uint8_t b = uint8_t(slot);
        mSharedGlobalMask |= (uint64_t(1u) << b);
        mSharedGlobals[b] = gr;
        return uint16_t(b);
    }

    uint16_t addGlobal(const GlobalRecord& gr) {
        const uint16_t id = uint16_t(kMaterialGlobalBase + mMatGlobals.size());
        mMatGlobals.push_back(gr);
        return id;
    }

    uint16_t addIoGlobal(spv::StorageClass sc, uint16_t valTy, uint8_t loc,
            uint16_t flags = GF_NONE, const char* nm = nullptr) {
        GlobalRecord gr{};
        gr.storageClass = uint8_t(sc);
        gr.bindingOrLoc = loc;
        gr.valueTypeId = valTy;
        gr.ptrTypeId = addPtr(sc, valTy);
        gr.abiNameStrId = nm ? addString(nm) : 0u;
        gr.flags = uint16_t(GF_HAS_LOC | flags);
        return addGlobal(gr);
    }

    uint16_t addSetBndGlobal(spv::StorageClass sc, uint16_t valTy, uint8_t set, uint8_t bnd,
            const char* nm, uint16_t flags = GF_NONE) {
        GlobalRecord gr{};
        gr.storageClass = uint8_t(sc);
        gr.setOrBuiltIn = set & 0xFu;
        gr.bindingOrLoc = bnd;
        gr.valueTypeId = valTy;
        gr.ptrTypeId = addPtr(sc, valTy);
        gr.abiNameStrId = addString(nm);
        gr.flags = uint16_t(GF_HAS_SET_BND | flags);
        return addGlobal(gr);
    }

    uint16_t addBuiltIn(uint8_t slot, spv::StorageClass sc, uint16_t valTy,
            spv::BuiltIn bi) {
        GlobalRecord gr{};
        gr.storageClass = uint8_t(sc);
        gr.setBuiltIn(uint16_t(bi));
        gr.valueTypeId = valTy;
        gr.ptrTypeId = addPtr(sc, valTy);
        gr.flags = GF_HAS_BUILTIN;
        return addSharedGlobal(slot, gr);
    }

    uint32_t addIface(std::initializer_list<uint16_t> gids) {
        const uint32_t st = uint32_t(mIface.size());
        mIface.insert(mIface.end(), gids.begin(), gids.end());
        return st;
    }

    uint16_t addLocal(uint16_t valTy) {
        const uint16_t idx = uint16_t(mLocals.size());
        mLocals.push_back({
            valTy, addPtr(spv::StorageClass::Function, valTy), 0u, LVF_LOCAL, { 0, 0 }
        });
        return idx;
    }

    uint16_t addParamOrLocal(uint16_t valTy, LocalVarFlags flags,
            PrecisionClass pc = PrecisionClass::High32) {
        const uint16_t idx = uint16_t(mLocals.size());
        uint16_t ptrTy = 0u;
        if (flags == LVF_PARAM_UC || flags == LVF_PARAM_UC_EXT) {
            ptrTy = addPtr(spv::StorageClass::UniformConstant, valTy);
        } else if (flags != LVF_PARAM_VAL) {
            ptrTy = addPtr(spv::StorageClass::Function, valTy);
        }
        mLocals.push_back({ valTy, ptrTy, uint8_t(pc), uint8_t(flags), { 0, 0 } });
        return idx;
    }

    uint16_t addFunc(uint32_t rootB, uint16_t lvStart = 0u, uint16_t lvCnt = 0u) {
        const uint16_t id = uint16_t(mFuncs.size());
        mFuncs.push_back({ TYPE_VOID, 0u, FUNC_ENTRY, lvStart, lvCnt, rootB, 0u });
        return id;
    }

    uint16_t addHelperFunc(uint32_t rootB, uint16_t retTy, uint8_t paramCnt, uint16_t lvStart,
            uint16_t lvCnt, uint8_t funcFlags = FUNC_NONE,
            PrecisionClass retPrec = PrecisionClass::High32, uint32_t ifaceStart = 0u,
            uint16_t ifaceCount = 0u) {
        mHeaderFlags = uint16_t(mHeaderFlags | HDR_HAS_FUNC_EXT);
        const uint16_t id = uint16_t(mFuncs.size());
        FuncRecord fr{};
        fr.retTypeId = retTy;
        fr.paramCount = paramCnt;
        fr.funcFlags = funcFlags;
        fr.setRetPrec(retPrec);
        fr.localVarStart = lvStart;
        fr.localVarCount = lvCnt;
        fr.rootBlockId = rootB;
        mFuncs.push_back(fr);
        if (mFuncExt.size() < id) {
            mFuncExt.resize(id, FuncExtMeta{ 0u, 0u, 0u });
        }
        mFuncExt.push_back({ ifaceStart, ifaceCount, 0u });
        return id;
    }

    uint16_t addComputeMeta(uint32_t x, uint32_t y, uint32_t z, uint8_t mask) {
        const uint16_t idx = uint16_t(mComputeMeta.size());
        mComputeMeta.push_back({ { x, y, z }, mask, { 0, 0, 0 } });
        return idx;
    }

    // Points the most recently added entry's spec-constant slice at `cids` (child pool).
    void setLastEntrySpecConsts(const std::vector<uint16_t>& cids) {
        mEntries.back().specConstStart = uint32_t(mChildren.size());
        mEntries.back().specConstCount = uint16_t(cids.size());
        mChildren.insert(mChildren.end(), cids.begin(), cids.end());
    }

    void addEntry(uint8_t model, uint8_t stage, uint8_t variant, uint16_t fnId,
            uint32_t ifaceStart, uint16_t ifaceCount, uint32_t feat = FEAT_NONE,
            uint16_t auxIdx = 0xFFFFu, uint8_t profIdx = 0u) {
        EntryRecord e{};
        e.shaderModel = model;
        e.stage = stage;
        e.variant = variant;
        e.supportedApiMask = uint8_t(0x07u | ((profIdx & 0x0Fu) << 4u));
        e.rootFuncId = fnId;
        e.ifaceCount = ifaceCount;
        e.ifaceStart = ifaceStart;
        e.featureFlags = feat;
        e.auxMetaIdx = auxIdx;
        mEntries.push_back(e);
    }

    uint8_t addMslProfile(std::initializer_list<MslSidebandDesc> descs) {
        const uint8_t idx = uint8_t(mProfiles.size());
        const uint16_t st = uint16_t(mDescs.size());
        mDescs.insert(mDescs.end(), descs.begin(), descs.end());
        mProfiles.push_back({ st, uint16_t(descs.size()) });
        return idx;
    }

    uint32_t beginBlock() {
        mCurBlock = { uint32_t(mOps.size()), 0u, 0u, uint32_t(mTags.size()),
                      uint32_t(mOpnds.size()) };
        return uint32_t(mBlocks.size());
    }
    uint32_t endBlock() {
        mCurBlock.opCount = uint16_t(mOps.size() - mCurBlock.opStart);
        const uint32_t id = uint32_t(mBlocks.size());
        mBlocks.push_back(mCurBlock);
        return id;
    }
    void op(IrOp o) { mOps.push_back(uint8_t(o)); }
    void tag(uint16_t ty, PrecisionClass pc = PrecisionClass::High32) {
        writeUleb(mTags, (uint32_t(ty) << 2u) | uint32_t(pc));
    }
    void uleb(uint32_t v) { writeUleb(mOpnds, v); }
    void sleb(int32_t v) { writeSleb(mOpnds, v); }
    void stmtCall(uint16_t fnId, std::initializer_list<uint32_t> ptrArgs, uint8_t valCnt) {
        op(IrOp::StmtCall);
        uleb(fnId);
        uleb(uint32_t(ptrArgs.size()));
        uleb(valCnt);
        for (uint32_t a : ptrArgs) {
            uleb(a);
        }
    }
    void exprCall(uint16_t fnId, std::initializer_list<uint32_t> ptrArgs, uint8_t valCnt) {
        op(IrOp::ExprCall);
        uleb(fnId);
        uleb(uint32_t(ptrArgs.size()));
        uleb(valCnt);
        for (uint32_t a : ptrArgs) {
            uleb(a);
        }
    }

    FuzzSeed finalize(bool computeOnly = false) const {
        std::vector<uint8_t> out(sizeof(UirHeader), 0u);
        auto alignTo = [&](size_t a) {
            while ((out.size() % a) != 0u) out.push_back(0u);
        };
        auto put = [&](const void* p, size_t n) {
            if (n > 0u) {
                const auto* b = reinterpret_cast<const uint8_t*>(p);
                out.insert(out.end(), b, b + n);
            }
        };

        UirHeader hdr{};
        hdr.magic = UIR_MAGIC;
        hdr.irVersion = UIR_VERSION;
        hdr.flags = mHeaderFlags;
        hdr.supportedApiMask = API_OPENGL | API_VULKAN | API_METAL;
        hdr.shaderModelMask = 0x3u;
        hdr.entryCount = uint32_t(mEntries.size());
        hdr.uniqueFuncCount = uint32_t(mFuncs.size());
        hdr.typeCount = uint32_t(kMaterialTypeBase + mMatTypes.size());
        hdr.constCount = uint32_t(kBuiltinConstCount + mConsts.size());
        hdr.globalCount = uint32_t(kMaterialGlobalBase + mMatGlobals.size());

        hdr.sections[SEC_STRINGS] = { uint32_t(out.size()), uint32_t(mStrings.size()) };
        put(mStrings.data(), mStrings.size());

        alignTo(4u);
        const uint32_t ts = uint32_t(out.size());
        uint32_t ct = 0u;
        for (uint32_t b = 0; b < kSharedTypeCount; ++b) {
            if (mSharedTypeMask & (1u << b)) ++ct;
        }
        const uint32_t stCnt = uint32_t(ct + mMatTypes.size());
        put(&mSharedTypeMask, 4u);
        put(&stCnt, 4u);
        for (uint32_t b = 0; b < kSharedTypeCount; ++b) {
            if (mSharedTypeMask & (1u << b)) put(&mSharedTypes[b], sizeof(TypeRecord));
        }
        put(mMatTypes.data(), mMatTypes.size() * sizeof(TypeRecord));
        put(mFields.data(), mFields.size() * sizeof(StructFieldRecord));
        hdr.sections[SEC_TYPES] = { ts, uint32_t(out.size() - ts) };

        alignTo(4u);
        const uint32_t cs = uint32_t(out.size());
        const uint32_t lc = uint32_t(mLit32.size());
        const uint32_t cc = uint32_t(mChildren.size());
        put(&lc, 4u); put(&cc, 4u);
        put(mConsts.data(), mConsts.size() * sizeof(ConstRecord));
        put(mLit32.data(), mLit32.size() * 4u);
        put(mChildren.data(), mChildren.size() * 2u);
        hdr.sections[SEC_CONSTS] = { cs, uint32_t(out.size() - cs) };

        alignTo(4u);
        const uint32_t gs = uint32_t(out.size());
        uint32_t cg = 0u;
        for (uint32_t b = 0; b < kSharedGlobalCount; ++b) {
            if (mSharedGlobalMask & (uint64_t(1u) << b)) ++cg;
        }
        const uint32_t sgCnt = cg + uint32_t(mMatGlobals.size());
        put(&mSharedGlobalMask, 8u);
        put(&sgCnt, 4u);
        for (uint32_t b = 0; b < kSharedGlobalCount; ++b) {
            if (mSharedGlobalMask & (uint64_t(1u) << b)) {
                put(&mSharedGlobals[b], sizeof(GlobalRecord));
            }
        }
        put(mMatGlobals.data(), mMatGlobals.size() * sizeof(GlobalRecord));
        put(mIface.data(), mIface.size() * 2u);
        hdr.sections[SEC_GLOBALS] = { gs, uint32_t(out.size() - gs) };

        alignTo(8u);
        const uint32_t es = uint32_t(out.size());
        std::vector<EntryRecord> sorted = mEntries;
        std::sort(sorted.begin(), sorted.end(), [](const EntryRecord& a, const EntryRecord& b) {
            const uint32_t ka = (uint32_t(a.shaderModel) << 16u) |
                    (uint32_t(a.variant) << 8u) | uint32_t(a.stage);
            const uint32_t kb = (uint32_t(b.shaderModel) << 16u) |
                    (uint32_t(b.variant) << 8u) | uint32_t(b.stage);
            return ka < kb;
        });
        put(sorted.data(), sorted.size() * sizeof(EntryRecord));
        if (!mComputeMeta.empty()) {
            put(mComputeMeta.data(), mComputeMeta.size() * sizeof(ComputeEntryMeta));
        }
        hdr.sections[SEC_ENTRIES] = { es, uint32_t(out.size() - es) };

        alignTo(4u);
        const uint32_t fs = uint32_t(out.size());
        if ((mHeaderFlags & HDR_HAS_FUNC_EXT) != 0u) {
            const uint32_t lvCnt = uint32_t(mLocals.size());
            put(&lvCnt, sizeof(lvCnt));
            put(mFuncs.data(), mFuncs.size() * sizeof(FuncRecord));
            put(mLocals.data(), mLocals.size() * sizeof(LocalVarDecl));
            std::vector<FuncExtMeta> paddedExt = mFuncExt;
            if (paddedExt.size() < mFuncs.size()) {
                paddedExt.resize(mFuncs.size(), FuncExtMeta{ 0u, 0u, 0u });
            }
            put(paddedExt.data(), mFuncs.size() * sizeof(FuncExtMeta));
        } else {
            put(mFuncs.data(), mFuncs.size() * sizeof(FuncRecord));
            put(mLocals.data(), mLocals.size() * sizeof(LocalVarDecl));
        }
        hdr.sections[SEC_FUNCS] = { fs, uint32_t(out.size() - fs) };

        alignTo(4u);
        const uint32_t bs = uint32_t(out.size());
        put(mBlocks.data(), mBlocks.size() * sizeof(RawBlockRecord));
        hdr.sections[SEC_BLOCKS] = { bs, uint32_t(out.size() - bs) };

        hdr.sections[SEC_OPCODES] = { uint32_t(out.size()), uint32_t(mOps.size()) };
        put(mOps.data(), mOps.size());
        hdr.sections[SEC_TYPETAGS] = { uint32_t(out.size()), uint32_t(mTags.size()) };
        put(mTags.data(), mTags.size());
        hdr.sections[SEC_OPERANDS] = { uint32_t(out.size()), uint32_t(mOpnds.size()) };
        put(mOpnds.data(), mOpnds.size());

        std::memcpy(out.data(), &hdr, sizeof(hdr));

        FuzzSeed seed;
        seed.mainBytes = std::move(out);
        seed.hasComputeOnly = computeOnly;
        if (!mProfiles.empty() || !mDescs.empty()) {
            const uint16_t pCnt = uint16_t(mProfiles.size());
            const uint16_t dCnt = uint16_t(mDescs.size());
            auto sbPut = [&](const void* p, size_t n) {
                const auto* b = reinterpret_cast<const uint8_t*>(p);
                seed.sidebandBytes.insert(seed.sidebandBytes.end(), b, b + n);
            };
            sbPut(&pCnt, 2u); sbPut(&dCnt, 2u);
            sbPut(mProfiles.data(), mProfiles.size() * sizeof(MslProfileSlice));
            sbPut(mDescs.data(), mDescs.size() * sizeof(MslSidebandDesc));
        }
        return seed;
    }

private:
    std::vector<uint8_t> mStrings;
    uint32_t mSharedTypeMask = 0u;
    TypeRecord mSharedTypes[kSharedTypeCount] = {};
    std::vector<TypeRecord> mMatTypes;
    std::vector<StructFieldRecord> mFields;
    std::vector<ConstRecord> mConsts;
    std::vector<uint32_t> mLit32;
    std::vector<uint16_t> mChildren;
    uint64_t mSharedGlobalMask = 0u;
    GlobalRecord mSharedGlobals[kSharedGlobalCount] = {};
    std::vector<GlobalRecord> mMatGlobals;
    std::vector<uint16_t> mIface;
    std::vector<EntryRecord> mEntries;
    std::vector<ComputeEntryMeta> mComputeMeta;
    uint16_t mHeaderFlags = HDR_NONE;
    std::vector<FuncRecord> mFuncs;
    std::vector<LocalVarDecl> mLocals;
    std::vector<FuncExtMeta> mFuncExt;
    std::vector<RawBlockRecord> mBlocks;
    RawBlockRecord mCurBlock = {};
    std::vector<uint8_t> mOps;
    std::vector<uint8_t> mTags;
    std::vector<uint8_t> mOpnds;
    std::vector<MslProfileSlice> mProfiles;
    std::vector<MslSidebandDesc> mDescs;
};

// Seed 0: Graphics VS + FS with FrameUniforms, sampler2D, PushConstants, ExprClipSpaceFixup,
// ExprTexOp, StmtIfElse, StmtLet, ExprSwizzle, SpecBool(2045) + SpecOp + SpecConstantComposite.
FuzzSeed makeSeed0() {
    FuzzSeedBuilder b;
    const uint16_t fuF0 = b.addField(TYPE_VEC4, 0u);
    const uint16_t fuTypeNm = b.addString("FrameUniforms");
    const uint16_t fuTy = b.addSharedStruct(kSharedTypeCount - 1u, TF_IS_BLOCK, fuF0, 1u, fuTypeNm);
    const uint16_t fuGlobNm = b.addString("frameUniforms");
    GlobalRecord fuGr{};
    fuGr.storageClass = uint8_t(spv::StorageClass::Uniform);
    fuGr.valueTypeId = fuTy;
    fuGr.ptrTypeId = b.addPtr(spv::StorageClass::Uniform, fuTy);
    fuGr.abiNameStrId = fuGlobNm;
    fuGr.flags = GF_HAS_SET_BND;
    const uint16_t fuG = b.addSharedGlobal(kSharedGlobalCount - 1u, fuGr);

    const uint16_t pcF0 = b.addField(TYPE_VEC4, 0u, b.addString("pcOffset"));
    const uint16_t pcTy = b.addSharedStruct(7u, TF_IS_BLOCK, pcF0, 1u,
            b.addString("PushConstants"));
    GlobalRecord pcGr{};
    pcGr.storageClass = uint8_t(spv::StorageClass::PushConstant);
    pcGr.valueTypeId = pcTy;
    pcGr.ptrTypeId = b.addPtr(spv::StorageClass::PushConstant, pcTy);
    const uint16_t pcG = b.addSharedGlobal(SGLOB_FIRST_RESOURCE, pcGr);

    const uint16_t texNm = b.addString("seedTex");
    const uint16_t texG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
            TYPE_SIMG_2D, 2u, 0u, "seedTex");
    const uint16_t glPos = b.addBuiltIn(SGLOB_POSITION, spv::StorageClass::Output,
            TYPE_VEC4, spv::BuiltIn::Position);
    const uint16_t uvIn = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u, GF_NONE, "uv");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");

    const uint16_t scEm = b.addSpecBool(SPEC_ID_EMULATE_TEXTURE_GATHER, false);
    const uint16_t sc5 = b.addSpecBool(5u, true);
    const uint16_t scOr = b.addSpecOp(TYPE_BOOL, spv::Op::OpLogicalOr, { scEm, sc5 });
    const uint16_t scF = b.addSpecScalar(TYPE_FLOAT, 7u, floatBits(1.0f));
    const uint16_t scComp = b.addComposite(TYPE_VEC4, { scF, CONST_F0, CONST_F0, scF });

    // VS block
    const uint32_t vsB = b.beginBlock();
    b.op(IrOp::StmtStoreGlobal); b.uleb(glPos);
    b.op(IrOp::ExprClipSpaceFixup); b.uleb(fuG + 1u); b.uleb(0u);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_FADD) << 2u);
    b.op(IrOp::ExprLoadChainGlobal); b.uleb(pcG); b.uleb(1u << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);
    b.op(IrOp::ExprConst); b.uleb(scComp << 1u);
    b.endBlock();

    // FS blocks
    const uint32_t fsThen = b.beginBlock();
    b.op(IrOp::StmtLet);
    b.op(IrOp::ExprTexOp); b.tag(TYPE_VEC4);
    b.uleb(uint32_t(spv::Op::OpImageSampleImplicitLod)); b.uleb(0u); b.uleb(texG);
    b.uleb(TYPE_IMG_2D); b.uleb(0u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(uvIn << 2u);
    b.op(IrOp::StmtStoreGlobal); b.uleb(outC);
    b.op(IrOp::ExprSwizzle); b.uleb(4u | 0x20u); b.uleb(0xE4u);
    b.op(IrOp::ExprLocalLet); b.uleb(0u);
    b.endBlock();

    const uint32_t fsRoot = b.beginBlock();
    b.op(IrOp::StmtIfElse); b.uleb(fsThen + 1u); b.uleb(0u);
    b.op(IrOp::ExprConst); b.uleb(scOr << 1u);
    b.endBlock();

    const uint16_t vsFn = b.addFunc(vsB);
    const uint16_t fsFn = b.addFunc(fsRoot);
    const uint8_t prof = b.addMslProfile({
        { 0u, 0u, 0x03u, 0u, fuGlobNm, fuTypeNm },
        { 2u, 0u, 0x03u, 2u, texNm, 0u },
    });
    b.addEntry(1u, 0u, 0u, vsFn, b.addIface({ fuG, pcG, glPos }), 3u, FEAT_NONE, 0xFFFFu, prof);
    b.addEntry(1u, 1u, 0u, fsFn, b.addIface({ texG, uvIn, outC }), 3u, FEAT_NONE, 0xFFFFu, prof);
    b.setLastEntrySpecConsts({ scEm, sc5 });
    return b.finalize();
}

// Seed 1: Control-flow (Switch + Loop + Break/Continue) & Complex std140 Structs
FuzzSeed makeSeed1() {
    FuzzSeedBuilder b;
    const uint16_t tF0 = b.addField(TYPE_FLOAT, 0u);
    b.addField(TYPE_FLOAT, 4u);
    const uint16_t tinyTy = b.addStruct(TF_NONE, tF0, 2u, b.addString("TinyS"));

    const uint16_t uF0 = b.addField(TYPE_MAT3X2, 0u, 16u, FF_COL_MAJOR);
    b.addField(TYPE_VEC3, 48u);
    b.addField(TYPE_UINT, 60u);
    b.addField(tinyTy, 64u);
    const uint16_t uNm = b.addString("ComplexUbo");
    const uint16_t uTy = b.addStruct(TF_IS_BLOCK, uF0, 4u, uNm);
    const uint16_t uGNm = b.addString("complexUbo");
    const uint16_t uG = b.addSetBndGlobal(spv::StorageClass::Uniform, uTy, 0u, 0u, "complexUbo");
    const uint16_t inSel = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 0u, GF_FLAT, "sel");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");
    const uint16_t lvI = b.addLocal(TYPE_INT);
    const uint16_t lvV = b.addLocal(TYPE_VEC4);

    const uint32_t c0 = b.beginBlock();
    b.op(IrOp::StmtStoreLocal); b.uleb(lvV);
    b.op(IrOp::ExprConst); b.uleb(CONST_VEC4_1 << 1u);
    b.endBlock();
    const uint32_t c1 = b.beginBlock();
    b.op(IrOp::StmtStoreChainLocal); b.uleb(lvV); b.uleb(1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);
    b.op(IrOp::ExprLoadChainGlobal); b.uleb(uG); b.uleb(2u << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I3 << 1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);
    b.endBlock();
    const uint32_t cDef = b.beginBlock();
    b.op(IrOp::StmtStoreLocal); b.uleb(lvV);
    b.op(IrOp::ExprInsert); b.tag(TYPE_VEC4); b.uleb(1u); b.uleb(0u);
    b.op(IrOp::ExprExtract); b.uleb((2u << 2u)); b.uleb(0u); b.uleb(0u);
    b.op(IrOp::ExprLoadChainGlobal); b.uleb(uG); b.uleb(1u << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_VEC4_0 << 1u);
    b.endBlock();

    const uint32_t brkB = b.beginBlock(); b.op(IrOp::StmtBreak); b.endBlock();
    const uint32_t cntB = b.beginBlock(); b.op(IrOp::StmtContinue); b.endBlock();
    const uint32_t stepB = b.beginBlock();
    b.op(IrOp::StmtStoreLocal); b.uleb(lvI);
    b.op(IrOp::ExprSpvBinary); b.tag(TYPE_INT); b.uleb(uint32_t(BOP_IADD) << 2u);
    b.op(IrOp::ExprLoadLocal); b.uleb(lvI << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I1 << 1u);
    b.endBlock();
    const uint32_t bodyB = b.beginBlock();
    b.op(IrOp::StmtIfElse); b.uleb(brkB + 1u); b.uleb(0u);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_SGE) << 2u);
    b.op(IrOp::ExprLoadLocal); b.uleb(lvI << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I3 << 1u);
    b.op(IrOp::StmtIfElse); b.uleb(cntB + 1u); b.uleb(0u);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_IEQ) << 2u);
    b.op(IrOp::ExprLoadLocal); b.uleb(lvI << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I1 << 1u);
    b.endBlock();

    const uint32_t rootB = b.beginBlock();
    b.op(IrOp::StmtSwitch); b.uleb(cDef + 1u); b.uleb(4u);
    b.sleb(0); b.uleb(c0 + 1u);
    b.sleb(1); b.uleb(c1 + 1u);
    b.sleb(-1); b.uleb(c0 + 1u);
    b.sleb(2); b.uleb(c1 + 1u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(inSel << 2u);
    b.op(IrOp::StmtLoop); b.uleb(bodyB); b.uleb(stepB + 1u); b.uleb(0x03u);
    b.op(IrOp::StmtStoreGlobal); b.uleb(outC);
    b.op(IrOp::ExprLoadLocal); b.uleb(lvV << 2u);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB, 0u, 2u);
    const uint8_t prof = b.addMslProfile({ { 0u, 0u, 0x03u, 0u, uGNm, uNm } });
    b.addEntry(2u, 1u, 0u, fn, b.addIface({ uG, inSel, outC }), 3u, FEAT_NONE, 0xFFFFu, prof);
    return b.finalize();
}

// Seed 2: Extended inline (1040 B) + Escaped (300000 B) ArrayStride + Escaped RuntimeArray (131072 B)
FuzzSeed makeSeed2() {
    FuzzSeedBuilder b;
    const uint16_t a1040 = b.addArrayInline(TYPE_FLOAT, CONST_U2, 1040u);
    const uint16_t a300k = b.addArrayEscaped(TYPE_FLOAT, CONST_U2, 300000u);
    const uint16_t r131k = b.addRuntimeArray(TYPE_FLOAT, 131072u, true);

    const uint16_t s0Nm = b.addString("Arr1040Ubo");
    const uint16_t s0Ty = b.addStruct(TF_IS_BLOCK, b.addField(a1040, 0u), 1u, s0Nm);
    const uint16_t s0G = b.addSetBndGlobal(spv::StorageClass::Uniform, s0Ty, 0u, 0u, "arr1040Ubo");

    const uint16_t s1Nm = b.addString("Arr300kUbo");
    const uint16_t s1Ty = b.addStruct(TF_IS_BLOCK, b.addField(a300k, 0u), 1u, s1Nm);
    const uint16_t s1G = b.addSetBndGlobal(spv::StorageClass::Uniform, s1Ty, 0u, 1u, "arr300kUbo");

    const uint16_t s2Nm = b.addString("Rarr131kSsbo");
    const uint16_t s2Ty = b.addStruct(TF_IS_BLOCK | TF_STD430, b.addField(r131k, 0u), 1u, s2Nm);
    const uint16_t s2G = b.addSetBndGlobal(spv::StorageClass::StorageBuffer, s2Ty, 0u, 2u,
            "rarr131kSsbo");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);

    const uint32_t rootB = b.beginBlock();
    b.op(IrOp::StmtStoreGlobal); b.uleb(outC);
    b.op(IrOp::ExprConstruct); b.tag(TYPE_VEC4); b.uleb(4u);
    b.op(IrOp::ExprLoadChainGlobal); b.uleb(s0G); b.uleb(2u << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u); b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);
    b.op(IrOp::ExprLoadChainGlobal); b.uleb(s1G); b.uleb(2u << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u); b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);
    b.op(IrOp::ExprLoadChainGlobal); b.uleb(s2G); b.uleb(2u << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u); b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_F1 << 1u);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    const uint8_t prof = b.addMslProfile({
        { 0u, 0u, 0x03u, 0u, b.addString("arr1040Ubo"), s0Nm },
        { 0u, 1u, 0x03u, 0u, b.addString("arr300kUbo"), s1Nm },
        { 0u, 2u, 0x03u, 1u, b.addString("rarr131kSsbo"), s2Nm },
    });
    b.addEntry(2u, 1u, 0u, fn, b.addIface({ s0G, s1G, s2G, outC }), 4u, FEAT_NONE, 0xFFFFu, prof);
    return b.finalize();
}

// Seed 3: Compute Entry with ComputeEntryMeta + SpecScalar + SpecOp(OpIMul) + SSBO store
FuzzSeed makeSeed3() {
    FuzzSeedBuilder b;
    const uint16_t rarrF = b.addRuntimeArray(TYPE_FLOAT, 4u);
    const uint16_t ssTy = b.addStruct(TF_IS_BLOCK | TF_STD430, b.addField(rarrF, 0u), 1u,
            b.addString("ComputeSsbo"));
    const uint16_t ssG = b.addSetBndGlobal(spv::StorageClass::StorageBuffer, ssTy, 0u, 0u,
            "computeSsbo");
    const uint16_t gidG = b.addBuiltIn(SGLOB_GLOBAL_INVOC_ID, spv::StorageClass::Input,
            TYPE_UVEC3, spv::BuiltIn::GlobalInvocationId);

    const uint16_t scX = b.addSpecScalar(TYPE_UINT, 10u, 8u);
    const uint16_t scMul = b.addSpecOp(TYPE_UINT, spv::Op::OpIMul, { scX, CONST_U2 });
    const uint16_t cm = b.addComputeMeta(scMul, 4u, 1u, 0x01u);

    const uint32_t rootB = b.beginBlock();
    b.op(IrOp::StmtStoreChainGlobal); b.uleb(ssG); b.uleb(2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);
    b.op(IrOp::ExprSwizzle); b.uleb(1u | 0x20u); b.uleb(0u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(gidG << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_F1 << 1u);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    b.addEntry(2u, 2u, 0u, fn, b.addIface({ ssG, gidG }), 2u, FEAT_NONE, cm);
    return b.finalize(/*computeOnly=*/true);
}

// Seed 4: Valid leading EIFF zero-padded Seed 0 (3B zero pad for MAT_UIR, 2B zero pad for MAT_UIRS)
FuzzSeed makeSeed4() {
    FuzzSeed s = makeSeed0();
    s.mainPadZeros = 3u;
    s.sidebandPadZeros = 2u;
    return s;
}

// Seed 5: Rich adversarial seed (2-vec ExprSwizzle, ExprImageQuery, ExprVecDynExtract/Insert,
// OpSpecConstantOp casts/signedness, StmtLoop continue/break + nested StmtSwitch, StmtDiscard)
FuzzSeed makeSeed5() {
    FuzzSeedBuilder b;
    const uint16_t texNm = b.addString("advTex");
    const uint16_t texG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
            TYPE_SIMG_2D, 2u, 0u, "advTex");
    const uint16_t inV1 = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u, GF_NONE, "inV1");
    const uint16_t inV2 = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 1u, GF_NONE, "inV2");
    const uint16_t inIdx = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 2u, GF_FLAT, "inIdx");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");

    const uint16_t scI = b.addSpecScalar(TYPE_INT, 30u, 3u);
    const uint16_t scU = b.addSpecOp(TYPE_UINT, spv::Op::OpUConvert, { scI });
    const uint16_t scDiv = b.addSpecOp(TYPE_UINT, spv::Op::OpUDiv, { scI, CONST_I2 });
    const uint16_t scSmod = b.addSpecOp(TYPE_INT, spv::Op::OpSMod, { scU, CONST_U2 });
    const uint16_t scShr = b.addSpecOp(TYPE_INT, spv::Op::OpShiftRightLogical, { scSmod, CONST_I1 });

    const uint16_t lvCnt = b.addLocal(TYPE_INT);
    const uint16_t lvAcc = b.addLocal(TYPE_VEC4);

    // Loop with pureStores=0, bodyHasCont=1, StmtBreak, StmtContinue, and inner StmtSwitch break
    const uint32_t swCase0 = b.beginBlock();
    b.op(IrOp::StmtStoreLocal); b.uleb(lvAcc);
    b.op(IrOp::ExprVecDynInsert); b.uleb(0u);
    b.op(IrOp::ExprLoadLocal); b.uleb(lvAcc << 2u);
    b.op(IrOp::ExprVecDynExtract); b.uleb(0u);
    b.op(IrOp::ExprLoadLocal); b.uleb(lvAcc << 2u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(inIdx << 2u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(inIdx << 2u);
    b.op(IrOp::StmtBreak);
    b.endBlock();

    const uint32_t swDef = b.beginBlock();
    b.op(IrOp::StmtStoreLocal); b.uleb(lvAcc);
    b.op(IrOp::ExprConst); b.uleb(CONST_VEC4_1 << 1u);
    b.endBlock();

    const uint32_t brkB = b.beginBlock(); b.op(IrOp::StmtBreak); b.endBlock();
    const uint32_t contB = b.beginBlock(); b.op(IrOp::StmtContinue); b.endBlock();
    const uint32_t discB = b.beginBlock(); b.op(IrOp::StmtDiscard); b.endBlock();

    const uint32_t stepB = b.beginBlock();
    b.op(IrOp::StmtLet);
    b.op(IrOp::ExprSpvBinary); b.tag(TYPE_INT); b.uleb(uint32_t(BOP_IADD) << 2u);
    b.op(IrOp::ExprLoadLocal); b.uleb(lvCnt << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I1 << 1u);
    b.op(IrOp::StmtStoreLocal); b.uleb(lvCnt);
    b.op(IrOp::ExprLocalLet); b.uleb(0u);
    b.endBlock();

    const uint32_t loopBodyB = b.beginBlock();
    b.op(IrOp::StmtIfElse); b.uleb(brkB + 1u); b.uleb(0u);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_SGE) << 2u);
    b.op(IrOp::ExprLoadLocal); b.uleb(lvCnt << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I2 << 1u);
    b.op(IrOp::StmtIfElse); b.uleb(contB + 1u); b.uleb(0u);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_IEQ) << 2u);
    b.op(IrOp::ExprLoadLocal); b.uleb(lvCnt << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I1 << 1u);
    b.op(IrOp::StmtSwitch); b.uleb(swDef + 1u); b.uleb(1u);
    b.sleb(0); b.uleb(swCase0 + 1u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(inIdx << 2u);
    b.endBlock();

    const uint32_t rootB = b.beginBlock();
    b.op(IrOp::StmtIfElse); b.uleb(discB + 1u); b.uleb(0u);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_SLT) << 2u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(inIdx << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);

    // 2-vec cross-shuffle (maskLen=4: v1.x, v2.x, v1.y, v2.y)
    b.op(IrOp::StmtStoreLocal); b.uleb(lvAcc);
    b.op(IrOp::ExprSwizzle); b.uleb(4u);
    b.uleb(0u); b.uleb(2u); b.uleb(1u); b.uleb(3u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(inV1 << 2u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(inV2 << 2u);

    // 2-vec 1-lane extract from v2 (maskLen=1, lane=3 -> v2.y) + ImageQuerySizeLod + SpecOps
    b.op(IrOp::StmtLet);
    b.op(IrOp::ExprSwizzle); b.uleb(1u); b.uleb(3u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(inV1 << 2u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(inV2 << 2u);

    b.op(IrOp::StmtLet);
    b.op(IrOp::ExprImageQuery); b.tag(TYPE_IVEC2);
    b.uleb(uint32_t(spv::Op::OpImageQuerySizeLod)); b.uleb(texG); b.uleb(TYPE_IMG_2D); b.uleb(1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);

    b.op(IrOp::StmtStoreLocal); b.uleb(lvCnt);
    b.op(IrOp::ExprSpvBinary); b.tag(TYPE_INT); b.uleb(uint32_t(BOP_IADD) << 2u);
    b.op(IrOp::ExprConst); b.uleb(scShr << 1u);
    b.op(IrOp::ExprSpvBinary); b.tag(TYPE_INT); b.uleb(uint32_t(BOP_IADD) << 2u);
    b.op(IrOp::ExprConst); b.uleb(scDiv << 1u);
    b.op(IrOp::ExprExtract); b.uleb(1u << 2u); b.uleb(0u);
    b.op(IrOp::ExprLocalLet); b.uleb(0u);

    b.op(IrOp::StmtLoop); b.uleb(loopBodyB); b.uleb(stepB + 1u); b.uleb(0x02u);

    b.op(IrOp::StmtStoreGlobal); b.uleb(outC);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_FADD) << 2u);
    b.op(IrOp::ExprLoadLocal); b.uleb(lvAcc << 2u);
    b.op(IrOp::ExprConstruct); b.tag(TYPE_VEC4); b.uleb(4u);
    b.op(IrOp::ExprLocalLet); b.uleb(1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_F0 << 1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_F0 << 1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_F1 << 1u);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB, 0u, 2u);
    const uint8_t prof = b.addMslProfile({
        { 2u, 0u, 0x03u, 2u, texNm, 0u },
    });
    b.addEntry(2u, 1u, 0u, fn, b.addIface({ texG, inV1, inV2, inIdx, outC }), 5u,
            FEAT_USES_IMAGE_QUERY, 0xFFFFu, prof);
    return b.finalize();
}

// Seed 6: Mobile FS multi-function (HDR_HAS_FUNC_EXT) with LVF_PARAM_UC & LVF_PARAM_UC_EXT,
// transitive UC forwarding, ExprTexOp & ExprImageQuery with kSamplerParamFlag, VAL/IN/INOUT
// params, FUNC_NOINLINE, RelaxedKeep32OnMsl return, early StmtReturnVal, Private/Input/Output
// globals, FuncExtMeta slices, and MAT_UIRS profile.
FuzzSeed makeSeed6() {
    FuzzSeedBuilder b;
    const uint16_t inUv = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u, GF_NONE, "uv");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "o");
    const uint16_t tRegNm = b.addString("tReg");
    const uint16_t tExtNm = b.addString("tExt");
    const uint16_t gReg = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
            2u, 0u, "tReg");
    const uint16_t gExt = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
            2u, 1u, "tExt", GF_EXTERNAL_2D);
    GlobalRecord privRec{};
    privRec.storageClass = uint8_t(spv::StorageClass::Private);
    privRec.valueTypeId = TYPE_FLOAT;
    privRec.ptrTypeId = b.addPtr(spv::StorageClass::Private, TYPE_FLOAT);
    const uint16_t gPriv = b.addGlobal(privRec);

    // fLeaf (fn0, FUNC_NOINLINE): (UC sampler2D, IN float, INOUT float, VAL vec2) -> vec4 (rel)
    const uint16_t lv0 = b.addParamOrLocal(TYPE_SIMG_2D, LVF_PARAM_UC,
            PrecisionClass::RelaxedKeep32OnMsl);
    b.addParamOrLocal(TYPE_FLOAT, LVF_PARAM_IN);
    b.addParamOrLocal(TYPE_FLOAT, LVF_PARAM_INOUT);
    b.addParamOrLocal(TYPE_VEC2, LVF_PARAM_VAL);
    const uint32_t bEarly = b.beginBlock();
    b.op(IrOp::StmtReturnVal);
    b.op(IrOp::ExprConst); b.uleb(CONST_VEC4_1 << 1u);
    b.endBlock();
    const uint32_t bLeaf = b.beginBlock();
    b.op(IrOp::StmtStoreLocal); b.uleb(2u);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_FADD) << 2u);
    b.op(IrOp::ExprLoadLocal); b.uleb(1u << 2u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(gPriv << 2u);
    b.op(IrOp::StmtLet);
    b.op(IrOp::ExprImageQuery); b.tag(TYPE_IVEC2);
    b.uleb(uint32_t(spv::Op::OpImageQuerySizeLod));
    b.uleb(kSamplerParamFlag | 0u); b.uleb(TYPE_IMG_2D); b.uleb(1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);
    b.op(IrOp::StmtIfElse); b.uleb(bEarly + 1u); b.uleb(0u);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_SLT) << 2u);
    b.op(IrOp::ExprExtract); b.uleb(1u << 2u); b.uleb(0u);
    b.op(IrOp::ExprLocalLet); b.uleb(0u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);
    b.op(IrOp::StmtReturnVal);
    b.op(IrOp::ExprTexOp); b.tag(TYPE_VEC4, PrecisionClass::RelaxedKeep32OnMsl);
    b.uleb(uint32_t(spv::Op::OpImageSampleImplicitLod)); b.uleb(0u);
    b.uleb(kSamplerParamFlag | 0u); b.uleb(TYPE_IMG_2D); b.uleb(0u);
    b.op(IrOp::ExprLoadLocal); b.uleb(3u << 2u);
    b.endBlock();
    const uint32_t privSlice = b.addIface({ gPriv });
    const uint16_t fLeaf = b.addHelperFunc(bLeaf, TYPE_VEC4, 4u, lv0, 4u, FUNC_NOINLINE,
            PrecisionClass::RelaxedKeep32OnMsl, privSlice, 1u);

    // fFwd (fn1): forwards UC sampler2D + IN/INOUT + VAL to fLeaf
    const uint16_t lv1 = b.addParamOrLocal(TYPE_SIMG_2D, LVF_PARAM_UC);
    b.addParamOrLocal(TYPE_FLOAT, LVF_PARAM_IN);
    b.addParamOrLocal(TYPE_FLOAT, LVF_PARAM_INOUT);
    b.addParamOrLocal(TYPE_VEC2, LVF_PARAM_VAL);
    const uint32_t bFwd = b.beginBlock();
    b.op(IrOp::StmtReturnVal);
    b.exprCall(fLeaf, { (0u << 1u) | 1u, 1u, 2u }, 1u);
    b.op(IrOp::ExprLoadLocal); b.uleb(3u << 2u);
    b.endBlock();
    const uint16_t fFwd = b.addHelperFunc(bFwd, TYPE_VEC4, 4u, lv1, 4u, FUNC_NONE,
            PrecisionClass::RelaxedKeep32OnMsl, privSlice, 1u);

    // fExt (fn2): LVF_PARAM_UC_EXT external 2D sampler
    const uint16_t lv2 = b.addParamOrLocal(TYPE_SIMG_2D, LVF_PARAM_UC_EXT,
            PrecisionClass::RelaxedKeep32OnMsl);
    b.addParamOrLocal(TYPE_VEC2, LVF_PARAM_VAL);
    const uint32_t bExt = b.beginBlock();
    b.op(IrOp::StmtReturnVal);
    b.op(IrOp::ExprTexOp); b.tag(TYPE_VEC4);
    b.uleb(uint32_t(spv::Op::OpImageSampleImplicitLod)); b.uleb(0u);
    b.uleb(kSamplerParamFlag | 0u); b.uleb(TYPE_IMG_2D); b.uleb(0u);
    b.op(IrOp::ExprLoadLocal); b.uleb(1u << 2u);
    b.endBlock();
    const uint16_t fExt = b.addHelperFunc(bExt, TYPE_VEC4, 2u, lv2, 2u);

    const uint16_t eLv = b.addParamOrLocal(TYPE_FLOAT, LVF_LOCAL);
    b.addParamOrLocal(TYPE_FLOAT, LVF_LOCAL);
    const uint32_t bRoot = b.beginBlock();
    b.op(IrOp::StmtStoreGlobal); b.uleb(gPriv);
    b.op(IrOp::ExprConst); b.uleb(CONST_F0P5 << 1u);
    b.op(IrOp::StmtStoreLocal); b.uleb(0u);
    b.op(IrOp::ExprConst); b.uleb(CONST_F1 << 1u);
    b.op(IrOp::StmtStoreLocal); b.uleb(1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_F2 << 1u);
    b.op(IrOp::StmtStoreGlobal); b.uleb(outC);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_FADD) << 2u);
    b.exprCall(fFwd, { uint32_t(gReg) << 1u, 0u, 1u }, 1u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(inUv << 2u);
    b.exprCall(fExt, { uint32_t(gExt) << 1u }, 1u);
    b.op(IrOp::ExprLoadGlobal); b.uleb(inUv << 2u);
    b.endBlock();
    const uint16_t fEntry = b.addFunc(bRoot, eLv, 2u);
    const uint8_t prof = b.addMslProfile({
        { 2u, 0u, 0x03u, 2u, tRegNm, 0u },
        { 2u, 1u, 0x03u, 6u, tExtNm, 0u },
    });
    b.addEntry(1u, 1u, 0u, fEntry, b.addIface({ inUv, outC, gReg, gExt, gPriv }), 5u,
            FEAT_USES_IMAGE_QUERY, 0xFFFFu, prof);
    return b.finalize();
}

// Seed 7: Desktop FS multi-function (HDR_HAS_FUNC_EXT) with diamond DAG, out-of-order funcId
// (callee > caller), non-void struct return, OpUnreachable-tail helper, StmtCall discarding a
// non-void return, SPEC_ID_EMULATE_TEXTURE_GATHER branch pruning, UBO + Private + MAT_UIRS
// profile, and an unreachable FUNC_EXTERNAL_IMPORT record.
FuzzSeed makeSeed7() {
    FuzzSeedBuilder b;
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "o");
    const uint16_t uboTyNm = b.addString("ParamsUbo");
    const uint16_t uboNm = b.addString("paramsUbo");
    const uint16_t uF0 = b.addField(TYPE_VEC4, 0u);
    const uint16_t uboTy = b.addStruct(TF_IS_BLOCK, uF0, 1u, uboTyNm);
    const uint16_t gUbo = b.addSetBndGlobal(spv::StorageClass::Uniform, uboTy, 0u, 0u,
            "paramsUbo");
    const uint16_t texNm = b.addString("tex0");
    const uint16_t gTex = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
            2u, 0u, "tex0");
    GlobalRecord privRec{};
    privRec.storageClass = uint8_t(spv::StorageClass::Private);
    privRec.valueTypeId = TYPE_FLOAT;
    privRec.ptrTypeId = b.addPtr(spv::StorageClass::Private, TYPE_FLOAT);
    const uint16_t gPriv = b.addGlobal(privRec);

    const uint16_t stF0 = b.addField(TYPE_VEC4, 0u);
    const uint16_t stTy = b.addStruct(TF_NONE, stF0, 1u);
    const uint16_t cEmul = b.addSpecBool(SPEC_ID_EMULATE_TEXTURE_GATHER, false);

    // Func IDs (out-of-order DAG: 0=entry, 1=midA->3, 2=midB->3, 3=leafStruct,
    // 4=emul, 5=gather, 6=unreachable FUNC_EXTERNAL_IMPORT)
    const uint32_t bEntry = b.beginBlock();
    b.stmtCall(1u, {}, 0u); // discard non-void struct return
    b.op(IrOp::StmtLet);
    b.exprCall(1u, {}, 0u);
    b.op(IrOp::StmtLet);
    b.exprCall(2u, {}, 0u);
    b.op(IrOp::StmtStoreGlobal); b.uleb(outC);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_FADD) << 2u);
    b.op(IrOp::ExprExtract); b.uleb(1u << 2u); b.uleb(0u);
    b.op(IrOp::ExprLocalLet); b.uleb(1u);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_FADD) << 2u);
    b.op(IrOp::ExprExtract); b.uleb(1u << 2u); b.uleb(0u);
    b.op(IrOp::ExprLocalLet); b.uleb(0u);
    b.op(IrOp::ExprSelect); b.tag(TYPE_VEC4);
    b.op(IrOp::ExprConst); b.uleb(cEmul << 1u);
    b.exprCall(4u, { uint32_t(gTex) << 1u }, 0u);
    b.exprCall(5u, { uint32_t(gTex) << 1u }, 0u);
    b.endBlock();

    const uint32_t bMidA = b.beginBlock();
    b.op(IrOp::StmtReturnVal);
    b.exprCall(3u, {}, 1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_TRUE << 1u);
    b.endBlock();

    const uint32_t bMidB = b.beginBlock();
    b.op(IrOp::StmtReturnVal);
    b.exprCall(3u, {}, 1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_FALSE << 1u);
    b.endBlock();

    // OpUnreachable-tail struct-returning helper (if/else both return)
    const uint16_t lvLeaf = b.addParamOrLocal(TYPE_BOOL, LVF_PARAM_VAL);
    const uint32_t bT = b.beginBlock();
    b.op(IrOp::StmtReturnVal);
    b.op(IrOp::ExprConstruct); b.tag(stTy); b.uleb(1u);
    b.op(IrOp::ExprLoadChainGlobal); b.uleb(gUbo); b.uleb(1u << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);
    b.endBlock();
    const uint32_t bF = b.beginBlock();
    b.op(IrOp::StmtStoreGlobal); b.uleb(gPriv);
    b.op(IrOp::ExprConst); b.uleb(CONST_F1 << 1u);
    b.op(IrOp::StmtReturnVal);
    b.op(IrOp::ExprConstruct); b.tag(stTy); b.uleb(1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_VEC4_0001 << 1u);
    b.endBlock();
    const uint32_t bLeaf = b.beginBlock();
    b.op(IrOp::StmtIfElse); b.uleb(bT + 1u); b.uleb(bF + 1u);
    b.op(IrOp::ExprLoadLocal); b.uleb(0u << 2u);
    b.endBlock();

    const uint16_t lvEmul = b.addParamOrLocal(TYPE_SIMG_2D, LVF_PARAM_UC);
    const uint32_t bEmul = b.beginBlock();
    b.op(IrOp::StmtReturnVal);
    b.op(IrOp::ExprTexOp); b.tag(TYPE_VEC4);
    b.uleb(uint32_t(spv::Op::OpImageSampleImplicitLod)); b.uleb(0u);
    b.uleb(kSamplerParamFlag | 0u); b.uleb(TYPE_IMG_2D); b.uleb(0u);
    b.op(IrOp::ExprConst); b.uleb(CONST_VEC2_0 << 1u);
    b.endBlock();

    const uint16_t lvGath = b.addParamOrLocal(TYPE_SIMG_2D, LVF_PARAM_UC);
    const uint32_t bGath = b.beginBlock();
    b.op(IrOp::StmtReturnVal);
    b.op(IrOp::ExprTexOp); b.tag(TYPE_VEC4);
    b.uleb(uint32_t(spv::Op::OpImageGather)); b.uleb(0u);
    b.uleb(kSamplerParamFlag | 0u); b.uleb(TYPE_IMG_2D); b.uleb(0u);
    b.op(IrOp::ExprConst); b.uleb(CONST_VEC2_0 << 1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_I0 << 1u);
    b.endBlock();

    const uint32_t upSlice = b.addIface({ gUbo, gPriv });
    const uint16_t f0 = b.addFunc(bEntry);
    b.addHelperFunc(bMidA, stTy, 0u, 0u, 0u, FUNC_NONE, PrecisionClass::High32, upSlice, 2u);
    b.addHelperFunc(bMidB, stTy, 0u, 0u, 0u, FUNC_NONE, PrecisionClass::High32, upSlice, 2u);
    b.addHelperFunc(bLeaf, stTy, 1u, lvLeaf, 1u, FUNC_NONE, PrecisionClass::High32, upSlice, 2u);
    b.addHelperFunc(bEmul, TYPE_VEC4, 1u, lvEmul, 1u);
    b.addHelperFunc(bGath, TYPE_VEC4, 1u, lvGath, 1u);
    // Unreachable FUNC_EXTERNAL_IMPORT with opaque rootBlockId so fuzz mutations exercise imports.
    b.addHelperFunc(0x12345678u, TYPE_VOID, 0u, 0u, 0u, FUNC_EXTERNAL_IMPORT);

    const uint8_t prof = b.addMslProfile({
        { 0u, 0u, 0x03u, 0u, uboNm, uboTyNm },
        { 2u, 0u, 0x03u, 2u, texNm, 0u },
    });
    b.addEntry(2u, 1u, 0u, f0, b.addIface({ outC, gUbo, gTex, gPriv }), 4u,
            FEAT_NONE, 0xFFFFu, prof);
    return b.finalize();
}

// Seed 8: Mobile FS with paired TF_IMAGE_SUBPASS (OpImageRead) + all 6 packing ops +
// UOP_QUANTIZE_F16, exercising both FBF remapping and desktop/ESSL packing polyfills.
FuzzSeed makeSeed8() {
    FuzzSeedBuilder b;
    GlobalRecord subRec{};
    subRec.storageClass = uint8_t(spv::StorageClass::UniformConstant);
    subRec.setOrBuiltIn = 2u; // set=2, inputAttachmentIndex=0
    subRec.bindingOrLoc = 0u;
    subRec.precClass = uint8_t(PrecisionClass::RelaxedHalf16);
    subRec.valueTypeId = TYPE_IMG_SUBPASS;
    subRec.ptrTypeId = b.addPtr(spv::StorageClass::UniformConstant, TYPE_IMG_SUBPASS);
    subRec.abiNameStrId = b.addString("materialParams_colorBuffer");
    subRec.flags = GF_HAS_SET_BND | GF_HAS_INPUT_ATT;
    const uint16_t gSub = b.addGlobal(subRec);
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");
    const uint16_t lvU = b.addLocal(TYPE_UINT);

    const uint32_t blk = b.beginBlock();
    // lvU = packHalf2x16(subpass.xy) ^ packUnorm4x8(subpass) ^ packSnorm4x8(subpass)
    b.op(IrOp::StmtStoreLocal); b.uleb(lvU);
    b.op(IrOp::ExprSpvBinary); b.tag(TYPE_UINT); b.uleb(uint32_t(BOP_BIT_XOR) << 2u);
    b.op(IrOp::ExprSpvBinary); b.tag(TYPE_UINT); b.uleb(uint32_t(BOP_BIT_XOR) << 2u);
    b.op(IrOp::ExprExtInst); b.uleb(uint32_t(EOP_PACK_HALF2X16) << 2u);
    b.op(IrOp::ExprSwizzle); b.uleb(2u | 0x20u); b.uleb(0u | (1u << 2u));
    b.op(IrOp::ExprTexOp); b.tag(TYPE_VEC4);
    b.uleb(uint32_t(spv::Op::OpImageRead)); b.uleb(0u);
    b.uleb(gSub); b.uleb(TYPE_IMG_SUBPASS); b.uleb(0u);
    b.op(IrOp::ExprConst); b.uleb(CONST_IVEC2_0 << 1u);
    b.op(IrOp::ExprExtInst); b.uleb(uint32_t(EOP_PACK_UNORM4X8) << 2u);
    b.op(IrOp::ExprTexOp); b.tag(TYPE_VEC4);
    b.uleb(uint32_t(spv::Op::OpImageRead)); b.uleb(0u);
    b.uleb(gSub); b.uleb(TYPE_IMG_SUBPASS); b.uleb(0u);
    b.op(IrOp::ExprConst); b.uleb(CONST_IVEC2_0 << 1u);
    b.op(IrOp::ExprExtInst); b.uleb(uint32_t(EOP_PACK_SNORM4X8) << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_VEC4_1 << 1u);

    // outC = quantizeF16(unpackUnorm4x8(lvU) + unpackSnorm4x8(lvU)
    //                    + vec4(unpackHalf2x16(lvU), 0.0, 1.0))
    b.op(IrOp::StmtStoreGlobal); b.uleb(outC);
    b.op(IrOp::ExprSpvUnary); b.uleb(uint32_t(UOP_QUANTIZE_F16) << 2u);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_FADD) << 2u);
    b.op(IrOp::ExprSpvBinary); b.uleb(uint32_t(BOP_FADD) << 2u);
    b.op(IrOp::ExprExtInst); b.uleb(uint32_t(EOP_UNPACK_U4X8) << 2u);
    b.op(IrOp::ExprLoadLocal); b.uleb(uint32_t(lvU) << 2u);
    b.op(IrOp::ExprExtInst); b.uleb(uint32_t(EOP_UNPACK_S4X8) << 2u);
    b.op(IrOp::ExprLoadLocal); b.uleb(uint32_t(lvU) << 2u);
    b.op(IrOp::ExprConstruct); b.tag(TYPE_VEC4); b.uleb(3u);
    b.op(IrOp::ExprExtInst); b.uleb(uint32_t(EOP_UNPACK_H2X16) << 2u);
    b.op(IrOp::ExprLoadLocal); b.uleb(uint32_t(lvU) << 2u);
    b.op(IrOp::ExprConst); b.uleb(CONST_F0 << 1u);
    b.op(IrOp::ExprConst); b.uleb(CONST_F1 << 1u);
    b.endBlock();

    const uint16_t f0 = b.addFunc(blk, 0u, 1u);
    b.addEntry(1u, 1u, 0u, f0, b.addIface({ gSub, outC }), 2u, FEAT_USES_SUBPASS);
    return b.finalize();
}

std::vector<FuzzSeed> buildAllSeeds() {
    return {
        makeSeed0(), makeSeed1(), makeSeed2(), makeSeed3(),
        makeSeed4(), makeSeed5(), makeSeed6(), makeSeed7(),
        makeSeed8(),
    };
}

TEST(FilairFuzzTest, ValidSeedsAllModesAndBackends) {
    const std::vector<FuzzSeed> seeds = buildAllSeeds();

    RehydrateOptions modes[7] = {};
    modes[0].specMode = SpecConstMode::FOLD_AND_PRUNE;
    modes[1].specMode = SpecConstMode::NATIVE;
    modes[2].es310 = true;
    modes[3].workaroundPowerVr = true;
    modes[4].stripTextureBiasOffset = true;
    modes[4].scalarizeHighpStructs = true;
    modes[5].forceDesktopGlsl = true;
    modes[5].emulateDesktopPacking = true;
    modes[6].useFramebufferFetch = true;

    AlignedSlice mainSlice, sbSlice;
    for (size_t s = 0u; s < seeds.size(); ++s) {
        buildAlignedSlice(seeds[s].mainBytes, 8u, seeds[s].mainPadZeros, 0x00u, mainSlice);
        const bool hasSb = !seeds[s].sidebandBytes.empty();
        if (hasSb) {
            buildAlignedSlice(seeds[s].sidebandBytes, 4u, seeds[s].sidebandPadZeros, 0x00u, sbSlice);
        }
        UirPackageView pkg;
        ASSERT_TRUE(pkg.parse(mainSlice.data(), mainSlice.size(),
                hasSb ? sbSlice.data() : nullptr, hasSb ? sbSlice.size() : 0u))
                << "Seed " << s << " failed parse()";

        for (uint32_t e = 0u; e < pkg.entryCount(); ++e) {
            const bool isCompute = (pkg.entry(e).stage == 2u);
            for (const RehydrateOptions& opts : modes) {
                if (isCompute) {
                    uint32_t gs[3] = {};
                    EXPECT_TRUE(pkg.getComputeGroupSize(e, opts, gs));
                    EXPECT_EQ(gs[0], 16u);
                    EXPECT_EQ(gs[1], 4u);
                    EXPECT_EQ(gs[2], 1u);
                }
#if defined(FILAIR_ENABLE_GLSL)
                if (!isCompute) {
                    TextBuffer outGlsl;
                    EXPECT_TRUE(rehydrateGlsl(pkg, e, opts, outGlsl))
                            << "GLSL failed seed=" << s << " entry=" << e;
                    EXPECT_FALSE(outGlsl.empty());
                }
#endif
#if defined(FILAIR_ENABLE_MSL)
                if (!isCompute) {
                    TextBuffer outMsl;
                    EXPECT_TRUE(rehydrateMsl(pkg, e, opts, outMsl))
                            << "MSL failed seed=" << s << " entry=" << e;
                    EXPECT_FALSE(outMsl.empty());
                }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
                {
                    std::vector<uint32_t> outSpv;
                    EXPECT_TRUE(rehydrateSpirv(pkg, e, opts, outSpv))
                            << "SPIRV failed seed=" << s << " entry=" << e;
                    EXPECT_GT(outSpv.size(), 5u);
                }
#endif
            }
        }
    }
}

TEST(FilairFuzzTest, MalformedWire20kIterations) {
    const std::vector<FuzzSeed> seeds = buildAllSeeds();

    // Capture pre-fuzz golden outputs for Seeds 0..3, 6, 7 for post-fuzz recovery check.
    constexpr size_t kGoldenSeeds[] = { 0u, 1u, 2u, 3u, 6u, 7u };
    constexpr size_t kNumGoldens = sizeof(kGoldenSeeds) / sizeof(kGoldenSeeds[0]);
#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_MSL) || defined(FILAIR_ENABLE_SPIRV)
    struct GoldenEntry {
#if defined(FILAIR_ENABLE_GLSL)
        TextBuffer glsl;
#endif
#if defined(FILAIR_ENABLE_MSL)
        TextBuffer msl;
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        std::vector<uint32_t> spv;
#endif
    };
    GoldenEntry goldens[kNumGoldens];
#endif
    AlignedSlice mainSlice, sbSlice;
    for (size_t g = 0u; g < kNumGoldens; ++g) {
        const size_t s = kGoldenSeeds[g];
        buildAlignedSlice(seeds[s].mainBytes, 8u, 0u, 0x00u, mainSlice);
        const bool hasSb = !seeds[s].sidebandBytes.empty();
        if (hasSb) {
            buildAlignedSlice(seeds[s].sidebandBytes, 4u, 0u, 0x00u, sbSlice);
        }
        UirPackageView pkg;
        ASSERT_TRUE(pkg.parse(mainSlice.data(), mainSlice.size(),
                hasSb ? sbSlice.data() : nullptr, hasSb ? sbSlice.size() : 0u));
#if defined(FILAIR_ENABLE_GLSL)
        if (!seeds[s].hasComputeOnly) {
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, goldens[g].glsl));
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        if (!seeds[s].hasComputeOnly) {
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, goldens[g].msl));
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, goldens[g].spv));
#endif
    }

    uint64_t rng = 0xCAFEBABE12345678ull;
    auto nextRng = [&]() noexcept -> uint64_t {
        rng ^= rng << 13u;
        rng ^= rng >> 7u;
        rng ^= rng << 17u;
        return rng;
    };

    constexpr size_t kFuzzIterations = 24000u;
    std::vector<uint8_t> mutBuf, mutSb;
    std::vector<uint32_t> evalWords, outSpv;
    std::vector<uint8_t> isSpec;
    TextBuffer outTxt;
    outTxt.reserve(65536u);
    outSpv.reserve(16384u);

    size_t fuzzRejected = 0u;
    size_t fuzzAccepted = 0u;

    for (size_t it = 0u; it < kFuzzIterations; ++it) {
        const FuzzSeed& seed = seeds[nextRng() % seeds.size()];
        const uint64_t kind = nextRng() % 7u;

        mutBuf = seed.mainBytes;
        mutSb = seed.sidebandBytes;
        size_t mainPrefix = 0u;
        uint8_t mainPadByte = 0x00u;
        size_t sbPrefix = 0u;
        uint8_t sbPadByte = 0x00u;

        if (kind == 0u) {
            // Random truncation of main buffer
            mutBuf.resize(size_t(nextRng() % (mutBuf.size() + 1u)));
        } else if (kind == 1u) {
            // Unaligned non-zero prefix (1..7 B of 0x5A) or random 0..7 B of 0x00
            if ((nextRng() & 1u) != 0u) {
                mainPrefix = 1u + size_t(nextRng() % 7u);
                mainPadByte = 0x5Au;
            } else {
                mainPrefix = size_t(nextRng() % 8u);
                mainPadByte = 0x00u;
            }
        } else if (kind == 2u) {
            // Header bit-flips (1..4 flips in bytes 0..111)
            const size_t nFlips = 1u + size_t(nextRng() % 4u);
            for (size_t k = 0u; k < nFlips; ++k) {
                mutBuf[size_t(nextRng() % sizeof(UirHeader))] ^= uint8_t(1u << (nextRng() & 7u));
            }
        } else if (kind == 3u) {
            // Metadata byte overwrites (SEC_STRINGS..SEC_BLOCKS)
            UirHeader hdr{};
            std::memcpy(&hdr, mutBuf.data(), sizeof(hdr));
            const size_t metaStart = sizeof(UirHeader);
            const size_t metaEnd = hdr.sections[SEC_OPCODES].byteOffset;
            if (metaEnd > metaStart && metaEnd <= mutBuf.size()) {
                const size_t nMut = 1u + size_t(nextRng() % 6u);
                for (size_t k = 0u; k < nMut; ++k) {
                    const size_t pos = metaStart + size_t(nextRng() % (metaEnd - metaStart));
                    mutBuf[pos] = uint8_t(nextRng() & 0xFFu);
                }
            }
        } else if (kind == 4u) {
            // Targeted bytecode-only mutations (SEC_OPCODES, SEC_TYPETAGS, SEC_OPERANDS)
            // so parse() succeeds and all enabled emitters are hammered with malformed IR!
            UirHeader hdr{};
            std::memcpy(&hdr, mutBuf.data(), sizeof(hdr));
            const size_t bcStart = hdr.sections[SEC_OPCODES].byteOffset;
            if (bcStart < mutBuf.size()) {
                const size_t nMut = 1u + size_t(nextRng() % 8u);
                for (size_t k = 0u; k < nMut; ++k) {
                    const size_t pos = bcStart + size_t(nextRng() % (mutBuf.size() - bcStart));
                    mutBuf[pos] = uint8_t(nextRng() & 0xFFu);
                }
            }
        } else if (kind == 5u) {
            // MAT_UIRS sideband mutations paired with valid main MAT_UIR
            if (!mutSb.empty()) {
                const uint64_t sbMode = nextRng() % 3u;
                if (sbMode == 0u) {
                    mutSb.resize(size_t(nextRng() % (mutSb.size() + 1u)));
                } else if (sbMode == 1u) {
                    sbPrefix = 1u + size_t(nextRng() % 3u);
                    sbPadByte = 0x5Au;
                } else {
                    const size_t nMut = 1u + size_t(nextRng() % 4u);
                    for (size_t k = 0u; k < nMut; ++k) {
                        mutSb[size_t(nextRng() % mutSb.size())] = uint8_t(nextRng() & 0xFFu);
                    }
                }
            } else {
                mutSb.resize(1u + size_t(nextRng() % 16u), uint8_t(nextRng() & 0xFFu));
            }
        } else {
            // Completely random garbage (0..512 B)
            const size_t sz = size_t(nextRng() % 513u);
            mutBuf.resize(sz);
            for (size_t k = 0u; k < sz; ++k) {
                mutBuf[k] = uint8_t(nextRng() & 0xFFu);
            }
        }

        buildAlignedSlice(mutBuf, 8u, mainPrefix, mainPadByte, mainSlice);
        const bool hasSb = (!mutSb.empty() || sbPrefix > 0u);
        if (hasSb) {
            buildAlignedSlice(mutSb, 4u, sbPrefix, sbPadByte, sbSlice);
        }

        UirPackageView v;
        if (!v.parse(mainSlice.data(), mainSlice.size(),
                hasSb ? sbSlice.data() : nullptr, hasSb ? sbSlice.size() : 0u)) {
            ASSERT_FALSE(v.valid());
            ++fuzzRejected;
            continue;
        }
        ++fuzzAccepted;

        RehydrateOptions opts{};
        opts.specMode = ((it & 1u) != 0u) ? SpecConstMode::NATIVE : SpecConstMode::FOLD_AND_PRUNE;
        opts.es310 = ((it & 2u) != 0u);
        opts.stripTextureBiasOffset = ((it & 4u) != 0u);
        opts.workaroundPowerVr = ((it & 8u) != 0u);
        opts.scalarizeHighpStructs = ((it & 16u) != 0u);
        opts.forceDesktopGlsl = ((it & 32u) != 0u);
        opts.emulateDesktopPacking = ((it & 64u) != 0u);
        opts.useFramebufferFetch = ((it & 128u) != 0u);

        evalWords.assign(v.constCount(), 0u);
        isSpec.assign(v.constCount(), 0u);
        v.evaluateConstants(opts, (it & 1u) != 0u, evalWords.data(), isSpec.data(),
                (it & 2u) != 0u);

        for (uint32_t t = 0u; t < v.typeCount(); ++t) {
            if (v.isTypePresent(uint16_t(t))) {
                (void)v.arrayStride(v.type(uint16_t(t)));
            }
        }

        const uint32_t maxE = std::min(v.entryCount(), 2u);
        for (uint32_t e = 0u; e < maxE; ++e) {
            const EntryRecord& er = v.entry(e);
            (void)v.findEntry(er.shaderModel, er.variant, er.stage);
            uint32_t gs[3] = {};
            (void)v.getComputeGroupSize(e, opts, gs);

#if defined(FILAIR_ENABLE_GLSL)
            outTxt.assign("X");
            if (!rehydrateGlsl(v, e, opts, outTxt)) {
                EXPECT_TRUE(outTxt.empty());
            }
#endif
#if defined(FILAIR_ENABLE_MSL)
            outTxt.assign("X");
            if (!rehydrateMsl(v, e, opts, outTxt)) {
                EXPECT_TRUE(outTxt.empty());
            }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
            outSpv.assign(1u, 1u);
            if (!rehydrateSpirv(v, e, opts, outSpv)) {
                EXPECT_TRUE(outSpv.empty());
            }
#endif
        }
    }

    EXPECT_GT(fuzzRejected, 5000u);
    EXPECT_GT(fuzzAccepted, 2000u);

    // Post-fuzz golden recovery across all enabled backends (proves zero scratch corruption!)
    for (size_t g = 0u; g < kNumGoldens; ++g) {
        const size_t s = kGoldenSeeds[g];
        buildAlignedSlice(seeds[s].mainBytes, 8u, 0u, 0x00u, mainSlice);
        const bool hasSb = !seeds[s].sidebandBytes.empty();
        if (hasSb) {
            buildAlignedSlice(seeds[s].sidebandBytes, 4u, 0u, 0x00u, sbSlice);
        }
        UirPackageView pkg;
        ASSERT_TRUE(pkg.parse(mainSlice.data(), mainSlice.size(),
                hasSb ? sbSlice.data() : nullptr, hasSb ? sbSlice.size() : 0u));
#if defined(FILAIR_ENABLE_GLSL)
        if (!seeds[s].hasComputeOnly) {
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, outTxt));
            ASSERT_EQ(outTxt.size(), goldens[g].glsl.size());
            EXPECT_EQ(std::memcmp(outTxt.data(), goldens[g].glsl.data(), outTxt.size()), 0);
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        if (!seeds[s].hasComputeOnly) {
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, outTxt));
            ASSERT_EQ(outTxt.size(), goldens[g].msl.size());
            EXPECT_EQ(std::memcmp(outTxt.data(), goldens[g].msl.data(), outTxt.size()), 0);
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, outSpv));
        EXPECT_EQ(outSpv, goldens[g].spv);
#endif
    }
}

} // namespace

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    const int rv = RUN_ALL_TESTS();
    if (::testing::UnitTest::GetInstance()->test_to_run_count() == 0) {
        return 1;
    }
    return rv;
}
