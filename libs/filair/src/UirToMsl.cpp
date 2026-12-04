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

#include <filair/Format.h>
#include <filair/Reader.h>
#include <filair/Rehydrate.h>

#include <spirv/unified1/spirv.hpp11>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace filair {

namespace {

constexpr char     kSwz[4] = { 'x', 'y', 'z', 'w' };
constexpr uint32_t kMaxTypeRecursionDepth = 32u;
constexpr uint32_t kMaxBlockDepth = 64u;
constexpr uint32_t kMaxExprDepth = 256u;
constexpr uint32_t kMaxTmpDepth = 256u;
constexpr uint32_t kMaxSwitchCases = 65536u;
constexpr uint32_t kMaxWorkOps = 8u * 1024u * 1024u;
constexpr uint32_t kMaxLayoutBytes = 0x7FFFFFFFu;
constexpr uint32_t kVisitingAlign = 0xFFFFFFFFu;
constexpr size_t   kMaxLiveTmpBytes = size_t(MAX_REHYDRATED_SHADER_SIZE) * 2u;
// Descriptor sets are argument buffers at [[buffer(21 + set)]]; push constants use buffer(20) and
// dynamic offsets buffer(25). These must match filament/backend/src/metal/MetalState.h and
// libs/filamat/src/shaders/CodeGenerator.h.
constexpr uint8_t  kMslMaxDescriptorSets = 4u;
constexpr size_t   kMaxTotalTmpBytes = size_t(MAX_REHYDRATED_SHADER_SIZE) * 8u;
constexpr size_t   kMaxRetainedScratchCap = 256u * 1024u;
constexpr size_t   kMaxRetainedInlineTmpCap = 16u * 1024u + 256u;
constexpr size_t   kMaxRetainedExtraTmpCap = 8u * 1024u + 128u;

struct MslCursor {
    const uint8_t* opP;
    const uint8_t* opEnd;
    const uint8_t* tagP;
    const uint8_t* tagEnd;
    const uint8_t* opndP;
    const uint8_t* opndEnd;
};

struct MslScratch {
    std::vector<uint32_t>       evalWords;
    std::vector<uint8_t>        isSpecConst;
    std::vector<uint8_t>        usedConsts;
    std::vector<uint8_t>        arraySizeConsts;
    std::vector<uint8_t>        bodyUsedGlobals;
    std::vector<uint8_t>        entryIfaceMask;
    std::vector<uint8_t>        calleeAllowedGlobals;
    std::vector<uint8_t>        usedStructTypes;
    std::vector<uint8_t>        emittedStructTypes;
    std::vector<uint8_t>        structInUbo; // bit0: UBO, bit1: expanded, bit2: visiting
    std::vector<uint32_t>       cachedTypeSize;
    std::vector<uint32_t>       cachedTypeAlign;
    std::vector<uint32_t>       letIds;
    std::vector<uint32_t>       letTypePrecs; // packed (typeId << 2) | precClass
    std::vector<uint32_t>       inGlobals;
    std::vector<uint32_t>       outGlobals;
    std::vector<uint32_t>       blockTypeMap;     // open-addressed TF_IS_BLOCK name -> TypeId
    std::vector<uint32_t>       emittedNameSpans; // pairs: [sbufOff, len]
    std::vector<uint32_t>       nameTable;        // pairs: [off, len] (len==0 empty)
    std::vector<uint32_t>       nameTableTmp;     // rehash backing buffer (0 warm allocs)
    std::vector<uint32_t>       dynBufParams;     // (descIdx << 2) | dynSlot
    std::vector<uint32_t>       setDescs;         // descIdx into profDescs
    std::vector<uint32_t>       switchCases;      // pairs: [uint32_t(val), blockIdPlus1]
    std::vector<uint32_t>       threadedGlobals;  // dyn UBO/SSBO: gId; Private: gId | 0x80000000u
    uint64_t                    dynDescBits[64] = {}; // 4096 bits: (set < 16, binding < 256)
    // 2 bits per (set < kMslMaxDescriptorSets, binding < 256): 1=UBO, 2=SSBO, 3=other/conflict.
    uint64_t                    dynDescKinds[kMslMaxDescriptorSets * 8u] = {};
    TextBuffer                 bodyBuf;
    TextBuffer                 structBuf;
    TextBuffer                 helpersBuf;
    CallGraphScratch           callGraph;
    TextBuffer                 tmp[64];
    TextBuffer                 overflowTmp;
    TextBuffer*                extraTmp[kMaxTmpDepth - 64u] = {};
    const TextBuffer*          lastOutPtr = nullptr;
    size_t                      liveTmpTotal = 0;
    size_t                      totalTmpWritten = 0;
    uint64_t                    trimmedTmpMask[4] = {}; // 256 bits: trimmed tmp slots
    uint32_t                    lastOutSlotPlus1 = 0;
    uint32_t                    tmpDepth = 0;
    uint32_t                    hashSeq = 0;
    uint32_t                    slotTrackedSz[kMaxTmpDepth] = {};

    MslScratch() = default;
    MslScratch(const MslScratch&) = delete;
    MslScratch& operator=(const MslScratch&) = delete;
    MslScratch(MslScratch&&) = delete;
    MslScratch& operator=(MslScratch&&) = delete;

    ~MslScratch() {
        for (TextBuffer* p : extraTmp) {
            delete p;
        }
    }

    void reset(const UirPackageView& pkg) {
        evalWords.assign(pkg.constCount(), 0u);
        isSpecConst.assign(pkg.constCount(), 0u);
        usedConsts.assign(pkg.constCount(), 0u);
        arraySizeConsts.assign(pkg.constCount(), 0u);
        bodyUsedGlobals.assign(pkg.globalCount(), 0u);
        entryIfaceMask.clear();
        calleeAllowedGlobals.clear();
        usedStructTypes.assign(pkg.typeCount(), 0u);
        emittedStructTypes.assign(pkg.typeCount(), 0u);
        structInUbo.assign(pkg.typeCount(), 0u);
        cachedTypeSize.assign(pkg.typeCount(), 0u);
        cachedTypeAlign.assign(pkg.typeCount(), 0u);
        letIds.clear();
        letTypePrecs.clear();
        ensureLetCap(256u);
        inGlobals.clear();
        outGlobals.clear();
        blockTypeMap.clear();
        emittedNameSpans.clear();
        nameTable.clear();
        nameTableTmp.clear();
        dynBufParams.clear();
        setDescs.clear();
        switchCases.clear();
        threadedGlobals.clear();
        std::memset(dynDescBits, 0, sizeof(dynDescBits));
        if (pkg.hasFuncExt()) {
            std::memset(dynDescKinds, 0, sizeof(dynDescKinds));
        }
        bodyBuf.clear();
        if (bodyBuf.capacity() < 16384u) {
            bodyBuf.reserve(16384u);
        }
        structBuf.clear();
        if (structBuf.capacity() < 8192u) {
            structBuf.reserve(8192u);
        }
        helpersBuf.clear();
        callGraph.topoOrder.clear();
        callGraph.callPtrArgs.clear();
        overflowTmp.clear();
        tmpDepth = 0u;
        lastOutPtr = nullptr;
        lastOutSlotPlus1 = 0u;
        liveTmpTotal = 0u;
        totalTmpWritten = 0u;
    }

    static void trimStr(TextBuffer& s, size_t keepCap) {
        if (s.capacity() > kMaxRetainedScratchCap) {
            s.reset();
            if (keepCap > 0u) {
                s.reserve(keepCap);
            }
        }
    }

    TextBuffer* tmpSlot(uint32_t d) noexcept {
        if (d < 64u) {
            return &tmp[d];
        }
        return (d < kMaxTmpDepth) ? extraTmp[d - 64u] : nullptr;
    }

    bool addTmpGrowth(size_t grown) noexcept {
        if (FILAIR_UNLIKELY(totalTmpWritten > kMaxTotalTmpBytes ||
                grown > kMaxTotalTmpBytes - totalTmpWritten)) {
            totalTmpWritten = kMaxTotalTmpBytes + 1u;
            return false;
        }
        totalTmpWritten += grown;
        return true;
    }

    bool syncSlot(uint32_t d, size_t sz) noexcept {
        const size_t prev = slotTrackedSz[d];
        if (sz == prev) {
            return true;
        }
        const size_t others = liveTmpTotal - prev;
        if (FILAIR_UNLIKELY(sz > kMaxLiveTmpBytes - others)) {
            return false;
        }
        if (sz > prev && FILAIR_UNLIKELY(!addTmpGrowth(sz - prev))) {
            return false;
        }
        liveTmpTotal = others + sz;
        slotTrackedSz[d] = uint32_t(sz);
        return true;
    }

    void reReserveTrimmedTmps() {
        for (uint32_t w = 0u; w < 4u; ++w) {
            const uint64_t m = trimmedTmpMask[w];
            if (FILAIR_LIKELY(m == 0u)) {
                continue;
            }
            trimmedTmpMask[w] = 0u;
            for (uint32_t b = 0u; b < 64u; ++b) {
                if ((m & (uint64_t(1u) << b)) != 0u) {
                    TextBuffer* p = tmpSlot(w * 64u + b);
                    if (p && p->capacity() < 2048u) {
                        p->reserve(2048u);
                    }
                }
            }
        }
    }

    void ensureLetCap(size_t cap) {
        if (letIds.capacity() < cap) {
            letIds.assign(cap, 0u);
            letIds.clear();
        }
        if (letTypePrecs.capacity() < cap) {
            letTypePrecs.assign(cap, 0u);
            letTypePrecs.clear();
        }
    }

    static void trimU32Vec(std::vector<uint32_t>& v, size_t maxCap, size_t keepCap = 0u) {
        if (FILAIR_UNLIKELY(v.capacity() > maxCap)) {
            std::vector<uint32_t>().swap(v);
            if (keepCap > 0u) {
                v.assign(keepCap, 0u);
                v.clear();
            }
        }
    }

    void releaseOversized() {
        tmpDepth = 0u;
        lastOutPtr = nullptr;
        lastOutSlotPlus1 = 0u;
        liveTmpTotal = 0u;
        totalTmpWritten = 0u;
        trimStr(bodyBuf, 32768u);
        trimStr(structBuf, 16384u);
        helpersBuf.clear();
        trimStr(helpersBuf, 0u); // keepCap=0u so bail path never allocates
        callGraph.trim();
        entryIfaceMask.clear();       // capacity bounded <= 65535 (globalCount cap)
        calleeAllowedGlobals.clear(); // capacity bounded <= 65535 (globalCount cap)
        overflowTmp.reset();
        trimU32Vec(switchCases, 4096u, 64u);
        trimU32Vec(threadedGlobals, 4096u);
        trimU32Vec(nameTable, 65536u, 512u);
        trimU32Vec(nameTableTmp, 65536u, 512u);
        trimU32Vec(blockTypeMap, 65536u, 512u);
        trimU32Vec(emittedNameSpans, 65536u, 512u);
        if (FILAIR_UNLIKELY(letIds.capacity() > 16384u)) {
            std::vector<uint32_t>().swap(letIds);
            std::vector<uint32_t>().swap(letTypePrecs);
            ensureLetCap(1024u);
        }
        reReserveTrimmedTmps();
    }

    TextBuffer& pushTmp(bool& failed) {
        lastOutPtr = nullptr;
        const uint32_t d = tmpDepth;
        if (FILAIR_LIKELY(d < 64u)) {
            ++tmpDepth;
            slotTrackedSz[d] = 0u;
            tmp[d].clear();
            return tmp[d];
        }
        if (FILAIR_UNLIKELY(d >= kMaxTmpDepth)) {
            ++tmpDepth;
            failed = true;
            overflowTmp.clear();
            return overflowTmp;
        }
        TextBuffer*& slot = extraTmp[d - 64u];
        if (!slot) {
            slot = new TextBuffer();
        }
        ++tmpDepth;
        slotTrackedSz[d] = 0u;
        slot->clear();
        return *slot;
    }

    void popTmp() noexcept {
        const uint32_t d = --tmpDepth;
        lastOutPtr = nullptr;
        TextBuffer* p = tmpSlot(d);
        if (!p) {
            return;
        }
        const size_t prev = slotTrackedSz[d];
        const size_t sz = p->size();
        liveTmpTotal -= prev;
        slotTrackedSz[d] = 0u;
        if (sz > prev) {
            (void)addTmpGrowth(sz - prev);
        }
        const size_t maxCap = (d < 64u) ? kMaxRetainedInlineTmpCap : kMaxRetainedExtraTmpCap;
        if (FILAIR_UNLIKELY(p->capacity() > maxCap)) {
            p->reset();
            trimmedTmpMask[d >> 6u] |= (uint64_t(1u) << (d & 63u));
        }
    }
};

enum MslHelperBit : uint32_t {
    MH_UNSAFE_ARRAY    = 1u << 0u,
    MH_PADDED_STD140   = 1u << 1u,
    MH_PADDED_ARR_ELEM = 1u << 2u,
    MH_MAT_CAST        = 1u << 3u,
    MH_UNPACK_ARR      = 1u << 4u,
    MH_UNPACK_MAT      = 1u << 5u,
    MH_UNPACK_MAT_ARR  = 1u << 6u,
    MH_DEPTH_CAST      = 1u << 7u,
    MH_MAT_INVERSE     = 1u << 8u,
    MH_SSIGN           = 1u << 9u,
    MH_FIND_SHIFT      = 10u,
};

struct MslEmitCtx {
    const UirPackageView&   pkg;
    const EntryRecord&      entry;
    const FuncRecord*       fn;
    const RehydrateOptions& opts;
    MslScratch&             scratch;
    uint32_t                fnLvStart = 0u;
    uint16_t                fnId = 0u;
    bool                    isEntry = true;
    uint8_t                 stageSetMask = 0u;
    uint32_t                mainParamMask = 0u;
    bool                    needglSampleMaskOut = false;
    const MslSidebandDesc*  profDescs = nullptr;
    uint32_t                profDescCount = 0;
    uint32_t                blockCount = 0;
    uint32_t                exprDepth = 0;
    uint32_t                blockDepth = 0;
    uint32_t                workOps = 0;
    uint32_t                nextLetId = 0;
    uint32_t                nextLpId = 0;
    uint32_t                breakDepth = 0;
    uint32_t                breakLpIds[kMaxBlockDepth] = {};
    uint32_t                hashSeed = 2166136261u;
    uint32_t                pushConstGlobalIdx = 0xFFFFFFFFu;
    uint16_t                pushConstTypeId = 0xFFFFu;
    uint32_t                helperMask = 0u;
    bool                    hasMainIn = false;
    bool                    hasMainOut = false;
    bool                    hasFragDepthOut = false;
    bool                    emittedPointSize = false;
    bool                    emittedClipDistance = false;
    uint16_t                subpassGlobals[16] = {};
    uint16_t                subpassAttachMask = 0u;
    uint8_t                 lastExprHalf = 2u; // 0=32-bit, 1=16-bit half, 2=unknown/mismatch
    bool                    failed = false;
};

struct ScopedHalfOut {
    uint8_t& dst;
    uint8_t  val = 2u;

    ~ScopedHalfOut() noexcept {
        dst = val;
    }
};

struct ScopedDepth {
    uint32_t& depth;

    explicit ScopedDepth(uint32_t& d) noexcept : depth(d) {
        ++depth;
    }
    ~ScopedDepth() {
        --depth;
    }

    ScopedDepth(const ScopedDepth&) = delete;
    ScopedDepth& operator=(const ScopedDepth&) = delete;
};

#if defined(__clang__) || defined(__GNUC__)
#define FILAIR_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define FILAIR_NOINLINE __declspec(noinline)
#else
#define FILAIR_NOINLINE
#endif

struct ScopedTmp {
    MslScratch&  scratch;
    TextBuffer& buf;

    explicit ScopedTmp(MslEmitCtx& ctx)
            : scratch(ctx.scratch), buf(ctx.scratch.pushTmp(ctx.failed)) {}
    ~ScopedTmp() {
        scratch.popTmp();
    }

    ScopedTmp(const ScopedTmp&) = delete;
    ScopedTmp& operator=(const ScopedTmp&) = delete;
};

struct ScopedTmpGroup {
    MslEmitCtx& ctx;
    uint32_t    count = 0;

    explicit ScopedTmpGroup(MslEmitCtx& c) noexcept : ctx(c) {}
    ~ScopedTmpGroup() {
        while (count-- > 0u) {
            ctx.scratch.popTmp();
        }
    }

    TextBuffer& push() {
        TextBuffer& ref = ctx.scratch.pushTmp(ctx.failed);
        ++count;
        return ref;
    }

    ScopedTmpGroup(const ScopedTmpGroup&) = delete;
    ScopedTmpGroup& operator=(const ScopedTmpGroup&) = delete;
};

bool combinedExceedsCap(size_t a, size_t b, size_t c = 0u, size_t d = 0u) noexcept {
    if (FILAIR_UNLIKELY(a > MAX_REHYDRATED_SHADER_SIZE)) {
        return true;
    }
    size_t rem = MAX_REHYDRATED_SHADER_SIZE - a;
    if (FILAIR_UNLIKELY(b > rem)) {
        return true;
    }
    rem -= b;
    if (FILAIR_UNLIKELY(c > rem)) {
        return true;
    }
    return d > (rem - c);
}

bool addFitsBudget(size_t& total, size_t add) noexcept {
    if (FILAIR_UNLIKELY(add > MAX_REHYDRATED_SHADER_SIZE ||
            total > MAX_REHYDRATED_SHADER_SIZE - add)) {
        return false;
    }
    total += add;
    return true;
}

bool mulFitsBudget(size_t len, uint32_t mult, size_t base) noexcept {
    if (FILAIR_UNLIKELY(base > MAX_REHYDRATED_SHADER_SIZE)) {
        return false;
    }
    if (mult == 0u) {
        return true;
    }
    if (FILAIR_UNLIKELY(len > MAX_REHYDRATED_SHADER_SIZE)) {
        return false;
    }
    return uint64_t(len) * uint64_t(mult) <= uint64_t(MAX_REHYDRATED_SHADER_SIZE - base);
}

bool consumeWork(MslEmitCtx& ctx, uint32_t cost) noexcept {
    if (FILAIR_UNLIKELY(ctx.failed || ctx.workOps > kMaxWorkOps ||
            cost > kMaxWorkOps - ctx.workOps)) {
        ctx.failed = true;
        return false;
    }
    ctx.workOps += cost;
    return true;
}

bool consumeBytes(MslEmitCtx& ctx, size_t n) noexcept {
    if (FILAIR_UNLIKELY(n > size_t(kMaxWorkOps))) {
        ctx.failed = true;
        return false;
    }
    return consumeWork(ctx, (n != 0u) ? uint32_t(n) : 1u);
}

bool skipExprChecked(MslEmitCtx& ctx, MslCursor& cur) noexcept {
    if (FILAIR_UNLIKELY(ctx.failed || cur.opP >= cur.opEnd)) {
        ctx.failed = true;
        return false;
    }
    const uint8_t* const beforeOp = cur.opP;
    const uint8_t* const beforeTag = cur.tagP;
    const uint8_t* const beforeOpnd = cur.opndP;
    skipExprSubtree(cur.opP, cur.opEnd, cur.tagP, cur.tagEnd, cur.opndP, cur.opndEnd);
    const size_t opDelta = size_t(cur.opP - beforeOp);
    const size_t tagDelta = (cur.tagP >= beforeTag) ? size_t(cur.tagP - beforeTag) : 0u;
    const size_t opndDelta = (cur.opndP >= beforeOpnd) ? size_t(cur.opndP - beforeOpnd) : 0u;
    const size_t maxA = (opDelta > opndDelta) ? opDelta : opndDelta;
    const size_t raw = (maxA > tagDelta) ? maxA : tagDelta;
    return consumeBytes(ctx, raw);
}

bool checkSize(MslEmitCtx& ctx, const TextBuffer& curOut) noexcept {
    MslScratch& sc = ctx.scratch;
    if (FILAIR_UNLIKELY(ctx.failed || sc.totalTmpWritten > kMaxTotalTmpBytes ||
            curOut.size() > MAX_REHYDRATED_SHADER_SIZE ||
            combinedExceedsCap(sc.bodyBuf.size(), sc.structBuf.size(), sc.helpersBuf.size()))) {
        ctx.failed = true;
        return false;
    }
    if (sc.tmpDepth > 0u) {
        if (sc.lastOutPtr != &curOut) {
            const uint32_t n = (sc.tmpDepth < kMaxTmpDepth) ? sc.tmpDepth : kMaxTmpDepth;
            const uint32_t wStart = (n > 4u) ? (n - 4u) : 0u;
            const bool maybeTmp = (&curOut != &sc.bodyBuf && &curOut != &sc.structBuf &&
                    &curOut != &sc.helpersBuf);
            uint32_t hitPlus1 = 0u;
            for (uint32_t i = n; i-- > 0u; ) {
                const TextBuffer* p = sc.tmpSlot(i);
                if (p && i >= wStart && FILAIR_UNLIKELY(!sc.syncSlot(i, p->size()))) {
                    ctx.failed = true;
                    return false;
                }
                if (maybeTmp && p == &curOut) {
                    hitPlus1 = i + 1u;
                    if (i < wStart && FILAIR_UNLIKELY(!sc.syncSlot(i, curOut.size()))) {
                        ctx.failed = true;
                        return false;
                    }
                }
                if (i <= wStart && (!maybeTmp || hitPlus1 != 0u)) {
                    break;
                }
            }
            sc.lastOutPtr = &curOut;
            sc.lastOutSlotPlus1 = hitPlus1;
        } else if (sc.lastOutSlotPlus1 != 0u &&
                FILAIR_UNLIKELY(!sc.syncSlot(sc.lastOutSlotPlus1 - 1u, curOut.size()))) {
            ctx.failed = true;
            return false;
        }
    }
    return true;
}

inline bool isScalarElemKind(TypeKind k) noexcept {
    return k == TypeKind::Bool || k == TypeKind::Int ||
            k == TypeKind::UInt || k == TypeKind::Float;
}

inline bool isSubpassImageType(const TypeRecord& tr) noexcept {
    return TypeKind(tr.kind) == TypeKind::Image &&
            ((tr.flags & TF_IMAGE_SUBPASS) != 0u ||
             spv::Dim(tr.widthOrDim) == spv::Dim::SubpassData);
}

inline bool isSubpassGlobal(const UirPackageView& pkg, const GlobalRecord& gr) noexcept {
    return spv::StorageClass(gr.storageClass) == spv::StorageClass::UniformConstant &&
            pkg.isTypePresent(gr.valueTypeId) &&
            isSubpassImageType(pkg.type(gr.valueTypeId));
}

bool getValidMatrixElem16(const UirPackageView& pkg, const TypeRecord& tr,
        bool& outIs16) noexcept {
    if (FILAIR_UNLIKELY(tr.widthOrDim < 2u || tr.widthOrDim > 4u ||
            tr.rowsOrFmt < 2u || tr.rowsOrFmt > 4u || !pkg.isTypePresent(tr.subTypeId))) {
        return false;
    }
    const TypeRecord& col = pkg.type(tr.subTypeId);
    if (FILAIR_UNLIKELY(TypeKind(col.kind) != TypeKind::Vector ||
            col.widthOrDim != tr.rowsOrFmt || !pkg.isTypePresent(col.subTypeId))) {
        return false;
    }
    const TypeRecord& elem = pkg.type(col.subTypeId);
    if (FILAIR_UNLIKELY(TypeKind(elem.kind) != TypeKind::Float)) {
        return false;
    }
    outIs16 = (elem.widthOrDim == 16u);
    return true;
}

void emitMslVecTypeName(MslEmitCtx& ctx, const TypeRecord& elem, uint32_t dim,
        PrecisionClass pc, TextBuffer& out) {
    if (FILAIR_UNLIKELY(dim < 2u || dim > 4u)) {
        ctx.failed = true;
        return;
    }
    const bool is16 = isHalfPrec(pc) || (elem.widthOrDim == 16u);
    const char* pfx = nullptr;
    switch (TypeKind(elem.kind)) {
        case TypeKind::Bool:  pfx = "bool"; break;
        case TypeKind::Int:   pfx = is16 ? "short" : "int"; break;
        case TypeKind::UInt:  pfx = is16 ? "ushort" : "uint"; break;
        case TypeKind::Float: pfx = is16 ? "half" : "float"; break;
        default:
            ctx.failed = true;
            return;
    }
    appendPrefixedU32(out, pfx, dim);
}

FILAIR_NOINLINE uint32_t readOpnd(MslEmitCtx& ctx, MslCursor& cur) noexcept {
    return readUlebChecked(cur.opndP, cur.opndEnd, ctx.failed);
}

FILAIR_NOINLINE int32_t readSlebOpnd(MslEmitCtx& ctx, MslCursor& cur) noexcept {
    return int32_t(readLebChecked(cur.opndP, cur.opndEnd, ctx.failed, true));
}

FILAIR_NOINLINE uint32_t readTag(MslEmitCtx& ctx, MslCursor& cur) noexcept {
    return readUlebChecked(cur.tagP, cur.tagEnd, ctx.failed);
}

bool readTypeTag(MslEmitCtx& ctx, MslCursor& cur, uint16_t& outTy,
        PrecisionClass& outPc) noexcept {
    const uint32_t rawTag = readTag(ctx, cur);
    const uint32_t ty = rawTag >> 2u;
    if (FILAIR_UNLIKELY(ctx.failed || ty >= ctx.pkg.typeCount() ||
            !ctx.pkg.isTypePresent(uint16_t(ty)))) {
        ctx.failed = true;
        return false;
    }
    outTy = uint16_t(ty);
    outPc = PrecisionClass(rawTag & 3u);
    return true;
}

uint32_t fnv1a32(const char* s, size_t len, uint32_t seed) noexcept {
    uint32_t h = seed;
    for (size_t i = 0u; i < len; ++i) {
        h ^= uint8_t(s[i]);
        h *= 16777619u;
    }
    h ^= h >> 16u;
    h *= 0x85ebca6bu;
    h ^= h >> 13u;
    return h;
}

uint32_t nextPow2U32(uint32_t v) noexcept {
    uint32_t p = 16u;
    while (p < v && p < 0x80000000u) {
        p <<= 1u;
    }
    return p;
}

bool findBlockTypeSlot(MslEmitCtx& ctx, const char* wantName, size_t& outSlot) noexcept {
    const auto& bm = ctx.scratch.blockTypeMap;
    if (bm.empty()) {
        return false;
    }
    const size_t len = std::strlen(wantName);
    if (FILAIR_UNLIKELY(!consumeBytes(ctx, len))) {
        return false;
    }
    const size_t mask = bm.size() - 1u;
    size_t slot = size_t(fnv1a32(wantName, len, ctx.hashSeed)) & mask;
    while (bm[slot] != 0xFFFFFFFFu) {
        if (FILAIR_UNLIKELY(!consumeBytes(ctx, len))) {
            return false;
        }
        const uint32_t tid = bm[slot];
        if (std::strcmp(ctx.pkg.getString(
                ctx.pkg.type(uint16_t(tid)).countOrNameId), wantName) == 0) {
            outSlot = slot;
            return true;
        }
        slot = (slot + 1u) & mask;
    }
    outSlot = slot;
    return false;
}

bool findSbufNameSlot(MslEmitCtx& ctx, const TextBuffer& sbuf,
        const char* name, uint32_t len, size_t& outIdx, bool charge = true) noexcept {
    const auto& tbl = ctx.scratch.nameTable;
    if (FILAIR_UNLIKELY(tbl.size() < 2u || (charge && !consumeBytes(ctx, len)))) {
        outIdx = 0u;
        return false;
    }
    const size_t mask = (tbl.size() >> 1u) - 1u;
    size_t idx = size_t(fnv1a32(name, len, ctx.hashSeed)) & mask;
    while (tbl[idx * 2u + 1u] != 0u) {
        const bool eqLen = (tbl[idx * 2u + 1u] == len);
        if (charge && FILAIR_UNLIKELY(!consumeBytes(ctx, eqLen ? size_t(len) : 1u))) {
            outIdx = idx;
            return false;
        }
        if (eqLen && std::memcmp(sbuf.data() + tbl[idx * 2u], name, len) == 0) {
            outIdx = idx;
            return true;
        }
        idx = (idx + 1u) & mask;
    }
    outIdx = idx;
    return false;
}

void insertSbufName(MslEmitCtx& ctx, const TextBuffer& sbuf,
        uint32_t off, uint32_t len, size_t& used, bool charge = true) {
    MslScratch& sc = ctx.scratch;
    const size_t cap = sc.nameTable.size() >> 1u;
    if ((used + 1u) * 2u > cap) {
        const size_t newCap = cap == 0u ? 16u : (cap * 2u);
        if (cap > 0u) {
            sc.nameTableTmp.assign(cap * 2u, 0u);
            std::memcpy(sc.nameTableTmp.data(), sc.nameTable.data(),
                    cap * 2u * sizeof(uint32_t));
        }
        sc.nameTable.assign(newCap * 2u, 0u);
        for (size_t i = 0u; i < cap; ++i) {
            const uint32_t olen = sc.nameTableTmp[i * 2u + 1u];
            if (olen != 0u) {
                const uint32_t ooff = sc.nameTableTmp[i * 2u];
                size_t dst = 0u;
                (void)findSbufNameSlot(ctx, sbuf, sbuf.data() + ooff, olen, dst, false);
                sc.nameTable[dst * 2u] = ooff;
                sc.nameTable[dst * 2u + 1u] = olen;
            }
        }
    }
    size_t idx = 0u;
    if (!findSbufNameSlot(ctx, sbuf, sbuf.data() + off, len, idx, charge) && !ctx.failed) {
        sc.nameTable[idx * 2u] = off;
        sc.nameTable[idx * 2u + 1u] = len;
        ++used;
    }
}

void emitSpecDefaultLit(const TypeRecord& tr, uint32_t defVal, bool wrap16, TextBuffer& out) {
    if (TypeKind(tr.kind) == TypeKind::Bool) {
        out += (defVal != 0u) ? "true" : "false";
    } else if (TypeKind(tr.kind) == TypeKind::Int) {
        const bool h16 = wrap16 && (tr.widthOrDim == 16u);
        if (h16) {
            out += "short(";
        }
        appendI32(out, int32_t(defVal), !h16);
        if (h16) {
            out.push_back(')');
        }
    } else if (TypeKind(tr.kind) == TypeKind::UInt) {
        const bool h16 = wrap16 && (tr.widthOrDim == 16u);
        if (h16) {
            out += "ushort(";
        }
        appendU32(out, defVal);
        out += h16 ? "u)" : "u";
    } else {
        const bool isF16 = (tr.widthOrDim == 16u);
        const uint32_t f32Bits = isF16 ? fp16ToFp32Bits(uint16_t(defVal)) : defVal;
        appendFloatLit(out, f32Bits, true, isF16);
    }
}

uint32_t safeMulU32(MslEmitCtx& ctx, uint32_t a, uint32_t b) noexcept {
    const uint64_t prod = uint64_t(a) * uint64_t(b);
    if (FILAIR_UNLIKELY(prod > kMaxLayoutBytes)) {
        ctx.failed = true;
        return 4u;
    }
    return uint32_t(prod);
}

uint32_t safeAddU32(MslEmitCtx& ctx, uint32_t a, uint32_t b) noexcept {
    const uint64_t sum = uint64_t(a) + uint64_t(b);
    if (FILAIR_UNLIKELY(sum > kMaxLayoutBytes)) {
        ctx.failed = true;
        return 4u;
    }
    return uint32_t(sum);
}

uint32_t safeAlignUpU32(MslEmitCtx& ctx, uint32_t val, uint32_t align) noexcept {
    if (FILAIR_UNLIKELY(align == 0u)) {
        ctx.failed = true;
        return val;
    }
    const uint64_t rem = val % align;
    if (rem == 0u) {
        return val;
    }
    const uint64_t aligned = uint64_t(val) + (uint64_t(align) - rem);
    if (FILAIR_UNLIKELY(aligned > kMaxLayoutBytes)) {
        ctx.failed = true;
        return 4u;
    }
    return uint32_t(aligned);
}

void sortGlobalsByLoc(const UirPackageView& pkg, std::vector<uint32_t>& globals,
        std::vector<uint32_t>& scratch) {
    const size_t n = globals.size();
    if (n <= 1u) {
        return;
    }
    uint32_t counts[256] = {};
    for (size_t i = 0u; i < n; ++i) {
        ++counts[pkg.global(uint16_t(globals[i])).bindingOrLoc];
    }
    uint32_t sum = 0u;
    for (uint32_t b = 0u; b < 256u; ++b) {
        const uint32_t c = counts[b];
        counts[b] = sum;
        sum += c;
    }
    scratch.assign(n, 0u);
    for (size_t i = 0u; i < n; ++i) {
        const uint32_t g = globals[i];
        scratch[counts[pkg.global(uint16_t(g)).bindingOrLoc]++] = g;
    }
    for (size_t i = 0u; i < n; ++i) {
        globals[i] = scratch[i];
    }
    scratch.clear();
}

void sortU32Asc(std::vector<uint32_t>& v) noexcept {
    const size_t n = v.size();
    if (n <= 1u) {
        return;
    }
    auto siftDown = [&](size_t start, size_t end) noexcept {
        size_t root = start;
        while (root * 2u + 1u < end) {
            size_t child = root * 2u + 1u;
            if (child + 1u < end && v[child] < v[child + 1u]) {
                ++child;
            }
            if (!(v[root] < v[child])) {
                return;
            }
            const uint32_t tmp = v[root];
            v[root] = v[child];
            v[child] = tmp;
            root = child;
        }
    };
    for (size_t i = n / 2u; i-- > 0u;) {
        siftDown(i, n);
    }
    for (size_t end = n; --end > 0u;) {
        const uint32_t tmp = v[0];
        v[0] = v[end];
        v[end] = tmp;
        siftDown(0u, end);
    }
}

void appendStructField(const MslEmitCtx& ctx, char prefixChar, uint16_t structTyId,
        uint32_t fieldIdx, uint16_t pushNameStrId, TextBuffer& out) {
    out.push_back(prefixChar);
    if (FILAIR_UNLIKELY(structTyId == ctx.pushConstTypeId)) {
        const char* fnm = ctx.pkg.getString(pushNameStrId);
        if (fnm && fnm[0]) {
            out += fnm;
        } else {
            appendPrefixedU32(out, "_pc", fieldIdx);
        }
        return;
    }
    appendStructFieldName(ctx.opts, structTyId, fieldIdx, out);
}

bool isExplicitLayoutStruct(const UirPackageView& pkg, uint16_t tyId) noexcept {
    if (!pkg.isTypePresent(tyId)) {
        return false;
    }
    const TypeRecord& tr = pkg.type(tyId);
    if (TypeKind(tr.kind) != TypeKind::Struct) {
        return false;
    }
    if (tr.flags & TF_IS_BLOCK) {
        return true;
    }
    return tr.rowsOrFmt > 0u && pkg.field(tr.subTypeId).byteOffset != 0xFFFFu;
}

bool isFieldPackedVec3(const MslEmitCtx& ctx, uint16_t structTyId, uint32_t fIdx) noexcept {
    if (!isExplicitLayoutStruct(ctx.pkg, structTyId)) {
        return false;
    }
    const TypeRecord& st = ctx.pkg.type(structTyId);
    if (FILAIR_UNLIKELY(fIdx >= st.rowsOrFmt)) {
        return false;
    }
    const StructFieldRecord& fr = ctx.pkg.field(st.subTypeId + fIdx);
    if (!ctx.pkg.isTypePresent(fr.fieldTypeId)) {
        return false;
    }
    const TypeRecord& ft = ctx.pkg.type(fr.fieldTypeId);
    if (TypeKind(ft.kind) != TypeKind::Vector || ft.widthOrDim != 3u ||
            !ctx.pkg.isTypePresent(ft.subTypeId)) {
        return false;
    }
    const TypeRecord& elem = ctx.pkg.type(ft.subTypeId);
    const TypeKind ek = TypeKind(elem.kind);
    if (ek != TypeKind::Int && ek != TypeKind::UInt && ek != TypeKind::Float) {
        return false;
    }
    const uint32_t unpackedSize = (elem.widthOrDim == 16u) ? 8u : 16u;
    if ((uint32_t(fr.byteOffset) & (unpackedSize - 1u)) != 0u) {
        return true;
    }
    if (structTyId == ctx.pushConstTypeId) {
        return true;
    }
    if (fIdx + 1u < st.rowsOrFmt) {
        const StructFieldRecord& nextFr = ctx.pkg.field(st.subTypeId + fIdx + 1u);
        if (uint32_t(nextFr.byteOffset) < uint32_t(fr.byteOffset) + unpackedSize) {
            return true;
        }
    }
    return false;
}

bool isFieldStd140MatCx2(MslEmitCtx& ctx, uint16_t structTyId, uint32_t fIdx,
        uint32_t* outCols = nullptr, uint32_t* outArrLen = nullptr) noexcept {
    if (structTyId == ctx.pushConstTypeId || !isExplicitLayoutStruct(ctx.pkg, structTyId)) {
        return false;
    }
    const TypeRecord& st = ctx.pkg.type(structTyId);
    if (FILAIR_UNLIKELY(fIdx >= st.rowsOrFmt)) {
        return false;
    }
    const StructFieldRecord& fr = ctx.pkg.field(st.subTypeId + fIdx);
    if (fr.stride != 16u || !ctx.pkg.isTypePresent(fr.fieldTypeId)) {
        return false;
    }
    const TypeRecord& ft = ctx.pkg.type(fr.fieldTypeId);
    bool is16 = false;
    if (TypeKind(ft.kind) == TypeKind::Matrix && ft.rowsOrFmt == 2u &&
            getValidMatrixElem16(ctx.pkg, ft, is16) && !is16) {
        if (outCols) {
            *outCols = ft.widthOrDim;
        }
        if (outArrLen) {
            *outArrLen = 0u;
        }
        return true;
    }
    if (TypeKind(ft.kind) == TypeKind::Array && ctx.pkg.isTypePresent(ft.subTypeId)) {
        const TypeRecord& et = ctx.pkg.type(ft.subTypeId);
        if (TypeKind(et.kind) == TypeKind::Matrix && et.rowsOrFmt == 2u &&
                getValidMatrixElem16(ctx.pkg, et, is16) && !is16 &&
                ft.countOrNameId < ctx.scratch.evalWords.size()) {
            const uint32_t matArrStride = ctx.pkg.arrayStride(ft);
            if (FILAIR_UNLIKELY(matArrStride != 0u &&
                    matArrStride != uint32_t(et.widthOrDim) * 16u)) {
                ctx.failed = true;
                return false;
            }
            uint32_t len = ctx.scratch.evalWords[ft.countOrNameId];
            if (len == 0u) {
                len = 1u;
            }
            if (outCols) {
                *outCols = et.widthOrDim;
            }
            if (outArrLen) {
                *outArrLen = len;
            }
            return true;
        }
    }
    return false;
}

void computeMslSizeAndAlign(MslEmitCtx& ctx, uint16_t tyId,
        uint32_t& outSize, uint32_t& outAlign, uint32_t depth = 0u) noexcept;

bool isFieldPaddedStd140Array(MslEmitCtx& ctx, uint16_t structTyId, uint32_t fIdx,
        uint32_t* outStrideBytes = nullptr, uint32_t* outElemAlign = nullptr,
        uint32_t depth = 0u) noexcept {
    if (FILAIR_UNLIKELY(ctx.failed || depth > kMaxTypeRecursionDepth)) {
        ctx.failed = true;
        return false;
    }
    if (!isExplicitLayoutStruct(ctx.pkg, structTyId)) {
        return false;
    }
    if (isFieldStd140MatCx2(ctx, structTyId, fIdx) || FILAIR_UNLIKELY(ctx.failed)) {
        return false;
    }
    const TypeRecord& st = ctx.pkg.type(structTyId);
    if (FILAIR_UNLIKELY(fIdx >= st.rowsOrFmt)) {
        ctx.failed = true;
        return false;
    }
    const StructFieldRecord& fr = ctx.pkg.field(st.subTypeId + fIdx);
    if (FILAIR_UNLIKELY(!ctx.pkg.isTypePresent(fr.fieldTypeId))) {
        ctx.failed = true;
        return false;
    }
    const TypeRecord& ft = ctx.pkg.type(fr.fieldTypeId);
    const TypeKind fk = TypeKind(ft.kind);
    if (fk != TypeKind::Array && fk != TypeKind::RuntimeArray) {
        return false;
    }
    const uint32_t strideBytes = ctx.pkg.arrayStride(ft);
    if (strideBytes == 0u) {
        return false;
    }
    uint32_t elemSize = 0u;
    uint32_t elemAlign = 1u;
    computeMslSizeAndAlign(ctx, ft.subTypeId, elemSize, elemAlign, depth + 1u);
    if (FILAIR_UNLIKELY(ctx.failed)) {
        return false;
    }
    if (FILAIR_UNLIKELY(elemAlign == 0u || strideBytes < elemSize ||
            (strideBytes % elemAlign) != 0u)) {
        ctx.failed = true;
        return false;
    }
    if (strideBytes > elemSize) {
        if (outStrideBytes) {
            *outStrideBytes = strideBytes;
        }
        if (outElemAlign) {
            *outElemAlign = elemAlign;
        }
        return true;
    }
    return false;
}

void computeFieldMslSizeAndAlign(MslEmitCtx& ctx, uint16_t structTyId, uint32_t fIdx,
        uint32_t& outSize, uint32_t& outAlign, uint32_t depth = 0u) noexcept {
    if (FILAIR_UNLIKELY(ctx.failed || depth > kMaxTypeRecursionDepth ||
            !consumeWork(ctx, 8u) || !ctx.pkg.isTypePresent(structTyId))) {
        ctx.failed = true;
        outSize = 4u;
        outAlign = 4u;
        return;
    }
    const TypeRecord& st = ctx.pkg.type(structTyId);
    if (FILAIR_UNLIKELY(fIdx >= st.rowsOrFmt)) {
        ctx.failed = true;
        outSize = 4u;
        outAlign = 4u;
        return;
    }
    const StructFieldRecord& fr = ctx.pkg.field(st.subTypeId + fIdx);
    if (isFieldPackedVec3(ctx, structTyId, fIdx)) {
        const TypeRecord& ft = ctx.pkg.type(fr.fieldTypeId);
        const bool is16 = (ctx.pkg.type(ft.subTypeId).widthOrDim == 16u);
        outSize = is16 ? 6u : 12u;
        outAlign = is16 ? 2u : 4u;
        return;
    }
    uint32_t cols = 0u;
    uint32_t arrLen = 0u;
    if (isFieldStd140MatCx2(ctx, structTyId, fIdx, &cols, &arrLen)) {
        outAlign = 16u;
        const uint32_t count = safeMulU32(ctx, arrLen > 0u ? arrLen : 1u, cols);
        outSize = safeMulU32(ctx, count, 16u);
        return;
    }
    uint32_t strideBytes = 0u;
    uint32_t elemAlign = 1u;
    if (isFieldPaddedStd140Array(ctx, structTyId, fIdx, &strideBytes, &elemAlign, depth)) {
        const TypeRecord& ft = ctx.pkg.type(fr.fieldTypeId);
        uint32_t len = 1u;
        if (TypeKind(ft.kind) == TypeKind::Array) {
            len = (ft.countOrNameId < ctx.scratch.evalWords.size())
                    ? ctx.scratch.evalWords[ft.countOrNameId] : 1u;
            if (len == 0u) {
                len = 1u;
            }
        }
        const bool isStd140Slot = (strideBytes == 16u && elemAlign <= 16u);
        outAlign = isStd140Slot ? 16u : (elemAlign ? elemAlign : 1u);
        outSize = safeMulU32(ctx, len, strideBytes);
        return;
    }
    if (FILAIR_UNLIKELY(ctx.failed)) {
        outSize = 4u;
        outAlign = 4u;
        return;
    }
    computeMslSizeAndAlign(ctx, fr.fieldTypeId, outSize, outAlign, depth);
}

void computeMslSizeAndAlign(MslEmitCtx& ctx, uint16_t tyId,
        uint32_t& outSize, uint32_t& outAlign, uint32_t depth) noexcept {
    if (FILAIR_UNLIKELY(ctx.failed || depth > kMaxTypeRecursionDepth ||
            !consumeWork(ctx, 4u) || !ctx.pkg.isTypePresent(tyId))) {
        ctx.failed = true;
        outSize = 4u;
        outAlign = 4u;
        return;
    }
    const TypeRecord& tr = ctx.pkg.type(tyId);
    switch (TypeKind(tr.kind)) {
        case TypeKind::Bool:
            outSize = 1u;
            outAlign = 1u;
            return;
        case TypeKind::Int:
        case TypeKind::UInt:
        case TypeKind::Float:
            outSize = (tr.widthOrDim == 16u) ? 2u : 4u;
            outAlign = outSize;
            return;
        case TypeKind::Vector: {
            if (FILAIR_UNLIKELY(tr.widthOrDim < 2u || tr.widthOrDim > 4u ||
                    !ctx.pkg.isTypePresent(tr.subTypeId) ||
                    !isScalarElemKind(TypeKind(ctx.pkg.type(tr.subTypeId).kind)))) {
                ctx.failed = true;
                outSize = 4u;
                outAlign = 4u;
                return;
            }
            uint32_t es = 0u;
            uint32_t ea = 1u;
            computeMslSizeAndAlign(ctx, tr.subTypeId, es, ea, depth + 1u);
            const uint32_t count = (tr.widthOrDim == 3u) ? 4u : uint32_t(tr.widthOrDim);
            outSize = safeMulU32(ctx, es, count);
            outAlign = outSize ? outSize : 1u;
            return;
        }
        case TypeKind::Matrix: {
            bool is16 = false;
            if (FILAIR_UNLIKELY(!getValidMatrixElem16(ctx.pkg, tr, is16))) {
                ctx.failed = true;
                outSize = 4u;
                outAlign = 4u;
                return;
            }
            uint32_t colSz = 0u;
            uint32_t colAl = 1u;
            computeMslSizeAndAlign(ctx, tr.subTypeId, colSz, colAl, depth + 1u);
            outSize = safeMulU32(ctx, colSz, tr.widthOrDim);
            outAlign = colAl ? colAl : 1u;
            return;
        }
        case TypeKind::Array:
        case TypeKind::RuntimeArray: {
            uint32_t es = 0u;
            uint32_t ea = 1u;
            computeMslSizeAndAlign(ctx, tr.subTypeId, es, ea, depth + 1u);
            if (FILAIR_UNLIKELY(ctx.failed)) {
                outSize = 4u;
                outAlign = 4u;
                return;
            }
            const uint32_t innerStride = ctx.pkg.arrayStride(tr);
            if (FILAIR_UNLIKELY(innerStride != 0u && innerStride != es)) {
                ctx.failed = true;
                outSize = 4u;
                outAlign = 4u;
                return;
            }
            uint32_t len = 1u;
            if (TypeKind(tr.kind) == TypeKind::Array) {
                len = (tr.countOrNameId < ctx.scratch.evalWords.size())
                        ? ctx.scratch.evalWords[tr.countOrNameId] : 1u;
                if (len == 0u) {
                    len = 1u;
                }
            }
            outSize = safeMulU32(ctx, es, len);
            outAlign = ea ? ea : 1u;
            return;
        }
        case TypeKind::Struct: {
            const uint32_t cachedA = ctx.scratch.cachedTypeAlign[tyId];
            if (cachedA == kVisitingAlign) {
                ctx.failed = true;
                outSize = 4u;
                outAlign = 4u;
                return;
            }
            if (cachedA != 0u) {
                outSize = ctx.scratch.cachedTypeSize[tyId];
                outAlign = cachedA;
                return;
            }
            ctx.scratch.cachedTypeAlign[tyId] = kVisitingAlign;
            uint32_t maxAlign = 1u;
            uint32_t cursor = 0u;
            if (isExplicitLayoutStruct(ctx.pkg, tyId)) {
                if (ctx.scratch.structInUbo[tyId] && tyId != ctx.pushConstTypeId) {
                    maxAlign = 16u;
                }
                for (uint32_t f = 0u; f < tr.rowsOrFmt; ++f) {
                    const StructFieldRecord& fr = ctx.pkg.field(tr.subTypeId + f);
                    uint32_t fs = 0u;
                    uint32_t fa = 1u;
                    computeFieldMslSizeAndAlign(ctx, tyId, f, fs, fa, depth + 1u);
                    if (FILAIR_UNLIKELY(ctx.failed)) {
                        ctx.scratch.cachedTypeAlign[tyId] = 0u;
                        outSize = 4u;
                        outAlign = 4u;
                        return;
                    }
                    if (fa > maxAlign) {
                        maxAlign = fa;
                    }
                    cursor = safeAddU32(ctx, fr.byteOffset, fs);
                }
            } else {
                for (uint32_t f = 0u; f < tr.rowsOrFmt; ++f) {
                    const StructFieldRecord& fr = ctx.pkg.field(tr.subTypeId + f);
                    uint32_t fs = 0u;
                    uint32_t fa = 1u;
                    computeMslSizeAndAlign(ctx, fr.fieldTypeId, fs, fa, depth + 1u);
                    if (FILAIR_UNLIKELY(ctx.failed)) {
                        ctx.scratch.cachedTypeAlign[tyId] = 0u;
                        outSize = 4u;
                        outAlign = 4u;
                        return;
                    }
                    if (fa > maxAlign) {
                        maxAlign = fa;
                    }
                    cursor = safeAlignUpU32(ctx, cursor, fa);
                    cursor = safeAddU32(ctx, cursor, fs);
                }
            }
            if (cursor == 0u) {
                cursor = 1u;
            }
            outAlign = maxAlign;
            outSize = safeAlignUpU32(ctx, cursor, maxAlign);
            if (FILAIR_UNLIKELY(ctx.failed)) {
                ctx.scratch.cachedTypeAlign[tyId] = 0u;
                return;
            }
            ctx.scratch.cachedTypeSize[tyId] = outSize;
            ctx.scratch.cachedTypeAlign[tyId] = outAlign;
            return;
        }
        default:
            outSize = 4u;
            outAlign = 4u;
            return;
    }
}

FILAIR_NOINLINE void appendMslArrayBound(MslEmitCtx& ctx, uint16_t countConstId,
        uint32_t litLen, TextBuffer& out) {
    out += ", ";
    if (ctx.scratch.isSpecConst[countConstId] != 0u) {
        ctx.scratch.usedConsts[countConstId] = 1u;
        ctx.scratch.arraySizeConsts[countConstId] = 1u;
        appendPrefixedU32(out, "_sc_", countConstId);
    } else {
        appendU32(out, litLen ? litLen : 1u);
    }
    out.push_back('>');
}

void emitMslType(MslEmitCtx& ctx, uint16_t typeId, PrecisionClass pc, TextBuffer& out,
        bool markStruct = true, uint32_t depth = 0u) {
    if (FILAIR_UNLIKELY(!checkSize(ctx, out) || depth > kMaxTypeRecursionDepth ||
            !ctx.pkg.isTypePresent(typeId))) {
        ctx.failed = true;
        return;
    }
    const TypeRecord& tr = ctx.pkg.type(typeId);
    const bool halfP = isHalfPrec(pc);
    switch (TypeKind(tr.kind)) {
        case TypeKind::Void:  out += "void"; return;
        case TypeKind::Bool:  out += "bool"; return;
        case TypeKind::Int:   out += (halfP || tr.widthOrDim == 16u) ? "short" : "int"; return;
        case TypeKind::UInt:  out += (halfP || tr.widthOrDim == 16u) ? "ushort" : "uint"; return;
        case TypeKind::Float: out += (halfP || tr.widthOrDim == 16u) ? "half" : "float"; return;
        case TypeKind::Vector: {
            if (FILAIR_UNLIKELY(!ctx.pkg.isTypePresent(tr.subTypeId))) {
                ctx.failed = true;
                return;
            }
            emitMslVecTypeName(ctx, ctx.pkg.type(tr.subTypeId), tr.widthOrDim, pc, out);
            return;
        }
        case TypeKind::Matrix: {
            bool elem16 = false;
            if (FILAIR_UNLIKELY(!getValidMatrixElem16(ctx.pkg, tr, elem16))) {
                ctx.failed = true;
                return;
            }
            appendPrefixedU32(out, (halfP || elem16) ? "half" : "float", tr.widthOrDim);
            out.push_back('x');
            appendU32(out, tr.rowsOrFmt);
            return;
        }
        case TypeKind::Array: {
            if (FILAIR_UNLIKELY(tr.countOrNameId >= ctx.scratch.evalWords.size())) {
                ctx.failed = true;
                return;
            }
            ctx.helperMask |= MH_UNSAFE_ARRAY;
            out += "spvUnsafeArray<";
            emitMslType(ctx, tr.subTypeId, pc, out, markStruct, depth + 1u);
            appendMslArrayBound(ctx, tr.countOrNameId, ctx.scratch.evalWords[tr.countOrNameId],
                    out);
            return;
        }
        case TypeKind::Struct: {
            if (markStruct) {
                ctx.scratch.usedStructTypes[typeId] |= 1u;
            }
            const char* sname = (typeId == ctx.pushConstTypeId)
                    ? "PushConstants" : ctx.pkg.getString(tr.countOrNameId);
            if (sname && sname[0]) {
                out += sname;
            } else {
                appendPrefixedU32(out, "_S", typeId);
            }
            return;
        }
        default:
            ctx.failed = true;
            return;
    }
}

void emitMslTextureTypeFromDesc(MslEmitCtx& ctx, uint8_t kindAndFlags, bool isDepthUsed,
        TextBuffer& out) {
    const uint8_t kind = kindAndFlags & 0x1Fu;
    const uint8_t fmt = (kindAndFlags >> 5u) & 0x3u;
    const char* elemT = (fmt == 1u) ? "int" : (fmt == 2u ? "uint" : "float");
    if (isDepthUsed && fmt == 0u) {
        if (kind == 3u) {
            out += "depth2d_array<float>";
        } else if (kind == 4u) {
            out += "depthcube<float>";
        } else if (kind == 7u) {
            out += "depthcube_array<float>";
        } else {
            out += "depth2d<float>";
        }
        return;
    }
    switch (kind) {
        case 2u: case 6u: out += "texture2d<"; break;
        case 3u: out += "texture2d_array<"; break;
        case 4u: out += "texturecube<"; break;
        case 5u: out += "texture3d<"; break;
        case 7u: out += "texturecube_array<"; break;
        case 8u: out += "texture2d_ms<"; break;
        case 9u: out += "texture2d_ms_array<"; break;
        default:
            ctx.failed = true;
            return;
    }
    out += elemT;
    out.push_back('>');
}

void emitMslImageTypeFromTypeRec(MslEmitCtx& ctx, const TypeRecord& imgTr, TextBuffer& out) {
    constexpr uint8_t kAllowedImgFlags =
            uint8_t(TF_IMAGE_DEPTH | TF_IMAGE_ARRAYED | TF_IMAGE_MS);
    if (FILAIR_UNLIKELY(TypeKind(imgTr.kind) != TypeKind::Image || imgTr.rowsOrFmt > 2u ||
            (imgTr.flags & ~kAllowedImgFlags) != 0u)) {
        ctx.failed = true;
        return;
    }
    const bool isArrayed = (imgTr.flags & TF_IMAGE_ARRAYED) != 0u;
    const bool isMs = (imgTr.flags & TF_IMAGE_MS) != 0u;
    uint8_t descKind = 0u;
    switch (spv::Dim(imgTr.widthOrDim)) {
        case spv::Dim::Dim2D:
            descKind = isMs ? (isArrayed ? 9u : 8u) : (isArrayed ? 3u : 2u);
            break;
        case spv::Dim::Cube:
            if (FILAIR_UNLIKELY(isMs)) {
                ctx.failed = true;
                return;
            }
            descKind = isArrayed ? 7u : 4u;
            break;
        case spv::Dim::Dim3D:
            if (FILAIR_UNLIKELY(isMs || isArrayed)) {
                ctx.failed = true;
                return;
            }
            descKind = 5u;
            break;
        default:
            ctx.failed = true;
            return;
    }
    emitMslTextureTypeFromDesc(ctx, uint8_t(descKind | uint8_t(imgTr.rowsOrFmt << 5u)),
            /*isDepthUsed=*/false, out);
}

void emitCastOpen(MslEmitCtx& ctx, uint16_t tyId, PrecisionClass dstPc, TextBuffer& out) {
    if (FILAIR_UNLIKELY(!ctx.pkg.isTypePresent(tyId))) {
        ctx.failed = true;
        return;
    }
    if (TypeKind(ctx.pkg.type(tyId).kind) == TypeKind::Matrix) {
        ctx.helperMask |= MH_MAT_CAST;
        bool elem16 = false;
        const bool m16 = isHalfPrec(dstPc) ||
                (getValidMatrixElem16(ctx.pkg, ctx.pkg.type(tyId), elem16) && elem16);
        out += m16 ? "_filair_cast_mat<half>(" : "_filair_cast_mat<float>(";
    } else {
        emitMslType(ctx, tyId, dstPc, out);
        out.push_back('(');
    }
}

void emitCastToType(MslEmitCtx& ctx, uint16_t tyId, PrecisionClass dstPc,
        const TextBuffer& innerExpr, TextBuffer& out) {
    emitCastOpen(ctx, tyId, dstPc, out);
    out += innerExpr;
    out.push_back(')');
}

void emitConstExpr(MslEmitCtx& ctx, uint16_t constId, PrecisionClass pc, uint8_t parentPrec,
        TextBuffer& out, uint32_t depth = 0u) {
    if (FILAIR_UNLIKELY(!checkSize(ctx, out) || depth > kMaxTypeRecursionDepth ||
            !ctx.pkg.isConstPresent(constId))) {
        ctx.failed = true;
        return;
    }
    const ConstRecord& cr = ctx.pkg.constant(constId);
    if (FILAIR_UNLIKELY(!ctx.pkg.isTypePresent(cr.typeId))) {
        ctx.failed = true;
        return;
    }
    const TypeRecord& tr = ctx.pkg.type(cr.typeId);
    const bool halfP = isHalfPrec(pc);

    if (ctx.scratch.isSpecConst[constId]) {
        ctx.scratch.usedConsts[constId] = 1u;
        if (halfP && (TypeKind(tr.kind) == TypeKind::Float || TypeKind(tr.kind) == TypeKind::Int ||
                TypeKind(tr.kind) == TypeKind::UInt || TypeKind(tr.kind) == TypeKind::Vector)) {
            emitMslType(ctx, cr.typeId, pc, out);
            out.push_back('(');
            appendPrefixedU32(out, "_sc_", constId);
            out.push_back(')');
        } else {
            appendPrefixedU32(out, "_sc_", constId);
        }
        return;
    }

    const ConstKind ck = ConstKind(cr.kind);
    if (ck == ConstKind::Null) {
        if (TypeKind(tr.kind) == TypeKind::Struct || TypeKind(tr.kind) == TypeKind::Array) {
            emitMslType(ctx, cr.typeId, pc, out);
            out += "{}";
            return;
        }
        switch (TypeKind(tr.kind)) {
            case TypeKind::Bool:  out += "false"; return;
            case TypeKind::Int:
                out += (halfP || tr.widthOrDim == 16u) ? "short(0)" : "0";
                return;
            case TypeKind::UInt:
                out += (halfP || tr.widthOrDim == 16u) ? "ushort(0)" : "0u";
                return;
            case TypeKind::Float:
                out += (halfP || tr.widthOrDim == 16u) ? "0.0h" : "0.0f";
                return;
            default:
                emitMslType(ctx, cr.typeId, pc, out);
                out += "(0)";
                return;
        }
    }

    if (ck == ConstKind::Composite) {
        emitMslType(ctx, cr.typeId, pc, out);
        const bool braceInit =
                (TypeKind(tr.kind) == TypeKind::Array || TypeKind(tr.kind) == TypeKind::Struct);
        out += braceInit ? "{ " : "(";
        const uint16_t arity = ctx.pkg.constArity(cr);
        for (uint16_t i = 0u; i < arity; ++i) {
            if (FILAIR_UNLIKELY(!checkSize(ctx, out))) {
                return;
            }
            if (i > 0u) {
                out += ", ";
            }
            PrecisionClass childPc = pc;
            if (TypeKind(tr.kind) == TypeKind::Struct) {
                if (FILAIR_UNLIKELY(i >= tr.rowsOrFmt)) {
                    ctx.failed = true;
                    return;
                }
                const StructFieldRecord& fr = ctx.pkg.field(tr.subTypeId + i);
                childPc = (fr.flags & FF_RELAXED_PREC)
                        ? PrecisionClass::RelaxedKeep32OnMsl : PrecisionClass::High32;
            }
            emitConstExpr(ctx, ctx.pkg.constChildOf(constId, i), childPc, 0u, out, depth + 1u);
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
        }
        out += braceInit ? " }" : ")";
        return;
    }

    const uint32_t w = ctx.scratch.evalWords[constId];
    switch (TypeKind(tr.kind)) {
        case TypeKind::Bool:
            out += (w != 0u) ? "true" : "false";
            return;
        case TypeKind::Int: {
            const int32_t iv = int32_t(w);
            const bool scalarHalf = halfP || (tr.widthOrDim == 16u);
            if (scalarHalf) {
                out += "short(";
                appendI32(out, iv, false);
                out.push_back(')');
            } else {
                const bool wrap = (iv < 0 && iv != (-2147483647 - 1) && parentPrec > 12u);
                if (wrap) {
                    out.push_back('(');
                }
                appendI32(out, iv, true);
                if (wrap) {
                    out.push_back(')');
                }
            }
            return;
        }
        case TypeKind::UInt:
            if (halfP || tr.widthOrDim == 16u) {
                out += "ushort(";
                appendU32(out, w);
                out += "u)";
            } else {
                appendU32(out, w);
                out.push_back('u');
            }
            return;
        case TypeKind::Float: {
            const bool isF16 = (tr.widthOrDim == 16u);
            const uint32_t f32Bits = isF16 ? fp16ToFp32Bits(uint16_t(w)) : w;
            const bool scalarHalf = halfP || isF16;
            const bool neg = (f32Bits & 0x80000000u) != 0u;
            const bool wrap = neg && parentPrec > 12u;
            if (wrap) {
                out.push_back('(');
            }
            appendFloatLit(out, f32Bits, /*isMsl=*/true, /*asHalf=*/scalarHalf);
            if (wrap) {
                out.push_back(')');
            }
            return;
        }
        default:
            ctx.failed = true;
            return;
    }
}

void emitVarIdentifier(const UirPackageView& pkg, uint32_t gIdx, TextBuffer& out) {
    const GlobalRecord& gr = pkg.global(uint16_t(gIdx));
    const char* nm = pkg.getString(gr.abiNameStrId);
    if (nm && nm[0]) {
        out += nm;
    } else {
        appendPrefixedU32(out, "_g", gIdx);
    }
}

bool checkCalleeGlobalAllowed(MslEmitCtx& ctx, uint32_t gIdx) noexcept {
    if (FILAIR_UNLIKELY(!ctx.isEntry &&
            (gIdx >= ctx.scratch.calleeAllowedGlobals.size() ||
             ctx.scratch.calleeAllowedGlobals[gIdx] == 0u))) {
        ctx.failed = true;
        return false;
    }
    if (gIdx < ctx.scratch.bodyUsedGlobals.size()) {
        ctx.scratch.bodyUsedGlobals[gIdx] = 1u;
    }
    return true;
}

void emitGlobalAccess(MslEmitCtx& ctx, uint32_t gIdx, TextBuffer& out,
        bool forSamplerObj = false) {
    if (FILAIR_UNLIKELY(gIdx >= ctx.pkg.globalCount() ||
            !ctx.pkg.isGlobalPresent(uint16_t(gIdx)))) {
        ctx.failed = true;
        return;
    }
    if (FILAIR_UNLIKELY(!checkCalleeGlobalAllowed(ctx, gIdx))) {
        return;
    }
    const GlobalRecord& gr = ctx.pkg.global(uint16_t(gIdx));
    if (gr.flags & GF_HAS_BUILTIN) {
        const spv::BuiltIn bi = spv::BuiltIn(gr.builtIn());
        if (bi == spv::BuiltIn::SampleMask) {
            out += (spv::StorageClass(gr.storageClass) == spv::StorageClass::Input)
                    ? "gl_SampleMaskIn" : "out.gl_SampleMask";
            return;
        }
        static constexpr struct { uint16_t id; const char* name; } kBuiltIns[] = {
            { uint16_t(spv::BuiltIn::Position),      "out.gl_Position" },
            { uint16_t(spv::BuiltIn::PointSize),     "out.gl_PointSize" },
            { uint16_t(spv::BuiltIn::FragDepth),     "out.gl_FragDepth" },
            { uint16_t(spv::BuiltIn::VertexId),      "int(gl_VertexIndex)" },
            { uint16_t(spv::BuiltIn::VertexIndex),   "int(gl_VertexIndex)" },
            { uint16_t(spv::BuiltIn::InstanceId),    "int(gl_InstanceIndex)" },
            { uint16_t(spv::BuiltIn::InstanceIndex), "int(gl_InstanceIndex)" },
            { uint16_t(spv::BuiltIn::FragCoord),     "gl_FragCoord" },
            { uint16_t(spv::BuiltIn::FrontFacing),   "gl_FrontFacing" },
            { uint16_t(spv::BuiltIn::PointCoord),    "gl_PointCoord" },
            { uint16_t(spv::BuiltIn::ClipDistance),  "out.gl_ClipDistance" },
            { uint16_t(spv::BuiltIn::ViewIndex),     "int(gl_ViewIndex)" },
            { uint16_t(spv::BuiltIn::SampleId),      "int(gl_SampleID)" },
        };
        for (const auto& entry : kBuiltIns) {
            if (entry.id == uint16_t(bi)) {
                if (bi == spv::BuiltIn::PointSize) {
                    ctx.emittedPointSize = true;
                } else if (bi == spv::BuiltIn::ClipDistance) {
                    ctx.emittedClipDistance = true;
                }
                out += entry.name;
                return;
            }
        }
        ctx.failed = true;
        return;
    }

    const auto sc = spv::StorageClass(gr.storageClass);
    if (sc == spv::StorageClass::PushConstant) {
        out += "pushConstants";
        return;
    }
    if (sc == spv::StorageClass::Input) {
        out += "in.";
        emitVarIdentifier(ctx.pkg, gIdx, out);
        return;
    }
    if (sc == spv::StorageClass::Output) {
        out += "out.";
        emitVarIdentifier(ctx.pkg, gIdx, out);
        return;
    }
    if (sc == spv::StorageClass::Uniform || sc == spv::StorageClass::StorageBuffer) {
        const uint8_t setIdx = gr.setOrBuiltIn & 0xFu;
        const uint8_t bnd = gr.bindingOrLoc;
        const uint32_t bitIdx = (uint32_t(setIdx) << 8u) | uint32_t(bnd);
        if ((ctx.scratch.dynDescBits[bitIdx >> 6u] & (uint64_t(1u) << (bitIdx & 63u))) != 0u) {
            emitVarIdentifier(ctx.pkg, gIdx, out);
            return;
        }
        appendPrefixedU32(out, "(*spvDescriptorSet", setIdx);
        out.push_back('.');
        emitVarIdentifier(ctx.pkg, gIdx, out);
        out.push_back(')');
        return;
    }
    if (sc == spv::StorageClass::UniformConstant) {
        if (isSubpassGlobal(ctx.pkg, gr)) {
            emitVarIdentifier(ctx.pkg, gIdx, out);
            return;
        }
        const uint8_t setIdx = gr.setOrBuiltIn & 0xFu;
        appendPrefixedU32(out, "spvDescriptorSet", setIdx);
        out.push_back('.');
        emitVarIdentifier(ctx.pkg, gIdx, out);
        if (forSamplerObj) {
            out += "Smplr";
        }
        return;
    }
    emitVarIdentifier(ctx.pkg, gIdx, out);
}

void emitSamplerRefAccess(MslEmitCtx& ctx, const ResolvedSamplerRef& sref, TextBuffer& out,
        bool forSamplerObj) {
    if (!sref.isParam) {
        emitGlobalAccess(ctx, sref.idx, out, forSamplerObj);
        return;
    }
    if (FILAIR_UNLIKELY(forSamplerObj &&
            TypeKind(ctx.pkg.type(sref.valueTypeId).kind) != TypeKind::SampledImage)) {
        ctx.failed = true;
        return;
    }
    appendPrefixedU32(out, "_l", sref.idx);
    if (forSamplerObj) {
        out += "Smplr";
    }
}

void emitMslThreadedParams(MslEmitCtx& ctx, uint16_t calleeId, bool isDecl, bool& firstArg,
        TextBuffer& out) {
    const FuncExtMeta* const ext = ctx.pkg.funcExt(calleeId);
    if (FILAIR_UNLIKELY(ext == nullptr)) {
        ctx.failed = true;
        return;
    }
    if (ext->ifaceCount == 0u) {
        return;
    }
    if (FILAIR_UNLIKELY(!consumeWork(ctx, ext->ifaceCount))) {
        return;
    }
    bool needIn = false;
    bool needOut = false;
    bool needPush = false;
    uint8_t setMask = 0u;
    uint32_t biMask = 0u;
    uint16_t subpassMask = 0u;
    uint16_t subpassGids[16] = {};
    auto& tglobs = ctx.scratch.threadedGlobals;
    tglobs.clear();

    for (uint32_t i = 0u; i < ext->ifaceCount; ++i) {
        const uint16_t gId = ctx.pkg.ifaceGlobalId(ext->ifaceStart + i);
        if (!isDecl && FILAIR_UNLIKELY(!checkCalleeGlobalAllowed(ctx, gId))) {
            return;
        }
        if (FILAIR_UNLIKELY(gId >= ctx.scratch.entryIfaceMask.size() ||
                ctx.scratch.entryIfaceMask[gId] == 0u)) {
            ctx.failed = true;
            return;
        }
        const GlobalRecord& gr = ctx.pkg.global(gId);
        const auto sc = spv::StorageClass(gr.storageClass);
        const TypeRecord& vt = ctx.pkg.type(gr.valueTypeId);
        // Check GF_HAS_BUILTIN first to match emitGlobalAccess() precedence.
        if ((gr.flags & GF_HAS_BUILTIN) != 0u) {
            if (FILAIR_UNLIKELY(sc == spv::StorageClass::PushConstant ||
                    sc == spv::StorageClass::Uniform ||
                    sc == spv::StorageClass::StorageBuffer)) {
                ctx.failed = true;
                return;
            }
            switch (spv::BuiltIn(gr.builtIn())) {
                case spv::BuiltIn::Position:
                case spv::BuiltIn::PointSize:
                case spv::BuiltIn::ClipDistance:
                    if (FILAIR_UNLIKELY(ctx.entry.stage != 0u || !ctx.hasMainOut)) {
                        ctx.failed = true;
                        return;
                    }
                    needOut = true;
                    break;
                case spv::BuiltIn::FragDepth:
                    if (FILAIR_UNLIKELY(ctx.entry.stage != 1u || !ctx.hasFragDepthOut)) {
                        ctx.failed = true;
                        return;
                    }
                    needOut = true;
                    break;
                case spv::BuiltIn::VertexId:
                case spv::BuiltIn::VertexIndex:   biMask |= (1u << 1u); break;
                case spv::BuiltIn::InstanceId:
                case spv::BuiltIn::InstanceIndex: biMask |= (1u << 2u); break;
                case spv::BuiltIn::FragCoord:     biMask |= (1u << 3u); break;
                case spv::BuiltIn::FrontFacing:   biMask |= (1u << 4u); break;
                case spv::BuiltIn::PointCoord:    biMask |= (1u << 5u); break;
                case spv::BuiltIn::ViewIndex:     biMask |= (1u << 6u); break;
                case spv::BuiltIn::SampleId:      biMask |= (1u << 7u); break;
                case spv::BuiltIn::SampleMask:
                    if (sc == spv::StorageClass::Input) {
                        biMask |= (1u << 8u);
                    } else {
                        if (FILAIR_UNLIKELY(!ctx.needglSampleMaskOut)) {
                            ctx.failed = true;
                            return;
                        }
                        needOut = true;
                    }
                    break;
                default:
                    ctx.failed = true;
                    return;
            }
        } else if (sc == spv::StorageClass::PushConstant) {
            if (FILAIR_UNLIKELY(uint32_t(gId) != ctx.pushConstGlobalIdx)) {
                ctx.failed = true;
                return;
            }
            needPush = true;
        } else if (sc == spv::StorageClass::Input) {
            if (TypeKind(vt.kind) == TypeKind::Struct && (vt.flags & TF_IS_BLOCK) != 0u) {
                needOut = true;
            } else {
                needIn = true;
            }
        } else if (sc == spv::StorageClass::Output) {
            needOut = true;
        } else if (sc == spv::StorageClass::Uniform || sc == spv::StorageClass::StorageBuffer) {
            const uint8_t setIdx = gr.setOrBuiltIn & 0xFu;
            if (FILAIR_UNLIKELY((gr.flags & GF_HAS_SET_BND) == 0u ||
                    setIdx >= kMslMaxDescriptorSets)) {
                ctx.failed = true;
                return;
            }
            const uint32_t bitIdx = (uint32_t(setIdx) << 8u) | uint32_t(gr.bindingOrLoc);
            if ((ctx.scratch.dynDescBits[bitIdx >> 6u] &
                    (uint64_t(1u) << (bitIdx & 63u))) != 0u) {
                const uint32_t wantKind =
                        (sc == spv::StorageClass::Uniform) ? 1u : 2u;
                const uint32_t gotKind = uint32_t(
                        (ctx.scratch.dynDescKinds[bitIdx >> 5u] >> ((bitIdx & 31u) * 2u)) & 3u);
                if (FILAIR_UNLIKELY(TypeKind(vt.kind) == TypeKind::Void ||
                        gotKind != wantKind)) {
                    ctx.failed = true;
                    return;
                }
                pushU32(tglobs, uint32_t(gId));
            } else {
                if (FILAIR_UNLIKELY((ctx.stageSetMask & uint8_t(1u << setIdx)) == 0u)) {
                    ctx.failed = true;
                    return;
                }
                setMask |= uint8_t(1u << setIdx);
            }
        } else if (sc == spv::StorageClass::UniformConstant) {
            if (isSubpassImageType(vt)) {
                if (FILAIR_UNLIKELY(ctx.entry.stage != 1u)) {
                    ctx.failed = true;
                    return;
                }
                const uint32_t attachIdx = (gr.flags & GF_HAS_INPUT_ATT)
                        ? uint32_t(gr.setOrBuiltIn >> 4u) : 0u;
                const uint16_t bit = uint16_t(1u << attachIdx);
                if ((subpassMask & bit) == 0u) {
                    subpassMask |= bit;
                    subpassGids[attachIdx] = gId;
                } else if (FILAIR_UNLIKELY(subpassGids[attachIdx] != gId)) {
                    ctx.failed = true;
                    return;
                }
            } else {
                const uint8_t setIdx = gr.setOrBuiltIn & 0xFu;
                if (FILAIR_UNLIKELY((gr.flags & GF_HAS_SET_BND) == 0u ||
                        setIdx >= kMslMaxDescriptorSets ||
                        (ctx.stageSetMask & uint8_t(1u << setIdx)) == 0u)) {
                    ctx.failed = true;
                    return;
                }
                setMask |= uint8_t(1u << setIdx);
            }
        } else if (sc == spv::StorageClass::Private) {
            if (FILAIR_UNLIKELY(TypeKind(vt.kind) == TypeKind::Void ||
                    (TypeKind(vt.kind) == TypeKind::Struct &&
                     (vt.flags & TF_IS_BLOCK) != 0u))) {
                ctx.failed = true;
                return;
            }
            pushU32(tglobs, uint32_t(gId) | 0x80000000u);
        } else {
            ctx.failed = true;
            return;
        }
    }

    if (FILAIR_UNLIKELY((needIn && !ctx.hasMainIn) || (needOut && !ctx.hasMainOut) ||
            (ctx.mainParamMask & biMask) != biMask)) {
        ctx.failed = true;
        return;
    }

    auto comma = [&]() {
        if (!firstArg) {
            out += ", ";
        }
        firstArg = false;
    };

    // 1. Non-builtin non-block Input
    if (needIn) {
        comma();
        out += isDecl ? "thread const main0_in& in" : "in";
    }
    // 2. Output (incl. block Input/Output and output BuiltIns)
    if (needOut) {
        comma();
        out += isDecl ? "thread main0_out& out" : "out";
    }
    // 3. PushConstant
    if (needPush) {
        comma();
        out += isDecl ? "constant PushConstants& pushConstants" : "pushConstants";
    }
    // 4. Descriptor sets 0..3
    for (uint8_t setIdx = 0u; setIdx < kMslMaxDescriptorSets; ++setIdx) {
        if ((setMask & uint8_t(1u << setIdx)) == 0u) {
            continue;
        }
        comma();
        if (isDecl) {
            appendPrefixedU32(out, "constant spvDescriptorSetBuffer", setIdx);
            appendPrefixedU32(out, "& spvDescriptorSet", setIdx);
        } else {
            appendPrefixedU32(out, "spvDescriptorSet", setIdx);
        }
    }
    // 5. Dynamic-offset Uniform / StorageBuffer globals (sorted, deduped, ascending GlobalId)
    sortU32Asc(tglobs);
    size_t idx = 0u;
    const size_t nTglobs = tglobs.size();
    while (idx < nTglobs && (tglobs[idx] & 0x80000000u) == 0u) {
        if (idx > 0u && tglobs[idx] == tglobs[idx - 1u]) {
            ++idx;
            continue;
        }
        if (FILAIR_UNLIKELY(!checkSize(ctx, out))) {
            return;
        }
        const uint16_t gId = uint16_t(tglobs[idx++]);
        comma();
        if (isDecl) {
            const GlobalRecord& gr = ctx.pkg.global(gId);
            out += (spv::StorageClass(gr.storageClass) == spv::StorageClass::Uniform)
                    ? "constant " : "device ";
            emitMslType(ctx, gr.valueTypeId, PrecisionClass::High32, out);
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
            out += "& ";
        }
        emitVarIdentifier(ctx.pkg, gId, out);
    }
    // 6. Input BuiltIns (matching kMainParamDecls[1..8])
    static constexpr const char* kBiDecls[8] = {
        "uint gl_VertexIndex",
        "uint gl_InstanceIndex",
        "float4 gl_FragCoord",
        "bool gl_FrontFacing",
        "float2 gl_PointCoord",
        "uint gl_ViewIndex",
        "uint gl_SampleID",
        "uint gl_SampleMaskIn",
    };
    for (uint32_t bit = 1u; bit <= 8u; ++bit) {
        if ((biMask & (1u << bit)) == 0u) {
            continue;
        }
        comma();
        const char* const decl = kBiDecls[bit - 1u];
        if (isDecl) {
            out += decl;
        } else {
            const char* const sp = std::strchr(decl, ' ');
            out += sp ? (sp + 1) : decl;
        }
    }
    // 7. Subpass attachments 0..15
    for (uint32_t a = 0u; a < 16u; ++a) {
        if ((subpassMask & uint16_t(1u << a)) == 0u) {
            continue;
        }
        const uint16_t gId = subpassGids[a];
        comma();
        if (isDecl) {
            const TypeRecord& vt = ctx.pkg.type(ctx.pkg.global(gId).valueTypeId);
            out += (vt.rowsOrFmt == 1u) ? "int4 "
                    : (vt.rowsOrFmt == 2u) ? "uint4 " : "float4 ";
        }
        emitVarIdentifier(ctx.pkg, gId, out);
    }
    // 8. Private globals (sorted, deduped, ascending GlobalId)
    while (idx < nTglobs) {
        if (idx > 0u && tglobs[idx] == tglobs[idx - 1u]) {
            ++idx;
            continue;
        }
        if (FILAIR_UNLIKELY(!checkSize(ctx, out))) {
            return;
        }
        const uint16_t gId = uint16_t(tglobs[idx++] & 0x7FFFFFFFu);
        comma();
        if (isDecl) {
            const GlobalRecord& gr = ctx.pkg.global(gId);
            out += "thread ";
            emitMslType(ctx, gr.valueTypeId, PrecisionClass(gr.precClass), out);
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
            out += "& ";
        }
        emitVarIdentifier(ctx.pkg, gId, out);
    }
}

ExprTypePrec inferNext(MslEmitCtx& ctx, const MslCursor& cur) noexcept {
    constexpr ExprTypePrec kFail = { TYPE_VOID, PrecisionClass::High32 };
    if (FILAIR_UNLIKELY(ctx.failed)) {
        return kFail;
    }
    const InferBudget budget = {
        &ctx.workOps, kMaxWorkOps,
        nullptr, 0u,
        0u,
        ctx.scratch.isSpecConst.data(),
    };
    const ExprTypePrec tp = inferExprTypeAndPrec(
            ctx.pkg, *ctx.fn,
            ctx.scratch.letTypePrecs.data(),
            ctx.scratch.letTypePrecs.size(),
            ctx.scratch.evalWords.data(),
            cur.opP, cur.opEnd, cur.tagP, cur.tagEnd, cur.opndP, cur.opndEnd,
            &ctx.failed, &budget, ctx.fnLvStart);
    if (FILAIR_UNLIKELY(ctx.failed || !ctx.pkg.isTypePresent(tp.typeId))) {
        ctx.failed = true;
        return kFail;
    }
    return tp;
}

bool tryEvalConstBool(MslEmitCtx& ctx, MslCursor& cur, bool& outVal) noexcept {
    return filair::tryEvalConstBool(ctx.pkg, ctx.scratch.evalWords.data(),
            ctx.scratch.isSpecConst.data(), cur.opP, cur.opEnd, cur.opndP, cur.opndEnd,
            ctx.failed, outVal);
}

bool arrayPrecisionAffectsMslType(const UirPackageView& pkg, uint16_t typeId) noexcept;

bool emitStd140Unpack(MslEmitCtx& ctx, uint16_t curType, PrecisionClass finalPc,
        bool wasPacked3, bool wasStd140MatCx2, bool pendingPaddedArrElem,
        uint32_t pendingStd140MatArr, bool castHalfFromExplicit,
        const TextBuffer& chain, TextBuffer& out) {
    if (wasPacked3) {
        emitMslType(ctx, curType, finalPc, out);
        out.push_back('(');
        out += chain;
        out.push_back(')');
        return true;
    }
    if (wasStd140MatCx2) {
        ctx.helperMask |= MH_UNPACK_MAT;
        const bool halfCast = isHalfPrec(finalPc);
        if (halfCast) {
            emitCastOpen(ctx, curType, finalPc, out);
        }
        out += "spvUnpackStd140Mat(";
        out += chain;
        out += halfCast ? "))" : ")";
        return true;
    }
    if (pendingPaddedArrElem || pendingStd140MatArr > 0u) {
        if (FILAIR_UNLIKELY(!ctx.pkg.isTypePresent(curType))) {
            ctx.failed = true;
            return false;
        }
        const TypeRecord& arrTr = ctx.pkg.type(curType);
        // _filair_elem_cast lacks a nested spvUnsafeArray specialization; reject narrowing
        // 2D+ padded arrays when the leaf scalar's MSL width changes with isHalfPrec().
        if (FILAIR_UNLIKELY(isHalfPrec(finalPc) && ctx.pkg.isTypePresent(arrTr.subTypeId) &&
                TypeKind(ctx.pkg.type(arrTr.subTypeId).kind) == TypeKind::Array &&
                arrayPrecisionAffectsMslType(ctx.pkg, arrTr.subTypeId))) {
            ctx.failed = true;
            return false;
        }
        if (pendingPaddedArrElem) {
            ctx.helperMask |= MH_UNSAFE_ARRAY | MH_UNPACK_ARR;
            out += "spvUnpackStd140Array<";
            emitMslType(ctx, arrTr.subTypeId, finalPc, out);
            out += ">(";
        } else {
            ctx.helperMask |= MH_UNSAFE_ARRAY | MH_UNPACK_MAT | MH_UNPACK_MAT_ARR | MH_MAT_CAST;
            out += "spvUnpackStd140MatArray<";
            emitMslType(ctx, arrTr.subTypeId, finalPc, out);
            out += isHalfPrec(finalPc) ? ", half>(" : ", float>(";
        }
        out += chain;
        out.push_back(')');
        return true;
    }
    if (castHalfFromExplicit && isHalfPrec(finalPc) && ctx.pkg.isTypePresent(curType)) {
        const TypeKind k = TypeKind(ctx.pkg.type(curType).kind);
        if (k != TypeKind::Struct && k != TypeKind::Array) {
            emitCastToType(ctx, curType, finalPc, chain, out);
            return true;
        }
    }
    out += chain;
    return false;
}

void emitExpr(MslEmitCtx& ctx, MslCursor& cur, uint8_t parentPrec, TextBuffer& out);

// Returns true if isHalfPrec() changes emitMslType() for an Array (or if the type is malformed).
bool arrayPrecisionAffectsMslType(const UirPackageView& pkg, uint16_t typeId) noexcept {
    uint16_t cur = typeId;
    uint32_t depth = 0u;
    const TypeRecord* tr = tryGetType(pkg, cur);
    while (tr != nullptr && TypeKind(tr->kind) == TypeKind::Array) {
        if (FILAIR_UNLIKELY(++depth > kMaxTypeRecursionDepth)) {
            return true;
        }
        cur = tr->subTypeId;
        tr = tryGetType(pkg, cur);
    }
    if (FILAIR_UNLIKELY(tr == nullptr)) {
        return true;
    }
    if (TypeKind(tr->kind) == TypeKind::Matrix) {
        bool elem16 = false;
        return !getValidMatrixElem16(pkg, *tr, elem16) || !elem16;
    }
    if (TypeKind(tr->kind) == TypeKind::Vector) {
        tr = tryGetType(pkg, tr->subTypeId);
        if (FILAIR_UNLIKELY(tr == nullptr)) {
            return true;
        }
    }
    const TypeKind k = TypeKind(tr->kind);
    return (k == TypeKind::Float || k == TypeKind::Int || k == TypeKind::UInt) &&
            tr->widthOrDim != 16u;
}

bool checkEmittedArrayPrec(MslEmitCtx& ctx, uint16_t typeId, PrecisionClass dstPrec,
        uint8_t emittedHalf) noexcept {
    if (FILAIR_UNLIKELY(!ctx.failed && ctx.pkg.isTypePresent(typeId) &&
            TypeKind(ctx.pkg.type(typeId).kind) == TypeKind::Array &&
            emittedHalf != uint8_t(isHalfPrec(dstPrec)) &&
            arrayPrecisionAffectsMslType(ctx.pkg, typeId))) {
        ctx.failed = true;
        return false;
    }
    return !ctx.failed;
}

void emitRhsExpr(MslEmitCtx& ctx, MslCursor& cur, uint16_t dstTypeId, PrecisionClass dstPrec,
        TextBuffer& out, bool requireExactType = false) {
    const TypeKind dk = TypeKind(ctx.pkg.type(dstTypeId).kind);
    const bool isAgg = (dk == TypeKind::Struct || dk == TypeKind::Array);
    if (requireExactType || !isAgg) {
        const ExprTypePrec rhsTp = inferNext(ctx, cur);
        if (FILAIR_UNLIKELY(ctx.failed || (requireExactType && rhsTp.typeId != dstTypeId))) {
            ctx.failed = true;
            return;
        }
        if (!isAgg && ((rhsTp.typeId != dstTypeId) ||
                (isHalfPrec(rhsTp.prec) != isHalfPrec(dstPrec)))) {
            emitCastOpen(ctx, dstTypeId, dstPrec, out);
            emitExpr(ctx, cur, 0u, out);
            out.push_back(')');
            return;
        }
    }
    emitExpr(ctx, cur, 0u, out);
    checkEmittedArrayPrec(ctx, dstTypeId, dstPrec, ctx.lastExprHalf);
}

void emitStoreRhs(MslEmitCtx& ctx, MslCursor& cur, uint16_t dstTypeId, PrecisionClass dstPrec,
        TextBuffer& out) {
    emitRhsExpr(ctx, cur, dstTypeId, dstPrec, out);
    out += ";\n";
}

void emitCall(MslEmitCtx& ctx, MslCursor& cur, bool isExpr, TextBuffer& out) {
    CallHeader hdr{};
    auto& ptrArgs = ctx.scratch.callGraph.callPtrArgs;
    if (FILAIR_UNLIKELY(ctx.failed || !readAndValidateCallHeader(
            ctx.pkg, *ctx.fn, ctx.fnLvStart, isExpr, ctx.scratch.callGraph,
            cur.opndP, cur.opndEnd, ptrArgs, hdr))) {
        ctx.failed = true;
        return;
    }
    struct PtrArgsGuard {
        std::vector<uint32_t>& buf;
        size_t base;
        ~PtrArgsGuard() {
            while (buf.size() > base) {
                buf.pop_back(); // avoids pulling vector::resize in -Oz; keeps capacity
            }
        }
    } ptrGuard{ ptrArgs, hdr.ptrArgsBase };

    if (FILAIR_UNLIKELY(!consumeWork(ctx, uint32_t(hdr.ptrCnt) + uint32_t(hdr.valCnt) + 1u))) {
        return;
    }
    const FuncRecord& callee = ctx.pkg.func(hdr.calleeId);
    const uint32_t calleeLvStart = ctx.pkg.funcLocalVarStart(hdr.calleeId);
    appendPrefixedU32(out, "_fn", hdr.calleeId);
    out.push_back('(');

    bool firstArg = true;
    uint32_t pi = 0u;
    for (uint32_t p = 0u; p < callee.paramCount && checkSize(ctx, out); ++p) {
        if (!firstArg) {
            out += ", ";
        }
        firstArg = false;
        const LocalVarDecl& param = ctx.pkg.localVar(calleeLvStart + p);
        if (param.flags == uint8_t(LVF_PARAM_VAL)) {
            if (FILAIR_UNLIKELY(param.precClass > uint8_t(PrecisionClass::Explicit16))) {
                ctx.failed = true;
                return;
            }
            emitRhsExpr(ctx, cur, param.valueTypeId, PrecisionClass(param.precClass), out,
                    /*requireExactType=*/true);
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
        } else if (param.flags >= uint8_t(LVF_PARAM_IN) &&
                param.flags <= uint8_t(LVF_PARAM_INOUT)) {
            // Always index fresh: nested ExprCall inside LVF_PARAM_VAL may reallocate ptrArgs.
            appendPrefixedU32(out, "_l", ptrArgs[hdr.ptrArgsBase + pi++]);
        } else {
            // LVF_PARAM_UC / LVF_PARAM_UC_EXT (validated by readAndValidateCallHeader).
            const uint32_t raw = ptrArgs[hdr.ptrArgsBase + pi++];
            const bool isParam = (raw & 1u) != 0u;
            const uint32_t id = raw >> 1u;
            const TypeKind vk = TypeKind(ctx.pkg.type(param.valueTypeId).kind);
            if (isParam) {
                appendPrefixedU32(out, "_l", id);
                if (vk == TypeKind::SampledImage) {
                    appendPrefixedU32(out, ", _l", id);
                    out += "Smplr";
                }
            } else {
                const GlobalRecord& gr = ctx.pkg.global(uint16_t(id));
                const uint8_t setIdx = gr.setOrBuiltIn & 0xFu;
                if (FILAIR_UNLIKELY(id >= ctx.scratch.entryIfaceMask.size() ||
                        ctx.scratch.entryIfaceMask[id] == 0u ||
                        (gr.flags & GF_HAS_BUILTIN) != 0u ||
                        (gr.flags & GF_HAS_SET_BND) == 0u ||
                        setIdx >= kMslMaxDescriptorSets ||
                        (ctx.stageSetMask & uint8_t(1u << setIdx)) == 0u)) {
                    ctx.failed = true;
                    return;
                }
                if (vk == TypeKind::SampledImage) {
                    emitGlobalAccess(ctx, id, out, false);
                    out += ", ";
                    emitGlobalAccess(ctx, id, out, true);
                } else {
                    // Bare Image -> texture field (false); bare Sampler -> Smplr field (true).
                    emitGlobalAccess(ctx, id, out, vk == TypeKind::Sampler);
                }
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    return;
                }
            }
        }
    }
    if (FILAIR_UNLIKELY(ctx.failed)) {
        return;
    }
    emitMslThreadedParams(ctx, hdr.calleeId, /*isDecl=*/false, firstArg, out);
    out.push_back(')');
    ctx.lastExprHalf = uint8_t(isHalfPrec(callee.retPrec()));
}

bool isExpr16Bit(const UirPackageView& pkg, uint16_t tyId, PrecisionClass pc) noexcept {
    if (FILAIR_UNLIKELY(!pkg.isTypePresent(tyId))) {
        return false;
    }
    const TypeRecord* er = &pkg.type(tyId);
    if (TypeKind(er->kind) == TypeKind::Vector) {
        if (FILAIR_UNLIKELY(!pkg.isTypePresent(er->subTypeId))) {
            return false;
        }
        er = &pkg.type(er->subTypeId);
    }
    const TypeKind ek = TypeKind(er->kind);
    return (ek == TypeKind::Int || ek == TypeKind::UInt || ek == TypeKind::Float) &&
            (isHalfPrec(pc) || er->widthOrDim == 16u);
}

void emitExprIntSign(MslEmitCtx& ctx, MslCursor& cur, bool wantUnsigned, bool targetIs16,
        uint8_t parentPrec, TextBuffer& out) {
    const ExprTypePrec src = inferNext(ctx, cur);
    if (FILAIR_UNLIKELY(ctx.failed)) {
        return;
    }
    const TypeRecord& sr = ctx.pkg.type(src.typeId);
    const bool isSigned = isSignedIntOrVec(ctx.pkg, src.typeId);
    const bool isUnsigned = isUnsignedIntOrVec(ctx.pkg, src.typeId);
    const bool signMismatch = wantUnsigned ? isSigned : isUnsigned;
    const bool widthMismatch = (isSigned || isUnsigned) &&
            (isExpr16Bit(ctx.pkg, src.typeId, src.prec) != targetIs16);
    if (!signMismatch && !widthMismatch) {
        emitExpr(ctx, cur, parentPrec, out);
        return;
    }
    const char* base = wantUnsigned
            ? (targetIs16 ? "ushort" : "uint")
            : (targetIs16 ? "short" : "int");
    if (TypeKind(sr.kind) == TypeKind::Vector) {
        if (FILAIR_UNLIKELY(sr.widthOrDim < 2u || sr.widthOrDim > 4u)) {
            ctx.failed = true;
            return;
        }
        appendPrefixedU32(out, base, sr.widthOrDim);
        out.push_back('(');
    } else {
        out += base;
        out.push_back('(');
    }
    emitExpr(ctx, cur, 0u, out);
    out.push_back(')');
}

void emitAccessChainSteps(MslEmitCtx& ctx, MslCursor& cur, uint16_t baseTypeId, uint32_t numIdx,
        bool isPushConstRoot, PrecisionClass finalPc, bool isLhsStore, TextBuffer& out,
        uint16_t* outFinalTy = nullptr, bool* outAlreadyCast = nullptr,
        bool* outFromExplicitStruct = nullptr) {
    if (FILAIR_UNLIKELY(ctx.failed || !ctx.pkg.isTypePresent(baseTypeId))) {
        ctx.failed = true;
        return;
    }
    uint16_t curType = baseTypeId;
    ScopedTmp chainTmp(ctx);
    if (FILAIR_UNLIKELY(ctx.failed)) {
        return;
    }
    TextBuffer& chain = chainTmp.buf;
    chain.assign(out.data(), out.size());
    out.clear();
    bool wasPacked3 = false;
    bool wasStd140MatCx2 = false;
    uint32_t pendingStd140MatArr = 0u;
    bool pendingPaddedArrElem = false;
    bool fromStruct = (TypeKind(ctx.pkg.type(baseTypeId).kind) == TypeKind::Struct);

    for (uint32_t i = 0u; i < numIdx; ++i) {
        if (FILAIR_UNLIKELY(!checkSize(ctx, chain) || !consumeWork(ctx, 1u) ||
                !ctx.pkg.isTypePresent(curType))) {
            ctx.failed = true;
            return;
        }
        const TypeRecord& ct = ctx.pkg.type(curType);
        if (TypeKind(ct.kind) == TypeKind::Struct) {
            wasPacked3 = false;
            wasStd140MatCx2 = false;
            pendingStd140MatArr = 0u;
            pendingPaddedArrElem = false;
            fromStruct = true;

            if (FILAIR_UNLIKELY(cur.opP >= cur.opEnd)) {
                ctx.failed = true;
                return;
            }
            const IrOp idxOp = IrOp(*cur.opP++);
            if (FILAIR_UNLIKELY(idxOp != IrOp::ExprConst)) {
                ctx.failed = true;
                return;
            }
            const uint32_t raw = readOpnd(ctx, cur);
            uint32_t fIdx = 0u;
            if (FILAIR_UNLIKELY(ctx.failed || !readValidatedStructFieldIdx(
                    ctx.pkg, ctx.scratch.evalWords.data(), ctx.scratch.isSpecConst.data(),
                    raw, ct.rowsOrFmt, fIdx))) {
                ctx.failed = true;
                return;
            }
            const StructFieldRecord& fr = ctx.pkg.field(ct.subTypeId + fIdx);

            if (i == 0u && isPushConstRoot) {
                appendStructField(ctx, '.', curType, fIdx, fr.stride, chain);
            } else if (fr.flags & FF_BUILTIN_POS) {
                chain.assign("out.gl_Position");
            } else if (fr.flags & FF_BUILTIN_PTSZ) {
                ctx.emittedPointSize = true;
                chain.assign("out.gl_PointSize");
            } else if (fr.flags & FF_BUILTIN_CLIP) {
                ctx.emittedClipDistance = true;
                chain.assign("out.gl_ClipDistance");
            } else {
                appendStructField(ctx, '.', curType, fIdx, fr.stride, chain);
            }

            if (isFieldPackedVec3(ctx, curType, fIdx)) {
                wasPacked3 = true;
            } else {
                uint32_t cols = 0u;
                uint32_t arrLen = 0u;
                if (isFieldStd140MatCx2(ctx, curType, fIdx, &cols, &arrLen)) {
                    if (arrLen > 0u) {
                        pendingStd140MatArr = cols;
                    } else {
                        wasStd140MatCx2 = true;
                    }
                } else if (isFieldPaddedStd140Array(ctx, curType, fIdx)) {
                    pendingPaddedArrElem = true;
                } else if (FILAIR_UNLIKELY(ctx.failed)) {
                    return;
                }
            }
            curType = fr.fieldTypeId;
        } else {
            wasPacked3 = false;
            chain.push_back('[');
            emitExpr(ctx, cur, 0u, chain);
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
            chain.push_back(']');
            if (pendingPaddedArrElem) {
                chain += ".data";
                pendingPaddedArrElem = false;
            } else if (pendingStd140MatArr > 0u) {
                pendingStd140MatArr = 0u;
                wasStd140MatCx2 = true;
            } else if (wasStd140MatCx2) {
                chain += ".data";
                wasStd140MatCx2 = false;
            }
            if (TypeKind(ct.kind) == TypeKind::Vector ||
                    TypeKind(ct.kind) == TypeKind::Matrix ||
                    TypeKind(ct.kind) == TypeKind::Array ||
                    TypeKind(ct.kind) == TypeKind::RuntimeArray) {
                curType = ct.subTypeId;
            } else {
                ctx.failed = true;
                return;
            }
        }
    }

    if (FILAIR_UNLIKELY(!checkSize(ctx, chain))) {
        return;
    }
    bool alreadyCast = false;
    if (isLhsStore) {
        out += chain;
    } else {
        alreadyCast = emitStd140Unpack(ctx, curType, finalPc, wasPacked3, wasStd140MatCx2,
                pendingPaddedArrElem, pendingStd140MatArr, false, chain, out);
    }
    if (outFinalTy) {
        *outFinalTy = curType;
    }
    if (outAlreadyCast) {
        *outAlreadyCast = alreadyCast;
    }
    if (outFromExplicitStruct) {
        *outFromExplicitStruct = fromStruct;
    }
}

const TextBuffer* readTexExtra(MslEmitCtx& ctx, MslCursor& cur, ScopedTmpGroup& tmps,
        bool cond, uint32_t& consumed, uint32_t extraCount) {
    if (!cond || consumed >= extraCount) {
        return nullptr;
    }
    TextBuffer& s = tmps.push();
    emitExpr(ctx, cur, 0u, s);
    ++consumed;
    return &s;
}

void emitMaybeCastChain(MslEmitCtx& ctx, uint16_t resTy, PrecisionClass srcPc,
        PrecisionClass resPc, bool alreadyCast, const TextBuffer& chain, TextBuffer& out) {
    if (FILAIR_UNLIKELY(ctx.failed || combinedExceedsCap(out.size(), chain.size()))) {
        ctx.failed = true;
        return;
    }
    if (!alreadyCast && ctx.pkg.isTypePresent(resTy) &&
            (isExpr16Bit(ctx.pkg, resTy, srcPc) != isExpr16Bit(ctx.pkg, resTy, resPc)) &&
            TypeKind(ctx.pkg.type(resTy).kind) != TypeKind::Struct &&
            TypeKind(ctx.pkg.type(resTy).kind) != TypeKind::Array) {
        emitCastToType(ctx, resTy, resPc, chain, out);
    } else {
        out += chain;
    }
}

void emitExpr(MslEmitCtx& ctx, MslCursor& cur, uint8_t parentPrec, TextBuffer& out) {
    if (FILAIR_UNLIKELY(!checkSize(ctx, out) || ctx.exprDepth >= kMaxExprDepth ||
            cur.opP >= cur.opEnd)) {
        ctx.failed = true;
        return;
    }
    ScopedDepth depthGuard(ctx.exprDepth);
    ScopedHalfOut outHalf{ ctx.lastExprHalf };
    const IrOp op = IrOp(*cur.opP++);
    switch (op) {
        case IrOp::ExprLocalLet: {
            const uint32_t dist = readOpnd(ctx, cur);
            if (FILAIR_UNLIKELY(dist >= ctx.scratch.letIds.size())) {
                ctx.failed = true;
                return;
            }
            const size_t slot = ctx.scratch.letIds.size() - 1u - dist;
            const uint32_t id = ctx.scratch.letIds[slot];
            appendPrefixedU32(out, "_t", id);
            outHalf.val = uint8_t(isHalfPrec(PrecisionClass(ctx.scratch.letTypePrecs[slot] & 3u)));
            return;
        }
        case IrOp::ExprConst: {
            const uint32_t raw = readOpnd(ctx, cur);
            const uint32_t cIdx = raw >> 1u;
            if (FILAIR_UNLIKELY(cIdx >= ctx.pkg.constCount() ||
                    !ctx.pkg.isConstPresent(uint16_t(cIdx)))) {
                ctx.failed = true;
                return;
            }
            const PrecisionClass pc =
                    (raw & 1u) ? PrecisionClass::RelaxedHalf16 : PrecisionClass::High32;
            emitConstExpr(ctx, uint16_t(cIdx), pc, parentPrec, out);
            outHalf.val = ctx.scratch.isSpecConst[cIdx] ? 0u : uint8_t(isHalfPrec(pc));
            return;
        }
        case IrOp::ExprLoadLocal:
        case IrOp::ExprLoadGlobal: {
            const bool isLocal = (op == IrOp::ExprLoadLocal);
            const uint32_t raw = readOpnd(ctx, cur);
            const uint32_t idx = raw >> 2u;
            const PrecisionClass resPc = PrecisionClass(raw & 3u);
            uint16_t resTy = TYPE_VOID;
            PrecisionClass varPc = PrecisionClass::High32;
            bool globAlways32 = false;
            if (isLocal) {
                if (FILAIR_UNLIKELY(idx >= ctx.fn->localVarCount)) {
                    ctx.failed = true;
                    return;
                }
                const LocalVarDecl& lvd = ctx.pkg.localVar(ctx.fnLvStart + idx);
                if (FILAIR_UNLIKELY(!isReadableLocalFlag(lvd.flags))) {
                    ctx.failed = true;
                    return;
                }
                resTy = lvd.valueTypeId;
                varPc = PrecisionClass(lvd.precClass);
            } else {
                if (FILAIR_UNLIKELY(idx >= ctx.pkg.globalCount() ||
                        !ctx.pkg.isGlobalPresent(uint16_t(idx)))) {
                    ctx.failed = true;
                    return;
                }
                const GlobalRecord& gr = ctx.pkg.global(uint16_t(idx));
                resTy = gr.valueTypeId;
                varPc = PrecisionClass(gr.precClass);
                if (FILAIR_UNLIKELY(!ctx.pkg.isTypePresent(resTy))) {
                    ctx.failed = true;
                    return;
                }
                const auto sc = spv::StorageClass(gr.storageClass);
                if ((gr.flags & GF_HAS_BUILTIN) != 0u &&
                        spv::BuiltIn(gr.builtIn()) == spv::BuiltIn::SampleMask &&
                        sc == spv::StorageClass::Input) {
                    if (FILAIR_UNLIKELY(!checkCalleeGlobalAllowed(ctx, idx))) {
                        return;
                    }
                    emitMslType(ctx, resTy, resPc, out);
                    out += "{ int(gl_SampleMaskIn) }";
                    outHalf.val = uint8_t(isHalfPrec(resPc));
                    return;
                }
                globAlways32 = (gr.flags & GF_HAS_BUILTIN) != 0u ||
                        sc == spv::StorageClass::Uniform ||
                        sc == spv::StorageClass::StorageBuffer ||
                        sc == spv::StorageClass::PushConstant;
            }
            const TypeKind rk = TypeKind(ctx.pkg.type(resTy).kind);
            const bool needCast = (isHalfPrec(resPc) != isHalfPrec(varPc)) &&
                    rk != TypeKind::Struct && rk != TypeKind::Array;
            if (needCast) {
                emitCastOpen(ctx, resTy, resPc, out);
            }
            if (isLocal) {
                appendPrefixedU32(out, "_l", idx);
            } else {
                emitGlobalAccess(ctx, idx, out);
            }
            if (needCast) {
                out.push_back(')');
            }
            outHalf.val = globAlways32 ? 0u : uint8_t(isHalfPrec(varPc));
            return;
        }
        case IrOp::ExprLoadChainLocal:
        case IrOp::ExprLoadChainGlobal: {
            const bool isLocal = (op == IrOp::ExprLoadChainLocal);
            const uint32_t idx = readOpnd(ctx, cur);
            const uint32_t np = readOpnd(ctx, cur);
            const uint32_t numIdx = np >> 2u;
            const PrecisionClass resPc = PrecisionClass(np & 3u);
            uint16_t baseTy = TYPE_VOID;
            PrecisionClass varPc = PrecisionClass::High32;
            bool isPush = false;
            bool storageAlways32 = false;
            ScopedTmp chainTmp(ctx);
            TextBuffer& chain = chainTmp.buf;
            if (isLocal) {
                if (FILAIR_UNLIKELY(idx >= ctx.fn->localVarCount)) {
                    ctx.failed = true;
                    return;
                }
                const LocalVarDecl& lvd = ctx.pkg.localVar(ctx.fnLvStart + idx);
                if (FILAIR_UNLIKELY(!isChainLoadableLocalFlag(lvd.flags))) {
                    ctx.failed = true;
                    return;
                }
                baseTy = lvd.valueTypeId;
                varPc = PrecisionClass(lvd.precClass);
                appendPrefixedU32(chain, "_l", idx);
            } else {
                if (FILAIR_UNLIKELY(idx >= ctx.pkg.globalCount() ||
                        !ctx.pkg.isGlobalPresent(uint16_t(idx)))) {
                    ctx.failed = true;
                    return;
                }
                const GlobalRecord& gr = ctx.pkg.global(uint16_t(idx));
                if ((gr.flags & GF_HAS_BUILTIN) != 0u &&
                        spv::BuiltIn(gr.builtIn()) == spv::BuiltIn::SampleMask &&
                        spv::StorageClass(gr.storageClass) == spv::StorageClass::Input) {
                    if (FILAIR_UNLIKELY(!checkCalleeGlobalAllowed(ctx, idx))) {
                        return;
                    }
                    for (uint32_t k = 0u; k < numIdx; ++k) {
                        if (FILAIR_UNLIKELY(!skipExprChecked(ctx, cur))) {
                            return;
                        }
                    }
                    emitMslType(ctx, TYPE_INT, resPc, out);
                    out += "(gl_SampleMaskIn)";
                    return;
                }
                baseTy = gr.valueTypeId;
                varPc = PrecisionClass(gr.precClass);
                isPush = (idx == ctx.pushConstGlobalIdx);
                const auto sc = spv::StorageClass(gr.storageClass);
                storageAlways32 = (sc == spv::StorageClass::Uniform ||
                        sc == spv::StorageClass::StorageBuffer ||
                        sc == spv::StorageClass::PushConstant);
                emitGlobalAccess(ctx, idx, chain);
            }
            uint16_t resTy = baseTy;
            bool alreadyCast = false;
            bool fromStruct = false;
            emitAccessChainSteps(ctx, cur, baseTy, numIdx, isPush, resPc, false,
                    chain, &resTy, &alreadyCast, &fromStruct);
            const PrecisionClass srcPc = (fromStruct || storageAlways32)
                    ? PrecisionClass::High32 : varPc;
            emitMaybeCastChain(ctx, resTy, srcPc, resPc, alreadyCast, chain, out);
            const bool chainAlways32 = fromStruct || storageAlways32 ||
                    (!isLocal && (ctx.pkg.global(uint16_t(idx)).flags & GF_HAS_BUILTIN) != 0u);
            outHalf.val = uint8_t(isHalfPrec(alreadyCast ? resPc
                    : (chainAlways32 ? PrecisionClass::High32 : varPc)));
            return;
        }
        case IrOp::ExprWidthCast: {
            uint16_t resTy = 0u;
            PrecisionClass dstPc = PrecisionClass::High32;
            if (FILAIR_UNLIKELY(!readTypeTag(ctx, cur, resTy, dstPc) ||
                    TypeKind(ctx.pkg.type(resTy).kind) == TypeKind::Array)) {
                ctx.failed = true;
                return;
            }
            emitCastOpen(ctx, resTy, dstPc, out);
            emitExpr(ctx, cur, 0u, out);
            out.push_back(')');
            return;
        }
        case IrOp::ExprConstruct: {
            uint16_t resTy = 0u;
            PrecisionClass resPc = PrecisionClass::High32;
            if (FILAIR_UNLIKELY(!readTypeTag(ctx, cur, resTy, resPc))) {
                return;
            }
            const uint32_t arity = readOpnd(ctx, cur);
            const TypeRecord& tr = ctx.pkg.type(resTy);
            const bool braceInit =
                    (TypeKind(tr.kind) == TypeKind::Array || TypeKind(tr.kind) == TypeKind::Struct);
            emitMslType(ctx, resTy, resPc, out);
            out += braceInit ? "{ " : "(";
            for (uint32_t i = 0u; i < arity; ++i) {
                if (FILAIR_UNLIKELY(!checkSize(ctx, out))) {
                    return;
                }
                if (i > 0u) {
                    out += ", ";
                }
                emitExpr(ctx, cur, 0u, out);
                if (TypeKind(tr.kind) == TypeKind::Array) {
                    checkEmittedArrayPrec(ctx, tr.subTypeId, resPc, ctx.lastExprHalf);
                } else if (TypeKind(tr.kind) == TypeKind::Struct && i < tr.rowsOrFmt) {
                    checkEmittedArrayPrec(ctx, ctx.pkg.field(tr.subTypeId + i).fieldTypeId,
                            PrecisionClass::High32, ctx.lastExprHalf);
                }
            }
            out += braceInit ? " }" : ")";
            outHalf.val = uint8_t(isHalfPrec(resPc));
            return;
        }
        case IrOp::ExprExtract: {
            const uint32_t np = readOpnd(ctx, cur);
            const uint32_t numLit = np >> 2u;
            const PrecisionClass resPc = PrecisionClass(np & 3u);
            if (FILAIR_UNLIKELY(numLit < 1u || numLit > 8u)) {
                ctx.failed = true;
                return;
            }
            uint32_t lits[8];
            for (uint32_t i = 0u; i < numLit; ++i) {
                lits[i] = readOpnd(ctx, cur);
            }

            uint16_t curTy = inferNext(ctx, cur).typeId;
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
            ScopedTmp chainTmp(ctx);
            TextBuffer& chain = chainTmp.buf;
            emitExpr(ctx, cur, 14u, chain);
            uint8_t baseHalf = ctx.lastExprHalf;
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }

            bool wasPacked3 = false;
            bool wasStd140MatCx2 = false;
            uint32_t pendingStd140MatArr = 0u;
            bool pendingPaddedArrElem = false;
            bool fromExplicitStruct = isExplicitLayoutStruct(ctx.pkg, curTy);

            for (uint32_t i = 0u; i < numLit; ++i) {
                if (FILAIR_UNLIKELY(!checkSize(ctx, chain))) {
                    return;
                }
                const uint16_t nextTy = stepCompositeLitIndex(ctx.pkg, curTy, lits[i],
                        ctx.scratch.evalWords.data(), ctx.scratch.isSpecConst.data());
                if (FILAIR_UNLIKELY(nextTy == TYPE_VOID)) {
                    ctx.failed = true;
                    return;
                }
                const TypeRecord& ct = ctx.pkg.type(curTy);
                if (TypeKind(ct.kind) == TypeKind::Struct) {
                    wasPacked3 = false;
                    wasStd140MatCx2 = false;
                    pendingStd140MatArr = 0u;
                    pendingPaddedArrElem = false;
                    baseHalf = 0u;
                    fromExplicitStruct = isExplicitLayoutStruct(ctx.pkg, curTy);
                    const uint32_t fIdx = lits[i];
                    const StructFieldRecord& fr = ctx.pkg.field(ct.subTypeId + fIdx);
                    appendStructField(ctx, '.', curTy, fIdx, fr.stride, chain);
                    if (isFieldPackedVec3(ctx, curTy, fIdx)) {
                        wasPacked3 = true;
                    } else {
                        uint32_t cols = 0u;
                        uint32_t arrLen = 0u;
                        if (isFieldStd140MatCx2(ctx, curTy, fIdx, &cols, &arrLen)) {
                            if (arrLen > 0u) {
                                pendingStd140MatArr = cols;
                            } else {
                                wasStd140MatCx2 = true;
                            }
                        } else if (isFieldPaddedStd140Array(ctx, curTy, fIdx)) {
                            pendingPaddedArrElem = true;
                        } else if (FILAIR_UNLIKELY(ctx.failed)) {
                            return;
                        }
                    }
                } else if (TypeKind(ct.kind) == TypeKind::Vector) {
                    wasPacked3 = false;
                    chain.push_back('.');
                    chain.push_back(kSwz[lits[i]]);
                } else {
                    wasPacked3 = false;
                    chain.push_back('[');
                    appendU32(chain, lits[i]);
                    chain.push_back(']');
                    if (pendingPaddedArrElem) {
                        chain += ".data";
                        pendingPaddedArrElem = false;
                    } else if (pendingStd140MatArr > 0u) {
                        pendingStd140MatArr = 0u;
                        wasStd140MatCx2 = true;
                    } else if (wasStd140MatCx2) {
                        chain += ".data";
                        wasStd140MatCx2 = false;
                    }
                }
                curTy = nextTy;
            }

            if (FILAIR_UNLIKELY(combinedExceedsCap(out.size(), chain.size()))) {
                ctx.failed = true;
                return;
            }
            const bool unpacked = emitStd140Unpack(ctx, curTy, resPc, wasPacked3, wasStd140MatCx2,
                    pendingPaddedArrElem, pendingStd140MatArr, fromExplicitStruct, chain, out);
            outHalf.val = unpacked ? uint8_t(isHalfPrec(resPc)) : baseHalf;
            return;
        }
        case IrOp::ExprInsert: {
            uint16_t resTy = 0u;
            PrecisionClass resPc = PrecisionClass::High32;
            if (FILAIR_UNLIKELY(!readTypeTag(ctx, cur, resTy, resPc))) {
                return;
            }
            const uint32_t numLit = readOpnd(ctx, cur);
            if (FILAIR_UNLIKELY(numLit < 1u || numLit > 8u)) {
                ctx.failed = true;
                return;
            }
            uint32_t lits[8];
            for (uint32_t i = 0u; i < numLit; ++i) {
                lits[i] = readOpnd(ctx, cur);
            }
            const PrecisionClass valPc = inferNext(ctx, cur).prec;
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
            ScopedTmp valTmp(ctx);
            ScopedTmp compTmp(ctx);
            TextBuffer& valS = valTmp.buf;
            TextBuffer& compS = compTmp.buf;
            emitExpr(ctx, cur, 0u, valS);
            const uint8_t valHalf = ctx.lastExprHalf;
            emitExpr(ctx, cur, 14u, compS);
            const uint8_t compHalf = ctx.lastExprHalf;
            if (FILAIR_UNLIKELY(ctx.failed || valS.size() > MAX_REHYDRATED_SHADER_SIZE ||
                    compS.size() > MAX_REHYDRATED_SHADER_SIZE)) {
                ctx.failed = true;
                return;
            }

            auto emitInsertRec = [&](auto& self, uint16_t curTy, PrecisionClass curPc,
                    uint8_t curCompHalf, const TextBuffer& prefix, uint32_t depth) -> void {
                if (FILAIR_UNLIKELY(!checkSize(ctx, out) || !ctx.pkg.isTypePresent(curTy))) {
                    ctx.failed = true;
                    return;
                }
                if (depth == numLit) {
                    if (FILAIR_UNLIKELY(combinedExceedsCap(out.size(), valS.size()))) {
                        ctx.failed = true;
                        return;
                    }
                    if (!checkEmittedArrayPrec(ctx, curTy, curPc, valHalf)) {
                        return;
                    }
                    const TypeRecord& ltr = ctx.pkg.type(curTy);
                    if (isHalfPrec(valPc) != isHalfPrec(curPc) &&
                            TypeKind(ltr.kind) != TypeKind::Struct &&
                            TypeKind(ltr.kind) != TypeKind::Array) {
                        emitCastToType(ctx, curTy, curPc, valS, out);
                    } else {
                        out += valS;
                    }
                    return;
                }
                const uint32_t lit = lits[depth];
                const TypeRecord& tr = ctx.pkg.type(curTy);
                const TypeKind tk = TypeKind(tr.kind);
                const bool braceInit = (tk == TypeKind::Struct || tk == TypeKind::Array);
                emitMslType(ctx, curTy, curPc, out);
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    return;
                }
                out += braceInit ? "{ " : "(";
                uint32_t count = 0u;
                if (tk == TypeKind::Vector || tk == TypeKind::Matrix) {
                    if (FILAIR_UNLIKELY(tr.widthOrDim < 2u || tr.widthOrDim > 4u)) {
                        ctx.failed = true;
                        return;
                    }
                    count = tr.widthOrDim;
                } else if (tk == TypeKind::Struct) {
                    count = tr.rowsOrFmt;
                } else if (tk == TypeKind::Array) {
                    if (FILAIR_UNLIKELY(tr.countOrNameId >= ctx.scratch.evalWords.size())) {
                        ctx.failed = true;
                        return;
                    }
                    count = ctx.scratch.evalWords[tr.countOrNameId];
                    if (count == 0u) {
                        count = 1u;
                    }
                    if (FILAIR_UNLIKELY(count > MAX_REHYDRATED_SHADER_SIZE / 4u)) {
                        ctx.failed = true;
                        return;
                    }
                } else {
                    ctx.failed = true;
                    return;
                }
                if (FILAIR_UNLIKELY(lit >= count || (count >= 2u &&
                        !mulFitsBudget(prefix.size(), count - 1u, out.size())))) {
                    ctx.failed = true;
                    return;
                }
                for (uint32_t c = 0u; c < count; ++c) {
                    if (FILAIR_UNLIKELY(!checkSize(ctx, out))) {
                        return;
                    }
                    if (c > 0u) {
                        out += ", ";
                    }
                    ScopedTmp subTmp(ctx);
                    if (FILAIR_UNLIKELY(ctx.failed)) {
                        return;
                    }
                    TextBuffer& dst = (c == lit) ? subTmp.buf : out;
                    dst += prefix;
                    if (tk == TypeKind::Vector) {
                        dst.push_back('.');
                        dst.push_back(kSwz[c]);
                    } else if (tk == TypeKind::Struct) {
                        appendStructField(ctx, '.', curTy, c,
                                ctx.pkg.field(tr.subTypeId + c).stride, dst);
                    } else {
                        dst.push_back('[');
                        appendU32(dst, c);
                        dst.push_back(']');
                    }
                    if (c == lit) {
                        const uint16_t subTy = (tk == TypeKind::Struct)
                                ? ctx.pkg.field(tr.subTypeId + c).fieldTypeId : tr.subTypeId;
                        const PrecisionClass subPc =
                                (tk == TypeKind::Struct) ? PrecisionClass::High32 : curPc;
                        const uint8_t subCompHalf = (tk == TypeKind::Struct) ? 0u : curCompHalf;
                        if (FILAIR_UNLIKELY(!checkSize(ctx, dst))) {
                            return;
                        }
                        self(self, subTy, subPc, subCompHalf, dst, depth + 1u);
                    } else if (tk == TypeKind::Array &&
                            !checkEmittedArrayPrec(ctx, curTy, curPc, curCompHalf)) {
                        return;
                    }
                }
                out += braceInit ? " }" : ")";
            };
            emitInsertRec(emitInsertRec, resTy, resPc, compHalf, compS, 0u);
            outHalf.val = uint8_t(isHalfPrec(resPc));
            return;
        }
        case IrOp::ExprSwizzle: {
            const uint32_t lf = readOpnd(ctx, cur);
            const uint8_t maskLen = uint8_t(lf & 0x07u);
            const PrecisionClass resPc = PrecisionClass((lf >> 3u) & 3u);
            const bool sameVec = (lf & 0x20u) != 0u;
            if (FILAIR_UNLIKELY(maskLen < 1u || maskLen > 4u)) {
                ctx.failed = true;
                return;
            }
            uint32_t mask[4];
            if (sameVec) {
                const uint32_t packed = readOpnd(ctx, cur);
                for (uint32_t i = 0u; i < maskLen; ++i) {
                    mask[i] = (packed >> (i * 2u)) & 3u;
                }
            } else {
                for (uint32_t i = 0u; i < maskLen; ++i) {
                    mask[i] = readOpnd(ctx, cur);
                }
            }
            const ExprTypePrec v1Tp = inferNext(ctx, cur);
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
            if (sameVec) {
                if (FILAIR_UNLIKELY(!validateSwizzle(
                        ctx.pkg, v1Tp.typeId, TYPE_VOID, true, mask, maskLen))) {
                    ctx.failed = true;
                    return;
                }
                emitExpr(ctx, cur, 14u, out);
                out.push_back('.');
                for (uint32_t i = 0u; i < maskLen; ++i) {
                    out.push_back(kSwz[mask[i]]);
                }
            } else {
                ScopedTmp v1Tmp(ctx);
                ScopedTmp v2Tmp(ctx);
                emitExpr(ctx, cur, 14u, v1Tmp.buf);
                const uint16_t v2Ty = inferNext(ctx, cur).typeId;
                uint16_t elemTy = TYPE_VOID;
                uint32_t v1Len = 0u;
                if (FILAIR_UNLIKELY(ctx.failed || !validateSwizzle(ctx.pkg, v1Tp.typeId, v2Ty,
                        false, mask, maskLen, &elemTy, &v1Len))) {
                    ctx.failed = true;
                    return;
                }
                emitExpr(ctx, cur, 14u, v2Tmp.buf);
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    return;
                }
                size_t addSz = 0u;
                for (uint32_t i = 0u; i < maskLen; ++i) {
                    const uint32_t m = mask[i];
                    if (m != 0xFFFFFFFFu && FILAIR_UNLIKELY(!addFitsBudget(addSz,
                            (m < v1Len) ? v1Tmp.buf.size() : v2Tmp.buf.size()))) {
                        ctx.failed = true;
                        return;
                    }
                }
                if (FILAIR_UNLIKELY(combinedExceedsCap(out.size(), addSz))) {
                    ctx.failed = true;
                    return;
                }
                const PrecisionClass effPc =
                        (v1Tp.prec == PrecisionClass::Explicit16 && !isHalfPrec(resPc))
                                ? PrecisionClass::Explicit16 : resPc;
                if (maskLen == 1u) {
                    emitMslType(ctx, elemTy, effPc, out);
                } else {
                    emitMslVecTypeName(ctx, ctx.pkg.type(elemTy), maskLen, effPc, out);
                }
                out.push_back('(');
                for (uint32_t i = 0u; i < maskLen; ++i) {
                    if (FILAIR_UNLIKELY(!checkSize(ctx, out))) {
                        return;
                    }
                    if (i > 0u) {
                        out += ", ";
                    }
                    const uint32_t m = mask[i];
                    if (m == 0xFFFFFFFFu) {
                        out.push_back('0');
                    } else if (m < v1Len) {
                        out += v1Tmp.buf;
                        out.push_back('.');
                        out.push_back(kSwz[m]);
                    } else {
                        out += v2Tmp.buf;
                        out.push_back('.');
                        out.push_back(kSwz[m - v1Len]);
                    }
                }
                out.push_back(')');
            }
            return;
        }
        case IrOp::ExprVecDynExtract: {
            (void)readOpnd(ctx, cur);
            emitExpr(ctx, cur, 14u, out);
            out.push_back('[');
            emitExpr(ctx, cur, 0u, out);
            out.push_back(']');
            return;
        }
        case IrOp::ExprVecDynInsert: {
            const PrecisionClass resPc = PrecisionClass(readOpnd(ctx, cur) & 3u);
            const ExprTypePrec vTp = inferNext(ctx, cur);
            const uint16_t resTy = vTp.typeId;
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
            const TypeRecord& tr = ctx.pkg.type(resTy);
            if (FILAIR_UNLIKELY(TypeKind(tr.kind) != TypeKind::Vector ||
                    tr.widthOrDim < 2u || tr.widthOrDim > 4u)) {
                ctx.failed = true;
                return;
            }
            ScopedTmp vTmp(ctx);
            ScopedTmp valTmp(ctx);
            ScopedTmp idxTmp(ctx);
            emitExpr(ctx, cur, 14u, vTmp.buf);
            emitExpr(ctx, cur, 2u, valTmp.buf);
            emitExpr(ctx, cur, 0u, idxTmp.buf);
            size_t perComp = 0u;
            if (FILAIR_UNLIKELY(ctx.failed ||
                    !addFitsBudget(perComp, vTmp.buf.size()) ||
                    !addFitsBudget(perComp, valTmp.buf.size()) ||
                    !addFitsBudget(perComp, idxTmp.buf.size()) ||
                    !mulFitsBudget(perComp, uint32_t(tr.widthOrDim), out.size()))) {
                ctx.failed = true;
                return;
            }
            const PrecisionClass effPc = (vTp.prec == PrecisionClass::Explicit16)
                    ? PrecisionClass::Explicit16 : resPc;
            emitMslType(ctx, resTy, effPc, out);
            out.push_back('(');
            for (uint32_t c = 0u; c < tr.widthOrDim; ++c) {
                if (FILAIR_UNLIKELY(!checkSize(ctx, out))) {
                    return;
                }
                if (c > 0u) {
                    out += ", ";
                }
                out += "(int(";
                out += idxTmp.buf;
                out += ") == ";
                appendU32(out, c);
                out += ") ? ";
                out += valTmp.buf;
                out += " : ";
                out += vTmp.buf;
                out.push_back('.');
                out.push_back(kSwz[c]);
            }
            out.push_back(')');
            return;
        }
        case IrOp::ExprSpvUnary: {
            const uint32_t rawOp = readOpnd(ctx, cur);
            const uint32_t uOp = rawOp >> 2u;
            PrecisionClass resPc = PrecisionClass(rawOp & 3u);
            if (FILAIR_UNLIKELY(uOp >= UOP_COUNT)) {
                ctx.failed = true;
                return;
            }
            uint16_t resTy = 0u;
            if (opNeedsExplicitTag(IrOp::ExprSpvUnary, uOp)) {
                if (FILAIR_UNLIKELY(!readTypeTag(ctx, cur, resTy, resPc))) {
                    return;
                }
            }
            const UnaryOpInfo& info = kUnaryOpTable[uOp];
            const char* fnNm = info.mslName ? info.mslName : info.glslName;
            if (fnNm != nullptr) {
                out += fnNm;
                out.push_back('(');
                if (uOp == UOP_BIT_REVERSE) {
                    emitExprIntSign(ctx, cur, isUnsignedIntOrVec(ctx.pkg, resTy),
                            isExpr16Bit(ctx.pkg, resTy, resPc), 0u, out);
                } else {
                    emitExpr(ctx, cur, 0u, out);
                }
                out.push_back(')');
                return;
            }
            switch (UirUnaryOp(uOp)) {
                case UOP_SNEGATE:
                case UOP_FNEGATE:
                case UOP_LOGICAL_NOT:
                case UOP_BIT_NOT: {
                    const bool isSneg = (uOp == UOP_SNEGATE);
                    const bool isBnot = (uOp == UOP_BIT_NOT);
                    const bool resUns = (isSneg || isBnot) && isUnsignedIntOrVec(ctx.pkg, resTy);
                    const bool castWrap = isSneg && resUns;
                    const bool wrap = !castWrap && (12u < parentPrec);
                    if (castWrap) {
                        emitMslType(ctx, resTy, resPc, out);
                        out.push_back('(');
                    } else if (wrap) {
                        out.push_back('(');
                    }
                    out.push_back((uOp == UOP_LOGICAL_NOT) ? '!' : (isBnot ? '~' : '-'));
                    if (isSneg || isBnot) {
                        emitExprIntSign(ctx, cur, isBnot && resUns,
                                isExpr16Bit(ctx.pkg, resTy, resPc), 13u, out);
                    } else {
                        emitExpr(ctx, cur, 13u, out);
                    }
                    if (castWrap || wrap) {
                        out.push_back(')');
                    }
                    return;
                }
                case UOP_BIT_COUNT:
                    emitMslType(ctx, resTy, resPc, out);
                    out += "(popcount(";
                    emitExpr(ctx, cur, 0u, out);
                    out += "))";
                    return;
                case UOP_BITCAST:
                    out += "as_type<";
                    emitMslType(ctx, resTy, resPc, out);
                    out += ">(";
                    emitExpr(ctx, cur, 0u, out);
                    out.push_back(')');
                    return;
                case UOP_QUANTIZE_F16: {
                    const uint16_t aTy = inferNext(ctx, cur).typeId;
                    if (FILAIR_UNLIKELY(ctx.failed)) {
                        return;
                    }
                    const TypeRecord& tr = ctx.pkg.type(aTy);
                    if (TypeKind(tr.kind) == TypeKind::Vector) {
                        if (FILAIR_UNLIKELY(tr.widthOrDim < 2u || tr.widthOrDim > 4u)) {
                            ctx.failed = true;
                            return;
                        }
                        appendPrefixedU32(out, "float", tr.widthOrDim);
                        out.push_back('(');
                        appendPrefixedU32(out, "half", tr.widthOrDim);
                        out.push_back('(');
                    } else {
                        out += "float(half(";
                    }
                    emitExpr(ctx, cur, 0u, out);
                    out += "))";
                    return;
                }
                case UOP_COPY_OBJECT:
                    if (FILAIR_UNLIKELY(!consumeWork(ctx, 1u))) {
                        return;
                    }
                    emitExpr(ctx, cur, parentPrec, out);
                    outHalf.val = ctx.lastExprHalf;
                    return;
                case UOP_CONV_F_TO_U:
                case UOP_CONV_F_TO_S:
                case UOP_CONV_S_TO_F:
                case UOP_CONV_U_TO_F:
                case UOP_SCONVERT:
                case UOP_UCONVERT:
                case UOP_FCONVERT:
                    emitMslType(ctx, resTy, resPc, out);
                    out.push_back('(');
                    emitExpr(ctx, cur, 0u, out);
                    out.push_back(')');
                    return;
                default:
                    ctx.failed = true;
                    return;
            }
        }
        case IrOp::ExprSpvBinary: {
            const uint32_t rawOp = readOpnd(ctx, cur);
            const uint32_t bOp = rawOp >> 2u;
            PrecisionClass resPc = PrecisionClass(rawOp & 3u);
            if (FILAIR_UNLIKELY(bOp >= BOP_COUNT)) {
                ctx.failed = true;
                return;
            }
            uint16_t resTy = 0u;
            if (opNeedsExplicitTag(IrOp::ExprSpvBinary, bOp)) {
                if (FILAIR_UNLIKELY(!readTypeTag(ctx, cur, resTy, resPc))) {
                    return;
                }
            }
            const BinaryOpInfo& info = kBinaryOpTable[bOp];

            if (info.flags & BOF_SPECIAL) {
                if (bOp == BOP_DOT || bOp == BOP_FREM) {
                    out += (bOp == BOP_DOT) ? "dot(" : "fmod(";
                    emitExpr(ctx, cur, 0u, out);
                    out += ", ";
                    emitExpr(ctx, cur, 0u, out);
                    out.push_back(')');
                    return;
                }
                if (bOp == BOP_OUTER_PROD) {
                    const TypeRecord& mtr = ctx.pkg.type(resTy);
                    if (FILAIR_UNLIKELY(TypeKind(mtr.kind) != TypeKind::Matrix ||
                            mtr.widthOrDim < 2u || mtr.widthOrDim > 4u)) {
                        ctx.failed = true;
                        return;
                    }
                    ScopedTmp aTmp(ctx);
                    ScopedTmp bTmp(ctx);
                    emitExpr(ctx, cur, 11u, aTmp.buf);
                    emitExpr(ctx, cur, 14u, bTmp.buf);
                    size_t perCol = 0u;
                    if (FILAIR_UNLIKELY(ctx.failed ||
                            !addFitsBudget(perCol, aTmp.buf.size()) ||
                            !addFitsBudget(perCol, bTmp.buf.size()) ||
                            !mulFitsBudget(perCol, uint32_t(mtr.widthOrDim), out.size()))) {
                        ctx.failed = true;
                        return;
                    }
                    emitMslType(ctx, resTy, resPc, out);
                    out.push_back('(');
                    for (uint32_t c = 0u; c < mtr.widthOrDim; ++c) {
                        if (c > 0u) {
                            out += ", ";
                        }
                        out += aTmp.buf;
                        out += " * ";
                        out += bTmp.buf;
                        out.push_back('.');
                        out.push_back(kSwz[c]);
                    }
                    out.push_back(')');
                    return;
                }
                if (bOp == BOP_FMOD) {
                    ScopedTmp xTmp(ctx);
                    ScopedTmp yTmp(ctx);
                    emitExpr(ctx, cur, 11u, xTmp.buf);
                    emitExpr(ctx, cur, 12u, yTmp.buf);
                    size_t pairSz = 0u;
                    if (FILAIR_UNLIKELY(ctx.failed ||
                            !addFitsBudget(pairSz, xTmp.buf.size()) ||
                            !addFitsBudget(pairSz, yTmp.buf.size()) ||
                            !mulFitsBudget(pairSz, 2u, out.size()))) {
                        ctx.failed = true;
                        return;
                    }
                    const bool wrap = (10u < parentPrec);
                    if (wrap) {
                        out.push_back('(');
                    }
                    out += xTmp.buf;
                    out += " - ";
                    out += yTmp.buf;
                    out += " * floor(";
                    out += xTmp.buf;
                    out += " / ";
                    out += yTmp.buf;
                    out.push_back(')');
                    if (wrap) {
                        out.push_back(')');
                    }
                    return;
                }
                // BOP_SMOD (tagged): overflow-free inline signed modulo for int/short scalar & vec
                const bool resUns = isUnsignedIntOrVec(ctx.pkg, resTy);
                const bool resIs16 = isExpr16Bit(ctx.pkg, resTy, resPc);
                const TypeRecord& rtr = ctx.pkg.type(resTy);
                const uint32_t dim = (TypeKind(rtr.kind) == TypeKind::Vector) ? rtr.widthOrDim : 1u;
                if (FILAIR_UNLIKELY(dim < 1u || dim > 4u)) {
                    ctx.failed = true;
                    return;
                }
                ScopedTmp aTmp(ctx);
                ScopedTmp bTmp(ctx);
                const bool narrow16 = resIs16 && dim == 1u;
                const uint8_t subPrec = narrow16 ? 0u : 12u;
                emitExprIntSign(ctx, cur, false, resIs16, subPrec, aTmp.buf);
                emitExprIntSign(ctx, cur, false, resIs16, subPrec, bTmp.buf);
                size_t pairSz = 0u;
                if (FILAIR_UNLIKELY(ctx.failed ||
                        !addFitsBudget(pairSz, aTmp.buf.size()) ||
                        !addFitsBudget(pairSz, bTmp.buf.size()) ||
                        !mulFitsBudget(pairSz, 5u, out.size() + 192u))) {
                    ctx.failed = true;
                    return;
                }
                static constexpr const char* kZeroLit[2][4] = {
                    { "int(0)", "int2(0)", "int3(0)", "int4(0)" },
                    { "short(0)", "short2(0)", "short3(0)", "short4(0)" }
                };
                const char* const zLit = kZeroLit[resIs16 ? 1 : 0][dim - 1u];
                const bool castWrap = resUns || resIs16;
                if (castWrap) {
                    emitMslType(ctx, resTy, resPc, out);
                    out.push_back('(');
                }
                static constexpr const char* kSmodTmpl[2] = {
                    "(((A) % B) + select(Z, B, (((A) % B) != Z) && "
                    "((((A) % B) < Z) != (B < Z))))",
                    "(((short(A)) % short(B)) + select(Z, short(B), "
                    "(((short(A)) % short(B)) != Z) && "
                    "((((short(A)) % short(B)) < Z) != (short(B) < Z))))"
                };
                for (const char* p = kSmodTmpl[narrow16 ? 1 : 0]; *p != '\0'; ++p) {
                    if (*p == 'A') {
                        out += aTmp.buf;
                    } else if (*p == 'B') {
                        out += bTmp.buf;
                    } else if (*p == 'Z') {
                        out += zLit;
                    } else {
                        out.push_back(*p);
                    }
                }
                if (castWrap) {
                    out.push_back(')');
                }
                return;
            }

            if (info.flags & BOF_UNORD) {
                if (bOp == BOP_FUNORD_EQ) {
                    ScopedTmp aTmp(ctx);
                    ScopedTmp bTmp(ctx);
                    emitExpr(ctx, cur, 8u, aTmp.buf);
                    emitExpr(ctx, cur, 9u, bTmp.buf);
                    size_t pairSz = 0u;
                    if (FILAIR_UNLIKELY(ctx.failed ||
                            !addFitsBudget(pairSz, aTmp.buf.size()) ||
                            !addFitsBudget(pairSz, bTmp.buf.size()) ||
                            !mulFitsBudget(pairSz, 2u, out.size()))) {
                        ctx.failed = true;
                        return;
                    }
                    const bool wrap = (3u < parentPrec);
                    if (wrap) {
                        out.push_back('(');
                    }
                    out += "!(";
                    out += aTmp.buf;
                    out += " < ";
                    out += bTmp.buf;
                    out += ") && !(";
                    out += aTmp.buf;
                    out += " > ";
                    out += bTmp.buf;
                    out.push_back(')');
                    if (wrap) {
                        out.push_back(')');
                    }
                    return;
                }
                const bool wrap = (12u < parentPrec);
                if (wrap) {
                    out.push_back('(');
                }
                out += "!(";
                const uint8_t cmpPrec = (bOp == BOP_FUNORD_NE) ? 7u : 8u;
                emitExpr(ctx, cur, cmpPrec, out);
                out += info.infix;
                emitExpr(ctx, cur, uint8_t(cmpPrec + 1u), out);
                out.push_back(')');
                if (wrap) {
                    out.push_back(')');
                }
                return;
            }

            const uint8_t myPrec = info.prec;
            // Parenthesize operands that trigger Clang/Metal -Wshift-op-parentheses,
            // -Wbitwise-op-parentheses, or -Wlogical-op-parentheses under -Wall -Werror.
            const uint8_t lhsPrec = (myPrec == 9u) ? 11u
                    : ((myPrec == 4u || myPrec == 5u) ? 7u
                    : ((myPrec == 2u) ? 4u : myPrec));
            const uint8_t rhsPrec = (lhsPrec > myPrec) ? lhsPrec : uint8_t(myPrec + 1u);

            if (info.flags & BOF_SHIFT) {
                const ExprTypePrec lhsTp = inferNext(ctx, cur);
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    return;
                }
                const bool resUns = isUnsignedIntOrVec(ctx.pkg, resTy);
                const bool lhsUns =
                        (bOp == BOP_SHL) ? resUns : ((info.flags & BOF_OP_UNSIGNED) != 0u);
                const bool lhsIs16 = isExpr16Bit(ctx.pkg, lhsTp.typeId, lhsTp.prec);
                const bool needWrap = (lhsUns != resUns) ||
                        (lhsIs16 != isExpr16Bit(ctx.pkg, resTy, resPc));
                if (needWrap) {
                    emitMslType(ctx, resTy, resPc, out);
                    out.push_back('(');
                } else if (myPrec < parentPrec) {
                    out.push_back('(');
                }
                emitExprIntSign(ctx, cur, lhsUns, lhsIs16, lhsPrec, out);
                out += info.infix;
                emitExprIntSign(ctx, cur, lhsUns, lhsIs16, rhsPrec, out);
                if (needWrap || myPrec < parentPrec) {
                    out.push_back(')');
                }
                return;
            }
            if (info.flags & BOF_INT_RES_SIGN) {
                const bool resUns = isUnsignedIntOrVec(ctx.pkg, resTy);
                const bool resIs16 = isExpr16Bit(ctx.pkg, resTy, resPc);
                const bool wrap = (myPrec < parentPrec);
                if (wrap) {
                    out.push_back('(');
                }
                emitExprIntSign(ctx, cur, resUns, resIs16, lhsPrec, out);
                out += info.infix;
                emitExprIntSign(ctx, cur, resUns, resIs16, rhsPrec, out);
                if (wrap) {
                    out.push_back(')');
                }
                return;
            }
            if ((info.flags & (BOF_OP_UNSIGNED | BOF_OP_SIGNED)) != 0u) {
                const bool opUns = (info.flags & BOF_OP_UNSIGNED) != 0u;
                if (info.flags & BOF_CMP) {
                    const ExprTypePrec lTp = inferNext(ctx, cur);
                    if (FILAIR_UNLIKELY(ctx.failed)) {
                        return;
                    }
                    const bool lIs16 = isExpr16Bit(ctx.pkg, lTp.typeId, lTp.prec);
                    const bool wrap = (myPrec < parentPrec);
                    if (wrap) {
                        out.push_back('(');
                    }
                    emitExprIntSign(ctx, cur, opUns, lIs16, lhsPrec, out);
                    out += info.infix;
                    emitExprIntSign(ctx, cur, opUns, lIs16, rhsPrec, out);
                    if (wrap) {
                        out.push_back(')');
                    }
                } else {
                    const bool resIs16 = isExpr16Bit(ctx.pkg, resTy, resPc);
                    const bool castRes = (opUns != isUnsignedIntOrVec(ctx.pkg, resTy));
                    if (castRes) {
                        emitMslType(ctx, resTy, resPc, out);
                        out.push_back('(');
                    } else if (myPrec < parentPrec) {
                        out.push_back('(');
                    }
                    emitExprIntSign(ctx, cur, opUns, resIs16, lhsPrec, out);
                    out += info.infix;
                    emitExprIntSign(ctx, cur, opUns, resIs16, rhsPrec, out);
                    if (castRes || myPrec < parentPrec) {
                        out.push_back(')');
                    }
                }
                return;
            }
            if (info.flags & BOF_EQ_INT) {
                const ExprTypePrec l = inferNext(ctx, cur);
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    return;
                }
                const bool lUns = isUnsignedIntOrVec(ctx.pkg, l.typeId);
                const bool wrap = (myPrec < parentPrec);
                if (wrap) {
                    out.push_back('(');
                }
                emitExpr(ctx, cur, lhsPrec, out);
                out += info.infix;
                emitExprIntSign(ctx, cur, lUns,
                        isExpr16Bit(ctx.pkg, l.typeId, l.prec), rhsPrec, out);
                if (wrap) {
                    out.push_back(')');
                }
                return;
            }

            // Standard float/matrix/bool binary op — direct single-pass streaming
            const bool wrap = (myPrec < parentPrec);
            if (wrap) {
                out.push_back('(');
            }
            emitExpr(ctx, cur, lhsPrec, out);
            out += info.infix;
            emitExpr(ctx, cur, rhsPrec, out);
            if (wrap) {
                out.push_back(')');
            }
            return;
        }
        case IrOp::ExprSelect: {
            uint16_t resTy = 0u;
            PrecisionClass unusedPc = PrecisionClass::High32;
            if (FILAIR_UNLIKELY(!readTypeTag(ctx, cur, resTy, unusedPc))) {
                return;
            }
            (void)unusedPc;

            bool constCond = false;
            if (tryEvalConstBool(ctx, cur, constCond)) {
                if (constCond) {
                    emitExpr(ctx, cur, parentPrec, out);
                    outHalf.val = ctx.lastExprHalf;
                    (void)skipExprChecked(ctx, cur);
                } else {
                    if (FILAIR_UNLIKELY(!skipExprChecked(ctx, cur))) {
                        return;
                    }
                    emitExpr(ctx, cur, parentPrec, out);
                    outHalf.val = ctx.lastExprHalf;
                }
                return;
            }

            const uint16_t condTy = inferNext(ctx, cur).typeId;
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
            const TypeRecord& condTr = ctx.pkg.type(condTy);
            const TypeRecord& tr = ctx.pkg.type(resTy);

            if (TypeKind(tr.kind) == TypeKind::Vector &&
                    TypeKind(condTr.kind) == TypeKind::Vector) {
                if (FILAIR_UNLIKELY(tr.widthOrDim != condTr.widthOrDim)) {
                    ctx.failed = true;
                    return;
                }
                ScopedTmp cTmp(ctx);
                ScopedTmp tTmp(ctx);
                ScopedTmp fTmp(ctx);
                emitExpr(ctx, cur, 0u, cTmp.buf);
                emitExpr(ctx, cur, 0u, tTmp.buf);
                emitExpr(ctx, cur, 0u, fTmp.buf);
                size_t selSz = out.size();
                if (FILAIR_UNLIKELY(ctx.failed || selSz > MAX_REHYDRATED_SHADER_SIZE ||
                        !addFitsBudget(selSz, cTmp.buf.size()) ||
                        !addFitsBudget(selSz, tTmp.buf.size()) ||
                        !addFitsBudget(selSz, fTmp.buf.size()))) {
                    ctx.failed = true;
                    return;
                }
                out += "select(";
                out += fTmp.buf;
                out += ", ";
                out += tTmp.buf;
                out += ", ";
                out += cTmp.buf;
                out.push_back(')');
            } else {
                const bool wrap = (1u < parentPrec);
                if (wrap) {
                    out.push_back('(');
                }
                emitExpr(ctx, cur, 2u, out);
                out += " ? ";
                emitExpr(ctx, cur, 2u, out);
                const uint8_t tHalf = ctx.lastExprHalf;
                out += " : ";
                emitExpr(ctx, cur, 2u, out);
                const uint8_t fHalf = ctx.lastExprHalf;
                if (wrap) {
                    out.push_back(')');
                }
                if (FILAIR_UNLIKELY(!ctx.failed && TypeKind(tr.kind) == TypeKind::Array &&
                        (tHalf != fHalf || tHalf > 1u) &&
                        arrayPrecisionAffectsMslType(ctx.pkg, resTy))) {
                    ctx.failed = true;
                    return;
                }
                outHalf.val = (tHalf == fHalf) ? tHalf : 2u;
            }
            return;
        }
        case IrOp::ExprExtInst: {
            const uint32_t rawOp = readOpnd(ctx, cur);
            const uint32_t eOp = rawOp >> 2u;
            PrecisionClass resPc = PrecisionClass(rawOp & 3u);
            if (FILAIR_UNLIKELY(eOp >= EOP_COUNT)) {
                ctx.failed = true;
                return;
            }
            uint16_t resTy = 0u;
            if (opNeedsExplicitTag(IrOp::ExprExtInst, eOp)) {
                if (FILAIR_UNLIKELY(!readTypeTag(ctx, cur, resTy, resPc))) {
                    return;
                }
            }
            if (eOp == EOP_RADIANS || eOp == EOP_DEGREES) {
                const bool wrap = (11u < parentPrec);
                if (wrap) {
                    out.push_back('(');
                }
                emitExpr(ctx, cur, 11u, out);
                const bool isDeg = (eOp == EOP_DEGREES);
                out += isHalfPrec(resPc) ? (isDeg ? " * 57.29578h" : " * 0.017453292h")
                        : (isDeg ? " * 57.29577951308232f" : " * 0.017453292519943295f");
                if (wrap) {
                    out.push_back(')');
                }
                return;
            }
            if (eOp == EOP_PACK_HALF2X16) {
                out += "as_type<uint>(half2(";
                emitExpr(ctx, cur, 0u, out);
                out += "))";
                return;
            }
            if (eOp == EOP_UNPACK_H2X16) {
                const bool half = isHalfPrec(resPc);
                out += half ? "as_type<half2>(" : "float2(as_type<half2>(";
                emitExpr(ctx, cur, 0u, out);
                out += half ? ")" : "))";
                return;
            }
            const ExtOpInfo& info = kExtOpTable[eOp];
            if (eOp == EOP_SSIGN) {
                ctx.helperMask |= MH_SSIGN;
            } else if (eOp == EOP_MAT_INVERSE) {
                ctx.helperMask |= MH_MAT_INVERSE;
            } else if (eOp >= EOP_FIND_ILSB && eOp <= EOP_FIND_UMSB) {
                ctx.helperMask |= 1u << (MH_FIND_SHIFT + (eOp - EOP_FIND_ILSB));
            }
            const char* fnName = (eOp == EOP_NORMALIZE)
                    ? (isHalfPrec(resPc) ? "normalize" : "fast::normalize")
                    : (info.mslName ? info.mslName : info.glslName);
            int intSignMode = -1;
            bool checkResSign = false;
            switch (ExtSignMode(info.signMode)) {
                case ESM_SIGNED_WRAP:
                case ESM_SIGNED_ARGS:   intSignMode = 0; checkResSign = true; break;
                case ESM_UNSIGNED_WRAP:
                case ESM_UNSIGNED_ARGS: intSignMode = 1; checkResSign = true; break;
                default: break;
            }
            if (eOp == EOP_FIND_ILSB) {
                intSignMode = isUnsignedIntOrVec(ctx.pkg, resTy) ? 1 : 0;
            }
            const bool wrapRes =
                    checkResSign && (isUnsignedIntOrVec(ctx.pkg, resTy) != (intSignMode == 1));
            const bool wrapHalfUnpack = isHalfPrec(resPc) &&
                    (eOp == EOP_UNPACK_U2X16 || eOp == EOP_UNPACK_S2X16 ||
                     eOp == EOP_UNPACK_U4X8 || eOp == EOP_UNPACK_S4X8);
            if (wrapRes) {
                emitMslType(ctx, resTy, resPc, out);
                out.push_back('(');
            } else if (wrapHalfUnpack) {
                out += (eOp == EOP_UNPACK_U4X8 || eOp == EOP_UNPACK_S4X8) ? "half4(" : "half2(";
            }
            out += fnName;
            out.push_back('(');
            const bool extIs16 = (intSignMode >= 0) && isExpr16Bit(ctx.pkg, resTy, resPc);
            for (uint32_t i = 0u; i < info.arity; ++i) {
                if (i > 0u) {
                    out += ", ";
                }
                if (intSignMode >= 0) {
                    emitExprIntSign(ctx, cur, intSignMode == 1, extIs16, 0u, out);
                } else {
                    emitExpr(ctx, cur, 0u, out);
                }
            }
            out.push_back(')');
            if (wrapRes || wrapHalfUnpack) {
                out.push_back(')');
            }
            return;
        }
        case IrOp::ExprTexOp: {
            uint16_t resTy = 0u;
            PrecisionClass resPc = PrecisionClass::High32;
            if (FILAIR_UNLIKELY(!readTypeTag(ctx, cur, resTy, resPc))) {
                return;
            }
            const auto spvOp = spv::Op(readOpnd(ctx, cur));
            const uint32_t mask = readOpnd(ctx, cur);
            const uint32_t sampGlob = readOpnd(ctx, cur);
            const uint32_t rawImgTy = readOpnd(ctx, cur);
            const uint32_t extraCount = readOpnd(ctx, cur);

            ResolvedSamplerRef sref{};
            if (FILAIR_UNLIKELY(ctx.failed || rawImgTy >= ctx.pkg.typeCount() ||
                    !ctx.pkg.isTypePresent(uint16_t(rawImgTy)) ||
                    !resolveSamplerRef(ctx.pkg, *ctx.fn, ctx.fnLvStart, sampGlob, sref) ||
                    (sref.isParam && !isValidParamImageType(ctx.pkg, sref, rawImgTy)))) {
                ctx.failed = true;
                return;
            }
            const uint16_t imgTyId = uint16_t(rawImgTy);

            const TypeRecord& imgTr = ctx.pkg.type(imgTyId);
            const auto dim = spv::Dim(imgTr.widthOrDim);
            const bool isArrayed = (imgTr.flags & TF_IMAGE_ARRAYED) != 0u;
            const bool isMs = (imgTr.flags & TF_IMAGE_MS) != 0u;

            if (spvOp == spv::Op::OpImageRead || isSubpassImageType(imgTr)) {
                if (FILAIR_UNLIKELY(sref.isParam)) {
                    ctx.failed = true;
                    return;
                }
                const GlobalRecord& sgr = ctx.pkg.global(sref.idx);
                if (FILAIR_UNLIKELY(spvOp != spv::Op::OpImageRead ||
                        !isSubpassImageType(imgTr) ||
                        ctx.entry.stage != 1u ||
                        !isSubpassGlobal(ctx.pkg, sgr) ||
                        ctx.pkg.type(sgr.valueTypeId).rowsOrFmt != imgTr.rowsOrFmt ||
                        !checkCalleeGlobalAllowed(ctx, sref.idx) ||
                        !skipExprChecked(ctx, cur))) {
                    ctx.failed = true;
                    return;
                }
                for (uint32_t i = 0u; i < extraCount; ++i) {
                    if (FILAIR_UNLIKELY(!skipExprChecked(ctx, cur))) {
                        return;
                    }
                }
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    return;
                }
                const uint32_t attachIdx = (sgr.flags & GF_HAS_INPUT_ATT)
                        ? uint32_t(sgr.setOrBuiltIn >> 4u) : 0u;
                const uint16_t attachBit = uint16_t(1u << attachIdx);
                if ((ctx.subpassAttachMask & attachBit) == 0u) {
                    ctx.subpassAttachMask |= attachBit;
                    ctx.subpassGlobals[attachIdx] = sref.idx;
                } else if (FILAIR_UNLIKELY(ctx.subpassGlobals[attachIdx] != sref.idx)) {
                    ctx.failed = true;
                    return;
                }
                if (isHalfPrec(resPc)) {
                    emitMslType(ctx, resTy, resPc, out);
                    out.push_back('(');
                }
                emitGlobalAccess(ctx, sref.idx, out, false);
                if (isHalfPrec(resPc)) {
                    out.push_back(')');
                }
                return;
            }

            const bool isDref = (spvOp == spv::Op::OpImageSampleDrefImplicitLod ||
                    spvOp == spv::Op::OpImageSampleDrefExplicitLod ||
                    spvOp == spv::Op::OpImageDrefGather ||
                    spvOp == spv::Op::OpImageSampleProjDrefImplicitLod ||
                    spvOp == spv::Op::OpImageSampleProjDrefExplicitLod);
            const bool isProj = (spvOp == spv::Op::OpImageSampleProjImplicitLod ||
                    spvOp == spv::Op::OpImageSampleProjExplicitLod ||
                    spvOp == spv::Op::OpImageSampleProjDrefImplicitLod ||
                    spvOp == spv::Op::OpImageSampleProjDrefExplicitLod);
            const bool isFetch = (spvOp == spv::Op::OpImageFetch);
            const bool isGather = (spvOp == spv::Op::OpImageGather ||
                    spvOp == spv::Op::OpImageDrefGather);

            const bool hasBias = (mask & uint32_t(spv::ImageOperandsMask::Bias)) != 0u;
            const bool hasLod = (mask & uint32_t(spv::ImageOperandsMask::Lod)) != 0u;
            const bool hasGrad = (mask & uint32_t(spv::ImageOperandsMask::Grad)) != 0u;
            const bool hasConstOffset = (mask & (uint32_t(spv::ImageOperandsMask::ConstOffset) |
                    uint32_t(spv::ImageOperandsMask::Offset))) != 0u;
            const bool hasSample = (mask & uint32_t(spv::ImageOperandsMask::Sample)) != 0u;

            ScopedTmpGroup tmps(ctx);

            const uint16_t coordTy = inferNext(ctx, cur).typeId;
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
            const uint8_t coordWidth = ctx.pkg.type(coordTy).widthOrDim;
            TextBuffer& coordS = tmps.push();
            emitExpr(ctx, cur, 14u, coordS);

            const TextBuffer* drefOrCompP = nullptr;
            if (isDref || spvOp == spv::Op::OpImageGather) {
                TextBuffer& s = tmps.push();
                emitExpr(ctx, cur, 0u, s);
                drefOrCompP = &s;
            }

            uint32_t consumed = 0u;
            const TextBuffer* biasP = readTexExtra(ctx, cur, tmps, hasBias, consumed, extraCount);
            const TextBuffer* lodP = readTexExtra(ctx, cur, tmps, hasLod, consumed, extraCount);
            const TextBuffer* dxP = nullptr;
            const TextBuffer* dyP = nullptr;
            if (hasGrad && consumed + 1u < extraCount) {
                dxP = readTexExtra(ctx, cur, tmps, true, consumed, extraCount);
                dyP = readTexExtra(ctx, cur, tmps, true, consumed, extraCount);
            }
            const TextBuffer* offP =
                    readTexExtra(ctx, cur, tmps, hasConstOffset, consumed, extraCount);
            const TextBuffer* sampleP =
                    readTexExtra(ctx, cur, tmps, hasSample, consumed, extraCount);
            while (consumed < extraCount) {
                if (FILAIR_UNLIKELY(!skipExprChecked(ctx, cur))) {
                    return;
                }
                ++consumed;
            }
            const uint32_t coordMult = (isProj && isDref) ? 3u
                    : (((isFetch && isArrayed) ||
                        (!isFetch && (isProj || (isArrayed &&
                                (dim == spv::Dim::Dim2D || dim == spv::Dim::Cube)))))
                                ? 2u : 1u);
            size_t estLen = out.size();
            bool okTexSz = !ctx.failed && estLen <= MAX_REHYDRATED_SHADER_SIZE &&
                    mulFitsBudget(coordS.size(), coordMult, estLen);
            if (okTexSz) {
                estLen += coordS.size() * coordMult;
                const TextBuffer* const texExtras[7] = {
                    drefOrCompP, biasP, lodP, dxP, dyP, offP, sampleP
                };
                for (const TextBuffer* ep : texExtras) {
                    if (ep != nullptr && !addFitsBudget(estLen, ep->size())) {
                        okTexSz = false;
                        break;
                    }
                }
            }
            if (FILAIR_UNLIKELY(!okTexSz)) {
                ctx.failed = true;
                return;
            }

            const bool needHalfWrap = isHalfPrec(resPc);
            if (needHalfWrap) {
                emitMslType(ctx, resTy, resPc, out);
                out.push_back('(');
            }

            const bool drefVecWrap = isDref && !isGather &&
                    (TypeKind(ctx.pkg.type(resTy).kind) == TypeKind::Vector);
            if (drefVecWrap) {
                out += "float4(";
            }

            if (isDref) {
                ctx.helperMask |= MH_DEPTH_CAST;
                out += "spvDepthCast(";
                emitSamplerRefAccess(ctx, sref, out, false);
                out.push_back(')');
            } else {
                emitSamplerRefAccess(ctx, sref, out, false);
            }

            if (isFetch) {
                out += ".read(";
                const char* sampleArg =
                        (hasSample && sampleP && !sampleP->empty()) ? sampleP->c_str() : "0";
                const char* lodArg =
                        (hasLod && lodP && !lodP->empty()) ? lodP->c_str() : "0";
                const char* extraArg = isMs ? sampleArg : lodArg;
                const bool addOff = hasConstOffset && offP != nullptr && !offP->empty();
                out += (!isMs && !isArrayed && dim == spv::Dim::Dim3D) ? "uint3(" : "uint2(";
                out += coordS;
                if (isArrayed) {
                    out += ".xy";
                    if (addOff) {
                        out += " + (";
                        out += *offP;
                        out.push_back(')');
                    }
                    out += "), uint(";
                    out += coordS;
                    out += ".z";
                } else if (addOff) {
                    out += " + (";
                    out += *offP;
                    out.push_back(')');
                }
                out += "), uint(";
                out += extraArg;
                out += "))";
            } else {
                if (isGather) {
                    out += isDref ? ".gather_compare(" : ".gather(";
                } else {
                    out += isDref ? ".sample_compare(" : ".sample(";
                }
                emitSamplerRefAccess(ctx, sref, out, true);
                out += ", ";

                const bool dim3 = (dim == spv::Dim::Cube || dim == spv::Dim::Dim3D);
                const char* denSwz = (dim == spv::Dim::Dim3D) ? ".w)" :
                                     (dim == spv::Dim::Dim1D) ? ".y)" : ".z)";
                if (isProj) {
                    out.push_back('(');
                }
                out += coordS;
                if (isProj) {
                    out += (dim == spv::Dim::Dim3D) ? ".xyz / " :
                           (dim == spv::Dim::Dim1D) ? ".x / " : ".xy / ";
                    out += coordS;
                    out += denSwz;
                } else if (isArrayed && (dim == spv::Dim::Dim2D || dim == spv::Dim::Cube)) {
                    out += dim3 ? ".xyz, uint(rint(" : ".xy, uint(rint(";
                    out += coordS;
                    out += dim3 ? ".w))" : ".z))";
                } else if (!isArrayed && coordWidth > (dim3 ? 3u : 2u)) {
                    out += dim3 ? ".xyz" : ".xy";
                }

                if (isDref) {
                    out += ", ";
                    if (drefOrCompP) {
                        if (isProj) {
                            out += "((";
                            out += *drefOrCompP;
                            out += ") / ";
                            out += coordS;
                            out += denSwz;
                        } else {
                            out += *drefOrCompP;
                        }
                    }
                }

                if (!isGather) {
                    if (hasLod && lodP) {
                        out += ", level(";
                        out += *lodP;
                        out.push_back(')');
                    } else if (hasGrad && dxP && dyP) {
                        const char* gradFn = (dim == spv::Dim::Cube) ? "gradientcube(" :
                                             (dim == spv::Dim::Dim3D) ? "gradient3d(" :
                                             "gradient2d(";
                        out += ", ";
                        out += gradFn;
                        out += *dxP;
                        out += ", ";
                        out += *dyP;
                        out.push_back(')');
                    } else if (hasBias && biasP) {
                        out += ", bias(";
                        out += *biasP;
                        out.push_back(')');
                    }
                    if (hasConstOffset && offP && dim != spv::Dim::Cube) {
                        out += ", ";
                        out += *offP;
                    }
                } else {
                    if (hasConstOffset && offP && dim != spv::Dim::Cube) {
                        out += ", ";
                        out += *offP;
                    } else if (!isDref && dim != spv::Dim::Cube) {
                        out += ", int2(0)";
                    }
                    if (!isDref) {
                        out += ", component::";
                        char compCh = 'x';
                        if (drefOrCompP &&
                                (drefOrCompP->size() == 1u ||
                                 (drefOrCompP->size() == 2u && (*drefOrCompP)[1] == 'u'))) {
                            const char d0 = (*drefOrCompP)[0];
                            if (d0 >= '1' && d0 <= '3') {
                                compCh = kSwz[uint32_t(d0 - '0')];
                            }
                        }
                        out.push_back(compCh);
                    }
                }
                out.push_back(')');
            }

            if (drefVecWrap) {
                out += ", 0.0f, 0.0f, 0.0f)";
            }
            if (needHalfWrap) {
                out.push_back(')');
            }
            return;
        }
        case IrOp::ExprImageQuery: {
            uint16_t resTy = 0u;
            PrecisionClass resPc = PrecisionClass::High32;
            if (FILAIR_UNLIKELY(!readTypeTag(ctx, cur, resTy, resPc))) {
                return;
            }
            const auto qOp = spv::Op(readOpnd(ctx, cur));
            const uint32_t sampGlob = readOpnd(ctx, cur);
            const uint32_t rawImgTy = readOpnd(ctx, cur);
            const uint32_t hasLod = readOpnd(ctx, cur);

            ResolvedSamplerRef sref{};
            if (FILAIR_UNLIKELY(ctx.failed || hasLod > 1u || rawImgTy >= ctx.pkg.typeCount() ||
                    !ctx.pkg.isTypePresent(uint16_t(rawImgTy)) ||
                    !resolveSamplerRef(ctx.pkg, *ctx.fn, ctx.fnLvStart, sampGlob, sref) ||
                    (sref.isParam && !isValidParamImageType(ctx.pkg, sref, rawImgTy)))) {
                ctx.failed = true;
                return;
            }
            const uint16_t imgTyId = uint16_t(rawImgTy);
            const TypeRecord& imgTr = ctx.pkg.type(imgTyId);
            const bool isMs = (imgTr.flags & TF_IMAGE_MS) != 0u;
            const bool isNoLod = (qOp == spv::Op::OpImageQueryLevels ||
                    qOp == spv::Op::OpImageQuerySamples ||
                    (qOp != spv::Op::OpImageQueryLod && isMs));
            if (FILAIR_UNLIKELY(hasLod && isNoLod)) {
                ctx.failed = true;
                return;
            }
            ScopedTmp argTmp(ctx);
            if (hasLod) {
                if (qOp == spv::Op::OpImageQueryLod) {
                    emitExpr(ctx, cur, 0u, argTmp.buf);
                } else {
                    argTmp.buf += "uint(";
                    emitExpr(ctx, cur, 0u, argTmp.buf);
                    argTmp.buf.push_back(')');
                }
            } else if (!isNoLod && qOp != spv::Op::OpImageQueryLod) {
                argTmp.buf += "0u";
            }

            ScopedTmp texTmp(ctx);
            emitSamplerRefAccess(ctx, sref, texTmp.buf, false);
            if (FILAIR_UNLIKELY(!checkSize(ctx, texTmp.buf))) {
                return;
            }
            const TypeRecord& qRtr = ctx.pkg.type(resTy);
            const uint32_t qComps =
                    (TypeKind(qRtr.kind) == TypeKind::Vector) ? uint32_t(qRtr.widthOrDim) : 1u;
            uint32_t argMult = 1u;
            uint32_t texMult = 1u;
            if (qOp == spv::Op::OpImageQueryLod) {
                argMult = 2u;
                texMult = 4u;
            } else if (qOp != spv::Op::OpImageQueryLevels && qOp != spv::Op::OpImageQuerySamples) {
                if (qComps >= 3u) {
                    texMult = 3u;
                    argMult = ((imgTr.flags & TF_IMAGE_ARRAYED) == 0u) ? 3u : 2u;
                } else if (qComps >= 2u) {
                    texMult = 2u;
                    argMult = 2u;
                }
            }
            size_t estQ = 0u;
            if (FILAIR_UNLIKELY(ctx.failed ||
                    !mulFitsBudget(argTmp.buf.size(), argMult, 0u) ||
                    !addFitsBudget(estQ, argTmp.buf.size() * argMult) ||
                    !mulFitsBudget(texTmp.buf.size(), texMult, 0u) ||
                    !addFitsBudget(estQ, texTmp.buf.size() * texMult) ||
                    combinedExceedsCap(out.size(), estQ))) {
                ctx.failed = true;
                return;
            }

            emitMslType(ctx, resTy, resPc, out);
            out.push_back('(');
            if (qOp == spv::Op::OpImageQueryLevels) {
                out += texTmp.buf;
                out += ".get_num_mip_levels()";
            } else if (qOp == spv::Op::OpImageQuerySamples) {
                out += texTmp.buf;
                out += ".get_num_samples()";
            } else if (qOp == spv::Op::OpImageQueryLod) {
                ScopedTmp sampTmp(ctx);
                emitSamplerRefAccess(ctx, sref, sampTmp.buf, true);
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    return;
                }
                const char* cArg = argTmp.buf.empty() ? "float2(0.0)" : argTmp.buf.c_str();
                out += texTmp.buf;
                out += ".calculate_clamped_lod(";
                out += sampTmp.buf;
                out += ", ";
                out += cArg;
                out += "), ";
                out += texTmp.buf;
                out += ".calculate_unclamped_lod(";
                out += sampTmp.buf;
                out += ", ";
                out += cArg;
                out.push_back(')');
            } else {
                const char* lodArg = isMs ? "" : argTmp.buf.c_str();
                out += texTmp.buf;
                out += ".get_width(";
                out += lodArg;
                out.push_back(')');
                if (qComps >= 2u) {
                    out += ", ";
                    out += texTmp.buf;
                    out += ".get_height(";
                    out += lodArg;
                    out.push_back(')');
                }
                if (qComps >= 3u) {
                    if (imgTr.flags & TF_IMAGE_ARRAYED) {
                        out += ", ";
                        out += texTmp.buf;
                        out += ".get_array_size()";
                    } else {
                        out += ", ";
                        out += texTmp.buf;
                        out += ".get_depth(";
                        out += lodArg;
                        out.push_back(')');
                    }
                }
            }
            out.push_back(')');
            return;
        }
        case IrOp::ExprClipSpaceFixup: {
            (void)readOpnd(ctx, cur);
            (void)readOpnd(ctx, cur);
            if (FILAIR_UNLIKELY(!consumeWork(ctx, 1u))) {
                return;
            }
            emitExpr(ctx, cur, parentPrec, out);
            return;
        }
        case IrOp::ExprCall:
            emitCall(ctx, cur, /*isExpr=*/true, out);
            outHalf.val = ctx.lastExprHalf;
            return;
        default:
            ctx.failed = true;
            return;
    }
}

bool emitBlock(MslEmitCtx& ctx, uint32_t blockId, uint32_t indent, TextBuffer& out);

void emitBlockWithBreak(MslEmitCtx& ctx, uint32_t blockId, uint32_t indent, uint32_t lpId,
        TextBuffer& out) {
    const bool pushed = ctx.breakDepth < kMaxBlockDepth;
    if (pushed) {
        ctx.breakLpIds[ctx.breakDepth++] = lpId;
    }
    emitBlock(ctx, blockId, indent, out);
    if (pushed) {
        --ctx.breakDepth;
    }
}

bool emitBlock(MslEmitCtx& ctx, uint32_t blockId, uint32_t indent, TextBuffer& out) {
    if (FILAIR_UNLIKELY(!checkSize(ctx, out) || !consumeWork(ctx, 16u) ||
            ctx.blockDepth >= kMaxBlockDepth || blockId >= ctx.blockCount)) {
        ctx.failed = true;
        return false;
    }
    ScopedDepth depthGuard(ctx.blockDepth);
    const UirPackageView::BlockView bv = ctx.pkg.block(blockId);
    MslCursor cur{
        bv.opPtr, bv.opPtr + bv.opCount,
        bv.tagPtr, bv.tagEnd,
        bv.opndPtr, bv.opndEnd
    };

    const size_t savedLetDepth = ctx.scratch.letIds.size();
    bool endedWithRetVal = false;

    while (cur.opP < cur.opEnd && checkSize(ctx, out) && consumeWork(ctx, 1u)) {
        endedWithRetVal = false;
        const IrOp op = IrOp(*cur.opP++);
        switch (op) {
            case IrOp::StmtStoreLocal: {
                const uint32_t lv = readOpnd(ctx, cur);
                if (FILAIR_UNLIKELY(lv >= ctx.fn->localVarCount)) {
                    ctx.failed = true;
                    break;
                }
                const LocalVarDecl& lvd = ctx.pkg.localVar(ctx.fnLvStart + lv);
                if (FILAIR_UNLIKELY(!isWritableLocalFlag(lvd.flags) ||
                        !ctx.pkg.isTypePresent(lvd.valueTypeId))) {
                    ctx.failed = true;
                    break;
                }
                appendIndent(out, indent);
                appendPrefixedU32(out, "_l", lv);
                out += " = ";
                emitStoreRhs(ctx, cur, lvd.valueTypeId, PrecisionClass(lvd.precClass), out);
                break;
            }
            case IrOp::StmtStoreGlobal: {
                const uint32_t gIdx = readOpnd(ctx, cur);
                if (FILAIR_UNLIKELY(gIdx >= ctx.pkg.globalCount() ||
                        !ctx.pkg.isGlobalPresent(uint16_t(gIdx)))) {
                    ctx.failed = true;
                    break;
                }
                const GlobalRecord& gr = ctx.pkg.global(uint16_t(gIdx));
                if (FILAIR_UNLIKELY(!ctx.pkg.isTypePresent(gr.valueTypeId))) {
                    ctx.failed = true;
                    break;
                }
                const bool isSampleMaskOut = (gr.flags & GF_HAS_BUILTIN) != 0u &&
                        spv::BuiltIn(gr.builtIn()) == spv::BuiltIn::SampleMask &&
                        spv::StorageClass(gr.storageClass) == spv::StorageClass::Output;
                appendIndent(out, indent);
                if (isSampleMaskOut) {
                    if (FILAIR_UNLIKELY(!checkCalleeGlobalAllowed(ctx, gIdx))) {
                        break;
                    }
                    out += "out.gl_SampleMask = uint(";
                    emitExpr(ctx, cur, 14u, out);
                    out += "[0]);\n";
                } else {
                    emitGlobalAccess(ctx, gIdx, out);
                    out += " = ";
                    const auto sc = spv::StorageClass(gr.storageClass);
                    const bool forceArrHigh32 =
                            TypeKind(ctx.pkg.type(gr.valueTypeId).kind) == TypeKind::Array &&
                            ((gr.flags & GF_HAS_BUILTIN) != 0u ||
                             sc == spv::StorageClass::Uniform ||
                             sc == spv::StorageClass::StorageBuffer ||
                             sc == spv::StorageClass::PushConstant);
                    emitStoreRhs(ctx, cur, gr.valueTypeId,
                            forceArrHigh32 ? PrecisionClass::High32 : PrecisionClass(gr.precClass),
                            out);
                }
                break;
            }
            case IrOp::StmtStoreChainLocal:
            case IrOp::StmtStoreChainGlobal: {
                const bool isLocal = (op == IrOp::StmtStoreChainLocal);
                const uint32_t idx = readOpnd(ctx, cur);
                const uint32_t numIdx = readOpnd(ctx, cur);
                uint16_t baseTy = TYPE_VOID;
                PrecisionClass varPc = PrecisionClass::High32;
                bool forceHigh32 = false;
                bool arrHigh32Global = false;
                if (isLocal) {
                    if (FILAIR_UNLIKELY(idx >= ctx.fn->localVarCount)) {
                        ctx.failed = true;
                        break;
                    }
                    const LocalVarDecl& lvd = ctx.pkg.localVar(ctx.fnLvStart + idx);
                    if (FILAIR_UNLIKELY(!isWritableLocalFlag(lvd.flags))) {
                        ctx.failed = true;
                        break;
                    }
                    baseTy = lvd.valueTypeId;
                    varPc = PrecisionClass(lvd.precClass);
                } else {
                    if (FILAIR_UNLIKELY(idx >= ctx.pkg.globalCount() ||
                            !ctx.pkg.isGlobalPresent(uint16_t(idx)))) {
                        ctx.failed = true;
                        break;
                    }
                    const GlobalRecord& gr = ctx.pkg.global(uint16_t(idx));
                    baseTy = gr.valueTypeId;
                    varPc = PrecisionClass(gr.precClass);
                    const auto sc = spv::StorageClass(gr.storageClass);
                    if ((gr.flags & GF_HAS_BUILTIN) != 0u &&
                            spv::BuiltIn(gr.builtIn()) == spv::BuiltIn::SampleMask &&
                            sc == spv::StorageClass::Output) {
                        if (FILAIR_UNLIKELY(!checkCalleeGlobalAllowed(ctx, idx))) {
                            break;
                        }
                        appendIndent(out, indent);
                        for (uint32_t k = 0u; k < numIdx; ++k) {
                            if (FILAIR_UNLIKELY(!skipExprChecked(ctx, cur))) {
                                break;
                            }
                        }
                        if (FILAIR_UNLIKELY(ctx.failed)) {
                            break;
                        }
                        out += "out.gl_SampleMask = uint(";
                        emitExpr(ctx, cur, 0u, out);
                        out += ");\n";
                        break;
                    }
                    forceHigh32 = (sc == spv::StorageClass::StorageBuffer ||
                            sc == spv::StorageClass::Uniform);
                    arrHigh32Global = ((gr.flags & GF_HAS_BUILTIN) != 0u ||
                            sc == spv::StorageClass::PushConstant);
                }
                uint16_t finalTy = baseTy;
                bool fromStruct = false;
                appendIndent(out, indent);
                {
                    ScopedTmp lhsTmp(ctx);
                    if (isLocal) {
                        appendPrefixedU32(lhsTmp.buf, "_l", idx);
                    } else {
                        emitGlobalAccess(ctx, idx, lhsTmp.buf);
                    }
                    emitAccessChainSteps(ctx, cur, baseTy, numIdx, false,
                            varPc, true, lhsTmp.buf, &finalTy, nullptr, &fromStruct);
                    if (FILAIR_UNLIKELY(ctx.failed ||
                            combinedExceedsCap(out.size(), lhsTmp.buf.size()))) {
                        ctx.failed = true;
                        break;
                    }
                    out += lhsTmp.buf;
                }
                out += " = ";
                const bool forceArrHigh32 = arrHigh32Global && ctx.pkg.isTypePresent(finalTy) &&
                        TypeKind(ctx.pkg.type(finalTy).kind) == TypeKind::Array;
                const PrecisionClass dstPc = (fromStruct || forceHigh32 || forceArrHigh32)
                        ? PrecisionClass::High32 : varPc;
                emitStoreRhs(ctx, cur, finalTy, dstPc, out);
                break;
            }
            case IrOp::StmtLet: {
                const ExprTypePrec tp = inferNext(ctx, cur);
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    break;
                }
                const uint32_t id = ctx.nextLetId++;

                appendIndent(out, indent);
                emitMslType(ctx, tp.typeId, tp.prec, out);
                appendPrefixedU32(out, " _t", id);
                out += " = ";
                emitExpr(ctx, cur, 0u, out);
                if (FILAIR_UNLIKELY(!checkEmittedArrayPrec(
                        ctx, tp.typeId, tp.prec, ctx.lastExprHalf))) {
                    break;
                }
                out += ";\n";
                pushU32(ctx.scratch.letIds, id);
                pushU32(ctx.scratch.letTypePrecs,
                        (uint32_t(tp.typeId) << 2u) | uint32_t(tp.prec));
                break;
            }
            case IrOp::StmtIfElse: {
                const uint32_t thenBPlus1 = readOpnd(ctx, cur);
                const uint32_t elseBPlus1 = readOpnd(ctx, cur);
                bool constCond = false;
                if (tryEvalConstBool(ctx, cur, constCond)) {
                    if (constCond) {
                        if (thenBPlus1) {
                            endedWithRetVal = emitBlock(ctx, thenBPlus1 - 1u, indent, out);
                        }
                    } else {
                        if (elseBPlus1) {
                            endedWithRetVal = emitBlock(ctx, elseBPlus1 - 1u, indent, out);
                        }
                    }
                    break;
                }
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    break;
                }
                appendIndent(out, indent);
                out += "if (";
                emitExpr(ctx, cur, 0u, out);
                out += ") {\n";
                if (thenBPlus1) {
                    emitBlock(ctx, thenBPlus1 - 1u, indent + 1u, out);
                }
                appendIndent(out, indent);
                if (elseBPlus1) {
                    out += "} else {\n";
                    emitBlock(ctx, elseBPlus1 - 1u, indent + 1u, out);
                    appendIndent(out, indent);
                }
                out += "}\n";
                break;
            }
            case IrOp::StmtSwitch: {
                const uint32_t defBPlus1 = readOpnd(ctx, cur);
                const uint32_t caseCount = readOpnd(ctx, cur);
                const size_t caseBase = ctx.scratch.switchCases.size();
                const size_t usedCases = caseBase / 2u;
                if (FILAIR_UNLIKELY(caseCount > kMaxSwitchCases ||
                        usedCases > size_t(kMaxSwitchCases - caseCount) ||
                        caseCount > size_t(cur.opndEnd - cur.opndP) / 2u ||
                        !consumeWork(ctx, caseCount))) {
                    ctx.failed = true;
                    break;
                }
                for (uint32_t i = 0u; i < caseCount && !ctx.failed; ++i) {
                    const uint32_t val = uint32_t(readSlebOpnd(ctx, cur));
                    const uint32_t bPlus1 = readOpnd(ctx, cur);
                    pushU32(ctx.scratch.switchCases, val);
                    pushU32(ctx.scratch.switchCases, bPlus1);
                }
                const uint16_t selTy = inferNext(ctx, cur).typeId;
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    while (ctx.scratch.switchCases.size() > caseBase) {
                        ctx.scratch.switchCases.pop_back();
                    }
                    break;
                }
                const bool isUintSel = (TypeKind(ctx.pkg.type(selTy).kind) == TypeKind::UInt);
                appendIndent(out, indent);
                out += "switch (";
                emitExpr(ctx, cur, 0u, out);
                out += ") {\n";
                for (uint32_t i = 0u; i < caseCount && checkSize(ctx, out); ++i) {
                    const int32_t cVal = int32_t(
                            ctx.scratch.switchCases[caseBase + size_t(i) * 2u]);
                    const uint32_t cbPlus1 =
                            ctx.scratch.switchCases[caseBase + size_t(i) * 2u + 1u];
                    appendIndent(out, indent + 1u);
                    out += "case ";
                    if (isUintSel) {
                        appendU32(out, uint32_t(cVal));
                        out.push_back('u');
                    } else {
                        appendI32(out, cVal, true);
                    }
                    out += ": {\n";
                    if (cbPlus1) {
                        emitBlockWithBreak(ctx, cbPlus1 - 1u, indent + 2u, 0u, out);
                    }
                    appendIndent(out, indent + 2u);
                    out += "break;\n";
                    appendIndent(out, indent + 1u);
                    out += "}\n";
                }
                while (ctx.scratch.switchCases.size() > caseBase) {
                    ctx.scratch.switchCases.pop_back();
                }
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    break;
                }
                appendIndent(out, indent + 1u);
                out += "default: {\n";
                if (defBPlus1) {
                    emitBlockWithBreak(ctx, defBPlus1 - 1u, indent + 2u, 0u, out);
                }
                appendIndent(out, indent + 2u);
                out += "break;\n";
                appendIndent(out, indent + 1u);
                out += "}\n";
                appendIndent(out, indent);
                out += "}\n";
                break;
            }
            case IrOp::StmtLoop: {
                const uint32_t bodyB = readOpnd(ctx, cur);
                const uint32_t contBPlus1 = readOpnd(ctx, cur);
                const uint32_t loopFlags = readOpnd(ctx, cur);
                const bool pureStores = (loopFlags & 1u) != 0u;
                const bool bodyHasCont = (loopFlags & 2u) != 0u;

                appendIndent(out, indent);
                if (contBPlus1 == 0u) {
                    out += "for (;;) {\n";
                    emitBlockWithBreak(ctx, bodyB, indent + 1u, 0u, out);
                    appendIndent(out, indent);
                    out += "}\n";
                } else if (!bodyHasCont || pureStores) {
                    if (pureStores && bodyHasCont) {
                        {
                            ScopedTmp contTmp(ctx);
                            TextBuffer& contStep = contTmp.buf;
                            emitBlock(ctx, contBPlus1 - 1u, 0u, contStep);
                            if (FILAIR_UNLIKELY(ctx.failed ||
                                    combinedExceedsCap(out.size(), contStep.size()))) {
                                ctx.failed = true;
                                break;
                            }
                            while (!contStep.empty() && (contStep.back() == ' ' ||
                                    contStep.back() == '\n' || contStep.back() == ';')) {
                                contStep.pop_back();
                            }
                            for (char& ch : contStep) {
                                if (ch == '\n') {
                                    ch = ' ';
                                } else if (ch == ';') {
                                    ch = ',';
                                }
                            }
                            out += "for (;; ";
                            out += contStep;
                            out += ") {\n";
                        }
                        emitBlockWithBreak(ctx, bodyB, indent + 1u, 0u, out);
                        appendIndent(out, indent);
                        out += "}\n";
                    } else {
                        out += "for (;;) {\n";
                        emitBlockWithBreak(ctx, bodyB, indent + 1u, 0u, out);
                        emitBlockWithBreak(ctx, contBPlus1 - 1u, indent + 1u, 0u, out);
                        appendIndent(out, indent);
                        out += "}\n";
                    }
                } else {
                    const uint32_t lpId = ++ctx.nextLpId;
                    appendPrefixedU32(out, "for (bool _lp", lpId);
                    appendPrefixedU32(out, " = true; _lp", lpId);
                    out += ";) {\n";
                    appendIndent(out, indent + 1u);
                    out += "do {\n";
                    emitBlockWithBreak(ctx, bodyB, indent + 2u, lpId, out);
                    appendIndent(out, indent + 1u);
                    out += "} while (false);\n";
                    appendIndent(out, indent + 1u);
                    appendPrefixedU32(out, "if (!_lp", lpId);
                    out += ") break;\n";
                    emitBlockWithBreak(ctx, contBPlus1 - 1u, indent + 1u, 0u, out);
                    appendIndent(out, indent);
                    out += "}\n";
                }
                break;
            }
            case IrOp::StmtBreak:
                appendIndent(out, indent);
                if (ctx.breakDepth > 0u && ctx.breakLpIds[ctx.breakDepth - 1u] != 0u) {
                    appendPrefixedU32(out, "_lp", ctx.breakLpIds[ctx.breakDepth - 1u]);
                    out += " = false; break;\n";
                } else {
                    out += "break;\n";
                }
                break;
            case IrOp::StmtContinue:
                appendIndent(out, indent);
                out += "continue;\n";
                break;
            case IrOp::StmtReturn:
                if (FILAIR_UNLIKELY(ctx.fn->retTypeId != TYPE_VOID)) {
                    ctx.failed = true;
                    break;
                }
                appendIndent(out, indent);
                out += (ctx.isEntry && ctx.hasMainOut) ? "return out;\n" : "return;\n";
                break;
            case IrOp::StmtReturnVal:
                if (FILAIR_UNLIKELY(ctx.isEntry || ctx.fn->retTypeId == TYPE_VOID)) {
                    ctx.failed = true;
                    break;
                }
                appendIndent(out, indent);
                out += "return ";
                emitRhsExpr(ctx, cur, ctx.fn->retTypeId, ctx.fn->retPrec(), out,
                        /*requireExactType=*/true);
                out += ";\n";
                endedWithRetVal = true;
                break;
            case IrOp::StmtDiscard:
                if (FILAIR_UNLIKELY(ctx.entry.stage != 1u)) {
                    ctx.failed = true;
                    break;
                }
                appendIndent(out, indent);
                out += "discard_fragment();\n";
                break;
            case IrOp::StmtCall:
                appendIndent(out, indent);
                emitCall(ctx, cur, /*isExpr=*/false, out);
                out += ";\n";
                break;
            default:
                ctx.failed = true;
                break;
        }
    }

    while (ctx.scratch.letIds.size() > savedLetDepth) {
        ctx.scratch.letIds.pop_back();
        ctx.scratch.letTypePrecs.pop_back();
    }
    return endedWithRetVal;
}

void emitStructFieldDecl(MslEmitCtx& ctx, uint16_t structTyId, uint32_t fIdx, TextBuffer& out) {
    if (FILAIR_UNLIKELY(!checkSize(ctx, out) || !ctx.pkg.isTypePresent(structTyId))) {
        ctx.failed = true;
        return;
    }
    const TypeRecord& st = ctx.pkg.type(structTyId);
    if (FILAIR_UNLIKELY(fIdx >= st.rowsOrFmt)) {
        ctx.failed = true;
        return;
    }
    const StructFieldRecord& fr = ctx.pkg.field(st.subTypeId + fIdx);
    if (FILAIR_UNLIKELY(!ctx.pkg.isTypePresent(fr.fieldTypeId))) {
        ctx.failed = true;
        return;
    }
    const TypeRecord& ft = ctx.pkg.type(fr.fieldTypeId);
    const bool explicitLayout = isExplicitLayoutStruct(ctx.pkg, structTyId);

    bool isRuntimeArr = false;
    out += "    ";
    if (isFieldPackedVec3(ctx, structTyId, fIdx)) {
        const TypeRecord& elem = ctx.pkg.type(ft.subTypeId);
        const bool is16 = (elem.widthOrDim == 16u);
        if (TypeKind(elem.kind) == TypeKind::Int) {
            out += is16 ? "packed_short3" : "packed_int3";
        } else if (TypeKind(elem.kind) == TypeKind::UInt) {
            out += is16 ? "packed_ushort3" : "packed_uint3";
        } else {
            out += is16 ? "packed_half3" : "packed_float3";
        }
    } else {
        uint32_t cols = 0u;
        uint32_t arrLen = 0u;
        uint32_t strideBytes = 0u;
        uint32_t elemAlign = 1u;
        if (isFieldStd140MatCx2(ctx, structTyId, fIdx, &cols, &arrLen)) {
            ctx.helperMask |= MH_UNSAFE_ARRAY | MH_PADDED_STD140;
            if (arrLen > 0u) {
                FILAIR_ASSERT(TypeKind(ft.kind) == TypeKind::Array &&
                        ft.countOrNameId < ctx.scratch.isSpecConst.size());
                out += "spvUnsafeArray<spvUnsafeArray<spvPaddedStd140<float2>, ";
                appendU32(out, cols);
                out.push_back('>');
                appendMslArrayBound(ctx, ft.countOrNameId, arrLen, out);
            } else {
                out += "spvUnsafeArray<spvPaddedStd140<float2>, ";
                appendU32(out, cols);
                out.push_back('>');
            }
        } else if (isFieldPaddedStd140Array(ctx, structTyId, fIdx, &strideBytes, &elemAlign)) {
            isRuntimeArr = (TypeKind(ft.kind) == TypeKind::RuntimeArray);
            if (!isRuntimeArr) {
                if (FILAIR_UNLIKELY(ft.countOrNameId >= ctx.scratch.evalWords.size())) {
                    ctx.failed = true;
                    return;
                }
                ctx.helperMask |= MH_UNSAFE_ARRAY;
                out += "spvUnsafeArray<";
            }
            if (strideBytes == 16u && elemAlign <= 16u) {
                ctx.helperMask |= MH_PADDED_STD140;
                out += "spvPaddedStd140<";
                emitMslType(ctx, ft.subTypeId, PrecisionClass::High32, out, false);
                out.push_back('>');
            } else {
                ctx.helperMask |= MH_PADDED_ARR_ELEM;
                out += "spvPaddedArrayElement<";
                emitMslType(ctx, ft.subTypeId, PrecisionClass::High32, out, false);
                out += ", ";
                appendU32(out, strideBytes);
                out.push_back('>');
            }
            if (!isRuntimeArr) {
                appendMslArrayBound(ctx, ft.countOrNameId, ctx.scratch.evalWords[ft.countOrNameId],
                        out);
            }
        } else if (FILAIR_UNLIKELY(ctx.failed)) {
            return;
        } else if (TypeKind(ft.kind) == TypeKind::RuntimeArray) {
            isRuntimeArr = true;
            emitMslType(ctx, ft.subTypeId, PrecisionClass::High32, out, false);
        } else {
            const PrecisionClass fpc = explicitLayout
                    ? PrecisionClass::High32
                    : ((fr.flags & FF_RELAXED_PREC)
                            ? PrecisionClass::RelaxedKeep32OnMsl : PrecisionClass::High32);
            emitMslType(ctx, fr.fieldTypeId, fpc, out, false);
        }
    }

    appendStructField(ctx, ' ', structTyId, fIdx, fr.stride, out);
    out += isRuntimeArr ? "[1];\n" : ";\n";
}

void markStructReach(MslEmitCtx& ctx, uint16_t rootTy, bool fromUbo, bool uboOnly,
        uint32_t depth = 0u) noexcept {
    if (FILAIR_UNLIKELY(ctx.failed || depth > kMaxTypeRecursionDepth ||
            !consumeWork(ctx, 1u) || !ctx.pkg.isTypePresent(rootTy))) {
        if (depth > kMaxTypeRecursionDepth) {
            ctx.failed = true;
        }
        return;
    }
    const TypeRecord& tr = ctx.pkg.type(rootTy);
    const TypeKind tk = TypeKind(tr.kind);
    if (tk == TypeKind::Array || tk == TypeKind::RuntimeArray) {
        if (!uboOnly && tk == TypeKind::Array &&
                tr.countOrNameId < ctx.scratch.isSpecConst.size() &&
                ctx.scratch.isSpecConst[tr.countOrNameId]) {
            ctx.scratch.usedConsts[tr.countOrNameId] = 1u;
            ctx.scratch.arraySizeConsts[tr.countOrNameId] = 1u;
        }
        markStructReach(ctx, tr.subTypeId, fromUbo, uboOnly, depth + 1u);
        return;
    }
    if (tk != TypeKind::Struct) {
        return;
    }
    uint8_t& state = uboOnly ? ctx.scratch.structInUbo[rootTy]
            : ctx.scratch.usedStructTypes[rootTy];
    const uint8_t visitBit = uboOnly ? 0x4u : 0x8u;
    if ((state & visitBit) != 0u) {
        ctx.failed = true;
        return;
    }
    const bool effUbo = uboOnly || fromUbo || (ctx.scratch.structInUbo[rootTy] != 0u);
    const uint8_t doneMask = uboOnly ? 0x2u : (effUbo ? 0x4u : 0x6u);
    if ((state & doneMask) != 0u) {
        return;
    }
    state |= uboOnly ? 0x5u : 0x9u;
    if (!uboOnly && effUbo) {
        ctx.scratch.structInUbo[rootTy] |= 1u;
    }
    for (uint32_t f = 0u; f < tr.rowsOrFmt; ++f) {
        markStructReach(ctx, ctx.pkg.field(tr.subTypeId + f).fieldTypeId,
                effUbo, uboOnly, depth + 1u);
        if (FILAIR_UNLIKELY(ctx.failed)) {
            return;
        }
    }
    state = uint8_t((state & ~visitBit) | (uboOnly ? 0x2u : (effUbo ? 0x6u : 0x2u)));
}

bool typeBaseIsStructMsl(const UirPackageView& pkg, uint16_t tyId) noexcept {
    for (uint32_t d = 0u; d <= kMaxTypeRecursionDepth && pkg.isTypePresent(tyId); ++d) {
        const TypeRecord& tr = pkg.type(tyId);
        if (TypeKind(tr.kind) == TypeKind::Struct) {
            return true;
        }
        if (TypeKind(tr.kind) != TypeKind::Array &&
                TypeKind(tr.kind) != TypeKind::RuntimeArray) {
            return false;
        }
        tyId = tr.subTypeId;
    }
    return false;
}

void emitMslSpecHdr(MslEmitCtx& ctx, uint16_t tyId, uint32_t cid, const char* sfx,
        TextBuffer& out) {
    out += "constant ";
    emitMslType(ctx, tyId, PrecisionClass::High32, out, false);
    appendPrefixedU32(out, " _sc_", cid);
    out += sfx;
}

void emitNativeSpecConsts(MslEmitCtx& ctx, bool wantStructs, size_t extraSz, TextBuffer& outMsl) {
    const UirPackageView& pkg = ctx.pkg;
    bool emittedAnySpec = false;
    for (uint32_t c = kBuiltinConstCount; c < pkg.constCount(); ++c) {
        if (FILAIR_UNLIKELY(ctx.failed ||
                combinedExceedsCap(outMsl.size(), extraSz, ctx.scratch.helpersBuf.size(),
                        ctx.scratch.bodyBuf.size()))) {
            ctx.failed = true;
            return;
        }
        if (!ctx.scratch.isSpecConst[c] || !ctx.scratch.usedConsts[c]) {
            continue;
        }
        const ConstRecord& cr = pkg.constant(uint16_t(c));
        if (typeBaseIsStructMsl(pkg, cr.typeId) != wantStructs) {
            continue;
        }
        const ConstKind ck = ConstKind(cr.kind);
        if (ck != ConstKind::SpecBool && ck != ConstKind::SpecScalar &&
                ck != ConstKind::Composite && ck != ConstKind::SpecOp) {
            continue;
        }
        emittedAnySpec = true;
        const TypeRecord& tr = pkg.type(cr.typeId);
        const bool isScalar = (ck == ConstKind::SpecBool || ck == ConstKind::SpecScalar);
        if (isScalar) {
            if (ctx.scratch.arraySizeConsts[c]) {
                appendPrefixedU32(outMsl, "#ifndef SPIRV_CROSS_CONSTANT_ID_", cr.specIdOrOp);
                appendPrefixedU32(outMsl, "\n#define SPIRV_CROSS_CONSTANT_ID_", cr.specIdOrOp);
                outMsl.push_back(' ');
                emitSpecDefaultLit(tr, ctx.scratch.evalWords[c], false, outMsl);
                outMsl += "\n#endif\n";
            } else {
                emitMslSpecHdr(ctx, cr.typeId, c, "_tmp [[function_constant(", outMsl);
                appendU32(outMsl, cr.specIdOrOp);
                outMsl += ")]];\n";
            }
        }
        emitMslSpecHdr(ctx, cr.typeId, c, " = ", outMsl);
        if (isScalar) {
            if (ctx.scratch.arraySizeConsts[c]) {
                appendPrefixedU32(outMsl, "SPIRV_CROSS_CONSTANT_ID_", cr.specIdOrOp);
            } else {
                appendPrefixedU32(outMsl, "is_function_constant_defined(_sc_", c);
                appendPrefixedU32(outMsl, "_tmp) ? _sc_", c);
                outMsl += "_tmp : ";
                emitSpecDefaultLit(tr, ctx.scratch.evalWords[c], true, outMsl);
            }
            outMsl += ";\n";
        } else if (ck == ConstKind::Composite) {
            const bool braceInit = (TypeKind(tr.kind) == TypeKind::Array ||
                    TypeKind(tr.kind) == TypeKind::Struct);
            emitMslType(ctx, cr.typeId, PrecisionClass::High32, outMsl, false);
            outMsl += braceInit ? "{ " : "(";
            const uint16_t arity = pkg.constArity(cr);
            for (uint16_t k = 0u; k < arity; ++k) {
                if (FILAIR_UNLIKELY(ctx.failed ||
                        combinedExceedsCap(outMsl.size(), extraSz, ctx.scratch.helpersBuf.size(),
                                ctx.scratch.bodyBuf.size()))) {
                    ctx.failed = true;
                    return;
                }
                if (k > 0u) {
                    outMsl += ", ";
                }
                emitConstExpr(ctx, pkg.constChildOf(uint16_t(c), k),
                        PrecisionClass::High32, 0u, outMsl);
            }
            outMsl += braceInit ? " };\n" : ");\n";
        } else {
            ScopedTmpGroup tmps(ctx);
            TextBuffer* args[3] = { &tmps.push(), &tmps.push(), &tmps.push() };
            for (uint16_t k = 0u; k < cr.arity && k < 3u; ++k) {
                emitConstExpr(ctx, pkg.constChildOf(uint16_t(c), k),
                        PrecisionClass::High32, 0u, *args[k]);
            }
            if (FILAIR_UNLIKELY(ctx.failed ||
                    !mulFitsBudget(args[0]->size(), 4u, 128u) ||
                    !mulFitsBudget(args[1]->size(), 5u, 128u) ||
                    combinedExceedsCap(args[0]->size() * 4u + 128u, args[1]->size() * 5u,
                            args[2]->size()))) {
                ctx.failed = true;
                return;
            }
            emitSpecConstOpExpr(cr.specIdOrOp, *args[0], *args[1], *args[2], outMsl,
                    TypeKind(tr.kind));
        }
    }
    if (emittedAnySpec) {
        outMsl.push_back('\n');
    }
}

} // namespace

bool rehydrateMsl(const UirPackageView& pkg, uint32_t entryIdx, const RehydrateOptions& opts,
        TextBuffer& outMsl) {
    if (!pkg.valid() || entryIdx >= pkg.entryCount()) {
        outMsl.clear();
        return false;
    }
    const EntryRecord& entry = pkg.entry(entryIdx);
    if (entry.rootFuncId >= pkg.uniqueFuncCount() || entry.stage > 1u) {
        outMsl.clear();
        return false;
    }
    const FuncRecord& fn = pkg.func(entry.rootFuncId);
    if (FILAIR_UNLIKELY((fn.funcFlags & FUNC_EXTERNAL_IMPORT) != 0u ||
            fn.retTypeId != TYPE_VOID || fn.paramCount != 0u)) {
        outMsl.clear();
        return false;
    }

    static thread_local MslScratch tlsScratch;
    tlsScratch.reset(pkg);
    const uint32_t entryLvStart = pkg.funcLocalVarStart(entry.rootFuncId);
    MslEmitCtx ctx{ pkg, entry, &fn, opts, tlsScratch };
    ctx.fnLvStart = entryLvStart;
    ctx.fnId = entry.rootFuncId;
    ctx.isEntry = true;
    const uint64_t ptrMix =
            uint64_t(reinterpret_cast<std::uintptr_t>(&ctx)) ^
            (uint64_t(reinterpret_cast<std::uintptr_t>(&pkg)) >> 3u) ^
            (uint64_t(reinterpret_cast<std::uintptr_t>(pkg.header())) >> 4u);
    uint32_t seed = 2166136261u ^ uint32_t(ptrMix) ^ uint32_t(ptrMix >> 32u) ^
            (++tlsScratch.hashSeq * 0x9e3779b9u);
    seed ^= seed >> 16u;
    seed *= 0x85ebca6bu;
    seed ^= seed >> 13u;
    ctx.hashSeed = seed;
    auto failExit = [&]() -> bool {
        outMsl.clear();
        tlsScratch.releaseOversized();
        return false;
    };
    ctx.blockCount = pkg.blockCount();
    pkg.evaluateConstants(opts, /*flipRenderTargetY=*/true,
            ctx.scratch.evalWords.data(), ctx.scratch.isSpecConst.data(), false);

    const bool hasFuncExt = pkg.hasFuncExt();
    if (hasFuncExt && FILAIR_UNLIKELY(!collectReachableFuncs(pkg, entry.rootFuncId,
            ctx.scratch.evalWords.data(), ctx.scratch.isSpecConst.data(),
            ctx.scratch.callGraph))) {
        return failExit();
    }
    const bool hasHelpers = hasFuncExt && !ctx.scratch.callGraph.topoOrder.empty();

    auto& inGlobals = ctx.scratch.inGlobals;
    auto& outGlobals = ctx.scratch.outGlobals;
    for (uint32_t i = 0u; i < entry.ifaceCount; ++i) {
        const uint16_t gId = pkg.ifaceGlobalId(entry.ifaceStart + i);
        if (FILAIR_UNLIKELY(!pkg.isGlobalPresent(gId))) {
            return failExit();
        }
        if (ctx.scratch.bodyUsedGlobals[gId]) {
            continue;
        }
        ctx.scratch.bodyUsedGlobals[gId] = 1u;
        const GlobalRecord& gr = pkg.global(gId);
        if (FILAIR_UNLIKELY(!pkg.isTypePresent(gr.valueTypeId))) {
            return failExit();
        }
        const auto sc = spv::StorageClass(gr.storageClass);
        const TypeRecord& vt = pkg.type(gr.valueTypeId);

        if (sc == spv::StorageClass::PushConstant) {
            ctx.pushConstGlobalIdx = gId;
            ctx.pushConstTypeId = gr.valueTypeId;
        } else if (sc == spv::StorageClass::Uniform) {
            if (TypeKind(vt.kind) == TypeKind::Struct) {
                ctx.scratch.structInUbo[gr.valueTypeId] |= 1u;
            }
        } else if (sc == spv::StorageClass::StorageBuffer) {
            // marked in usedStructTypes after emitBlock if referenced
        } else if (gr.flags & GF_HAS_BUILTIN) {
            switch (spv::BuiltIn(gr.builtIn())) {
                case spv::BuiltIn::Position:
                case spv::BuiltIn::PointSize:
                case spv::BuiltIn::ClipDistance:  ctx.hasMainOut = true; break;
                case spv::BuiltIn::FragDepth:
                    ctx.hasMainOut = true;
                    ctx.hasFragDepthOut = true;
                    break;
                case spv::BuiltIn::VertexId:
                case spv::BuiltIn::VertexIndex:   ctx.mainParamMask |= (1u << 1u); break;
                case spv::BuiltIn::InstanceId:
                case spv::BuiltIn::InstanceIndex: ctx.mainParamMask |= (1u << 2u); break;
                case spv::BuiltIn::FragCoord:     ctx.mainParamMask |= (1u << 3u); break;
                case spv::BuiltIn::FrontFacing:   ctx.mainParamMask |= (1u << 4u); break;
                case spv::BuiltIn::PointCoord:    ctx.mainParamMask |= (1u << 5u); break;
                case spv::BuiltIn::ViewIndex:     ctx.mainParamMask |= (1u << 6u); break;
                case spv::BuiltIn::SampleId:      ctx.mainParamMask |= (1u << 7u); break;
                case spv::BuiltIn::SampleMask:
                    if (sc == spv::StorageClass::Input) {
                        ctx.mainParamMask |= (1u << 8u);
                    } else {
                        ctx.needglSampleMaskOut = true;
                        ctx.hasMainOut = true;
                    }
                    break;
                default: break;
            }
        } else if (sc == spv::StorageClass::Input) {
            if (TypeKind(vt.kind) == TypeKind::Struct && (vt.flags & TF_IS_BLOCK)) {
                ctx.hasMainOut = true;
            } else {
                pushU32(inGlobals, gId);
                ctx.hasMainIn = true;
            }
        } else if (sc == spv::StorageClass::Output) {
            if (TypeKind(vt.kind) == TypeKind::Struct && (vt.flags & TF_IS_BLOCK)) {
                ctx.hasMainOut = true;
            } else {
                pushU32(outGlobals, gId);
                ctx.hasMainOut = true;
            }
        }
    }
    if (hasHelpers) {
        ctx.scratch.entryIfaceMask.assign(pkg.globalCount(), 0u);
        if (pkg.globalCount() > 0u) {
            std::memcpy(ctx.scratch.entryIfaceMask.data(),
                    ctx.scratch.bodyUsedGlobals.data(), pkg.globalCount());
        }
    }
    ctx.scratch.bodyUsedGlobals.assign(pkg.globalCount(), 0u);
    if (entry.stage == 0u) {
        ctx.hasMainOut = true;
    }

    sortGlobalsByLoc(pkg, inGlobals, ctx.scratch.setDescs);
    sortGlobalsByLoc(pkg, outGlobals, ctx.scratch.setDescs);

    const MslProfileSlice profSlice = pkg.mslProfile(uint32_t(entry.supportedApiMask >> 4u));
    const MslSidebandDesc* profDescs =
            (profSlice.count > 0u && pkg.mslDescs() != nullptr)
                    ? (pkg.mslDescs() + profSlice.start) : nullptr;
    const uint32_t profDescCount = profDescs ? profSlice.count : 0u;
    ctx.profDescs = profDescs;
    ctx.profDescCount = profDescCount;
    const uint8_t myStageBit = (entry.stage == 0u) ? 1u : 2u;

    bool stageHasAnyDynamicDesc = false;
    if (profDescCount > 0u) {
        for (uint32_t d = 0u; d < profDescCount; ++d) {
            const MslSidebandDesc& sd = profDescs[d];
            if ((sd.stageMask & myStageBit) != 0u) {
                if (sd.set < kMslMaxDescriptorSets) {
                    ctx.stageSetMask |= uint8_t(1u << sd.set);
                }
                if ((sd.kindAndFlags & 0x80u) != 0u) {
                    stageHasAnyDynamicDesc = true;
                    if (sd.set < 16u) {
                        const uint32_t bitIdx = (uint32_t(sd.set) << 8u) | uint32_t(sd.binding);
                        ctx.scratch.dynDescBits[bitIdx >> 6u] |=
                                (uint64_t(1u) << (bitIdx & 63u));
                        if (hasHelpers && sd.set < kMslMaxDescriptorSets) {
                            const uint8_t kind = sd.kindAndFlags & 0x1Fu;
                            const uint64_t mask = (kind == 0u) ? 1u : (kind == 1u ? 2u : 3u);
                            ctx.scratch.dynDescKinds[bitIdx >> 5u] |=
                                    mask << ((bitIdx & 31u) * 2u);
                        }
                    }
                }
            }
        }
        uint32_t blockCount = 0u;
        for (uint32_t t = kSharedTypeBase; t < pkg.typeCount(); ++t) {
            if (!pkg.isTypePresent(uint16_t(t))) {
                continue;
            }
            const TypeRecord& tr = pkg.type(uint16_t(t));
            if (TypeKind(tr.kind) == TypeKind::Struct && (tr.flags & TF_IS_BLOCK)) {
                ++blockCount;
            }
        }
        if (blockCount > 0u) {
            const uint32_t bmCap = nextPow2U32(blockCount * 2u);
            auto& bm = ctx.scratch.blockTypeMap;
            bm.assign(bmCap, 0xFFFFFFFFu);
            auto insertBlock = [&](uint16_t tid) {
                if (tid == ctx.pushConstTypeId || !pkg.isTypePresent(tid)) {
                    return;
                }
                const TypeRecord& tr = pkg.type(tid);
                if (TypeKind(tr.kind) != TypeKind::Struct || !(tr.flags & TF_IS_BLOCK)) {
                    return;
                }
                const char* nm = pkg.getString(tr.countOrNameId);
                if (!nm || !nm[0]) {
                    return;
                }
                size_t slot = 0u;
                if (!findBlockTypeSlot(ctx, nm, slot) && !ctx.failed) {
                    bm[slot] = tid;
                }
            };
            // Prefer this entry's own UBO/SSBO block TypeIds over other entries' variants
            // (e.g., desktop highp vs mobile mediump blocks sharing a name in -p all packages).
            for (uint32_t i = 0u; i < entry.ifaceCount && !ctx.failed; ++i) {
                const GlobalRecord& gr = pkg.global(pkg.ifaceGlobalId(entry.ifaceStart + i));
                const auto sc = spv::StorageClass(gr.storageClass);
                if (sc == spv::StorageClass::Uniform || sc == spv::StorageClass::StorageBuffer) {
                    insertBlock(gr.valueTypeId);
                }
            }
            for (uint32_t t = kSharedTypeBase; t < pkg.typeCount() && !ctx.failed; ++t) {
                insertBlock(uint16_t(t));
            }
        }
    }

    for (uint32_t d = 0u; d < profDescCount && !ctx.failed; ++d) {
        const MslSidebandDesc& sd = profDescs[d];
        const uint8_t kind = sd.kindAndFlags & 0x1Fu;
        if (kind == 0u && sd.typeNameStrId != 0u) {
            size_t slot = 0u;
            if (findBlockTypeSlot(ctx, pkg.getString(sd.typeNameStrId), slot)) {
                ctx.scratch.structInUbo[ctx.scratch.blockTypeMap[slot]] |= 1u;
            }
        }
    }
    for (uint32_t t = kSharedTypeBase; t < pkg.typeCount() && !ctx.failed; ++t) {
        if (ctx.scratch.structInUbo[t]) {
            markStructReach(ctx, uint16_t(t), true, true);
        }
    }
    for (uint32_t gId : inGlobals) {
        markStructReach(ctx, pkg.global(uint16_t(gId)).valueTypeId, false, false);
    }
    for (uint32_t gId : outGlobals) {
        markStructReach(ctx, pkg.global(uint16_t(gId)).valueTypeId, false, false);
    }

    bool hasPrivGlobals = false;
    for (uint32_t i = 0u; i < entry.ifaceCount && checkSize(ctx, ctx.scratch.bodyBuf); ++i) {
        const uint16_t gId = pkg.ifaceGlobalId(entry.ifaceStart + i);
        if (ctx.scratch.bodyUsedGlobals[gId]) {
            continue;
        }
        const GlobalRecord& gr = pkg.global(gId);
        if (spv::StorageClass(gr.storageClass) != spv::StorageClass::Private ||
                (gr.flags & GF_HAS_BUILTIN) != 0u) {
            continue;
        }
        const TypeRecord& vt = pkg.type(gr.valueTypeId);
        if (FILAIR_UNLIKELY(TypeKind(vt.kind) == TypeKind::Void ||
                (TypeKind(vt.kind) == TypeKind::Struct && (vt.flags & TF_IS_BLOCK) != 0u))) {
            ctx.failed = true;
            break;
        }
        ctx.scratch.bodyUsedGlobals[gId] = 1u;
        hasPrivGlobals = true;
        ctx.scratch.bodyBuf += "    ";
        emitMslType(ctx, gr.valueTypeId, PrecisionClass(gr.precClass), ctx.scratch.bodyBuf);
        ctx.scratch.bodyBuf.push_back(' ');
        emitVarIdentifier(pkg, gId, ctx.scratch.bodyBuf);
        ctx.scratch.bodyBuf += " = {};\n";
    }
    if (hasPrivGlobals) {
        ctx.scratch.bodyUsedGlobals.assign(pkg.globalCount(), 0u);
    }
    if (FILAIR_UNLIKELY(ctx.failed)) {
        return failExit();
    }
    if (hasHelpers) {
        // Pass 1: verify every helper's FuncExtMeta globals belong to entry.ifaceGlobals and mark
        // them used so main0 declares every threaded arg even if a branch inside the helper folds.
        for (const uint16_t fid : ctx.scratch.callGraph.topoOrder) {
            const FuncExtMeta* const ext = pkg.funcExt(fid);
            if (FILAIR_UNLIKELY(ext == nullptr || !consumeWork(ctx, ext->ifaceCount))) {
                return failExit();
            }
            for (uint32_t i = 0u; i < ext->ifaceCount; ++i) {
                const uint16_t gId = pkg.ifaceGlobalId(ext->ifaceStart + i);
                if (FILAIR_UNLIKELY(gId >= ctx.scratch.entryIfaceMask.size() ||
                        ctx.scratch.entryIfaceMask[gId] == 0u)) {
                    return failExit();
                }
                ctx.scratch.bodyUsedGlobals[gId] = 1u;
                const GlobalRecord& gr = pkg.global(gId);
                if ((gr.flags & GF_HAS_BUILTIN) != 0u) {
                    const spv::BuiltIn bi = spv::BuiltIn(gr.builtIn());
                    if (bi == spv::BuiltIn::PointSize) {
                        ctx.emittedPointSize = true;
                    } else if (bi == spv::BuiltIn::ClipDistance) {
                        ctx.emittedClipDistance = true;
                    }
                } else if (isSubpassGlobal(pkg, gr)) {
                    if (FILAIR_UNLIKELY(entry.stage != 1u)) {
                        return failExit();
                    }
                    const uint32_t attachIdx = (gr.flags & GF_HAS_INPUT_ATT)
                            ? uint32_t(gr.setOrBuiltIn >> 4u) : 0u;
                    const uint16_t attachBit = uint16_t(1u << attachIdx);
                    if ((ctx.subpassAttachMask & attachBit) == 0u) {
                        ctx.subpassAttachMask |= attachBit;
                        ctx.subpassGlobals[attachIdx] = gId;
                    } else if (FILAIR_UNLIKELY(ctx.subpassGlobals[attachIdx] != gId)) {
                        return failExit();
                    }
                }
            }
        }
        // Pass 2: emit plain static helpers in strict post-order; mark/clear only each helper's
        // slice in calleeAllowedGlobals to avoid O(F * G) zeroing.
        ctx.scratch.calleeAllowedGlobals.assign(pkg.globalCount(), 0u);
        TextBuffer& hbuf = ctx.scratch.helpersBuf;
        for (const uint16_t fid : ctx.scratch.callGraph.topoOrder) {
            if (FILAIR_UNLIKELY(!checkSize(ctx, hbuf))) {
                return failExit();
            }
            const FuncRecord& hf = pkg.func(fid);
            const uint32_t hLvStart = pkg.funcLocalVarStart(fid);
            const FuncExtMeta* const ext = pkg.funcExt(fid);
            for (uint32_t i = 0u; i < ext->ifaceCount; ++i) {
                ctx.scratch.calleeAllowedGlobals[pkg.ifaceGlobalId(ext->ifaceStart + i)] = 1u;
            }
            ctx.fn = &hf;
            ctx.fnId = fid;
            ctx.fnLvStart = hLvStart;
            ctx.isEntry = false;
            ctx.nextLetId = 0u;
            ctx.nextLpId = 0u;

            hbuf += "static ";
            emitMslType(ctx, hf.retTypeId, hf.retPrec(), hbuf);
            appendPrefixedU32(hbuf, " _fn", fid);
            hbuf.push_back('(');

            bool firstParam = true;
            for (uint32_t p = 0u; p < hf.paramCount && checkSize(ctx, hbuf); ++p) {
                if (!firstParam) {
                    hbuf += ", ";
                }
                firstParam = false;
                const LocalVarDecl& lvd = pkg.localVar(hLvStart + p);
                if (FILAIR_UNLIKELY(lvd.precClass > uint8_t(PrecisionClass::Explicit16))) {
                    ctx.failed = true;
                    break;
                }
                const uint8_t pf = lvd.flags;
                const PrecisionClass ppc = PrecisionClass(lvd.precClass);
                if (pf == uint8_t(LVF_PARAM_VAL)) {
                    emitMslType(ctx, lvd.valueTypeId, ppc, hbuf);
                    appendPrefixedU32(hbuf, " _l", p);
                } else if (pf == uint8_t(LVF_PARAM_IN)) {
                    hbuf += "thread const ";
                    emitMslType(ctx, lvd.valueTypeId, ppc, hbuf);
                    appendPrefixedU32(hbuf, "& _l", p);
                } else if (pf == uint8_t(LVF_PARAM_OUT) || pf == uint8_t(LVF_PARAM_INOUT)) {
                    hbuf += "thread ";
                    emitMslType(ctx, lvd.valueTypeId, ppc, hbuf);
                    appendPrefixedU32(hbuf, "& _l", p);
                } else if (pf == uint8_t(LVF_PARAM_UC) || pf == uint8_t(LVF_PARAM_UC_EXT)) {
                    const TypeRecord& vtr = pkg.type(lvd.valueTypeId);
                    const TypeKind vk = TypeKind(vtr.kind);
                    if (vk == TypeKind::SampledImage) {
                        if (FILAIR_UNLIKELY(!pkg.isTypePresent(vtr.subTypeId))) {
                            ctx.failed = true;
                            break;
                        }
                        emitMslImageTypeFromTypeRec(ctx, pkg.type(vtr.subTypeId), hbuf);
                        appendPrefixedU32(hbuf, " _l", p);
                        appendPrefixedU32(hbuf, ", sampler _l", p);
                        hbuf += "Smplr";
                    } else if (vk == TypeKind::Image) {
                        emitMslImageTypeFromTypeRec(ctx, vtr, hbuf);
                        appendPrefixedU32(hbuf, " _l", p);
                    } else if (vk == TypeKind::Sampler) {
                        appendPrefixedU32(hbuf, "sampler _l", p);
                    } else {
                        ctx.failed = true;
                        break;
                    }
                } else {
                    ctx.failed = true;
                    break;
                }
            }
            if (!ctx.failed) {
                emitMslThreadedParams(ctx, fid, /*isDecl=*/true, firstParam, hbuf);
            }
            hbuf += ") {\n";
            for (uint32_t lv = hf.paramCount;
                    lv < hf.localVarCount && checkSize(ctx, hbuf); ++lv) {
                const LocalVarDecl& lvd = pkg.localVar(hLvStart + lv);
                if (FILAIR_UNLIKELY(lvd.flags != uint8_t(LVF_LOCAL))) {
                    ctx.failed = true;
                    break;
                }
                hbuf += "    ";
                emitMslType(ctx, lvd.valueTypeId, PrecisionClass(lvd.precClass), hbuf);
                appendPrefixedU32(hbuf, " _l", lv);
                hbuf += " = {};\n";
            }
            const bool endedWithRetVal =
                    ctx.failed ? false : emitBlock(ctx, hf.rootBlockId, 1u, hbuf);
            if (hf.retTypeId != TYPE_VOID && !endedWithRetVal) {
                hbuf += "    return {};\n";
            }
            hbuf += "}\n\n";
            for (uint32_t i = 0u; i < ext->ifaceCount; ++i) {
                ctx.scratch.calleeAllowedGlobals[pkg.ifaceGlobalId(ext->ifaceStart + i)] = 0u;
            }
            if (FILAIR_UNLIKELY(ctx.failed || tlsScratch.totalTmpWritten > kMaxTotalTmpBytes)) {
                return failExit();
            }
            FILAIR_ASSERT(ctx.scratch.letIds.empty() && ctx.scratch.letTypePrecs.empty() &&
                    ctx.breakDepth == 0u && ctx.scratch.callGraph.callPtrArgs.empty());
        }
        ctx.fn = &fn;
        ctx.fnId = entry.rootFuncId;
        ctx.fnLvStart = entryLvStart;
        ctx.isEntry = true;
        ctx.nextLetId = 0u;
        ctx.nextLpId = 0u;
    }
    for (uint32_t lv = 0u; lv < fn.localVarCount && checkSize(ctx, ctx.scratch.bodyBuf); ++lv) {
        const LocalVarDecl& lvd = pkg.localVar(entryLvStart + lv);
        if (FILAIR_UNLIKELY(lvd.flags != uint8_t(LVF_LOCAL))) {
            ctx.failed = true;
            break;
        }
        ctx.scratch.bodyBuf += "    ";
        emitMslType(ctx, lvd.valueTypeId, PrecisionClass(lvd.precClass), ctx.scratch.bodyBuf);
        appendPrefixedU32(ctx.scratch.bodyBuf, " _l", lv);
        ctx.scratch.bodyBuf += " = {};\n";
    }
    emitBlock(ctx, fn.rootBlockId, 1u, ctx.scratch.bodyBuf);

    if (FILAIR_UNLIKELY(ctx.failed || tlsScratch.totalTmpWritten > kMaxTotalTmpBytes)) {
        return failExit();
    }

    const bool pushConstUsed = (ctx.pushConstGlobalIdx != 0xFFFFFFFFu) &&
            (ctx.scratch.bodyUsedGlobals[ctx.pushConstGlobalIdx] != 0u);
    if (pushConstUsed && ctx.pushConstTypeId < ctx.scratch.usedStructTypes.size()) {
        ctx.scratch.usedStructTypes[ctx.pushConstTypeId] |= 1u;
    }

    bool setReferenced[kMslMaxDescriptorSets] = {};
    uint64_t refDynBits[kMslMaxDescriptorSets * 4u] = {}; // 256 bindings per set
    for (uint32_t i = 0u; i < entry.ifaceCount; ++i) {
        const uint16_t gId = pkg.ifaceGlobalId(entry.ifaceStart + i);
        if (!ctx.scratch.bodyUsedGlobals[gId]) {
            continue;
        }
        const GlobalRecord& gr = pkg.global(gId);
        const auto sc = spv::StorageClass(gr.storageClass);
        const TypeRecord& vt = pkg.type(gr.valueTypeId);
        if ((sc == spv::StorageClass::Uniform || sc == spv::StorageClass::StorageBuffer ||
                (sc == spv::StorageClass::UniformConstant && !isSubpassImageType(vt))) &&
                (gr.flags & GF_HAS_SET_BND)) {
            const uint8_t s = gr.setOrBuiltIn & 0xFu;
            if (FILAIR_UNLIKELY(s >= kMslMaxDescriptorSets)) {
                return failExit(); // no argument-buffer slot for this set: fail loudly
            }
            setReferenced[s] = true;
            if (sc == spv::StorageClass::Uniform || sc == spv::StorageClass::StorageBuffer) {
                const uint32_t bit = uint32_t(s) * 256u + uint32_t(gr.bindingOrLoc);
                refDynBits[bit >> 6u] |= (uint64_t(1u) << (bit & 63u));
            }
        }
        if ((sc == spv::StorageClass::Uniform || sc == spv::StorageClass::StorageBuffer) &&
                TypeKind(vt.kind) == TypeKind::Struct) {
            ctx.scratch.usedStructTypes[gr.valueTypeId] |= 1u;
        }
    }
    for (uint32_t d = 0u; d < profDescCount && !ctx.failed; ++d) {
        const MslSidebandDesc& sd = profDescs[d];
        if (sd.set >= kMslMaxDescriptorSets || !setReferenced[sd.set] ||
                (sd.stageMask & myStageBit) == 0u) {
            continue;
        }
        const uint8_t kind = sd.kindAndFlags & 0x1Fu;
        if ((kind == 0u || kind == 1u) && sd.typeNameStrId != 0u) {
            size_t slot = 0u;
            if (findBlockTypeSlot(ctx, pkg.getString(sd.typeNameStrId), slot)) {
                ctx.scratch.usedStructTypes[ctx.scratch.blockTypeMap[slot]] |= 1u;
            }
        }
    }

    for (uint32_t t = kSharedTypeBase; t < pkg.typeCount() && !ctx.failed; ++t) {
        if (ctx.scratch.usedStructTypes[t]) {
            markStructReach(ctx, uint16_t(t), ctx.scratch.structInUbo[t] != 0u, false);
        }
    }

    if (opts.specMode == SpecConstMode::NATIVE) {
        for (int pass = 0; pass < 2 && !ctx.failed; ++pass) {
            for (uint32_t c = pkg.constCount(); c-- > kBuiltinConstCount;) {
                if (!ctx.scratch.usedConsts[c]) {
                    continue;
                }
                const ConstRecord& cr = pkg.constant(uint16_t(c));
                const ConstKind ck = ConstKind(cr.kind);
                const uint16_t ar = (ck == ConstKind::Composite) ? pkg.constArity(cr)
                        : (ck == ConstKind::SpecOp ? cr.arity : uint16_t(0u));
                if (FILAIR_UNLIKELY(ar > 0u && !consumeWork(ctx, ar))) {
                    break;
                }
                const bool forArrSize = ctx.scratch.arraySizeConsts[c] != 0u;
                for (uint16_t k = 0u; k < ar; ++k) {
                    const uint16_t ch = pkg.constChildOf(uint16_t(c), k);
                    if (ch < ctx.scratch.isSpecConst.size() && ctx.scratch.isSpecConst[ch]) {
                        ctx.scratch.usedConsts[ch] = 1u;
                        if (forArrSize) {
                            ctx.scratch.arraySizeConsts[ch] = 1u;
                        }
                    }
                }
            }
            if (pass == 0) {
                for (uint32_t c = kBuiltinConstCount; c < pkg.constCount() && !ctx.failed; ++c) {
                    if (!ctx.scratch.isSpecConst[c] || !ctx.scratch.usedConsts[c]) {
                        continue;
                    }
                    const uint16_t cTy = pkg.constant(uint16_t(c)).typeId;
                    markStructReach(ctx, cTy, false, false);
                    if (pkg.isTypePresent(cTy) &&
                            TypeKind(pkg.type(cTy).kind) == TypeKind::Array) {
                        ctx.helperMask |= MH_UNSAFE_ARRAY;
                    }
                }
            }
        }
    }

    TextBuffer& sbuf = ctx.scratch.structBuf;

    // Topological post-order DFS struct emission (3-color cycle detection + depth guard)
    auto emitStructDefRec = [&](uint16_t tyId, uint32_t depth, auto& self) -> void {
        if (FILAIR_UNLIKELY(!checkSize(ctx, sbuf) || depth > kMaxTypeRecursionDepth ||
                !consumeWork(ctx, 1u) || !pkg.isTypePresent(tyId))) {
            if (depth > kMaxTypeRecursionDepth) {
                ctx.failed = true;
            }
            return;
        }
        const TypeRecord& tr = pkg.type(tyId);
        if (TypeKind(tr.kind) == TypeKind::Array || TypeKind(tr.kind) == TypeKind::RuntimeArray) {
            self(tr.subTypeId, depth + 1u, self);
            return;
        }
        if (TypeKind(tr.kind) != TypeKind::Struct || !ctx.scratch.usedStructTypes[tyId]) {
            return;
        }
        if (ctx.scratch.emittedStructTypes[tyId] == 2u) {
            return;
        }
        if (ctx.scratch.emittedStructTypes[tyId] == 1u) {
            ctx.failed = true;
            return;
        }
        ctx.scratch.emittedStructTypes[tyId] = 1u;

        for (uint32_t f = 0u; f < tr.rowsOrFmt; ++f) {
            if (pkg.field(tr.subTypeId + f).flags &
                    (FF_BUILTIN_POS | FF_BUILTIN_PTSZ | FF_BUILTIN_CLIP)) {
                ctx.scratch.emittedStructTypes[tyId] = 2u;
                return;
            }
        }
        for (uint32_t f = 0u; f < tr.rowsOrFmt; ++f) {
            self(pkg.field(tr.subTypeId + f).fieldTypeId, depth + 1u, self);
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
        }

        const bool isPush = (tyId == ctx.pushConstTypeId);
        const bool explicitLayout = isExplicitLayoutStruct(pkg, tyId);

        sbuf += "struct ";
        if (explicitLayout && ctx.scratch.structInUbo[tyId] && !isPush) {
            sbuf += "alignas(16) ";
        }
        const size_t nmOffSz = sbuf.size();
        emitMslType(ctx, tyId, PrecisionClass::High32, sbuf, false);
        const size_t nmLenSz = sbuf.size() - nmOffSz;
        if (profDescCount > 0u && nmLenSz > 0u && sbuf.size() <= MAX_REHYDRATED_SHADER_SIZE) {
            pushU32(ctx.scratch.emittedNameSpans, uint32_t(nmOffSz));
            pushU32(ctx.scratch.emittedNameSpans, uint32_t(nmLenSz));
        }
        sbuf += " {\n";

        uint32_t cursor = 0u;
        uint32_t padIdx = 0u;
        for (uint32_t f = 0u; f < tr.rowsOrFmt && checkSize(ctx, sbuf); ++f) {
            const StructFieldRecord& fr = pkg.field(tr.subTypeId + f);
            if (explicitLayout) {
                uint32_t fieldSize = 0u;
                uint32_t fieldAlign = 1u;
                computeFieldMslSizeAndAlign(ctx, tyId, f, fieldSize, fieldAlign);
                if (FILAIR_UNLIKELY(ctx.failed || fieldAlign == 0u ||
                        fr.byteOffset < cursor || (fr.byteOffset % fieldAlign) != 0u)) {
                    ctx.failed = true;
                    return;
                }
                if (fr.byteOffset > cursor) {
                    appendPrefixedU32(sbuf, "    char _pad", padIdx++);
                    sbuf.push_back('[');
                    appendU32(sbuf, fr.byteOffset - cursor);
                    sbuf += "];\n";
                    cursor = fr.byteOffset;
                }
                emitStructFieldDecl(ctx, tyId, f, sbuf);
                cursor = safeAddU32(ctx, cursor, fieldSize);
            } else {
                emitStructFieldDecl(ctx, tyId, f, sbuf);
            }
        }
        sbuf += "};\n\n";
        ctx.scratch.emittedStructTypes[tyId] = 2u;
    };
    for (uint32_t i = kSharedTypeBase; i < pkg.typeCount() && checkSize(ctx, sbuf); ++i) {
        if (ctx.scratch.usedStructTypes[i]) {
            emitStructDefRec(uint16_t(i), 0u, emitStructDefRec);
        }
    }

    if (profDescCount > 0u && checkSize(ctx, sbuf)) {
        size_t nameUsed = 0u;
        const auto& spans = ctx.scratch.emittedNameSpans;
        const uint32_t initCap = nextPow2U32(uint32_t(spans.size()));
        ctx.scratch.nameTable.assign(size_t(initCap) * 2u, 0u);
        for (size_t si = 0u; si < spans.size() && !ctx.failed; si += 2u) {
            insertSbufName(ctx, sbuf, spans[si], spans[si + 1u], nameUsed);
        }
        for (uint32_t d = 0u; d < profDescCount && checkSize(ctx, sbuf); ++d) {
            const MslSidebandDesc& sd = profDescs[d];
            if (sd.set >= kMslMaxDescriptorSets || !setReferenced[sd.set] ||
                    (sd.stageMask & myStageBit) == 0u) {
                continue;
            }
            const uint8_t kind = sd.kindAndFlags & 0x1Fu;
            if ((kind == 0u || kind == 1u) && sd.typeNameStrId != 0u) {
                const char* wantNm = pkg.getString(sd.typeNameStrId);
                if (wantNm && wantNm[0]) {
                    const size_t wlen = std::strlen(wantNm);
                    if (FILAIR_UNLIKELY(wlen > MAX_REHYDRATED_SHADER_SIZE)) {
                        ctx.failed = true;
                        break;
                    }
                    const uint32_t wlen32 = uint32_t(wlen);
                    size_t slot = 0u;
                    if (!findSbufNameSlot(ctx, sbuf, wantNm, wlen32, slot)) {
                        if (FILAIR_UNLIKELY(ctx.failed ||
                                combinedExceedsCap(sbuf.size(), ctx.scratch.helpersBuf.size(),
                                        wlen, 9u))) {
                            ctx.failed = true;
                            break;
                        }
                        sbuf += "struct ";
                        const uint32_t fwdOff = uint32_t(sbuf.size());
                        sbuf.append(wantNm, wlen);
                        sbuf += ";\n";
                        insertSbufName(ctx, sbuf, fwdOff, wlen32, nameUsed, false);
                    }
                }
            }
        }
    }

    bool setPresent[kMslMaxDescriptorSets] = {};
    auto& dynBufParams = ctx.scratch.dynBufParams;
    auto isReferencedDynamicUbo = [&](uint8_t s, uint8_t b) noexcept -> bool {
        const uint32_t bit = uint32_t(s) * 256u + uint32_t(b);
        return (refDynBits[bit >> 6u] & (uint64_t(1u) << (bit & 63u))) != 0u;
    };

    for (uint8_t setIdx = 0u; setIdx < kMslMaxDescriptorSets && checkSize(ctx, sbuf); ++setIdx) {
        if (!setReferenced[setIdx]) {
            continue;
        }
        auto& setDescs = ctx.scratch.setDescs;
        setDescs.clear();
        for (uint32_t d = 0u; d < profDescCount; ++d) {
            const MslSidebandDesc& sd = profDescs[d];
            if (sd.set != setIdx || (sd.stageMask & myStageBit) == 0u) {
                continue;
            }
            if ((sd.kindAndFlags & 0x80u) != 0u && isReferencedDynamicUbo(setIdx, sd.binding)) {
                const uint32_t slotPlus1 = (sd.stageMask >> 2u) & 0x3u;
                const uint32_t dynSlot = slotPlus1 > 0u ? (slotPlus1 - 1u) : 0u;
                pushU32(dynBufParams, (d << 2u) | dynSlot);
            }
            pushU32(setDescs, d);
        }
        if (setDescs.empty()) {
            continue;
        }
        setPresent[setIdx] = true;
        appendPrefixedU32(sbuf, "struct spvDescriptorSetBuffer", setIdx);
        sbuf += " {\n";
        for (uint32_t dIdx : setDescs) {
            if (FILAIR_UNLIKELY(!checkSize(ctx, sbuf))) {
                break;
            }
            const MslSidebandDesc& sd = profDescs[dIdx];
            const uint8_t kind = sd.kindAndFlags & 0x1Fu;
            const uint32_t mslId = 2u * uint32_t(sd.binding);
            const char* fieldNm = pkg.getString(sd.nameStrId);
            if (kind == 0u || kind == 1u) {
                sbuf += (kind == 0u) ? "    constant " : "    device ";
                sbuf += pkg.getString(sd.typeNameStrId);
                sbuf += "* ";
                sbuf += fieldNm;
                appendPrefixedU32(sbuf, " [[id(", mslId);
                sbuf += ")]];\n";
            } else {
                sbuf += "    ";
                emitMslTextureTypeFromDesc(ctx, sd.kindAndFlags, false, sbuf);
                sbuf.push_back(' ');
                sbuf += fieldNm;
                appendPrefixedU32(sbuf, " [[id(", mslId);
                sbuf += ")]];\n    sampler ";
                sbuf += fieldNm;
                appendPrefixedU32(sbuf, "Smplr [[id(", mslId + 1u);
                sbuf += ")]];\n";
            }
        }
        sbuf += "};\n\n";
    }

    auto emitIoFields = [&](const std::vector<uint32_t>& globs, const char* directAttr) {
        for (uint32_t gId32 : globs) {
            const uint16_t gId = uint16_t(gId32);
            if (FILAIR_UNLIKELY(!checkSize(ctx, sbuf))) {
                break;
            }
            const GlobalRecord& gr = pkg.global(gId);
            sbuf += "    ";
            emitMslType(ctx, gr.valueTypeId, PrecisionClass(gr.precClass), sbuf, false);
            sbuf.push_back(' ');
            emitVarIdentifier(pkg, gId, sbuf);
            if (directAttr) {
                appendPrefixedU32(sbuf, directAttr, gr.bindingOrLoc);
                sbuf += ")]];\n";
            } else {
                appendPrefixedU32(sbuf, " [[user(locn", gr.bindingOrLoc);
                sbuf += ")]]";
                if (gr.flags & GF_FLAT) {
                    sbuf += " [[flat]]";
                }
                sbuf += ";\n";
            }
        }
    };

    if (ctx.hasMainOut && checkSize(ctx, sbuf)) {
        sbuf += "struct main0_out {\n";
        emitIoFields(outGlobals, (entry.stage == 1u) ? " [[color(" : nullptr);
        if (entry.stage == 0u) {
            sbuf += "    float4 gl_Position [[position]];\n";
            if (ctx.emittedPointSize) {
                sbuf += "    float gl_PointSize [[point_size]];\n";
            }
            if (ctx.emittedClipDistance || (entry.featureFlags & FEAT_USES_CLIP_DISTANCE)) {
                sbuf += "    float gl_ClipDistance [[clip_distance]] [2];\n";
            }
        }
        if (entry.stage == 1u && ctx.hasFragDepthOut) {
            sbuf += "    float gl_FragDepth [[depth(any)]];\n";
        }
        if (ctx.needglSampleMaskOut) {
            sbuf += "    uint gl_SampleMask [[sample_mask]];\n";
        }
        sbuf += "};\n\n";
    }

    if (ctx.hasMainIn && checkSize(ctx, sbuf)) {
        sbuf += "struct main0_in {\n";
        emitIoFields(inGlobals, (entry.stage == 0u) ? " [[attribute(" : nullptr);
        sbuf += "};\n\n";
    }

    if (FILAIR_UNLIKELY(ctx.failed ||
            combinedExceedsCap(sbuf.size(), ctx.scratch.helpersBuf.size(),
                    ctx.scratch.bodyBuf.size()))) {
        return failExit();
    }

    outMsl.clear();
    const size_t est = sbuf.size() + ctx.scratch.helpersBuf.size() +
            ctx.scratch.bodyBuf.size() + 4096u;
    const size_t reserveTarget =
            est < MAX_REHYDRATED_SHADER_SIZE ? est : MAX_REHYDRATED_SHADER_SIZE;
    if (outMsl.capacity() < reserveTarget) {
        outMsl.reserve(reserveTarget);
    }
    outMsl += "#include <metal_stdlib>\n#include <simd/simd.h>\nusing namespace metal;\n\n";

    static constexpr const char* kMslHelperSources[13] = {
        /* 0: spvUnsafeArray */
        "template<typename T, size_t Num>\n"
        "struct spvUnsafeArray {\n"
        "    T elements[Num ? Num : 1];\n"
        "    thread T& operator [] (size_t pos) thread { return elements[pos]; }\n"
        "    constexpr const thread T& operator [] (size_t pos) const thread { return elements[pos]; }\n"
        "    device T& operator [] (size_t pos) device { return elements[pos]; }\n"
        "    constexpr const device T& operator [] (size_t pos) const device { return elements[pos]; }\n"
        "    constexpr const constant T& operator [] (size_t pos) const constant { return elements[pos]; }\n"
        "};\n\n",
        /* 1: spvPaddedStd140 */
        "template<typename T>\n"
        "struct spvPaddedStd140 {\n"
        "    alignas(16) T data;\n"
        "};\n\n",
        /* 2: spvPaddedArrayElement */
        "template<typename T, uint Stride>\n"
        "struct spvPaddedArrayElement {\n"
        "    T data;\n"
        "    char _pad[Stride - sizeof(T)];\n"
        "};\n\n",
        /* 3: _filair_cast_mat */
        "template<typename DstT, typename SrcT, int Cols, int Rows>\n"
        "inline matrix<DstT, Cols, Rows> _filair_cast_mat(matrix<SrcT, Cols, Rows> m) {\n"
        "    matrix<DstT, Cols, Rows> r;\n"
        "    for (int c = 0; c < Cols; ++c) r[c] = vec<DstT, Rows>(m[c]);\n"
        "    return r;\n"
        "}\n\n",
        /* 4: spvUnpackStd140Array */
        "template<typename DstT>\n"
        "struct _filair_elem_cast {\n"
        "    template<typename SrcT>\n"
        "    static inline DstT run(SrcT v) { return DstT(v); }\n"
        "};\n"
        "template<typename DstS, int C, int R>\n"
        "struct _filair_elem_cast<matrix<DstS, C, R>> {\n"
        "    template<typename SrcS>\n"
        "    static inline matrix<DstS, C, R> run(matrix<SrcS, C, R> m) {\n"
        "        matrix<DstS, C, R> r;\n"
        "        for (int c = 0; c < C; ++c) r[c] = vec<DstS, R>(m[c]);\n"
        "        return r;\n"
        "    }\n"
        "};\n"
        "template<typename DstT, typename WrapT, size_t N>\n"
        "inline spvUnsafeArray<DstT, N> spvUnpackStd140Array(thread const spvUnsafeArray<WrapT, N>& s) {\n"
        "    spvUnsafeArray<DstT, N> r;\n"
        "    for (size_t i = 0; i < N; ++i) r[i] = _filair_elem_cast<DstT>::run(s[i].data);\n"
        "    return r;\n"
        "}\n"
        "template<typename DstT, typename WrapT, size_t N>\n"
        "inline spvUnsafeArray<DstT, N> spvUnpackStd140Array(constant spvUnsafeArray<WrapT, N>& s) {\n"
        "    spvUnsafeArray<DstT, N> r;\n"
        "    for (size_t i = 0; i < N; ++i) r[i] = _filair_elem_cast<DstT>::run(s[i].data);\n"
        "    return r;\n"
        "}\n"
        "template<typename DstT, typename WrapT, size_t N>\n"
        "inline spvUnsafeArray<DstT, N> spvUnpackStd140Array(device const spvUnsafeArray<WrapT, N>& s) {\n"
        "    spvUnsafeArray<DstT, N> r;\n"
        "    for (size_t i = 0; i < N; ++i) r[i] = _filair_elem_cast<DstT>::run(s[i].data);\n"
        "    return r;\n"
        "}\n\n",
        /* 5: spvUnpackStd140Mat */
        "inline float2x2 spvUnpackStd140Mat(thread const spvUnsafeArray<spvPaddedStd140<float2>, 2>& m) { return float2x2(m[0].data, m[1].data); }\n"
        "inline float2x2 spvUnpackStd140Mat(constant spvUnsafeArray<spvPaddedStd140<float2>, 2>& m) { return float2x2(m[0].data, m[1].data); }\n"
        "inline float2x2 spvUnpackStd140Mat(device const spvUnsafeArray<spvPaddedStd140<float2>, 2>& m) { return float2x2(m[0].data, m[1].data); }\n"
        "inline float3x2 spvUnpackStd140Mat(thread const spvUnsafeArray<spvPaddedStd140<float2>, 3>& m) { return float3x2(m[0].data, m[1].data, m[2].data); }\n"
        "inline float3x2 spvUnpackStd140Mat(constant spvUnsafeArray<spvPaddedStd140<float2>, 3>& m) { return float3x2(m[0].data, m[1].data, m[2].data); }\n"
        "inline float3x2 spvUnpackStd140Mat(device const spvUnsafeArray<spvPaddedStd140<float2>, 3>& m) { return float3x2(m[0].data, m[1].data, m[2].data); }\n"
        "inline float4x2 spvUnpackStd140Mat(thread const spvUnsafeArray<spvPaddedStd140<float2>, 4>& m) { return float4x2(m[0].data, m[1].data, m[2].data, m[3].data); }\n"
        "inline float4x2 spvUnpackStd140Mat(constant spvUnsafeArray<spvPaddedStd140<float2>, 4>& m) { return float4x2(m[0].data, m[1].data, m[2].data, m[3].data); }\n"
        "inline float4x2 spvUnpackStd140Mat(device const spvUnsafeArray<spvPaddedStd140<float2>, 4>& m) { return float4x2(m[0].data, m[1].data, m[2].data, m[3].data); }\n\n",
        /* 6: spvUnpackStd140MatArray */
        "template<typename DstMatT, typename DstScalarT, typename PadColArrT, size_t N>\n"
        "inline spvUnsafeArray<DstMatT, N> spvUnpackStd140MatArray(thread const spvUnsafeArray<PadColArrT, N>& s) {\n"
        "    spvUnsafeArray<DstMatT, N> r;\n"
        "    for (size_t i = 0; i < N; ++i) r[i] = _filair_cast_mat<DstScalarT>(spvUnpackStd140Mat(s[i]));\n"
        "    return r;\n"
        "}\n"
        "template<typename DstMatT, typename DstScalarT, typename PadColArrT, size_t N>\n"
        "inline spvUnsafeArray<DstMatT, N> spvUnpackStd140MatArray(constant spvUnsafeArray<PadColArrT, N>& s) {\n"
        "    spvUnsafeArray<DstMatT, N> r;\n"
        "    for (size_t i = 0; i < N; ++i) r[i] = _filair_cast_mat<DstScalarT>(spvUnpackStd140Mat(s[i]));\n"
        "    return r;\n"
        "}\n"
        "template<typename DstMatT, typename DstScalarT, typename PadColArrT, size_t N>\n"
        "inline spvUnsafeArray<DstMatT, N> spvUnpackStd140MatArray(device const spvUnsafeArray<PadColArrT, N>& s) {\n"
        "    spvUnsafeArray<DstMatT, N> r;\n"
        "    for (size_t i = 0; i < N; ++i) r[i] = _filair_cast_mat<DstScalarT>(spvUnpackStd140Mat(s[i]));\n"
        "    return r;\n"
        "}\n\n",
        /* 7: spvDepthCast */
        "template<typename T>\n"
        "static inline depth2d<T> spvDepthCast(texture2d<T> t) { return reinterpret_cast<thread const depth2d<T>&>(t); }\n"
        "template<typename T>\n"
        "static inline depth2d_array<T> spvDepthCast(texture2d_array<T> t) { return reinterpret_cast<thread const depth2d_array<T>&>(t); }\n"
        "template<typename T>\n"
        "static inline depthcube<T> spvDepthCast(texturecube<T> t) { return reinterpret_cast<thread const depthcube<T>&>(t); }\n"
        "template<typename T>\n"
        "static inline depthcube_array<T> spvDepthCast(texturecube_array<T> t) { return reinterpret_cast<thread const depthcube_array<T>&>(t); }\n\n",
        /* 8: _filair_inverse */
        "template<typename T>\n"
        "inline matrix<T, 2, 2> _filair_inverse(matrix<T, 2, 2> m) {\n"
        "    T invDet = T(1.0) / determinant(m);\n"
        "    return matrix<T, 2, 2>(vec<T, 2>(m[1][1], -m[0][1]) * invDet, vec<T, 2>(-m[1][0], m[0][0]) * invDet);\n"
        "}\n"
        "template<typename T>\n"
        "inline matrix<T, 3, 3> _filair_inverse(matrix<T, 3, 3> m) {\n"
        "    vec<T, 3> c0 = cross(m[1], m[2]), c1 = cross(m[2], m[0]), c2 = cross(m[0], m[1]);\n"
        "    T invDet = T(1.0) / dot(c2, m[2]);\n"
        "    return transpose(matrix<T, 3, 3>(c0 * invDet, c1 * invDet, c2 * invDet));\n"
        "}\n"
        "template<typename T>\n"
        "inline matrix<T, 4, 4> _filair_inverse(matrix<T, 4, 4> m) {\n"
        "    T c0 = m[0][0] * m[1][1] - m[1][0] * m[0][1];\n"
        "    T c1 = m[0][0] * m[1][2] - m[1][0] * m[0][2];\n"
        "    T c2 = m[0][0] * m[1][3] - m[1][0] * m[0][3];\n"
        "    T c3 = m[0][1] * m[1][2] - m[1][1] * m[0][2];\n"
        "    T c4 = m[0][1] * m[1][3] - m[1][1] * m[0][3];\n"
        "    T c5 = m[0][2] * m[1][3] - m[1][2] * m[0][3];\n"
        "    T d0 = m[2][0] * m[3][1] - m[3][0] * m[2][1];\n"
        "    T d1 = m[2][0] * m[3][2] - m[3][0] * m[2][2];\n"
        "    T d2 = m[2][0] * m[3][3] - m[3][0] * m[2][3];\n"
        "    T d3 = m[2][1] * m[3][2] - m[3][1] * m[2][2];\n"
        "    T d4 = m[2][1] * m[3][3] - m[3][1] * m[2][3];\n"
        "    T d5 = m[2][2] * m[3][3] - m[3][2] * m[2][3];\n"
        "    T k = T(1.0) / (c0 * d5 - c1 * d4 + c2 * d3 + c3 * d2 - c4 * d1 + c5 * d0);\n"
        "    return matrix<T, 4, 4>(\n"
        "        vec<T, 4>( m[1][1] * d5 - m[1][2] * d4 + m[1][3] * d3,\n"
        "                  -m[0][1] * d5 + m[0][2] * d4 - m[0][3] * d3,\n"
        "                   m[3][1] * c5 - m[3][2] * c4 + m[3][3] * c3,\n"
        "                  -m[2][1] * c5 + m[2][2] * c4 - m[2][3] * c3) * k,\n"
        "        vec<T, 4>(-m[1][0] * d5 + m[1][2] * d2 - m[1][3] * d1,\n"
        "                   m[0][0] * d5 - m[0][2] * d2 + m[0][3] * d1,\n"
        "                  -m[3][0] * c5 + m[3][2] * c2 - m[3][3] * c1,\n"
        "                   m[2][0] * c5 - m[2][2] * c2 + m[2][3] * c1) * k,\n"
        "        vec<T, 4>( m[1][0] * d4 - m[1][1] * d2 + m[1][3] * d0,\n"
        "                  -m[0][0] * d4 + m[0][1] * d2 - m[0][3] * d0,\n"
        "                   m[3][0] * c4 - m[3][1] * c2 + m[3][3] * c0,\n"
        "                  -m[2][0] * c4 + m[2][1] * c2 - m[2][3] * c0) * k,\n"
        "        vec<T, 4>(-m[1][0] * d3 + m[1][1] * d1 - m[1][2] * d0,\n"
        "                   m[0][0] * d3 - m[0][1] * d1 + m[0][2] * d0,\n"
        "                  -m[3][0] * c3 + m[3][1] * c1 - m[3][2] * c0,\n"
        "                   m[2][0] * c3 - m[2][1] * c1 + m[2][2] * c0) * k);\n"
        "}\n\n",
        /* 9: _filair_ssign */
        "template<typename T>\n"
        "inline T _filair_ssign(T x) {\n"
        "    return select(select(T(0), T(1), x > T(0)), T(-1), x < T(0));\n"
        "}\n\n",
        /* 10: _filair_findLsb */
        "template<typename T>\n"
        "inline T _filair_findLsb(T x) {\n"
        "    return select(ctz(x), T(-1), x == T(0));\n"
        "}\n\n",
        /* 11: _filair_findSMsb */
        "template<typename T>\n"
        "inline T _filair_findSMsb(T x) {\n"
        "    T v = select(x, T(~x), x < T(0));\n"
        "    return select(T(clz(T(0)) - T(1) - clz(v)), T(-1), v == T(0));\n"
        "}\n\n",
        /* 12: _filair_findUMsb */
        "template<typename T>\n"
        "inline T _filair_findUMsb(T x) {\n"
        "    return select(T(clz(T(0)) - T(1) - clz(x)), T(-1), x == T(0));\n"
        "}\n\n",
    };
    uint32_t helperMask = ctx.helperMask;
    if (entry.featureFlags & FEAT_USES_UNSAFE_ARRAY) {
        helperMask |= MH_UNSAFE_ARRAY;
    }
    if (entry.featureFlags & FEAT_USES_DEPTH_CAST) {
        helperMask |= MH_DEPTH_CAST;
    }
    for (uint32_t i = 0u; i < 13u; ++i) {
        if ((helperMask & (1u << i)) != 0u) {
            outMsl += kMslHelperSources[i];
        }
    }

    if (opts.specMode == SpecConstMode::NATIVE) {
        emitNativeSpecConsts(ctx, false, sbuf.size(), outMsl);
    }

    if (FILAIR_UNLIKELY(ctx.failed || tlsScratch.totalTmpWritten > kMaxTotalTmpBytes ||
            combinedExceedsCap(outMsl.size(), sbuf.size(), ctx.scratch.helpersBuf.size(),
                    ctx.scratch.bodyBuf.size()))) {
        return failExit();
    }

    outMsl += sbuf;

    if (opts.specMode == SpecConstMode::NATIVE) {
        emitNativeSpecConsts(ctx, true, 0u, outMsl);
        if (FILAIR_UNLIKELY(ctx.failed || tlsScratch.totalTmpWritten > kMaxTotalTmpBytes ||
                combinedExceedsCap(outMsl.size(), ctx.scratch.helpersBuf.size(),
                        ctx.scratch.bodyBuf.size()))) {
            return failExit();
        }
    }

    if (!ctx.scratch.helpersBuf.empty()) {
        if (FILAIR_UNLIKELY(combinedExceedsCap(outMsl.size(), ctx.scratch.helpersBuf.size(),
                ctx.scratch.bodyBuf.size()))) {
            return failExit();
        }
        outMsl += ctx.scratch.helpersBuf;
    }

    outMsl += (entry.stage == 0u) ? "vertex " : "fragment ";
    outMsl += ctx.hasMainOut ? "main0_out " : "void ";
    outMsl += "main0(";

    bool firstArg = true;
    auto comma = [&]() {
        if (!firstArg) {
            outMsl += ", ";
        }
        firstArg = false;
    };

    if (ctx.hasMainIn) {
        comma();
        outMsl += "main0_in in [[stage_in]]";
    }
    if (pushConstUsed) {
        comma();
        outMsl += "constant PushConstants& pushConstants [[buffer(20)]]";
    }
    for (uint8_t setIdx = 0u; setIdx < kMslMaxDescriptorSets; ++setIdx) {
        if (!setPresent[setIdx]) {
            continue;
        }
        comma();
        appendPrefixedU32(outMsl, "constant spvDescriptorSetBuffer", setIdx);
        appendPrefixedU32(outMsl, "& spvDescriptorSet", setIdx);
        appendPrefixedU32(outMsl, " [[buffer(", 21u + setIdx);
        outMsl += ")]]";
    }
    static constexpr const char* kMainParamDecls[9] = {
        "constant uint* spvDynamicOffsets [[buffer(25)]]",
        "uint gl_VertexIndex [[vertex_id]]",
        "uint gl_InstanceIndex [[instance_id]]",
        "float4 gl_FragCoord [[position]]",
        "bool gl_FrontFacing [[front_facing]]",
        "float2 gl_PointCoord [[point_coord]]",
        "uint gl_ViewIndex [[amplification_id]]",
        "uint gl_SampleID [[sample_id]]",
        "uint gl_SampleMaskIn [[sample_mask]]",
    };
    if (stageHasAnyDynamicDesc || !dynBufParams.empty()) {
        ctx.mainParamMask |= (1u << 0u);
    }
    for (uint32_t i = 0u; i < 9u; ++i) {
        if ((ctx.mainParamMask & (1u << i)) != 0u) {
            comma();
            outMsl += kMainParamDecls[i];
        }
    }
    if (ctx.subpassAttachMask != 0u) {
        for (uint32_t a = 0u; a < 16u && checkSize(ctx, outMsl); ++a) {
            if ((ctx.subpassAttachMask & (1u << a)) == 0u) {
                continue;
            }
            const uint16_t gId = ctx.subpassGlobals[a];
            const TypeRecord& vt = pkg.type(pkg.global(gId).valueTypeId);
            comma();
            outMsl += (vt.rowsOrFmt == 1u) ? "int4 "
                    : (vt.rowsOrFmt == 2u) ? "uint4 " : "float4 ";
            emitVarIdentifier(pkg, gId, outMsl);
            appendPrefixedU32(outMsl, " [[color(", a);
            outMsl += ")]]";
        }
    }

    outMsl += ") {\n";
    if (ctx.hasMainOut) {
        outMsl += "    main0_out out = {};\n";
    }
    for (uint32_t packedDyn : dynBufParams) {
        if (FILAIR_UNLIKELY(combinedExceedsCap(outMsl.size(), ctx.scratch.bodyBuf.size()))) {
            return failExit();
        }
        const MslSidebandDesc& sd = profDescs[packedDyn >> 2u];
        const uint32_t dynSlot = packedDyn & 3u;
        const uint8_t kind = sd.kindAndFlags & 0x1Fu;
        const char* addrSpace = (kind == 0u) ? "constant " : "device ";
        const char* tyNm = pkg.getString(sd.typeNameStrId);
        const char* varNm = pkg.getString(sd.nameStrId);
        outMsl += "    ";
        outMsl += addrSpace;
        outMsl += tyNm;
        outMsl += "& ";
        outMsl += varNm;
        outMsl += " = *reinterpret_cast<";
        outMsl += addrSpace;
        outMsl += tyNm;
        outMsl += "*>(reinterpret_cast<";
        outMsl += addrSpace;
        appendPrefixedU32(outMsl, "char*>(spvDescriptorSet", sd.set);
        outMsl.push_back('.');
        outMsl += varNm;
        appendPrefixedU32(outMsl, ") + spvDynamicOffsets[", dynSlot);
        outMsl += "]);\n";
    }
    if (FILAIR_UNLIKELY(ctx.failed ||
            combinedExceedsCap(outMsl.size(), ctx.scratch.bodyBuf.size()))) {
        return failExit();
    }
    outMsl += ctx.scratch.bodyBuf;
    outMsl += ctx.hasMainOut ? "    return out;\n}\n" : "}\n";

    if (FILAIR_UNLIKELY(ctx.failed || tlsScratch.totalTmpWritten > kMaxTotalTmpBytes ||
            outMsl.size() > MAX_REHYDRATED_SHADER_SIZE)) {
        return failExit();
    }
    FILAIR_ASSERT(tlsScratch.tmpDepth == 0u && ctx.exprDepth == 0u && ctx.blockDepth == 0u &&
            tlsScratch.callGraph.callPtrArgs.empty());
    MslScratch::trimU32Vec(tlsScratch.switchCases, 4096u, 64u);
    MslScratch::trimU32Vec(tlsScratch.threadedGlobals, 4096u);
    if (hasFuncExt) {
        tlsScratch.callGraph.trim();
    }
    tlsScratch.reReserveTrimmedTmps();
    return true;
}

} // namespace filair
