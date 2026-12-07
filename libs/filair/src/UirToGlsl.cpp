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

constexpr uint32_t kMaxTypeDepth  = 32u;
constexpr uint32_t kMaxConstDepth = 32u;
constexpr uint32_t kMaxBlockDepth = 64u;
constexpr uint32_t kMaxBlockVisits = 65536u;
constexpr uint32_t kMaxStmtVisits = 262144u;
constexpr uint32_t kMaxExprVisits = 1048576u;
constexpr uint32_t kMaxExprDepth  = 256u;
constexpr uint32_t kMaxTmpDepth   = 512u;
constexpr size_t   kMaxSwitchCases = 65536u;
constexpr size_t   kMaxLiveTmpBytes = 3u * MAX_REHYDRATED_SHADER_SIZE;  // 12 MiB live
constexpr size_t   kMaxTotalTmpBytes = 8u * MAX_REHYDRATED_SHADER_SIZE; // 32 MiB cumulative
constexpr size_t   kMaxOpndBytesScanned = 8u * 1024u * 1024u;           // 8 MiB skipped IR
constexpr size_t   kMaxRetainedInlineTmpBytes = 32768u;                 // 32 KiB/slot
constexpr size_t   kMaxRetainedExtraTmpBytes  = 16384u;                 // 16 KiB/slot
constexpr size_t   kMaxRetainedOverflowBytes  = 4096u;                  // 4 KiB
constexpr size_t   kMaxTotalRetainedTmpBytes  = 2u * 1024u * 1024u;     // 2 MiB hard total

void clearOrShrink(TextBuffer& s, size_t maxCap) noexcept {
    if (FILAIR_UNLIKELY(s.capacity() > maxCap)) {
        s.reset();
    } else {
        s.clear();
    }
}

// Shrink a vector without instantiating std::vector<T>::__append in -Oz builds.
template <typename T>
void shrinkVecTo(std::vector<T>& v, size_t n) noexcept {
    while (v.size() > n) {
        v.pop_back();
    }
}

constexpr uint8_t kStructUsed     = 1u << 0;
constexpr uint8_t kStructVisiting = 1u << 1;
constexpr uint8_t kStructScanned  = 1u << 2;

constexpr uint8_t kEmitUnvisited  = 0u;
constexpr uint8_t kEmitVisiting   = 1u;
constexpr uint8_t kEmitDone       = 2u;

constexpr char kSwz[4] = { 'x', 'y', 'z', 'w' };

struct GlslScratch {
    std::vector<uint32_t> evalWords;
    std::vector<uint8_t> isSpecConst;
    std::vector<uint8_t> usedConsts;
    std::vector<uint8_t> usedStructTypes;    // bitmask: kStructUsed | kStructVisiting | kStructScanned
    std::vector<uint8_t> emittedStructTypes; // 0 = unvisited, 1 = visiting, 2 = emitted
    std::vector<uint8_t> emittedGlobals;
    std::vector<uint32_t> letIds;
    std::vector<uint32_t> letTypePrecs; // packed (typeId << 2) | precClass
    std::vector<uint32_t> switchCases; // packed (uint32_t(caseVal), blockIdPlus1) pairs
    TextBuffer bodyBuf;
    TextBuffer helpersBuf;
    CallGraphScratch callGraph;
    TextBuffer overflowTmp;
    TextBuffer tmp[64];
    TextBuffer* extraTmp[kMaxTmpDepth - 64u] = {};
    uint32_t extraTmpCount = 0u;
    static_assert(kMaxLiveTmpBytes <= 0xFFFFFFFFu, "kMaxLiveTmpBytes must fit uint32_t");
    uint32_t slotLiveBytes[kMaxTmpDepth] = {};
    size_t liveTmpBytes = 0u;
    uint32_t tmpDepth = 0u;

    GlslScratch() = default;
    GlslScratch(const GlslScratch&) = delete;
    GlslScratch& operator=(const GlslScratch&) = delete;
    GlslScratch(GlslScratch&&) = delete;
    GlslScratch& operator=(GlslScratch&&) = delete;

    ~GlslScratch() {
        for (uint32_t i = 0u; i < extraTmpCount; ++i) {
            delete extraTmp[i];
        }
    }

    static void resetU8(std::vector<uint8_t>& v, uint32_t n) {
        // Use assign() (already instantiated) rather than reserve() on uint8_t vectors to avoid
        // emitting redundant std::vector<uint8_t>::reserve/__split_buffer code in -Oz builds.
        if (v.capacity() < 256u) {
            v.assign(256u, 0u);
        }
        v.assign(n, 0u);
    }

    static void resetU32(std::vector<uint32_t>& v, uint32_t minCap) {
        if (v.capacity() < minCap) {
            v.assign(minCap, 0u);
        }
        v.clear();
    }

    void reset(const UirPackageView& pkg) {
        const uint32_t cc = pkg.constCount();
        const uint32_t tc = pkg.typeCount();
        resetU32(evalWords, 256u);
        evalWords.assign(cc, 0u);
        resetU8(isSpecConst, cc);
        resetU8(usedConsts, cc);
        resetU8(usedStructTypes, tc);
        static_assert(kEmitUnvisited == 0u, "kEmitUnvisited must be 0 for resetU8");
        resetU8(emittedStructTypes, tc);
        resetU8(emittedGlobals, pkg.globalCount());
        resetU32(letIds, 256u);
        resetU32(letTypePrecs, 256u);
        resetU32(switchCases, 64u);
        bodyBuf.clear();
        helpersBuf.clear();
        if (bodyBuf.capacity() < 16384u) {
            bodyBuf.reserve(16384u);
        }
        overflowTmp.clear();
        tmpDepth = 0u;
        liveTmpBytes = 0u;
    }

    TextBuffer& slotRef(uint32_t i) noexcept {
        return (i < 64u) ? tmp[i] : *extraTmp[i - 64u];
    }

    void trimTmpBuffers() noexcept {
        clearOrShrink(overflowTmp, kMaxRetainedOverflowBytes);
        size_t retained = 0u;
        const uint32_t total = 64u + extraTmpCount;
        for (uint32_t i = 0u; i < total; ++i) {
            TextBuffer& s = slotRef(i);
            const size_t cap = s.capacity();
            if (cap <= 64u) {
                s.clear();
                continue;
            }
            const size_t slotLim = slotCapLimit(i);
            const size_t avail = kMaxTotalRetainedTmpBytes - retained;
            const size_t lim = (slotLim < avail) ? slotLim : avail;
            clearOrShrink(s, lim);
            if (cap <= lim) {
                retained += cap;
            }
        }
        tmpDepth = 0u;
        liveTmpBytes = 0u;
    }

    static size_t slotCapLimit(uint32_t i) noexcept {
        return (i < 64u) ? kMaxRetainedInlineTmpBytes : kMaxRetainedExtraTmpBytes;
    }

    void clearForBail() noexcept {
        letIds.clear();
        letTypePrecs.clear();
        if (FILAIR_UNLIKELY(switchCases.capacity() > kMaxSwitchCases * 2u)) {
            std::vector<uint32_t>().swap(switchCases);
        } else {
            switchCases.clear();
        }
        // Keep bodyBuf intact up to 2x 4 MiB (+64 KiB) to accommodate geometric doubling on
        // standard 4 MiB bailouts so post-bail same-thread recovery stays at 0 warm allocations.
        clearOrShrink(bodyBuf, MAX_REHYDRATED_SHADER_SIZE * 2u + 65536u);
        clearOrShrink(helpersBuf, MAX_REHYDRATED_SHADER_SIZE * 2u + 65536u);
        callGraph.trim();
        trimTmpBuffers();
    }

    TextBuffer& pushTmp(bool& failed) {
        // Exact incremental O(1) live-byte accounting: across all pushTmp() call sites, any active
        // slot that can be mutated before the next pushTmp() lies within distance <= 11 of
        // tmpDepth (at most 3 sibling slots + 8 slots inside 8-level emitInsertRec).
        if (FILAIR_LIKELY(!failed)) {
            const uint32_t lo = (tmpDepth > 12u) ? (tmpDepth - 12u) : 0u;
            for (uint32_t i = lo; i < tmpDepth; ++i) {
                const size_t sz = slotRef(i).size();
                liveTmpBytes -= slotLiveBytes[i];
                if (FILAIR_UNLIKELY(sz > kMaxLiveTmpBytes - liveTmpBytes)) {
                    slotLiveBytes[i] = 0u;
                    failed = true;
                    break;
                }
                slotLiveBytes[i] = uint32_t(sz);
                liveTmpBytes += sz;
            }
        }
        if (FILAIR_UNLIKELY(failed || tmpDepth >= kMaxTmpDepth)) {
            failed = true;
            overflowTmp.clear();
            return overflowTmp;
        }
        const uint32_t d = tmpDepth;
        if (d >= 64u) {
            const uint32_t idx = d - 64u;
            while (extraTmpCount <= idx) {
                TextBuffer* p = new TextBuffer();
                extraTmp[extraTmpCount++] = p;
            }
        }
        tmpDepth = d + 1u;
        slotLiveBytes[d] = 0u;
        TextBuffer& out = slotRef(d);
        out.clear();
        return out;
    }

    void popTmpTo(uint32_t savedDepth, size_t& emittedTmpBytes, bool& failed) noexcept {
        for (uint32_t i = savedDepth; i < tmpDepth; ++i) {
            liveTmpBytes -= slotLiveBytes[i];
            TextBuffer& s = slotRef(i);
            if (FILAIR_LIKELY(!failed)) {
                const size_t sz = s.size();
                if (FILAIR_UNLIKELY(sz > kMaxTotalTmpBytes - emittedTmpBytes)) {
                    failed = true;
                } else {
                    emittedTmpBytes += sz;
                }
            }
            clearOrShrink(s, slotCapLimit(i));
        }
        tmpDepth = savedDepth;
    }
};

struct DepthGuard {
    uint16_t& depth;

    explicit DepthGuard(uint16_t& d) noexcept : depth(d) {
        depth++;
    }
    DepthGuard(const DepthGuard&) = delete;
    DepthGuard& operator=(const DepthGuard&) = delete;
    ~DepthGuard() {
        depth--;
    }
};

struct VecFrameGuard {
    std::vector<uint32_t>& vec;
    size_t base;

    VecFrameGuard(std::vector<uint32_t>& v, size_t b) noexcept : vec(v), base(b) {}
    VecFrameGuard(const VecFrameGuard&) = delete;
    VecFrameGuard& operator=(const VecFrameGuard&) = delete;
    ~VecFrameGuard() {
        shrinkVecTo(vec, base);
    }
};

struct GlslEmitCtx {
    const UirPackageView& pkg;
    const EntryRecord& entry;
    const FuncRecord* fn;
    const RehydrateOptions& opts;
    GlslScratch& scratch;
    uint32_t blockCount;
    uint32_t fnLvStart;
    uint16_t fnId;
    bool isEs = true;
    bool useModernVer = false; // 310 es (mobile) or 430 (desktop)
    bool isEntry = true;
    bool failed = false;
    bool sawReturnVal = false;
    bool useFbf = false;
    size_t maxOutBytes = MAX_REHYDRATED_SHADER_SIZE;
    size_t emittedTmpBytes = 0u;
    size_t opndBytesScanned = 0u;
    uint32_t nextLetId = 0u;
    uint16_t pushConstTypeId = 0xFFFFu;
    uint16_t exprDepth = 0u;
    uint16_t blockDepth = 0u;
    uint16_t constDepth = 0u;
    uint32_t blockVisits = 0u;
    uint32_t stmtVisits = 0u;
    uint32_t exprVisits = 0u;
    uint32_t typeVisits = 0u;
    // bit0=queryLod, bit1=clipDist, bit2=queryLevels, bit3=multiview, bit4=fbf
    uint8_t extMask = 0u;
    // bits 0..3: bitCount, smod, gather2D, gather2DArr
    // bits 4..9: packHalf2x16, unpackHalf2x16, packUnorm4x8, packSnorm4x8,
    //            unpackUnorm4x8, unpackSnorm4x8
    uint16_t helperMask = 0u;
    uint16_t fbfOutLocMask = 0u;
    uint16_t fbfDupOutLocMask = 0u;
    uint16_t fbfUsedLocMask = 0u;
    uint16_t fbfOutGlobalForLoc[16] = {};
    uint16_t fbfSubpassGlobalForLoc[16] = {};
    uint32_t breakLpIds[kMaxBlockDepth] = {};
    uint32_t breakDepth = 0u;
    uint32_t nextLpId = 0u;
};

#if defined(__clang__) || defined(__GNUC__)
#define FILAIR_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define FILAIR_NOINLINE __declspec(noinline)
#else
#define FILAIR_NOINLINE
#endif

struct ScopedTmpMark {
    GlslEmitCtx& ctx;
    uint32_t savedDepth;

    explicit ScopedTmpMark(GlslEmitCtx& c) noexcept
            : ctx(c), savedDepth(c.scratch.tmpDepth) {}
    ScopedTmpMark(const ScopedTmpMark&) = delete;
    ScopedTmpMark& operator=(const ScopedTmpMark&) = delete;
    ~ScopedTmpMark() {
        ctx.scratch.popTmpTo(savedDepth, ctx.emittedTmpBytes, ctx.failed);
    }
};

struct ExprGuard {
    GlslEmitCtx& ctx;
    const TextBuffer& out;
    uint32_t savedTmpDepth;

    ExprGuard(GlslEmitCtx& c, const TextBuffer& o) noexcept
            : ctx(c), out(o), savedTmpDepth(c.scratch.tmpDepth) {
        ctx.exprDepth++;
    }
    ExprGuard(const ExprGuard&) = delete;
    ExprGuard& operator=(const ExprGuard&) = delete;
    ~ExprGuard() {
        ctx.exprDepth--;
        if (FILAIR_UNLIKELY(out.size() > ctx.maxOutBytes)) {
            ctx.failed = true;
        }
        ctx.scratch.popTmpTo(savedTmpDepth, ctx.emittedTmpBytes, ctx.failed);
    }
};

struct GlslCursors {
    const uint8_t* opP;
    const uint8_t* opEnd;
    const uint8_t* tagP;
    const uint8_t* tagEnd;
    const uint8_t* opndP;
    const uint8_t* opndEnd;
    bool& failed;

    FILAIR_NOINLINE uint32_t readOpnd() noexcept {
        return readUlebChecked(opndP, opndEnd, failed);
    }
    FILAIR_NOINLINE int32_t readSlebOpnd() noexcept {
        return int32_t(readLebChecked(opndP, opndEnd, failed, true));
    }
    FILAIR_NOINLINE uint32_t readTag() noexcept {
        return readUlebChecked(tagP, tagEnd, failed);
    }
};

TextBuffer& pushTmp(GlslEmitCtx& ctx) {
    return ctx.scratch.pushTmp(ctx.failed);
}

void appendDotFieldName(const GlslEmitCtx& ctx, uint16_t structTypeId,
        uint32_t fieldIdx, TextBuffer& out) {
    out.push_back('.');
    const bool isPc = (structTypeId == ctx.pushConstTypeId);
    const char* name = nullptr;
    if (FILAIR_UNLIKELY(isPc)) {
        const TypeRecord& st = ctx.pkg.type(structTypeId);
        FILAIR_ASSERT(TypeKind(st.kind) == TypeKind::Struct && fieldIdx < st.rowsOrFmt);
        name = ctx.pkg.getString(ctx.pkg.field(st.subTypeId + fieldIdx).stride);
    } else {
        name = resolveStructFieldName(ctx.opts, structTypeId, fieldIdx);
    }
    if (name && name[0]) {
        out += name;
    } else {
        appendPrefixedU32(out, isPc ? "_pc" : "_f", fieldIdx);
    }
}

bool checkSize(GlslEmitCtx& ctx, const TextBuffer& out) noexcept {
    if (FILAIR_UNLIKELY(ctx.failed || out.size() > ctx.maxOutBytes)) {
        ctx.failed = true;
        return false;
    }
    return true;
}

bool checkAddFit(GlslEmitCtx& ctx, const TextBuffer& out, size_t extra) noexcept {
    if (FILAIR_UNLIKELY(ctx.failed || out.size() > ctx.maxOutBytes ||
            extra > ctx.maxOutBytes - out.size())) {
        ctx.failed = true;
        return false;
    }
    return true;
}

bool appendChecked(GlslEmitCtx& ctx, TextBuffer& out, const TextBuffer& src) {
    if (!checkAddFit(ctx, out, src.size())) {
        return false;
    }
    out += src;
    return true;
}

void appendCommaChecked(GlslEmitCtx& ctx, TextBuffer& out, const TextBuffer& src) {
    out += ", ";
    (void)appendChecked(ctx, out, src);
}

bool chargeExprWork(GlslEmitCtx& ctx, uint64_t n = 1u) noexcept {
    if (FILAIR_UNLIKELY(ctx.failed || n > uint64_t(kMaxExprVisits - ctx.exprVisits))) {
        ctx.failed = true;
        return false;
    }
    ctx.exprVisits += uint32_t(n);
    return true;
}

bool checkSizeAndWork(GlslEmitCtx& ctx, const TextBuffer& out) noexcept {
    return checkSize(ctx, out) && chargeExprWork(ctx);
}

bool checkVecDim(GlslEmitCtx& ctx, uint8_t dim) noexcept {
    if (FILAIR_UNLIKELY(dim < 2u || dim > 4u)) {
        ctx.failed = true;
        return false;
    }
    return true;
}

bool enterTypeVisit(GlslEmitCtx& ctx, uint16_t tyId, uint32_t depth) noexcept {
    if (FILAIR_UNLIKELY(ctx.failed || ++ctx.typeVisits > kMaxExprVisits)) {
        ctx.failed = true;
        return false;
    }
    if (tyId < kBuiltinTypeCount) {
        return false;
    }
    if (FILAIR_UNLIKELY(depth >= kMaxTypeDepth || !ctx.pkg.isTypePresent(tyId))) {
        ctx.failed = true;
        return false;
    }
    return true;
}

bool skipExprChecked(GlslEmitCtx& ctx, GlslCursors& cur) noexcept {
    if (FILAIR_UNLIKELY(ctx.failed || cur.opP >= cur.opEnd)) {
        ctx.failed = true;
        return false;
    }
    const uint8_t* const opStart = cur.opP;
    const uint8_t* const tagStart = cur.tagP;
    const uint8_t* const opndStart = cur.opndP;
    auto skipN = [&](uint32_t n) noexcept -> uint32_t {
        uint32_t last = 0u;
        for (uint32_t i = 0u; i < n && !ctx.failed; ++i) {
            last = cur.readOpnd();
        }
        return last;
    };
    uint64_t rem = 1u;
    while (rem > 0u) {
        if (FILAIR_UNLIKELY(cur.opP >= cur.opEnd)) {
            goto fail;
        }
        rem--;
        const IrOp op = IrOp(*cur.opP++);
        uint64_t add = 0u;
        switch (op) {
            case IrOp::ExprLocalLet:
            case IrOp::ExprConst:
            case IrOp::ExprLoadLocal:
            case IrOp::ExprLoadGlobal:
                (void)cur.readOpnd();
                break;
            case IrOp::ExprLoadChainLocal:
            case IrOp::ExprLoadChainGlobal:
                add = skipN(2u) >> 2u;
                break;
            case IrOp::ExprWidthCast:
                (void)cur.readTag();
                add = 1u;
                break;
            case IrOp::ExprConstruct:
                (void)cur.readTag();
                add = cur.readOpnd();
                break;
            case IrOp::ExprExtract:
            case IrOp::ExprInsert: {
                const bool isIns = (op == IrOp::ExprInsert);
                if (isIns) {
                    (void)cur.readTag();
                }
                const uint32_t w = cur.readOpnd();
                const uint32_t n = isIns ? w : (w >> 2u);
                if (FILAIR_UNLIKELY(n < 1u || n > 8u)) {
                    goto fail;
                }
                (void)skipN(n);
                add = isIns ? 2u : 1u;
                break;
            }
            case IrOp::ExprSwizzle: {
                const uint32_t lf = cur.readOpnd();
                const uint32_t maskLen = lf & 0x07u;
                const bool sameVec = (lf & 0x20u) != 0u;
                if (FILAIR_UNLIKELY(maskLen < 1u || maskLen > 4u)) {
                    goto fail;
                }
                (void)skipN(sameVec ? 1u : maskLen);
                add = sameVec ? 1u : 2u;
                break;
            }
            case IrOp::ExprVecDynExtract:
            case IrOp::ExprVecDynInsert:
                (void)cur.readOpnd();
                add = (op == IrOp::ExprVecDynExtract) ? 2u : 3u;
                break;
            case IrOp::ExprSelect:
                (void)cur.readTag();
                add = 3u;
                break;
            case IrOp::ExprSpvUnary:
            case IrOp::ExprSpvBinary:
            case IrOp::ExprExtInst: {
                const uint32_t subOp = cur.readOpnd() >> 2u;
                const uint32_t lim = (op == IrOp::ExprSpvUnary) ? uint32_t(UOP_COUNT)
                        : ((op == IrOp::ExprSpvBinary) ? uint32_t(BOP_COUNT)
                                                       : uint32_t(EOP_COUNT));
                if (FILAIR_UNLIKELY(subOp >= lim)) {
                    goto fail;
                }
                if (opNeedsExplicitTag(op, subOp)) {
                    (void)cur.readTag();
                }
                add = (op == IrOp::ExprSpvUnary) ? 1u
                        : ((op == IrOp::ExprSpvBinary) ? 2u : uint64_t(kExtOpTable[subOp].arity));
                break;
            }
            case IrOp::ExprTexOp: {
                (void)cur.readTag();
                const uint32_t imgOp = cur.readOpnd();
                const uint32_t extraCnt = skipN(4u);
                add = 1ull + (texOpHasDrefOrGather(imgOp) ? 1ull : 0ull) + uint64_t(extraCnt);
                break;
            }
            case IrOp::ExprImageQuery:
            case IrOp::ExprSubgroupOp:
                (void)cur.readTag();
                add = skipN(4u);
                if (op == IrOp::ExprImageQuery && FILAIR_UNLIKELY(add > 1u)) {
                    goto fail;
                }
                break;
            case IrOp::ExprClipSpaceFixup:
                (void)skipN(2u);
                add = 1u;
                break;
            case IrOp::ExprAtomicChainGlobal: {
                (void)cur.readTag();
                const uint32_t nChain = skipN(5u);
                const uint32_t nVals = cur.readOpnd();
                add = uint64_t(nChain) + uint64_t(nVals);
                break;
            }
            case IrOp::ExprAtomicImage:
                (void)cur.readTag();
                add = 2ull + uint64_t(skipN(5u));
                break;
            case IrOp::ExprArrayLength:
                (void)skipN(2u);
                break;
            case IrOp::ExprCall: {
                (void)cur.readOpnd();
                const uint32_t ptrCnt = cur.readOpnd();
                const uint32_t valCnt = cur.readOpnd();
                if (FILAIR_UNLIKELY(ctx.failed || ptrCnt > 255u || valCnt > 255u)) {
                    goto fail;
                }
                (void)skipN(ptrCnt);
                add = valCnt;
                break;
            }
            default:
                goto fail;
        }
        if (FILAIR_UNLIKELY(ctx.failed)) {
            goto fail;
        }
        if (add > 0u) {
            const uint64_t avail = uint64_t(cur.opEnd - cur.opP);
            if (FILAIR_UNLIKELY(add > avail || rem > avail - add)) {
                goto fail;
            }
            rem += add;
        }
    }
    {
        // Section sizes are verified 32-bit values in parse(), so the 64-bit sum cannot overflow.
        const uint64_t opsSkipped = uint64_t(cur.opP - opStart);
        const uint64_t scanned = uint64_t(cur.opndP - opndStart) +
                uint64_t(cur.tagP - tagStart) + opsSkipped;
        if (FILAIR_UNLIKELY(scanned > uint64_t(kMaxOpndBytesScanned - ctx.opndBytesScanned))) {
            goto fail;
        }
        ctx.opndBytesScanned += size_t(scanned);
        return chargeExprWork(ctx, opsSkipped);
    }
fail:
    ctx.failed = true;
    return false;
}

bool checkType(GlslEmitCtx& ctx, uint32_t tyId) noexcept {
    if (FILAIR_UNLIKELY(tyId >= ctx.pkg.typeCount() ||
            !ctx.pkg.isTypePresent(uint16_t(tyId)))) {
        ctx.failed = true;
        return false;
    }
    return true;
}

bool readTagType(GlslEmitCtx& ctx, GlslCursors& cur, uint16_t& outTy) noexcept {
    const uint32_t rawTy = cur.readTag() >> 2u;
    if (FILAIR_UNLIKELY(ctx.failed) || !checkType(ctx, rawTy)) {
        return false;
    }
    outTy = uint16_t(rawTy);
    return true;
}

bool checkGlobal(GlslEmitCtx& ctx, uint32_t gIdx) noexcept {
    if (FILAIR_UNLIKELY(gIdx >= ctx.pkg.globalCount() ||
            !ctx.pkg.isGlobalPresent(uint16_t(gIdx)))) {
        ctx.failed = true;
        return false;
    }
    return true;
}

bool checkConst(GlslEmitCtx& ctx, uint32_t cIdx) noexcept {
    if (FILAIR_UNLIKELY(cIdx >= ctx.pkg.constCount() ||
            !ctx.pkg.isConstPresent(uint16_t(cIdx)))) {
        ctx.failed = true;
        return false;
    }
    return true;
}

bool checkLocal(GlslEmitCtx& ctx, uint32_t lv) noexcept {
    if (FILAIR_UNLIKELY(lv >= ctx.fn->localVarCount)) {
        ctx.failed = true;
        return false;
    }
    return true;
}

bool checkBlock(GlslEmitCtx& ctx, uint32_t blockId) noexcept {
    if (FILAIR_UNLIKELY(blockId >= ctx.blockCount)) {
        ctx.failed = true;
        return false;
    }
    return true;
}

bool typeAcceptsPrecision(const UirPackageView& pkg, uint16_t typeId) noexcept {
    uint16_t cur = typeId;
    uint32_t hops = 0u;
    while (hops < 64u && pkg.isTypePresent(cur)) {
        const TypeKind k = TypeKind(pkg.type(cur).kind);
        if (k != TypeKind::Array && k != TypeKind::RuntimeArray) {
            break;
        }
        cur = pkg.type(cur).subTypeId;
        hops++;
    }
    if (!pkg.isTypePresent(cur)) {
        return false;
    }
    const TypeRecord& tr = pkg.type(cur);
    const TypeKind tk = TypeKind(tr.kind);
    if (tk == TypeKind::Void || tk == TypeKind::Bool || tk == TypeKind::Struct ||
            tk == TypeKind::Array || tk == TypeKind::RuntimeArray) {
        return false;
    }
    if (tk == TypeKind::Vector && pkg.isTypePresent(tr.subTypeId) &&
            TypeKind(pkg.type(tr.subTypeId).kind) == TypeKind::Bool) {
        return false;
    }
    return true;
}

const char* precQual(const GlslEmitCtx& ctx, PrecisionClass pc, uint16_t typeId = 0xFFFFu) noexcept {
    if (!ctx.isEs) {
        return "";
    }
    if (typeId != 0xFFFFu && !typeAcceptsPrecision(ctx.pkg, typeId)) {
        return "";
    }
    switch (pc) {
        case PrecisionClass::High32:
            return "highp ";
        case PrecisionClass::RelaxedHalf16:
        case PrecisionClass::RelaxedKeep32OnMsl:
        case PrecisionClass::Explicit16:
            return "mediump ";
    }
    return "";
}

bool typeBaseIsStruct(const UirPackageView& pkg, uint16_t typeId) noexcept {
    uint16_t cur = typeId;
    for (uint32_t hops = 0u; hops < kMaxTypeDepth && pkg.isTypePresent(cur); ++hops) {
        const TypeKind k = TypeKind(pkg.type(cur).kind);
        if (k == TypeKind::Struct) {
            return true;
        }
        if (k != TypeKind::Array && k != TypeKind::RuntimeArray) {
            return false;
        }
        cur = pkg.type(cur).subTypeId;
    }
    return false;
}

bool isSubpassImageType(const TypeRecord& tr) noexcept {
    return TypeKind(tr.kind) == TypeKind::Image &&
            (tr.flags & TF_IMAGE_STORAGE) == 0u &&
            ((tr.flags & TF_IMAGE_SUBPASS) != 0u ||
             spv::Dim(tr.widthOrDim) == spv::Dim::SubpassData);
}

const TypeRecord* findSubpassImageType(const UirPackageView& pkg,
        const GlobalRecord& gr) noexcept {
    if (spv::StorageClass(gr.storageClass) != spv::StorageClass::UniformConstant ||
            (gr.flags & (GF_HAS_BUILTIN | GF_EXTERNAL_2D)) != 0u ||
            !pkg.isTypePresent(gr.valueTypeId)) {
        return nullptr;
    }
    const TypeRecord& vt = pkg.type(gr.valueTypeId);
    const TypeRecord* img = nullptr;
    if (TypeKind(vt.kind) == TypeKind::Image) {
        img = &vt;
    } else if (TypeKind(vt.kind) == TypeKind::SampledImage && pkg.isTypePresent(vt.subTypeId)) {
        img = &pkg.type(vt.subTypeId);
    }
    return (img != nullptr && isSubpassImageType(*img)) ? img : nullptr;
}

bool isCompatibleFbfOutputType(const UirPackageView& pkg, const TypeRecord& outVt,
        uint8_t subFmt) noexcept {
    if (TypeKind(outVt.kind) != TypeKind::Vector || outVt.widthOrDim != 4u ||
            !pkg.isTypePresent(outVt.subTypeId)) {
        return false;
    }
    const TypeKind wantElem = (subFmt == 1u) ? TypeKind::Int
                            : (subFmt == 2u) ? TypeKind::UInt : TypeKind::Float;
    return TypeKind(pkg.type(outVt.subTypeId).kind) == wantElem;
}

uint32_t fbfOutputLocationSpan(const UirPackageView& pkg, const uint32_t* evalWords,
        uint16_t typeId, uint32_t maxSpan) noexcept {
    uint32_t span = 1u;
    uint16_t cur = typeId;
    for (uint32_t hops = 0u; hops < kMaxTypeDepth; ++hops) {
        if (!pkg.isTypePresent(cur)) {
            return maxSpan;
        }
        const TypeRecord& tr = pkg.type(cur);
        const TypeKind tk = TypeKind(tr.kind);
        if (tk == TypeKind::Array) {
            if (!pkg.isConstPresent(tr.countOrNameId)) {
                return maxSpan;
            }
            const uint32_t rawLen = evalWords[tr.countOrNameId];
            const uint32_t len = rawLen ? rawLen : 1u;
            if (len >= maxSpan || span > maxSpan / len) {
                return maxSpan;
            }
            span *= len;
            cur = tr.subTypeId;
            continue;
        }
        if (tk == TypeKind::Matrix) {
            const uint32_t cols = tr.widthOrDim ? uint32_t(tr.widthOrDim) : 1u;
            return (cols >= maxSpan || span > maxSpan / cols) ? maxSpan : (span * cols);
        }
        if (tk == TypeKind::Struct || tk == TypeKind::RuntimeArray) {
            return maxSpan;
        }
        return span;
    }
    return maxSpan;
}

uint16_t walkArrayBase(GlslEmitCtx& ctx, uint16_t typeId, uint32_t& depth) noexcept {
    uint16_t cur = typeId;
    while (true) {
        const TypeRecord& ar = ctx.pkg.type(cur);
        const TypeKind tk = TypeKind(ar.kind);
        if (tk != TypeKind::Array && tk != TypeKind::RuntimeArray) {
            return cur;
        }
        if (FILAIR_UNLIKELY((tk == TypeKind::RuntimeArray && cur != typeId) ||
                ++depth > kMaxTypeDepth)) {
            ctx.failed = true;
            return cur;
        }
        if ((tk == TypeKind::Array && !checkConst(ctx, ar.countOrNameId)) ||
                !checkType(ctx, ar.subTypeId)) {
            return cur;
        }
        cur = ar.subTypeId;
    }
}

void emitArrayDims(GlslEmitCtx& ctx, uint16_t typeId, uint16_t baseTyId, TextBuffer& out) {
    for (uint16_t t = typeId; t != baseTyId && !ctx.failed; t = ctx.pkg.type(t).subTypeId) {
        const TypeRecord& ar = ctx.pkg.type(t);
        if (TypeKind(ar.kind) == TypeKind::RuntimeArray) {
            out += "[]";
        } else {
            out.push_back('[');
            const uint32_t len = ctx.scratch.evalWords[ar.countOrNameId];
            appendU32(out, len ? len : 1u);
            out.push_back(']');
        }
    }
}

void emitGlslType(GlslEmitCtx& ctx, uint16_t typeId, TextBuffer& out,
        bool markUsedStruct = true, uint32_t depth = 0u) {
    if (!checkSize(ctx, out) || !checkType(ctx, typeId)) {
        return;
    }
    if (FILAIR_UNLIKELY(depth > kMaxTypeDepth)) {
        ctx.failed = true;
        return;
    }
    const TypeRecord& tr = ctx.pkg.type(typeId);
    switch (TypeKind(tr.kind)) {
        case TypeKind::Void:  out += "void"; return;
        case TypeKind::Bool:  out += "bool"; return;
        case TypeKind::Int:   out += "int"; return;
        case TypeKind::UInt:  out += "uint"; return;
        case TypeKind::Float: out += "float"; return;
        case TypeKind::Vector: {
            if (!checkType(ctx, tr.subTypeId) || !checkVecDim(ctx, tr.widthOrDim)) {
                return;
            }
            const TypeRecord& elem = ctx.pkg.type(tr.subTypeId);
            const char* pfx = (TypeKind(elem.kind) == TypeKind::Bool) ? "bvec"
                            : (TypeKind(elem.kind) == TypeKind::Int)  ? "ivec"
                            : (TypeKind(elem.kind) == TypeKind::UInt) ? "uvec" : "vec";
            appendPrefixedU32(out, pfx, tr.widthOrDim);
            return;
        }
        case TypeKind::Matrix: {
            if (!checkVecDim(ctx, tr.widthOrDim) || !checkVecDim(ctx, tr.rowsOrFmt)) {
                return;
            }
            appendPrefixedU32(out, "mat", tr.widthOrDim);
            if (tr.widthOrDim != tr.rowsOrFmt) {
                out.push_back('x');
                appendU32(out, tr.rowsOrFmt);
            }
            return;
        }
        case TypeKind::Array:
        case TypeKind::RuntimeArray: {
            uint32_t d = depth;
            const uint16_t baseTy = walkArrayBase(ctx, typeId, d);
            if (!ctx.failed) {
                emitGlslType(ctx, baseTy, out, markUsedStruct, d);
                emitArrayDims(ctx, typeId, baseTy, out);
            }
            return;
        }
        case TypeKind::Struct: {
            if (typeId == ctx.pushConstTypeId) {
                out += "_PushConst";
                return;
            }
            if (markUsedStruct && (tr.flags & TF_IS_BLOCK) == 0u) {
                ctx.scratch.usedStructTypes[typeId] |= kStructUsed;
            }
            const char* sname = ctx.pkg.getString(tr.countOrNameId);
            if (sname && sname[0]) {
                out += sname;
            } else {
                appendPrefixedU32(out, "_S", typeId);
            }
            return;
        }
        case TypeKind::SampledImage:
        case TypeKind::Image: {
            const uint16_t imgTyId =
                    (TypeKind(tr.kind) == TypeKind::SampledImage) ? tr.subTypeId : typeId;
            if (!checkType(ctx, imgTyId)) {
                return;
            }
            const TypeRecord& img = ctx.pkg.type(imgTyId);
            const char* pfx = (img.rowsOrFmt == 1u) ? "i" : (img.rowsOrFmt == 2u ? "u" : "");
            if ((img.flags & TF_IMAGE_SUBPASS) != 0u) {
                out += pfx;
                out += "sampler2D";
                return;
            }
            const bool depthImg = (img.flags & TF_IMAGE_DEPTH) != 0u;
            const bool arr = (img.flags & TF_IMAGE_ARRAYED) != 0u;
            const bool ms = (img.flags & TF_IMAGE_MS) != 0u;
            const spv::Dim dim = spv::Dim(img.widthOrDim);
            out += pfx;
            out += "sampler";
            if (dim == spv::Dim::Dim2D) {
                if (ms) {
                    out += arr ? "2DMSArray" : "2DMS";
                } else {
                    out += "2D";
                    if (arr) {
                        out += "Array";
                    }
                    if (depthImg) {
                        out += "Shadow";
                    }
                }
            } else if (dim == spv::Dim::Dim3D) {
                out += "3D";
            } else if (dim == spv::Dim::Cube) {
                out += "Cube";
                if (arr) {
                    out += "Array";
                }
                if (depthImg) {
                    out += "Shadow";
                }
            } else if (dim == spv::Dim::Buffer) {
                out += "Buffer";
            } else {
                ctx.failed = true;
            }
            return;
        }
        default:
            ctx.failed = true;
            return;
    }
}

void emitGlslDeclName(GlslEmitCtx& ctx, uint16_t typeId, const char* varName,
        uint32_t varSuffix, bool hasSuffix,
        TextBuffer& out, bool markUsedStruct = true) {
    if (!checkSize(ctx, out) || !checkType(ctx, typeId)) {
        return;
    }
    uint32_t d = 0u;
    const uint16_t baseTy = walkArrayBase(ctx, typeId, d);
    if (FILAIR_UNLIKELY(ctx.failed)) {
        return;
    }
    emitGlslType(ctx, baseTy, out, markUsedStruct, d);
    if (FILAIR_UNLIKELY(ctx.failed)) {
        return;
    }
    out.push_back(' ');
    out += varName;
    if (hasSuffix) {
        appendU32(out, varSuffix);
    }
    emitArrayDims(ctx, typeId, baseTy, out);
}

void emitFieldPrecision(const GlslEmitCtx& ctx, const StructFieldRecord& fr, TextBuffer& out) {
    if (ctx.isEs && typeAcceptsPrecision(ctx.pkg, fr.fieldTypeId)) {
        out += ((fr.flags & FF_RELAXED_PREC) != 0u) ? "mediump " : "highp ";
    }
}

void emitGlslStructFieldDeclName(GlslEmitCtx& ctx, uint16_t structTypeId,
        uint32_t fieldIdx, uint16_t fieldTypeId, TextBuffer& out) {
    if (const char* fnm = resolveStructFieldName(ctx.opts, structTypeId, fieldIdx)) {
        emitGlslDeclName(ctx, fieldTypeId, fnm, 0u, false, out, false);
    } else {
        emitGlslDeclName(ctx, fieldTypeId, "_f", fieldIdx, true, out, false);
    }
}

void emitZeroInit(GlslEmitCtx& ctx, uint16_t typeId, uint32_t depth, TextBuffer& out) {
    if (!checkSize(ctx, out) || !checkType(ctx, typeId)) {
        return;
    }
    if (FILAIR_UNLIKELY(depth > kMaxTypeDepth)) {
        ctx.failed = true;
        return;
    }
    const TypeRecord& tr = ctx.pkg.type(typeId);
    switch (TypeKind(tr.kind)) {
        case TypeKind::Bool:  out += "false"; return;
        case TypeKind::Int:   out += "0"; return;
        case TypeKind::UInt:  out += "0u"; return;
        case TypeKind::Float: out += "0.0"; return;
        case TypeKind::Vector: {
            if (!checkType(ctx, tr.subTypeId)) {
                return;
            }
            emitGlslType(ctx, typeId, out);
            const TypeKind ek = TypeKind(ctx.pkg.type(tr.subTypeId).kind);
            out += (ek == TypeKind::Bool) ? "(false)"
                 : (ek == TypeKind::Int)  ? "(0)"
                 : (ek == TypeKind::UInt) ? "(0u)" : "(0.0)";
            return;
        }
        case TypeKind::Matrix:
            emitGlslType(ctx, typeId, out);
            out += "(0.0)";
            return;
        case TypeKind::Array: {
            if (!checkConst(ctx, tr.countOrNameId)) {
                return;
            }
            emitGlslType(ctx, typeId, out);
            out.push_back('(');
            uint32_t len = ctx.scratch.evalWords[tr.countOrNameId];
            if (len == 0u) {
                len = 1u;
            }
            for (uint32_t i = 0; i < len; ++i) {
                if (!checkSizeAndWork(ctx, out)) {
                    return;
                }
                if (i > 0u) {
                    out += ", ";
                }
                emitZeroInit(ctx, tr.subTypeId, depth + 1u, out);
            }
            out.push_back(')');
            return;
        }
        case TypeKind::Struct: {
            emitGlslType(ctx, typeId, out);
            out.push_back('(');
            for (uint32_t i = 0; i < tr.rowsOrFmt; ++i) {
                if (!checkSizeAndWork(ctx, out)) {
                    return;
                }
                if (i > 0u) {
                    out += ", ";
                }
                const uint16_t ftId = ctx.pkg.field(tr.subTypeId + i).fieldTypeId;
                emitZeroInit(ctx, ftId, depth + 1u, out);
            }
            out.push_back(')');
            return;
        }
        default:
            ctx.failed = true;
            return;
    }
}

void emitConstExpr(GlslEmitCtx& ctx, uint16_t constId, uint8_t parentPrec, TextBuffer& out) {
    if (!checkSize(ctx, out) || !checkConst(ctx, constId)) {
        return;
    }
    if (ctx.scratch.isSpecConst[constId]) {
        ctx.scratch.usedConsts[constId] = 1u;
        appendPrefixedU32(out, "_sc_", constId);
        return;
    }
    const ConstRecord& cr = ctx.pkg.constant(constId);
    if (!checkType(ctx, cr.typeId)) {
        return;
    }
    const TypeRecord& tr = ctx.pkg.type(cr.typeId);

    const ConstKind ck = ConstKind(cr.kind);
    if (ck == ConstKind::Null) {
        emitZeroInit(ctx, cr.typeId, 0u, out);
        return;
    }

    if (ck == ConstKind::Composite) {
        if (FILAIR_UNLIKELY(ctx.constDepth >= kMaxConstDepth)) {
            ctx.failed = true;
            return;
        }
        DepthGuard guard(ctx.constDepth);
        emitGlslType(ctx, cr.typeId, out);
        out.push_back('(');
        const uint16_t arity = ctx.pkg.constArity(cr);
        for (uint16_t i = 0; i < arity; ++i) {
            if (!checkSizeAndWork(ctx, out)) {
                return;
            }
            if (i > 0u) {
                out += ", ";
            }
            emitConstExpr(ctx, ctx.pkg.constChildOf(constId, i), 0u, out);
        }
        out.push_back(')');
        return;
    }

    const uint32_t w = ctx.scratch.evalWords[constId];
    switch (TypeKind(tr.kind)) {
        case TypeKind::Bool:
            out += (w != 0u) ? "true" : "false";
            return;
        case TypeKind::Int: {
            const int32_t iv = int32_t(w);
            const bool wrap = (iv < 0 && iv != (-2147483647 - 1) && parentPrec > 12u);
            if (wrap) {
                out.push_back('(');
            }
            appendI32(out, iv, true);
            if (wrap) {
                out.push_back(')');
            }
            return;
        }
        case TypeKind::UInt:
            appendU32(out, w);
            out.push_back('u');
            return;
        case TypeKind::Float: {
            const uint32_t f32Bits = (tr.widthOrDim == 16u) ? fp16ToFp32Bits(uint16_t(w)) : w;
            const bool neg = (f32Bits & 0x80000000u) != 0u;
            const bool wrap = neg && parentPrec > 12u;
            if (wrap) {
                out.push_back('(');
            }
            appendFloatLit(out, f32Bits, /*isMsl=*/false, /*asHalf=*/false);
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

void emitGlobalName(GlslEmitCtx& ctx, uint32_t gIdx, TextBuffer& out) {
    if (!checkGlobal(ctx, gIdx)) {
        return;
    }
    const GlobalRecord& gr = ctx.pkg.global(uint16_t(gIdx));
    if ((gr.flags & GF_HAS_BUILTIN) != 0u) {
        const spv::BuiltIn bi = spv::BuiltIn(gr.builtIn());
        if (bi == spv::BuiltIn::InstanceId || bi == spv::BuiltIn::InstanceIndex) {
            out += ctx.opts.workaroundPowerVr
                    ? "((1 + gl_InstanceID) - 1)" : "gl_InstanceID";
            return;
        }
        static constexpr struct { uint16_t id; uint8_t extBit; const char* name; } kBuiltIns[] = {
            { uint16_t(spv::BuiltIn::Position),       0u, "gl_Position" },
            { uint16_t(spv::BuiltIn::PointSize),      0u, "gl_PointSize" },
            { uint16_t(spv::BuiltIn::VertexId),       0u, "gl_VertexID" },
            { uint16_t(spv::BuiltIn::VertexIndex),    0u, "gl_VertexID" },
            { uint16_t(spv::BuiltIn::FragCoord),      0u, "gl_FragCoord" },
            { uint16_t(spv::BuiltIn::FrontFacing),    0u, "gl_FrontFacing" },
            { uint16_t(spv::BuiltIn::PointCoord),     0u, "gl_PointCoord" },
            { uint16_t(spv::BuiltIn::FragDepth),      0u, "gl_FragDepth" },
            { uint16_t(spv::BuiltIn::ClipDistance),   2u, "gl_ClipDistance" },
            { uint16_t(spv::BuiltIn::ViewIndex),      8u, "int(gl_ViewID_OVR)" },
            { uint16_t(spv::BuiltIn::PrimitiveId),    0u, "gl_PrimitiveID" },
            { uint16_t(spv::BuiltIn::SampleId),       0u, "gl_SampleID" },
            { uint16_t(spv::BuiltIn::SamplePosition), 0u, "gl_SamplePosition" },
            { uint16_t(spv::BuiltIn::SampleMask),     0u, "gl_SampleMask" },
        };
        for (const auto& entry : kBuiltIns) {
            if (entry.id == uint16_t(bi)) {
                ctx.extMask |= entry.extBit;
                out += entry.name;
                return;
            }
        }
        ctx.failed = true;
        return;
    }
    const char* name = ctx.pkg.getString(gr.abiNameStrId);
    if (name && name[0]) {
        out += name;
    } else if ((gr.flags & GF_HAS_LOC) != 0u) {
        const spv::StorageClass sc = spv::StorageClass(gr.storageClass);
        const char* pfx = (ctx.entry.stage == 0u && sc == spv::StorageClass::Input)
                ? "_in_loc"
                : (ctx.entry.stage == 1u && sc == spv::StorageClass::Output)
                        ? "_out_loc" : "_v_loc";
        appendPrefixedU32(out, pfx, gr.bindingOrLoc);
    } else {
        appendPrefixedU32(out, "_g", gIdx);
    }
}

void emitSamplerName(GlslEmitCtx& ctx, bool isParam, uint32_t idx, TextBuffer& out) {
    if (isParam) {
        appendPrefixedU32(out, "_l", idx);
    } else {
        emitGlobalName(ctx, idx, out);
    }
}

bool readStructFieldIdx(GlslEmitCtx& ctx, GlslCursors& cur, const TypeRecord& ct,
        uint32_t& outFIdx) noexcept {
    if (FILAIR_UNLIKELY(cur.opP >= cur.opEnd || IrOp(*cur.opP++) != IrOp::ExprConst)) {
        ctx.failed = true;
        return false;
    }
    const uint32_t raw = cur.readOpnd();
    if (FILAIR_UNLIKELY(ctx.failed || !readValidatedStructFieldIdx(
            ctx.pkg, ctx.scratch.evalWords.data(), ctx.scratch.isSpecConst.data(),
            raw, ct.rowsOrFmt, outFIdx))) {
        ctx.failed = true;
        return false;
    }
    return true;
}

bool inferNextChecked(GlslEmitCtx& ctx, const GlslCursors& cur, ExprTypePrec& outTp) noexcept {
    if (FILAIR_UNLIKELY(ctx.failed)) {
        return false;
    }
    const InferBudget budget = {
        &ctx.exprVisits, kMaxExprVisits,
        &ctx.opndBytesScanned, kMaxOpndBytesScanned,
        ctx.exprDepth,
    };
    outTp = inferExprTypeAndPrec(
            ctx.pkg, *ctx.fn,
            ctx.scratch.letTypePrecs.data(),
            ctx.scratch.letTypePrecs.size(),
            ctx.scratch.evalWords.data(),
            cur.opP, cur.opEnd, cur.tagP, cur.tagEnd, cur.opndP, cur.opndEnd,
            &ctx.failed, &budget, ctx.fnLvStart);
    return !ctx.failed && checkType(ctx, outTp.typeId);
}

bool tryEvalConstBool(GlslEmitCtx& ctx, GlslCursors& cur, bool& outVal) noexcept {
    return filair::tryEvalConstBool(ctx.pkg, ctx.scratch.evalWords.data(),
            ctx.scratch.isSpecConst.data(), cur.opP, cur.opEnd, cur.opndP, cur.opndEnd,
            ctx.failed, outVal);
}

bool isPerVertexStructType(const UirPackageView& pkg, uint16_t tyId) noexcept {
    if (!pkg.isTypePresent(tyId)) {
        return false;
    }
    const TypeRecord& tr = pkg.type(tyId);
    return TypeKind(tr.kind) == TypeKind::Struct && tr.rowsOrFmt > 0u &&
            (pkg.field(tr.subTypeId).flags &
                    (FF_BUILTIN_POS | FF_BUILTIN_PTSZ | FF_BUILTIN_CLIP)) != 0u;
}

void emitExpr(GlslEmitCtx& ctx, GlslCursors& cur, uint8_t parentPrec, TextBuffer& out);

const TextBuffer* emitOrSkipArg(GlslEmitCtx& ctx, GlslCursors& cur, bool keep, uint8_t prec) {
    if (keep) {
        TextBuffer& s = pushTmp(ctx);
        emitExpr(ctx, cur, prec, s);
        return &s;
    }
    skipExprChecked(ctx, cur);
    return nullptr;
}

void emitExprIntSign(GlslEmitCtx& ctx, GlslCursors& cur, bool wantUnsigned, uint8_t parentPrec,
        TextBuffer& out) {
    ExprTypePrec srcTp{};
    if (!inferNextChecked(ctx, cur, srcTp)) {
        return;
    }
    const TypeRecord& sr = ctx.pkg.type(srcTp.typeId);
    const bool needCast = wantUnsigned ? isSignedIntOrVec(ctx.pkg, srcTp.typeId)
                                       : isUnsignedIntOrVec(ctx.pkg, srcTp.typeId);
    if (!needCast) {
        emitExpr(ctx, cur, parentPrec, out);
        return;
    }
    if (TypeKind(sr.kind) == TypeKind::Vector) {
        if (!checkVecDim(ctx, sr.widthOrDim)) {
            return;
        }
        appendPrefixedU32(out, wantUnsigned ? "uvec" : "ivec", sr.widthOrDim);
        out.push_back('(');
    } else {
        out += wantUnsigned ? "uint(" : "int(";
    }
    emitExpr(ctx, cur, 0u, out);
    out.push_back(')');
}

void emitAccessChainSteps(GlslEmitCtx& ctx, GlslCursors& cur, uint16_t baseTypeId, uint32_t numIdx,
        TextBuffer& out) {
    uint16_t curType = baseTypeId;
    for (uint32_t i = 0; i < numIdx; ++i) {
        if (!checkSize(ctx, out) || !checkType(ctx, curType)) {
            return;
        }
        const TypeRecord& ct = ctx.pkg.type(curType);
        if (TypeKind(ct.kind) == TypeKind::Struct) {
            uint32_t fIdx = 0u;
            if (!chargeExprWork(ctx) || !readStructFieldIdx(ctx, cur, ct, fIdx)) {
                return;
            }
            const StructFieldRecord& fr = ctx.pkg.field(ct.subTypeId + fIdx);
            if ((fr.flags & FF_BUILTIN_POS) != 0u) {
                out += "gl_Position";
            } else if ((fr.flags & FF_BUILTIN_PTSZ) != 0u) {
                out += "gl_PointSize";
            } else if ((fr.flags & FF_BUILTIN_CLIP) != 0u) {
                ctx.extMask |= 2u;
                out += "gl_ClipDistance";
            } else {
                appendDotFieldName(ctx, curType, fIdx, out);
            }
            curType = fr.fieldTypeId;
        } else {
            out.push_back('[');
            emitExpr(ctx, cur, 0u, out);
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
            out.push_back(']');
            const TypeKind ck = TypeKind(ct.kind);
            if (ck == TypeKind::Vector || ck == TypeKind::Matrix ||
                    ck == TypeKind::Array || ck == TypeKind::RuntimeArray) {
                curType = ct.subTypeId;
            } else {
                ctx.failed = true;
                return;
            }
        }
    }
}

void appendMaybeSwz(TextBuffer& out, const TextBuffer& s, bool isVec, uint32_t k) {
    out += s;
    if (isVec) {
        out.push_back('.');
        out.push_back(kSwz[k]);
    }
}

void emitVecTernary(GlslEmitCtx& ctx, uint16_t resTy, uint32_t dim, uint8_t parentPrec,
        const TextBuffer& c, const TextBuffer& t, const TextBuffer& f,
        TextBuffer& out) {
    if (FILAIR_UNLIKELY(ctx.failed) ||
            !checkAddFit(ctx, out, size_t(dim) * (c.size() + t.size() + f.size()))) {
        return;
    }
    const bool isVec = (dim > 1u);
    const bool wrap = isVec || (1u < parentPrec);
    if (isVec) {
        emitGlslType(ctx, resTy, out);
    }
    if (wrap) {
        out.push_back('(');
    }
    for (uint32_t k = 0; k < dim; ++k) {
        if (k > 0u) {
            out += ", ";
        }
        appendMaybeSwz(out, c, isVec, k);
        out += " ? ";
        appendMaybeSwz(out, t, isVec, k);
        out += " : ";
        appendMaybeSwz(out, f, isVec, k);
    }
    if (wrap) {
        out.push_back(')');
    }
}

void emitCall(GlslEmitCtx& ctx, GlslCursors& cur, bool isExpr, TextBuffer& out) {
    CallHeader hdr{};
    if (FILAIR_UNLIKELY(ctx.failed) || !readAndValidateCallHeader(
            ctx.pkg, *ctx.fn, ctx.fnLvStart, isExpr, ctx.scratch.callGraph,
            cur.opndP, cur.opndEnd, ctx.scratch.callGraph.callPtrArgs, hdr)) {
        ctx.failed = true;
        return;
    }
    VecFrameGuard ptrGuard(ctx.scratch.callGraph.callPtrArgs, hdr.ptrArgsBase);
    const FuncRecord& callee = ctx.pkg.func(hdr.calleeId);
    const uint32_t calleeLvStart = ctx.pkg.funcLocalVarStart(hdr.calleeId);
    appendPrefixedU32(out, "_fn", hdr.calleeId);
    out.push_back('(');
    uint32_t pi = 0u;
    for (uint32_t p = 0u; p < callee.paramCount; ++p) {
        if (!checkSize(ctx, out)) {
            return;
        }
        if (p > 0u) {
            out += ", ";
        }
        const LocalVarDecl& param = ctx.pkg.localVar(calleeLvStart + p);
        if (param.flags == uint8_t(LVF_PARAM_VAL)) {
            ExprTypePrec argTp{};
            if (!inferNextChecked(ctx, cur, argTp) ||
                    FILAIR_UNLIKELY(argTp.typeId != param.valueTypeId)) {
                ctx.failed = true;
                return;
            }
            emitExpr(ctx, cur, 0u, out);
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }
        } else {
            // Re-index callPtrArgs every iteration: nested ExprCall valArgs may reallocate it.
            const uint32_t raw = ctx.scratch.callGraph.callPtrArgs[hdr.ptrArgsBase + pi++];
            if (param.flags == uint8_t(LVF_PARAM_UC) ||
                    param.flags == uint8_t(LVF_PARAM_UC_EXT)) {
                emitSamplerName(ctx, (raw & 1u) != 0u, raw >> 1u, out);
            } else {
                appendPrefixedU32(out, "_l", raw);
            }
        }
    }
    out.push_back(')');
}

void emitExpr(GlslEmitCtx& ctx, GlslCursors& cur, uint8_t parentPrec, TextBuffer& out) {
    if (!checkSize(ctx, out)) {
        return;
    }
    if (FILAIR_UNLIKELY(cur.opP >= cur.opEnd || ctx.exprDepth >= kMaxExprDepth)) {
        ctx.failed = true;
        return;
    }
    if (!chargeExprWork(ctx)) {
        return;
    }
    ExprGuard exprGuard(ctx, out);

    const IrOp op = IrOp(*cur.opP++);
    switch (op) {
        case IrOp::ExprLocalLet: {
            const uint32_t dist = cur.readOpnd();
            if (FILAIR_UNLIKELY(dist >= ctx.scratch.letIds.size())) {
                ctx.failed = true;
                return;
            }
            const uint32_t id = ctx.scratch.letIds[ctx.scratch.letIds.size() - 1u - dist];
            appendPrefixedU32(out, "_t", id);
            return;
        }
        case IrOp::ExprConst: {
            const uint32_t cIdx = cur.readOpnd() >> 1u;
            if (!checkConst(ctx, cIdx)) {
                return;
            }
            emitConstExpr(ctx, uint16_t(cIdx), parentPrec, out);
            return;
        }
        case IrOp::ExprLoadLocal:
        case IrOp::ExprLoadGlobal:
        case IrOp::ExprLoadChainLocal:
        case IrOp::ExprLoadChainGlobal: {
            const bool isLoc = (op == IrOp::ExprLoadLocal || op == IrOp::ExprLoadChainLocal);
            const bool isChain =
                    (op == IrOp::ExprLoadChainLocal || op == IrOp::ExprLoadChainGlobal);
            const uint32_t w0 = cur.readOpnd();
            const uint32_t idx = isChain ? w0 : (w0 >> 2u);
            const uint32_t numIdx = isChain ? (cur.readOpnd() >> 2u) : 0u;
            if (isLoc ? !checkLocal(ctx, idx) : !checkGlobal(ctx, idx)) {
                return;
            }
            if (isLoc) {
                const LocalVarDecl& lvd = ctx.pkg.localVar(ctx.fnLvStart + idx);
                if (FILAIR_UNLIKELY(isChain ? !isChainLoadableLocalFlag(lvd.flags)
                                            : !isReadableLocalFlag(lvd.flags))) {
                    ctx.failed = true;
                    return;
                }
                appendPrefixedU32(out, "_l", idx);
                if (isChain) {
                    emitAccessChainSteps(ctx, cur, lvd.valueTypeId, numIdx, out);
                }
                return;
            }
            const GlobalRecord& gr = ctx.pkg.global(uint16_t(idx));
            const bool isSampleMaskIn = (gr.flags & GF_HAS_BUILTIN) != 0u &&
                    spv::BuiltIn(gr.builtIn()) == spv::BuiltIn::SampleMask &&
                    spv::StorageClass(gr.storageClass) == spv::StorageClass::Input;
            if (isSampleMaskIn) {
                if (!isChain) {
                    emitGlslType(ctx, gr.valueTypeId, out);
                    out += "(gl_SampleMaskIn[0])";
                    return;
                }
                out += "gl_SampleMaskIn";
                emitAccessChainSteps(ctx, cur, gr.valueTypeId, numIdx, out);
                return;
            }
            if (!isChain || !isPerVertexStructType(ctx.pkg, gr.valueTypeId)) {
                emitGlobalName(ctx, idx, out);
            }
            if (isChain) {
                emitAccessChainSteps(ctx, cur, gr.valueTypeId, numIdx, out);
            }
            return;
        }
        case IrOp::ExprWidthCast: {
            (void)cur.readTag();
            emitExpr(ctx, cur, parentPrec, out);
            return;
        }
        case IrOp::ExprConstruct: {
            uint16_t resTy = 0u;
            if (!readTagType(ctx, cur, resTy)) {
                return;
            }
            const uint32_t arity = cur.readOpnd();
            emitGlslType(ctx, resTy, out);
            out.push_back('(');
            for (uint32_t i = 0; i < arity; ++i) {
                if (!checkSize(ctx, out)) {
                    return;
                }
                if (i > 0u) {
                    out += ", ";
                }
                emitExpr(ctx, cur, 0u, out);
            }
            out.push_back(')');
            return;
        }
        case IrOp::ExprExtract: {
            const uint32_t numLit = cur.readOpnd() >> 2u;
            if (FILAIR_UNLIKELY(numLit < 1u || numLit > 8u)) {
                ctx.failed = true;
                return;
            }
            uint32_t lits[8];
            for (uint32_t i = 0; i < numLit; ++i) {
                lits[i] = cur.readOpnd();
            }
            ExprTypePrec compTp{};
            if (!inferNextChecked(ctx, cur, compTp)) {
                return;
            }
            uint16_t curTy = compTp.typeId;
            emitExpr(ctx, cur, 14u, out);
            for (uint32_t i = 0; i < numLit; ++i) {
                if (!checkSize(ctx, out)) {
                    return;
                }
                const uint16_t nextTy = stepCompositeLitIndex(ctx.pkg, curTy, lits[i],
                        ctx.scratch.evalWords.data());
                if (FILAIR_UNLIKELY(nextTy == TYPE_VOID)) {
                    ctx.failed = true;
                    return;
                }
                const TypeKind ck = TypeKind(ctx.pkg.type(curTy).kind);
                if (ck == TypeKind::Vector) {
                    out.push_back('.');
                    out.push_back(kSwz[lits[i]]);
                } else if (ck == TypeKind::Struct) {
                    appendDotFieldName(ctx, curTy, lits[i], out);
                } else {
                    out.push_back('[');
                    appendU32(out, lits[i]);
                    out.push_back(']');
                }
                curTy = nextTy;
            }
            return;
        }
        case IrOp::ExprInsert: {
            (void)cur.readTag();
            const uint32_t numLit = cur.readOpnd();
            if (FILAIR_UNLIKELY(numLit < 1u || numLit > 8u)) {
                ctx.failed = true;
                return;
            }
            uint32_t lits[8];
            for (uint32_t i = 0; i < numLit; ++i) {
                lits[i] = cur.readOpnd();
            }
            TextBuffer& valS = pushTmp(ctx);
            emitExpr(ctx, cur, 0u, valS);
            ExprTypePrec compTp{};
            if (FILAIR_UNLIKELY(ctx.failed) || !inferNextChecked(ctx, cur, compTp)) {
                return;
            }
            bool fullOverwrite = true;
            uint16_t owTy = compTp.typeId;
            for (uint32_t d = 0u; d < numLit && fullOverwrite; ++d) {
                if (lits[d] != 0u || !ctx.pkg.isTypePresent(owTy)) {
                    fullOverwrite = false;
                    break;
                }
                const TypeRecord& tr = ctx.pkg.type(owTy);
                const TypeKind tk = TypeKind(tr.kind);
                fullOverwrite = (tk == TypeKind::Struct && tr.rowsOrFmt == 1u) ||
                        (tk == TypeKind::Array && tr.countOrNameId < ctx.pkg.constCount() &&
                                !ctx.scratch.isSpecConst[tr.countOrNameId] &&
                                ctx.scratch.evalWords[tr.countOrNameId] <= 1u);
                if (fullOverwrite) {
                    owTy = (tk == TypeKind::Struct)
                            ? ctx.pkg.field(tr.subTypeId).fieldTypeId : tr.subTypeId;
                }
            }
            const TextBuffer* compP = emitOrSkipArg(ctx, cur, !fullOverwrite, 14u);
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }

            auto emitInsertRec = [&](auto& self, uint16_t curTy, const TextBuffer* prefix,
                    uint32_t depth) -> void {
                if (!checkSize(ctx, out) || !checkType(ctx, curTy)) {
                    return;
                }
                ScopedTmpMark subMark(ctx);
                const uint32_t lit = lits[depth];
                const TypeRecord& tr = ctx.pkg.type(curTy);
                const TypeKind tk = TypeKind(tr.kind);
                uint32_t count = 0u;
                if (tk == TypeKind::Vector || tk == TypeKind::Matrix) {
                    if (!checkVecDim(ctx, tr.widthOrDim)) {
                        return;
                    }
                    count = tr.widthOrDim;
                } else if (tk == TypeKind::Struct) {
                    count = tr.rowsOrFmt;
                } else if (tk == TypeKind::Array) {
                    if (!checkConst(ctx, tr.countOrNameId)) {
                        return;
                    }
                    count = ctx.scratch.evalWords[tr.countOrNameId];
                    if (count == 0u) {
                        count = 1u;
                    }
                } else {
                    ctx.failed = true;
                    return;
                }
                if (FILAIR_UNLIKELY(lit >= count)) {
                    ctx.failed = true;
                    return;
                }
                emitGlslType(ctx, curTy, out);
                out.push_back('(');
                for (uint32_t c = 0; c < count; ++c) {
                    if (!chargeExprWork(ctx)) {
                        return;
                    }
                    if (c > 0u) {
                        out += ", ";
                    }
                    if (c == lit && depth + 1u == numLit) {
                        if (!appendChecked(ctx, out, valS)) {
                            return;
                        }
                        continue;
                    }
                    const uint16_t subTy = (tk == TypeKind::Struct)
                            ? ctx.pkg.field(tr.subTypeId + c).fieldTypeId : tr.subTypeId;
                    if (prefix == nullptr) {
                        self(self, subTy, nullptr, depth + 1u);
                        continue;
                    }
                    TextBuffer& dst = (c == lit) ? pushTmp(ctx) : out;
                    if (!appendChecked(ctx, dst, *prefix)) {
                        return;
                    }
                    if (tk == TypeKind::Vector) {
                        dst.push_back('.');
                        dst.push_back(kSwz[c]);
                    } else if (tk == TypeKind::Struct) {
                        appendDotFieldName(ctx, curTy, c, dst);
                        if (!checkSize(ctx, dst)) {
                            return;
                        }
                    } else {
                        dst.push_back('[');
                        appendU32(dst, c);
                        dst.push_back(']');
                    }
                    if (c == lit) {
                        self(self, subTy, &dst, depth + 1u);
                    }
                }
                out.push_back(')');
            };
            emitInsertRec(emitInsertRec, compTp.typeId, compP, 0u);
            return;
        }
        case IrOp::ExprSwizzle: {
            const uint32_t lf = cur.readOpnd();
            const uint8_t maskLen = uint8_t(lf & 0x07u);
            const bool sameVec = (lf & 0x20u) != 0u;
            if (FILAIR_UNLIKELY(maskLen < 1u || maskLen > 4u)) {
                ctx.failed = true;
                return;
            }
            uint32_t mask[4];
            if (sameVec) {
                const uint32_t packed = cur.readOpnd();
                for (uint32_t i = 0; i < maskLen; ++i) {
                    mask[i] = (packed >> (i * 2u)) & 3u;
                }
            } else {
                for (uint32_t i = 0; i < maskLen; ++i) {
                    mask[i] = cur.readOpnd();
                }
            }
            ExprTypePrec v1Tp{};
            if (!inferNextChecked(ctx, cur, v1Tp)) {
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
                for (uint32_t i = 0; i < maskLen; ++i) {
                    out.push_back(kSwz[mask[i]]);
                }
            } else {
                const TypeRecord& v1Tr = ctx.pkg.type(v1Tp.typeId);
                const uint32_t v1Len = v1Tr.widthOrDim;
                bool useV1 = false;
                bool useV2 = false;
                for (uint32_t i = 0; i < maskLen; ++i) {
                    const uint32_t m = mask[i];
                    if (m < v1Len) {
                        useV1 = true;
                    } else if (m != 0xFFFFFFFFu) {
                        useV2 = true;
                    }
                }
                const TextBuffer* v1P = emitOrSkipArg(ctx, cur, useV1, 14u);
                ExprTypePrec v2Tp{};
                uint16_t elemTy = TYPE_VOID;
                uint32_t checkedV1Len = 0u;
                if (FILAIR_UNLIKELY(ctx.failed) || !inferNextChecked(ctx, cur, v2Tp) ||
                        !validateSwizzle(ctx.pkg, v1Tp.typeId, v2Tp.typeId, false, mask, maskLen,
                                &elemTy, &checkedV1Len)) {
                    ctx.failed = true;
                    return;
                }
                const TypeRecord* etr = tryGetType(ctx.pkg, elemTy);
                if (FILAIR_UNLIKELY(etr == nullptr ||
                        uint32_t(etr->kind) - uint32_t(TypeKind::Bool) > 3u)) {
                    ctx.failed = true;
                    return;
                }
                const uint8_t ek = etr->kind;
                const TextBuffer* v2P = emitOrSkipArg(ctx, cur, useV2, 14u);
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    return;
                }
                static_assert(TYPE_BOOL == 1u && TYPE_INT == 5u && TYPE_UINT == 9u &&
                        TYPE_FLOAT == 13u && TYPE_VEC4 == 16u &&
                        uint8_t(TypeKind::Bool) == 1u && uint8_t(TypeKind::Float) == 4u,
                        "Canonical builtin scalar/vector TypeId layout changed");
                emitGlslType(ctx, uint16_t((uint32_t(ek) - 1u) * 4u + maskLen), out);
                out.push_back('(');
                for (uint32_t i = 0; i < maskLen; ++i) {
                    if (i > 0u) {
                        out += ", ";
                    }
                    const uint32_t m = mask[i];
                    if (m == 0xFFFFFFFFu) {
                        out.push_back('0');
                    } else if (m < checkedV1Len) {
                        if (!appendChecked(ctx, out, *v1P)) {
                            return;
                        }
                        out.push_back('.');
                        out.push_back(kSwz[m]);
                    } else {
                        if (!appendChecked(ctx, out, *v2P)) {
                            return;
                        }
                        out.push_back('.');
                        out.push_back(kSwz[m - checkedV1Len]);
                    }
                }
                out.push_back(')');
            }
            return;
        }
        case IrOp::ExprVecDynExtract: {
            (void)cur.readOpnd();
            emitExpr(ctx, cur, 14u, out);
            out.push_back('[');
            emitExpr(ctx, cur, 0u, out);
            out.push_back(']');
            return;
        }
        case IrOp::ExprVecDynInsert: {
            (void)cur.readOpnd();
            ExprTypePrec resTp{};
            if (!inferNextChecked(ctx, cur, resTp)) {
                return;
            }
            const TypeRecord& tr = ctx.pkg.type(resTp.typeId);
            if (FILAIR_UNLIKELY(TypeKind(tr.kind) != TypeKind::Vector)) {
                ctx.failed = true;
                return;
            }
            if (!checkVecDim(ctx, tr.widthOrDim)) {
                return;
            }
            TextBuffer& vS = pushTmp(ctx);
            TextBuffer& valS = pushTmp(ctx);
            TextBuffer& idxS = pushTmp(ctx);
            emitExpr(ctx, cur, 14u, vS);
            emitExpr(ctx, cur, 2u, valS);
            emitExpr(ctx, cur, 0u, idxS);
            if (FILAIR_UNLIKELY(ctx.failed) || !checkAddFit(ctx, out,
                    size_t(tr.widthOrDim) * (idxS.size() + valS.size() + vS.size()))) {
                return;
            }
            emitGlslType(ctx, resTp.typeId, out);
            out.push_back('(');
            for (uint32_t c = 0; c < tr.widthOrDim; ++c) {
                if (c > 0u) {
                    out += ", ";
                }
                out += "(int(";
                out += idxS;
                out += ") == ";
                appendU32(out, c);
                out += ") ? ";
                out += valS;
                out += " : ";
                out += vS;
                out.push_back('.');
                out.push_back(kSwz[c]);
            }
            out.push_back(')');
            return;
        }
        case IrOp::ExprSpvUnary: {
            const uint32_t uOp = cur.readOpnd() >> 2u;
            if (FILAIR_UNLIKELY(uOp >= UOP_COUNT)) {
                ctx.failed = true;
                return;
            }
            uint16_t resTy = 0u;
            if (opNeedsExplicitTag(IrOp::ExprSpvUnary, uOp) && !readTagType(ctx, cur, resTy)) {
                return;
            }
            const UnaryOpInfo& info = kUnaryOpTable[uOp];
            if (info.glslName != nullptr) {
                out += info.glslName;
                out.push_back('(');
                if (uOp == UOP_BIT_REVERSE) {
                    emitExprIntSign(ctx, cur, isUnsignedIntOrVec(ctx.pkg, resTy), 0u, out);
                } else {
                    emitExpr(ctx, cur, 0u, out);
                }
                out.push_back(')');
                return;
            }
            switch (UirUnaryOp(uOp)) {
                case UOP_FNEGATE:
                case UOP_SNEGATE:
                case UOP_LOGICAL_NOT:
                case UOP_BIT_NOT: {
                    if (uOp == UOP_LOGICAL_NOT) {
                        ExprTypePrec aTp{};
                        if (!inferNextChecked(ctx, cur, aTp)) {
                            return;
                        }
                        if (TypeKind(ctx.pkg.type(aTp.typeId).kind) == TypeKind::Vector) {
                            out += "not(";
                            emitExpr(ctx, cur, 0u, out);
                            out.push_back(')');
                            return;
                        }
                    }
                    const bool snegUns = (uOp == UOP_SNEGATE) &&
                            isUnsignedIntOrVec(ctx.pkg, resTy);
                    const bool wrap = snegUns || (12u < parentPrec);
                    if (snegUns) {
                        emitGlslType(ctx, resTy, out);
                    }
                    if (wrap) {
                        out.push_back('(');
                    }
                    out.push_back(uOp == UOP_LOGICAL_NOT ? '!'
                            : (uOp == UOP_BIT_NOT ? '~' : '-'));
                    if (uOp == UOP_SNEGATE || uOp == UOP_BIT_NOT) {
                        emitExprIntSign(ctx, cur,
                                (uOp == UOP_BIT_NOT) && isUnsignedIntOrVec(ctx.pkg, resTy),
                                13u, out);
                    } else {
                        emitExpr(ctx, cur, 13u, out);
                    }
                    if (wrap) {
                        out.push_back(')');
                    }
                    return;
                }
                case UOP_BIT_COUNT: {
                    const bool resUns = isUnsignedIntOrVec(ctx.pkg, resTy);
                    if (resUns) {
                        emitGlslType(ctx, resTy, out);
                        out.push_back('(');
                    }
                    if (ctx.isEs && !ctx.useModernVer) {
                        ctx.helperMask |= 1u;
                        out += "_filair_bitCount(";
                    } else {
                        out += "bitCount(";
                    }
                    emitExpr(ctx, cur, 0u, out);
                    out.push_back(')');
                    if (resUns) {
                        out.push_back(')');
                    }
                    return;
                }
                case UOP_COPY_OBJECT:
                    emitExpr(ctx, cur, parentPrec, out);
                    return;
                case UOP_BITCAST: {
                    ExprTypePrec srcTp{};
                    if (!inferNextChecked(ctx, cur, srcTp)) {
                        return;
                    }
                    const TypeRecord& tr = ctx.pkg.type(resTy);
                    const TypeRecord& sr = ctx.pkg.type(srcTp.typeId);
                    if (TypeKind(tr.kind) == TypeKind::Vector && !checkType(ctx, tr.subTypeId)) {
                        return;
                    }
                    if (TypeKind(sr.kind) == TypeKind::Vector && !checkType(ctx, sr.subTypeId)) {
                        return;
                    }
                    const TypeKind dstElem = (TypeKind(tr.kind) == TypeKind::Vector)
                            ? TypeKind(ctx.pkg.type(tr.subTypeId).kind) : TypeKind(tr.kind);
                    const TypeKind srcElem = (TypeKind(sr.kind) == TypeKind::Vector)
                            ? TypeKind(ctx.pkg.type(sr.subTypeId).kind) : TypeKind(sr.kind);
                    if (dstElem == srcElem) {
                        emitExpr(ctx, cur, parentPrec, out);
                    } else {
                        const char* fn = nullptr;
                        if (dstElem == TypeKind::Float && srcElem == TypeKind::Int) {
                            fn = "intBitsToFloat(";
                        } else if (dstElem == TypeKind::Float && srcElem == TypeKind::UInt) {
                            fn = "uintBitsToFloat(";
                        } else if (dstElem == TypeKind::Int && srcElem == TypeKind::Float) {
                            fn = "floatBitsToInt(";
                        } else if (dstElem == TypeKind::UInt && srcElem == TypeKind::Float) {
                            fn = "floatBitsToUint(";
                        }
                        if (fn != nullptr) {
                            out += fn;
                        } else {
                            emitGlslType(ctx, resTy, out);
                            out.push_back('(');
                        }
                        emitExpr(ctx, cur, 0u, out);
                        out.push_back(')');
                    }
                    return;
                }
                case UOP_CONV_F_TO_U:
                case UOP_CONV_F_TO_S:
                case UOP_CONV_S_TO_F:
                case UOP_CONV_U_TO_F:
                case UOP_SCONVERT:
                case UOP_UCONVERT:
                case UOP_FCONVERT:
                    emitGlslType(ctx, resTy, out);
                    out.push_back('(');
                    emitExpr(ctx, cur, 0u, out);
                    out.push_back(')');
                    return;
                case UOP_QUANTIZE_F16: {
                    ExprTypePrec aTp{};
                    if (!inferNextChecked(ctx, cur, aTp)) {
                        return;
                    }
                    const TypeRecord& tr = ctx.pkg.type(aTp.typeId);
                    TextBuffer& aS = pushTmp(ctx);
                    emitExpr(ctx, cur, 14u, aS);
                    if (FILAIR_UNLIKELY(ctx.failed)) {
                        return;
                    }
                    const bool emulHalf =
                            !ctx.isEs && !ctx.useModernVer && ctx.opts.emulateDesktopPacking;
                    const char* const qPfx = emulHalf
                            ? "_filair_unpackHalf2x16(_filair_packHalf2x16("
                            : "unpackHalf2x16(packHalf2x16(";
                    if (TypeKind(tr.kind) == TypeKind::Float) {
                        if (!checkAddFit(ctx, out, aS.size())) {
                            return;
                        }
                        out += qPfx;
                        out += "vec2(";
                        out += aS;
                        out += ", 0.0))).x";
                    } else if (TypeKind(tr.kind) == TypeKind::Vector && tr.widthOrDim == 2u) {
                        if (!checkAddFit(ctx, out, aS.size())) {
                            return;
                        }
                        out += qPfx;
                        out += aS;
                        out += "))";
                    } else if (TypeKind(tr.kind) == TypeKind::Vector && tr.widthOrDim == 3u) {
                        if (!checkAddFit(ctx, out, 2u * aS.size())) {
                            return;
                        }
                        out += "vec3(";
                        out += qPfx;
                        out += aS;
                        out += ".xy)), ";
                        out += qPfx;
                        out += "vec2(";
                        out += aS;
                        out += ".z, 0.0))).x)";
                    } else if (TypeKind(tr.kind) == TypeKind::Vector && tr.widthOrDim == 4u) {
                        if (!checkAddFit(ctx, out, 2u * aS.size())) {
                            return;
                        }
                        out += "vec4(";
                        out += qPfx;
                        out += aS;
                        out += ".xy)), ";
                        out += qPfx;
                        out += aS;
                        out += ".zw)))";
                    } else {
                        ctx.failed = true;
                        return;
                    }
                    if (emulHalf) {
                        ctx.helperMask |= uint16_t((1u << 4) | (1u << 5));
                    }
                    return;
                }
                default:
                    ctx.failed = true;
                    return;
            }
        }
        case IrOp::ExprSpvBinary: {
            const uint32_t bOp = cur.readOpnd() >> 2u;
            if (FILAIR_UNLIKELY(bOp >= BOP_COUNT)) {
                ctx.failed = true;
                return;
            }
            uint16_t resTy = 0u;
            if (opNeedsExplicitTag(IrOp::ExprSpvBinary, bOp) && !readTagType(ctx, cur, resTy)) {
                return;
            }
            const BinaryOpInfo& info = kBinaryOpTable[bOp];

            if ((info.flags & BOF_SPECIAL) != 0u) {
                if (bOp == BOP_DOT || bOp == BOP_OUTER_PROD || bOp == BOP_FMOD) {
                    out += (bOp == BOP_DOT) ? "dot("
                         : (bOp == BOP_OUTER_PROD) ? "outerProduct(" : "mod(";
                    emitExpr(ctx, cur, 0u, out);
                    out += ", ";
                    emitExpr(ctx, cur, 0u, out);
                    out.push_back(')');
                    return;
                }
                if (bOp == BOP_FREM) {
                    TextBuffer& a = pushTmp(ctx);
                    TextBuffer& b = pushTmp(ctx);
                    emitExpr(ctx, cur, 11u, a);
                    emitExpr(ctx, cur, 12u, b);
                    if (FILAIR_UNLIKELY(ctx.failed) ||
                            !checkAddFit(ctx, out, 2u * (a.size() + b.size()))) {
                        return;
                    }
                    const bool wrap = (10u < parentPrec);
                    if (wrap) {
                        out.push_back('(');
                    }
                    out += a;
                    out += " - ";
                    out += b;
                    out += " * trunc(";
                    out += a;
                    out += " / ";
                    out += b;
                    out.push_back(')');
                    if (wrap) {
                        out.push_back(')');
                    }
                    return;
                }
                // BOP_SMOD (tagged)
                ctx.helperMask |= 2u;
                const bool resUns = isUnsignedIntOrVec(ctx.pkg, resTy);
                if (resUns) {
                    emitGlslType(ctx, resTy, out);
                    out.push_back('(');
                }
                out += "_filair_smod(";
                emitExprIntSign(ctx, cur, false, 0u, out);
                out += ", ";
                emitExprIntSign(ctx, cur, false, 0u, out);
                out.push_back(')');
                if (resUns) {
                    out.push_back(')');
                }
                return;
            }

            // Check vector comparisons / vector logical ops
            if ((info.flags & BOF_CMP) != 0u || bOp == BOP_LOGICAL_AND || bOp == BOP_LOGICAL_OR) {
                ExprTypePrec lTp{};
                if (!inferNextChecked(ctx, cur, lTp)) {
                    return;
                }
                const uint16_t lTy = lTp.typeId;
                const TypeRecord& ltr = ctx.pkg.type(lTy);
                if (TypeKind(ltr.kind) == TypeKind::Vector) {
                    if (!checkVecDim(ctx, ltr.widthOrDim)) {
                        return;
                    }
                    if (bOp == BOP_FUNORD_EQ) {
                        TextBuffer& a = pushTmp(ctx);
                        TextBuffer& b = pushTmp(ctx);
                        emitExpr(ctx, cur, 0u, a);
                        emitExpr(ctx, cur, 0u, b);
                        if (FILAIR_UNLIKELY(ctx.failed) ||
                                !checkAddFit(ctx, out, 2u * (a.size() + b.size()))) {
                            return;
                        }
                        out += "equal(lessThan(";
                        out += a;
                        out += ", ";
                        out += b;
                        out += "), greaterThan(";
                        out += a;
                        out += ", ";
                        out += b;
                        out += "))";
                        return;
                    }
                    if (info.glslVecFn != nullptr) {
                        const bool negVec = (info.flags & BOF_UNORD) != 0u;
                        if (negVec) {
                            out += "not(";
                        }
                        out += info.glslVecFn;
                        out.push_back('(');
                        if ((info.flags & (BOF_OP_UNSIGNED | BOF_OP_SIGNED)) != 0u) {
                            const bool opUns = (info.flags & BOF_OP_UNSIGNED) != 0u;
                            emitExprIntSign(ctx, cur, opUns, 0u, out);
                            out += ", ";
                            emitExprIntSign(ctx, cur, opUns, 0u, out);
                        } else if ((info.flags & BOF_EQ_INT) != 0u) {
                            const bool lUns = isUnsignedIntOrVec(ctx.pkg, lTy);
                            emitExpr(ctx, cur, 0u, out);
                            out += ", ";
                            emitExprIntSign(ctx, cur, lUns, 0u, out);
                        } else {
                            emitExpr(ctx, cur, 0u, out);
                            out += ", ";
                            emitExpr(ctx, cur, 0u, out);
                        }
                        out.push_back(')');
                        if (negVec) {
                            out.push_back(')');
                        }
                        return;
                    }
                    // Vector LogicalAnd / LogicalOr
                    TextBuffer& a = pushTmp(ctx);
                    TextBuffer& b = pushTmp(ctx);
                    emitExpr(ctx, cur, 14u, a);
                    emitExpr(ctx, cur, 14u, b);
                    if (FILAIR_UNLIKELY(ctx.failed) || !checkAddFit(ctx, out,
                            size_t(ltr.widthOrDim) * (a.size() + b.size()))) {
                        return;
                    }
                    emitGlslType(ctx, lTy, out);
                    out.push_back('(');
                    for (uint32_t c = 0; c < ltr.widthOrDim; ++c) {
                        if (c > 0u) {
                            out += ", ";
                        }
                        out += a;
                        out.push_back('.');
                        out.push_back(kSwz[c]);
                        out += info.infix;
                        out += b;
                        out.push_back('.');
                        out.push_back(kSwz[c]);
                    }
                    out.push_back(')');
                    return;
                }
            }

            // Scalar unordered float comparisons
            if ((info.flags & BOF_UNORD) != 0u) {
                if (bOp == BOP_FUNORD_EQ) {
                    TextBuffer& a = pushTmp(ctx);
                    TextBuffer& b = pushTmp(ctx);
                    emitExpr(ctx, cur, 8u, a);
                    emitExpr(ctx, cur, 9u, b);
                    if (FILAIR_UNLIKELY(ctx.failed) ||
                            !checkAddFit(ctx, out, 2u * (a.size() + b.size()))) {
                        return;
                    }
                    const bool wrap = (3u < parentPrec);
                    if (wrap) {
                        out.push_back('(');
                    }
                    out += "!(";
                    out += a;
                    out += " < ";
                    out += b;
                    out += ") && !(";
                    out += a;
                    out += " > ";
                    out += b;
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
            const uint8_t rhsPrec = uint8_t(myPrec + 1u);
            bool castRes = false;
            int8_t lhsSign = -1; // -1: raw, 0: signed, 1: unsigned
            int8_t rhsSign = -1;

            if ((info.flags & BOF_SHIFT) != 0u) {
                const bool resUns = isUnsignedIntOrVec(ctx.pkg, resTy);
                const bool lhsUns =
                        (bOp == BOP_SHL) ? resUns : ((info.flags & BOF_OP_UNSIGNED) != 0u);
                castRes = (lhsUns != resUns);
                lhsSign = lhsUns ? 1 : 0;
            } else if ((info.flags & BOF_INT_RES_SIGN) != 0u) {
                const int8_t s = isUnsignedIntOrVec(ctx.pkg, resTy) ? 1 : 0;
                lhsSign = s;
                rhsSign = s;
            } else if ((info.flags & (BOF_OP_UNSIGNED | BOF_OP_SIGNED)) != 0u) {
                const bool opUns = (info.flags & BOF_OP_UNSIGNED) != 0u;
                castRes = ((info.flags & BOF_CMP) == 0u) &&
                        (opUns != isUnsignedIntOrVec(ctx.pkg, resTy));
                lhsSign = opUns ? 1 : 0;
                rhsSign = lhsSign;
            } else if ((info.flags & BOF_EQ_INT) != 0u) {
                ExprTypePrec lTp{};
                if (!inferNextChecked(ctx, cur, lTp)) {
                    return;
                }
                rhsSign = isUnsignedIntOrVec(ctx.pkg, lTp.typeId) ? 1 : 0;
            }

            const bool wrap = castRes || (myPrec < parentPrec);
            if (castRes) {
                emitGlslType(ctx, resTy, out);
            }
            if (wrap) {
                out.push_back('(');
            }
            if (lhsSign >= 0) {
                emitExprIntSign(ctx, cur, lhsSign != 0, myPrec, out);
            } else {
                emitExpr(ctx, cur, myPrec, out);
            }
            out += info.infix;
            if (rhsSign >= 0) {
                emitExprIntSign(ctx, cur, rhsSign != 0, rhsPrec, out);
            } else {
                emitExpr(ctx, cur, rhsPrec, out);
            }
            if (wrap) {
                out.push_back(')');
            }
            return;
        }
        case IrOp::ExprSelect: {
            uint16_t resTy = 0u;
            if (!readTagType(ctx, cur, resTy)) {
                return;
            }

            bool constCond = false;
            if (tryEvalConstBool(ctx, cur, constCond)) {
                if (constCond) {
                    emitExpr(ctx, cur, parentPrec, out);
                    skipExprChecked(ctx, cur);
                } else {
                    if (skipExprChecked(ctx, cur)) {
                        emitExpr(ctx, cur, parentPrec, out);
                    }
                }
                return;
            }

            ExprTypePrec condTp{};
            if (!inferNextChecked(ctx, cur, condTp)) {
                return;
            }
            const TypeRecord& condTr = ctx.pkg.type(condTp.typeId);
            const TypeRecord& tr = ctx.pkg.type(resTy);

            if (TypeKind(tr.kind) == TypeKind::Vector &&
                    TypeKind(condTr.kind) == TypeKind::Vector) {
                if (!checkType(ctx, tr.subTypeId)) {
                    return;
                }
                if (!checkVecDim(ctx, tr.widthOrDim) || tr.widthOrDim != condTr.widthOrDim) {
                    ctx.failed = true;
                    return;
                }
                const TypeRecord& elemTr = ctx.pkg.type(tr.subTypeId);
                const bool isFloat = (TypeKind(elemTr.kind) == TypeKind::Float);
                const uint8_t p = isFloat ? 0u : 14u;
                TextBuffer& c = pushTmp(ctx);
                TextBuffer& t = pushTmp(ctx);
                TextBuffer& f = pushTmp(ctx);
                emitExpr(ctx, cur, p, c);
                emitExpr(ctx, cur, p, t);
                emitExpr(ctx, cur, p, f);
                if (isFloat) {
                    if (FILAIR_UNLIKELY(ctx.failed) ||
                            !checkAddFit(ctx, out, c.size() + t.size() + f.size())) {
                        return;
                    }
                    out += "mix(";
                    out += f;
                    out += ", ";
                    out += t;
                    out += ", ";
                    out += c;
                    out.push_back(')');
                } else {
                    emitVecTernary(ctx, resTy, tr.widthOrDim, 0u, c, t, f, out);
                }
            } else {
                // Scalar select — direct single-pass streaming, 0 pushTmp.
                const bool wrap = (1u < parentPrec);
                if (wrap) {
                    out.push_back('(');
                }
                emitExpr(ctx, cur, 2u, out);
                out += " ? ";
                emitExpr(ctx, cur, 2u, out);
                out += " : ";
                emitExpr(ctx, cur, 2u, out);
                if (wrap) {
                    out.push_back(')');
                }
            }
            return;
        }
        case IrOp::ExprExtInst: {
            const uint32_t eOp = cur.readOpnd() >> 2u;
            if (FILAIR_UNLIKELY(eOp >= EOP_COUNT)) {
                ctx.failed = true;
                return;
            }
            uint16_t resTy = 0u;
            if (opNeedsExplicitTag(IrOp::ExprExtInst, eOp) && !readTagType(ctx, cur, resTy)) {
                return;
            }
            const ExtOpInfo& info = kExtOpTable[eOp];
            if (eOp == EOP_FMA && ctx.isEs) {
                const bool wrap = (10u < parentPrec);
                if (wrap) {
                    out.push_back('(');
                }
                emitExpr(ctx, cur, 11u, out);
                out += " * ";
                emitExpr(ctx, cur, 12u, out);
                out += " + ";
                emitExpr(ctx, cur, 11u, out);
                if (wrap) {
                    out.push_back(')');
                }
                return;
            }
            if (eOp == EOP_IMIX) {
                const TypeRecord& tr = ctx.pkg.type(resTy);
                const bool isVec = (TypeKind(tr.kind) == TypeKind::Vector);
                if (isVec && !checkVecDim(ctx, tr.widthOrDim)) {
                    return;
                }
                const uint8_t p = isVec ? 14u : 2u;
                TextBuffer& x = pushTmp(ctx);
                TextBuffer& y = pushTmp(ctx);
                TextBuffer& a = pushTmp(ctx);
                emitExpr(ctx, cur, p, x);
                emitExpr(ctx, cur, p, y);
                emitExpr(ctx, cur, p, a);
                emitVecTernary(ctx, resTy, isVec ? uint32_t(tr.widthOrDim) : 1u,
                        parentPrec, a, y, x, out);
                return;
            }
            int intSignMode = -1;
            bool checkResSign = false;
            switch (ExtSignMode(info.signMode)) {
                case ESM_SIGNED_WRAP:   intSignMode = 0; checkResSign = true; break;
                case ESM_UNSIGNED_WRAP: intSignMode = 1; checkResSign = true; break;
                case ESM_SIGNED_ARGS:   intSignMode = 0; break;
                case ESM_UNSIGNED_ARGS: intSignMode = 1; break;
                default: break;
            }
            const bool isFindOp = (eOp >= EOP_FIND_ILSB && eOp <= EOP_FIND_UMSB);
            const bool wrapRes = isFindOp
                    ? isUnsignedIntOrVec(ctx.pkg, resTy)
                    : (checkResSign && (isUnsignedIntOrVec(ctx.pkg, resTy) != (intSignMode == 1)));
            if (wrapRes) {
                emitGlslType(ctx, resTy, out);
                out.push_back('(');
            }
            if (!ctx.useModernVer && eOp >= EOP_PACK_HALF2X16 && eOp <= EOP_UNPACK_S4X8) {
                static_assert(EOP_PACK_UNORM4X8 == EOP_PACK_HALF2X16 + 1 &&
                        EOP_PACK_SNORM4X8 == EOP_PACK_HALF2X16 + 2 &&
                        EOP_UNPACK_H2X16 == EOP_PACK_HALF2X16 + 5 &&
                        EOP_UNPACK_U4X8 == EOP_PACK_HALF2X16 + 8 &&
                        EOP_UNPACK_S4X8 == EOP_PACK_HALF2X16 + 9);
                static constexpr uint8_t kPackBit[10] = { 4, 6, 7, 0, 0, 5, 0, 0, 8, 9 };
                const uint8_t bit = kPackBit[eOp - EOP_PACK_HALF2X16];
                const bool emul = (bit == 4u || bit == 5u)
                        ? (!ctx.isEs && ctx.opts.emulateDesktopPacking)
                        : (bit != 0u && (ctx.isEs || ctx.opts.emulateDesktopPacking));
                if (emul) {
                    ctx.helperMask |= uint16_t(1u << bit);
                    out += "_filair_";
                }
            }
            out += info.glslName;
            out.push_back('(');
            for (uint32_t i = 0; i < info.arity; ++i) {
                if (i > 0u) {
                    out += ", ";
                }
                if (intSignMode >= 0) {
                    emitExprIntSign(ctx, cur, intSignMode == 1, 0u, out);
                } else {
                    emitExpr(ctx, cur, 0u, out);
                }
            }
            out.push_back(')');
            if (wrapRes) {
                out.push_back(')');
            }
            return;
        }
        case IrOp::ExprTexOp: {
            uint16_t resTy = 0u;
            const bool okTag = readTagType(ctx, cur, resTy);
            const spv::Op spvOp = spv::Op(cur.readOpnd());
            const uint32_t mask = cur.readOpnd();
            const uint32_t sampRef = cur.readOpnd();
            const uint32_t imgTyRaw = cur.readOpnd();
            const uint32_t extraCount = cur.readOpnd();

            ResolvedSamplerRef sref{};
            if (!okTag || FILAIR_UNLIKELY(ctx.failed) ||
                    !resolveSamplerRef(ctx.pkg, *ctx.fn, ctx.fnLvStart, sampRef, sref) ||
                    !checkType(ctx, imgTyRaw)) {
                ctx.failed = true;
                return;
            }
            const TypeRecord& imgTr = ctx.pkg.type(uint16_t(imgTyRaw));
            if (FILAIR_UNLIKELY(sref.isParam && !isValidParamImageType(
                    ctx.pkg, sref, imgTyRaw))) {
                ctx.failed = true;
                return;
            }

            const TypeRecord* const fbfSgrImg = (!sref.isParam && ctx.useFbf)
                    ? findSubpassImageType(ctx.pkg, ctx.pkg.global(sref.idx)) : nullptr;
            const bool fbfImgSub = ctx.useFbf && isSubpassImageType(imgTr);
            if (spvOp == spv::Op::OpImageRead || (imgTr.flags & TF_IMAGE_SUBPASS) != 0u ||
                    fbfSgrImg != nullptr || fbfImgSub) {
                if (FILAIR_UNLIKELY(sref.isParam || texOpHasDrefOrGather(uint32_t(spvOp)))) {
                    ctx.failed = true;
                    return;
                }
                if (fbfSgrImg != nullptr || fbfImgSub) {
                    const GlobalRecord& sgr = ctx.pkg.global(sref.idx);
                    if (FILAIR_UNLIKELY(spvOp != spv::Op::OpImageRead ||
                            fbfSgrImg == nullptr || !fbfImgSub ||
                            ((fbfSgrImg->flags | imgTr.flags) & TF_IMAGE_MS) != 0u ||
                            fbfSgrImg->rowsOrFmt != imgTr.rowsOrFmt)) {
                        ctx.failed = true;
                        return;
                    }
                    if (!skipExprChecked(ctx, cur)) {
                        return;
                    }
                    for (uint32_t i = 0u; i < extraCount && skipExprChecked(ctx, cur); ++i) {
                    }
                    if (FILAIR_UNLIKELY(ctx.failed)) {
                        return;
                    }
                    const uint32_t attIdx = (sgr.flags & GF_HAS_INPUT_ATT) != 0u
                            ? uint32_t(sgr.setOrBuiltIn >> 4u) : 0u;
                    const uint16_t bit = uint16_t(1u << attIdx);
                    if ((ctx.fbfUsedLocMask & bit) == 0u) {
                        ctx.fbfUsedLocMask |= bit;
                        ctx.fbfSubpassGlobalForLoc[attIdx] = sref.idx;
                    } else if (FILAIR_UNLIKELY(ctx.fbfSubpassGlobalForLoc[attIdx] != sref.idx)) {
                        ctx.failed = true;
                        return;
                    }
                    ctx.extMask |= 16u;
                    if ((ctx.fbfOutLocMask & bit) != 0u) {
                        if (FILAIR_UNLIKELY((ctx.fbfDupOutLocMask & bit) != 0u)) {
                            ctx.failed = true;
                            return;
                        }
                        const uint16_t outGid = ctx.fbfOutGlobalForLoc[attIdx];
                        const TypeRecord& outVt =
                                ctx.pkg.type(ctx.pkg.global(outGid).valueTypeId);
                        if (FILAIR_UNLIKELY(!isCompatibleFbfOutputType(
                                ctx.pkg, outVt, fbfSgrImg->rowsOrFmt))) {
                            ctx.failed = true;
                            return;
                        }
                        emitGlobalName(ctx, outGid, out);
                    } else {
                        emitGlobalName(ctx, sref.idx, out);
                    }
                    return;
                }
                TextBuffer& coordS = pushTmp(ctx);
                emitExpr(ctx, cur, 0u, coordS);
                for (uint32_t i = 0; i < extraCount && skipExprChecked(ctx, cur); ++i) {
                }
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    return;
                }
                out += "texelFetch(";
                emitGlobalName(ctx, sref.idx, out);
                if (std::strcmp(coordS.c_str(), "ivec2(0.0)") == 0 ||
                        std::strcmp(coordS.c_str(), "ivec2(0)") == 0 ||
                        std::strcmp(coordS.c_str(), "uvec2(0u)") == 0) {
                    out += ", ivec2(gl_FragCoord.xy), 0)";
                } else {
                    if (!checkAddFit(ctx, out, coordS.size())) {
                        return;
                    }
                    out += ", ivec2(gl_FragCoord.xy) + ivec2(";
                    out += coordS;
                    out += "), 0)";
                }
                return;
            }

            const bool isDref = texOpHasDrefOrGather(uint32_t(spvOp)) &&
                    spvOp != spv::Op::OpImageGather;
            const bool isProj = (spvOp == spv::Op::OpImageSampleProjImplicitLod ||
                    spvOp == spv::Op::OpImageSampleProjExplicitLod ||
                    spvOp == spv::Op::OpImageSampleProjDrefImplicitLod ||
                    spvOp == spv::Op::OpImageSampleProjDrefExplicitLod);
            const bool isFetch = (spvOp == spv::Op::OpImageFetch);
            if (FILAIR_UNLIKELY(sref.isParam && !isFetch &&
                    TypeKind(ctx.pkg.type(sref.valueTypeId).kind) != TypeKind::SampledImage)) {
                ctx.failed = true;
                return;
            }
            const bool isGather = (spvOp == spv::Op::OpImageGather ||
                    spvOp == spv::Op::OpImageDrefGather);
            const bool isMs = (imgTr.flags & TF_IMAGE_MS) != 0u;
            const bool isBuffer = (spv::Dim(imgTr.widthOrDim) == spv::Dim::Buffer);
            const bool isArrayed = (imgTr.flags & TF_IMAGE_ARRAYED) != 0u;
            const bool samplerIsShadow = (imgTr.flags & TF_IMAGE_DEPTH) != 0u;
            const bool isEs300Gather = isGather && ctx.isEs && !ctx.useModernVer;
            if (isEs300Gather && FILAIR_UNLIKELY(isDref || samplerIsShadow ||
                    imgTr.rowsOrFmt != 0u || TypeKind(imgTr.kind) != TypeKind::Image ||
                    isMs || spv::Dim(imgTr.widthOrDim) != spv::Dim::Dim2D ||
                    sref.isExternal)) {
                ctx.failed = true;
                return;
            }
            const bool noShadowLod = isDref &&
                    (isArrayed || spv::Dim(imgTr.widthOrDim) == spv::Dim::Cube);
            // Adreno workaround (b): strip bias & offset strictly on non-explicit-LOD calls
            const bool stripBiasOffset =
                    ctx.opts.stripTextureBiasOffset && isImplicitLodTexOp(uint32_t(spvOp));

            const bool wantBias = (mask & uint32_t(spv::ImageOperandsMask::Bias)) != 0u;
            const bool wantLod = (mask & uint32_t(spv::ImageOperandsMask::Lod)) != 0u;
            const bool wantGrad = (mask & uint32_t(spv::ImageOperandsMask::Grad)) != 0u;
            const bool wantConstOffset =
                    (mask & (uint32_t(spv::ImageOperandsMask::ConstOffset) |
                            uint32_t(spv::ImageOperandsMask::Offset))) != 0u;
            const bool wantSample = (mask & uint32_t(spv::ImageOperandsMask::Sample)) != 0u;

            const TextBuffer& coordS = *emitOrSkipArg(ctx, cur, true, 0u);
            const TextBuffer* drefOrCompP = nullptr;
            if (isDref) {
                drefOrCompP = emitOrSkipArg(ctx, cur, true, 0u);
            } else if (spvOp == spv::Op::OpImageGather) {
                ExprTypePrec compTp{};
                if (!inferNextChecked(ctx, cur, compTp)) {
                    return;
                }
                TextBuffer& compS = pushTmp(ctx);
                emitExpr(ctx, cur, 0u, compS);
                if (compS.size() == 2u && compS[0] >= '0' && compS[0] <= '3' &&
                        compS[1] == 'u') {
                    compS.pop_back();
                    drefOrCompP = &compS;
                } else if (isUnsignedIntOrVec(ctx.pkg, compTp.typeId)) {
                    TextBuffer& wrapped = pushTmp(ctx);
                    wrapped += "int(";
                    wrapped += compS;
                    wrapped.push_back(')');
                    drefOrCompP = &wrapped;
                } else {
                    drefOrCompP = &compS;
                }
            }

            const TextBuffer* biasP = nullptr;
            const TextBuffer* lodP = nullptr;
            const TextBuffer* dxP = nullptr;
            const TextBuffer* dyP = nullptr;
            const TextBuffer* offP = nullptr;
            const TextBuffer* sampleP = nullptr;

            uint32_t consumed = 0u;
            if (wantBias && consumed < extraCount) {
                biasP = emitOrSkipArg(ctx, cur, !isFetch && !isGather && !stripBiasOffset, 0u);
                consumed++;
            }
            if (wantLod && consumed < extraCount) {
                const bool needLod = isFetch ? (!isMs && !isBuffer) : (!isGather && !noShadowLod);
                lodP = emitOrSkipArg(ctx, cur, needLod, 0u);
                consumed++;
            }
            if (wantGrad && consumed + 1u < extraCount) {
                const bool needGrad = !isFetch && !isGather && (lodP == nullptr);
                dxP = emitOrSkipArg(ctx, cur, needGrad, 0u);
                dyP = emitOrSkipArg(ctx, cur, needGrad, 0u);
                consumed += 2u;
            }
            if (wantConstOffset && consumed < extraCount) {
                offP = emitOrSkipArg(ctx, cur, !stripBiasOffset, 0u);
                consumed++;
            }
            if (wantSample && consumed < extraCount) {
                sampleP = emitOrSkipArg(ctx, cur, isFetch && isMs, 0u);
                consumed++;
            }
            while (consumed < extraCount && skipExprChecked(ctx, cur)) {
                consumed++;
            }
            if (FILAIR_UNLIKELY(ctx.failed)) {
                return;
            }

            const bool hasBias = (biasP != nullptr);
            const bool hasLod = (lodP != nullptr);
            const bool hasGrad = (dxP != nullptr && dyP != nullptr);
            const bool hasConstOffset = (offP != nullptr);

            const bool isCubeArrShadow = isDref &&
                    spv::Dim(imgTr.widthOrDim) == spv::Dim::Cube && isArrayed;
            const bool needShadowSwizzle = !isGather && isDref && samplerIsShadow &&
                    (TypeKind(ctx.pkg.type(resTy).kind) == TypeKind::Vector);

            if (needShadowSwizzle) {
                out += "vec4(";
            }

            if (isFetch) {
                out += "texelFetch";
                if (hasConstOffset) {
                    out += "Offset";
                }
                out.push_back('(');
                emitSamplerName(ctx, sref.isParam, sref.idx, out);
                appendCommaChecked(ctx, out, coordS);
                if (isMs || !isBuffer) {
                    const TextBuffer* argP = isMs ? sampleP : lodP;
                    if (argP != nullptr) {
                        appendCommaChecked(ctx, out, *argP);
                    } else {
                        out += ", 0";
                    }
                }
                if (hasConstOffset) {
                    appendCommaChecked(ctx, out, *offP);
                }
                out.push_back(')');
            } else if (isGather) {
                if (isEs300Gather) {
                    if (isArrayed) {
                        ctx.helperMask |= 8u;
                    } else {
                        ctx.helperMask |= 4u;
                    }
                    out += isArrayed ? "_filair_gather2DArr(" : "_filair_gather2D(";
                    emitSamplerName(ctx, sref.isParam, sref.idx, out);
                    appendCommaChecked(ctx, out, coordS);
                    if (drefOrCompP == nullptr || drefOrCompP->empty()) {
                        out += ", 0";
                    } else {
                        appendCommaChecked(ctx, out, *drefOrCompP);
                    }
                    if (hasConstOffset) {
                        appendCommaChecked(ctx, out, *offP);
                    } else {
                        out += ", ivec2(0)";
                    }
                    out.push_back(')');
                } else {
                    out += "textureGather";
                    if (hasConstOffset) {
                        out += "Offset";
                    }
                    out.push_back('(');
                    emitSamplerName(ctx, sref.isParam, sref.idx, out);
                    appendCommaChecked(ctx, out, coordS);
                    if (isDref && drefOrCompP != nullptr) {
                        appendCommaChecked(ctx, out, *drefOrCompP);
                    }
                    if (hasConstOffset) {
                        appendCommaChecked(ctx, out, *offP);
                    }
                    if (!isDref && drefOrCompP != nullptr && !drefOrCompP->empty() &&
                            std::strcmp(drefOrCompP->c_str(), "0") != 0) {
                        appendCommaChecked(ctx, out, *drefOrCompP);
                    }
                    out.push_back(')');
                }
            } else {
                const bool useLodSuffix = hasLod;
                out += "texture";
                if (isProj) {
                    out += "Proj";
                }
                if (useLodSuffix) {
                    out += "Lod";
                } else if (hasGrad) {
                    out += "Grad";
                }
                if (hasConstOffset) {
                    out += "Offset";
                }
                out.push_back('(');
                emitSamplerName(ctx, sref.isParam, sref.idx, out);
                out += ", ";
                if (isDref && !isProj && !isCubeArrShadow) {
                    uint32_t baseDim = (spv::Dim(imgTr.widthOrDim) == spv::Dim::Cube) ? 3u : 2u;
                    if (isArrayed) {
                        baseDim++;
                    }
                    appendPrefixedU32(out, "vec", baseDim + 1u);
                    out += "((";
                    appendChecked(ctx, out, coordS);
                    out += ")";
                    out += (baseDim == 2u) ? ".xy, " : ".xyz, ";
                    if (drefOrCompP != nullptr) {
                        appendChecked(ctx, out, *drefOrCompP);
                    }
                    out.push_back(')');
                } else if (isDref && isProj && drefOrCompP != nullptr) {
                    // SPIR-V OpImageSampleProjDref* puts projection divisor q at .z and passes
                    // unprojected dref separately; GLSL textureProj(sampler2DShadow, vec4) divides
                    // (.x, .y, .z=dref) by .w=q.
                    out += "vec4((";
                    appendChecked(ctx, out, coordS);
                    out += ").xy, ";
                    appendChecked(ctx, out, *drefOrCompP);
                    out += ", (";
                    appendChecked(ctx, out, coordS);
                    out += ").z)";
                } else {
                    appendChecked(ctx, out, coordS);
                    if (isCubeArrShadow && drefOrCompP != nullptr) {
                        appendCommaChecked(ctx, out, *drefOrCompP);
                    }
                }
                if (useLodSuffix) {
                    appendCommaChecked(ctx, out, *lodP);
                } else if (hasGrad) {
                    appendCommaChecked(ctx, out, *dxP);
                    appendCommaChecked(ctx, out, *dyP);
                }
                if (hasConstOffset) {
                    appendCommaChecked(ctx, out, *offP);
                }
                if (hasBias) {
                    appendCommaChecked(ctx, out, *biasP);
                }
                out.push_back(')');
            }

            if (needShadowSwizzle) {
                out += ", 0.0, 0.0, 0.0)";
            }
            return;
        }
        case IrOp::ExprImageQuery: {
            uint16_t resTy = 0u;
            const bool okTag = readTagType(ctx, cur, resTy);
            const spv::Op qOp = spv::Op(cur.readOpnd());
            const uint32_t sampRef = cur.readOpnd();
            const uint32_t imgTyRaw = cur.readOpnd();
            const uint32_t hasLod = cur.readOpnd();
            ResolvedSamplerRef sref{};
            if (!okTag || FILAIR_UNLIKELY(ctx.failed || hasLod > 1u) ||
                    !resolveSamplerRef(ctx.pkg, *ctx.fn, ctx.fnLvStart, sampRef, sref) ||
                    !checkType(ctx, imgTyRaw) ||
                    FILAIR_UNLIKELY(sref.isParam && qOp == spv::Op::OpImageQueryLod &&
                            TypeKind(ctx.pkg.type(sref.valueTypeId).kind) !=
                                    TypeKind::SampledImage)) {
                ctx.failed = true;
                return;
            }
            const TypeRecord& imgTr = ctx.pkg.type(uint16_t(imgTyRaw));
            if (FILAIR_UNLIKELY(sref.isParam && !isValidParamImageType(
                    ctx.pkg, sref, imgTyRaw))) {
                ctx.failed = true;
                return;
            }
            if (FILAIR_UNLIKELY(ctx.useFbf && !sref.isParam &&
                    (isSubpassImageType(imgTr) ||
                            findSubpassImageType(ctx.pkg, ctx.pkg.global(sref.idx)) != nullptr))) {
                ctx.failed = true;
                return;
            }
            const bool wantUnsigned = isUnsignedIntOrVec(ctx.pkg, resTy);
            if (wantUnsigned) {
                emitGlslType(ctx, resTy, out);
                out.push_back('(');
            }
            if (qOp == spv::Op::OpImageQueryLevels) {
                ctx.extMask |= 4u;
                out += "textureQueryLevels(";
                emitSamplerName(ctx, sref.isParam, sref.idx, out);
                if (hasLod && !skipExprChecked(ctx, cur)) {
                    return;
                }
                out.push_back(')');
            } else if (qOp == spv::Op::OpImageQuerySamples) {
                out += "textureSamples(";
                emitSamplerName(ctx, sref.isParam, sref.idx, out);
                if (hasLod && !skipExprChecked(ctx, cur)) {
                    return;
                }
                out.push_back(')');
            } else if (qOp == spv::Op::OpImageQueryLod) {
                ctx.extMask |= 1u;
                out += "textureQueryLod(";
                emitSamplerName(ctx, sref.isParam, sref.idx, out);
                out += ", ";
                if (hasLod) {
                    emitExpr(ctx, cur, 0u, out);
                } else {
                    out += "vec2(0.0)";
                }
                out.push_back(')');
            } else {
                out += "textureSize(";
                emitSamplerName(ctx, sref.isParam, sref.idx, out);
                if ((imgTr.flags & TF_IMAGE_MS) == 0u &&
                        spv::Dim(imgTr.widthOrDim) != spv::Dim::Buffer) {
                    out += ", ";
                    if (hasLod) {
                        out += "int(";
                        emitExpr(ctx, cur, 0u, out);
                        out.push_back(')');
                    } else {
                        out.push_back('0');
                    }
                } else if (hasLod && !skipExprChecked(ctx, cur)) {
                    return;
                }
                out.push_back(')');
            }
            if (wantUnsigned) {
                out.push_back(')');
            }
            return;
        }
        case IrOp::ExprClipSpaceFixup: {
            const uint32_t fuGlobPlus1 = cur.readOpnd();
            const uint32_t ccFieldIdx = cur.readOpnd();
            if (fuGlobPlus1 != 0u) {
                const uint32_t fuGlobIdx = fuGlobPlus1 - 1u;
                if (!checkGlobal(ctx, fuGlobIdx)) {
                    return;
                }
                const uint16_t fuStructTyId = ctx.pkg.global(uint16_t(fuGlobIdx)).valueTypeId;
                if (!checkType(ctx, fuStructTyId)) {
                    return;
                }
                const TypeRecord& fuTr = ctx.pkg.type(fuStructTyId);
                if (FILAIR_UNLIKELY(TypeKind(fuTr.kind) != TypeKind::Struct ||
                        ccFieldIdx >= fuTr.rowsOrFmt)) {
                    ctx.failed = true;
                    return;
                }
                // The field must be vec2..vec4: only its .x and .y are read.
                const uint16_t ccTyId = ctx.pkg.field(fuTr.subTypeId + ccFieldIdx).fieldTypeId;
                if (FILAIR_UNLIKELY(uint16_t(ccTyId - TYPE_VEC2) > TYPE_VEC4 - TYPE_VEC2)) {
                    ctx.failed = true;
                    return;
                }
                TextBuffer& pS = pushTmp(ctx);
                TextBuffer& fuName = pushTmp(ctx);
                emitExpr(ctx, cur, 14u, pS);
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    return;
                }
                emitGlobalName(ctx, fuGlobIdx, fuName);
                appendDotFieldName(ctx, fuStructTyId, ccFieldIdx, fuName);
                if (!checkSize(ctx, fuName) ||
                        !checkAddFit(ctx, out, 4u * pS.size() + 2u * fuName.size())) {
                    return;
                }
                out += "vec4(";
                out += pS;
                out += ".xy, ";
                out += pS;
                out += ".z * ";
                out += fuName;
                out += ".x + ";
                out += pS;
                out += ".w * ";
                out += fuName;
                out += ".y, ";
                out += pS;
                out += ".w)";
            } else {
                emitExpr(ctx, cur, parentPrec, out);
            }
            return;
        }
        case IrOp::ExprCall:
            emitCall(ctx, cur, /*isExpr=*/true, out);
            return;
        default:
            ctx.failed = true;
            return;
    }
}

void emitBlock(GlslEmitCtx& ctx, uint32_t blockId, uint32_t indent, TextBuffer& out);

void emitBlockWithBreak(GlslEmitCtx& ctx, uint32_t blockId, uint32_t indent, uint32_t lpId,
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

void emitBlock(GlslEmitCtx& ctx, uint32_t blockId, uint32_t indent, TextBuffer& out) {
    if (!checkSize(ctx, out) || !checkBlock(ctx, blockId)) {
        return;
    }
    if (FILAIR_UNLIKELY(ctx.blockDepth >= kMaxBlockDepth ||
            ++ctx.blockVisits > kMaxBlockVisits)) {
        ctx.failed = true;
        return;
    }
    DepthGuard depthGuard(ctx.blockDepth);

    const UirPackageView::BlockView bv = ctx.pkg.block(blockId);
    GlslCursors cur{
        bv.opPtr, bv.opPtr + bv.opCount,
        bv.tagPtr, bv.tagEnd,
        bv.opndPtr, bv.opndEnd,
        ctx.failed,
    };

    const size_t savedLetDepth = ctx.scratch.letIds.size();

    while (cur.opP < cur.opEnd && !ctx.failed) {
        if (!checkSize(ctx, out)) {
            break;
        }
        if (FILAIR_UNLIKELY(++ctx.stmtVisits > kMaxStmtVisits)) {
            ctx.failed = true;
            break;
        }
        const IrOp op = IrOp(*cur.opP++);
        switch (op) {
            case IrOp::StmtStoreLocal:
            case IrOp::StmtStoreGlobal:
            case IrOp::StmtStoreChainLocal:
            case IrOp::StmtStoreChainGlobal: {
                const bool isLoc = (op == IrOp::StmtStoreLocal ||
                        op == IrOp::StmtStoreChainLocal);
                const bool isChain = (op == IrOp::StmtStoreChainLocal ||
                        op == IrOp::StmtStoreChainGlobal);
                const uint32_t idx = cur.readOpnd();
                const uint32_t numIdx = isChain ? cur.readOpnd() : 0u;
                if (isLoc ? !checkLocal(ctx, idx) : !checkGlobal(ctx, idx)) {
                    break;
                }
                appendIndent(out, indent);
                uint16_t baseTy = TYPE_VOID;
                if (isLoc) {
                    const LocalVarDecl& lvd = ctx.pkg.localVar(ctx.fnLvStart + idx);
                    if (FILAIR_UNLIKELY(!isWritableLocalFlag(lvd.flags))) {
                        ctx.failed = true;
                        break;
                    }
                    baseTy = lvd.valueTypeId;
                    appendPrefixedU32(out, "_l", idx);
                } else {
                    const GlobalRecord& gr = ctx.pkg.global(uint16_t(idx));
                    baseTy = gr.valueTypeId;
                    if (!isChain && (gr.flags & GF_HAS_BUILTIN) != 0u &&
                            spv::BuiltIn(gr.builtIn()) == spv::BuiltIn::SampleMask &&
                            spv::StorageClass(gr.storageClass) == spv::StorageClass::Output) {
                        out += "gl_SampleMask[0] = ";
                        emitExpr(ctx, cur, 14u, out);
                        out += "[0];\n";
                        break;
                    }
                    if (!isChain || !isPerVertexStructType(ctx.pkg, baseTy)) {
                        emitGlobalName(ctx, idx, out);
                    }
                }
                if (isChain) {
                    emitAccessChainSteps(ctx, cur, baseTy, numIdx, out);
                }
                out += " = ";
                emitExpr(ctx, cur, 0u, out);
                out += ";\n";
                break;
            }
            case IrOp::StmtLet: {
                ExprTypePrec tp{};
                if (!inferNextChecked(ctx, cur, tp)) {
                    break;
                }
                const uint32_t id = ctx.nextLetId++;
                appendIndent(out, indent);
                out += precQual(ctx, tp.prec, tp.typeId);
                emitGlslDeclName(ctx, tp.typeId, "_t", id, true, out);
                out += " = ";
                emitExpr(ctx, cur, 0u, out);
                out += ";\n";
                pushU32(ctx.scratch.letIds, id);
                pushU32(ctx.scratch.letTypePrecs,
                        (uint32_t(tp.typeId) << 2u) | uint32_t(tp.prec));
                break;
            }
            case IrOp::StmtIfElse: {
                const uint32_t thenBPlus1 = cur.readOpnd();
                const uint32_t elseBPlus1 = cur.readOpnd();
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    break;
                }
                bool constCond = false;
                if (tryEvalConstBool(ctx, cur, constCond)) {
                    if (constCond) {
                        if (thenBPlus1 != 0u) {
                            emitBlock(ctx, thenBPlus1 - 1u, indent, out);
                        }
                    } else {
                        if (elseBPlus1 != 0u) {
                            emitBlock(ctx, elseBPlus1 - 1u, indent, out);
                        }
                    }
                    break;
                }
                appendIndent(out, indent);
                out += "if (";
                emitExpr(ctx, cur, 0u, out);
                out += ") {\n";
                if (thenBPlus1 != 0u) {
                    emitBlock(ctx, thenBPlus1 - 1u, indent + 1u, out);
                }
                appendIndent(out, indent);
                if (elseBPlus1 != 0u) {
                    out += "} else {\n";
                    emitBlock(ctx, elseBPlus1 - 1u, indent + 1u, out);
                    appendIndent(out, indent);
                }
                out += "}\n";
                break;
            }
            case IrOp::StmtSwitch: {
                const uint32_t defBPlus1 = cur.readOpnd();
                const uint32_t caseCount = cur.readOpnd();
                const size_t caseBase = ctx.scratch.switchCases.size();
                if (FILAIR_UNLIKELY(ctx.failed ||
                        caseBase / 2u > kMaxSwitchCases ||
                        caseCount > size_t(cur.opndEnd - cur.opndP) / 2u ||
                        caseCount > kMaxSwitchCases - caseBase / 2u)) {
                    ctx.failed = true;
                    break;
                }
                for (uint32_t i = 0; i < caseCount && !ctx.failed; ++i) {
                    const uint32_t val = uint32_t(cur.readSlebOpnd());
                    const uint32_t bPlus1 = cur.readOpnd();
                    pushU32(ctx.scratch.switchCases, val);
                    pushU32(ctx.scratch.switchCases, bPlus1);
                }
                ExprTypePrec selTp{};
                if (!inferNextChecked(ctx, cur, selTp)) {
                    shrinkVecTo(ctx.scratch.switchCases, caseBase);
                    break;
                }
                const bool isUintSel =
                        (TypeKind(ctx.pkg.type(selTp.typeId).kind) == TypeKind::UInt);
                appendIndent(out, indent);
                out += "switch (";
                emitExpr(ctx, cur, 0u, out);
                out += ") {\n";
                for (uint32_t i = 0; i < caseCount && !ctx.failed; ++i) {
                    if (!checkSize(ctx, out)) {
                        break;
                    }
                    const size_t slot = caseBase + size_t(i) * 2u;
                    const uint32_t rawVal = ctx.scratch.switchCases[slot];
                    const uint32_t cbPlus1 = ctx.scratch.switchCases[slot + 1u];
                    appendIndent(out, indent + 1u);
                    out += "case ";
                    if (isUintSel) {
                        appendU32(out, rawVal);
                        out.push_back('u');
                    } else {
                        appendI32(out, int32_t(rawVal), true);
                    }
                    out += ": {\n";
                    if (cbPlus1 != 0u) {
                        emitBlockWithBreak(ctx, cbPlus1 - 1u, indent + 2u, 0u, out);
                    }
                    appendIndent(out, indent + 2u);
                    out += "break;\n";
                    appendIndent(out, indent + 1u);
                    out += "}\n";
                }
                shrinkVecTo(ctx.scratch.switchCases, caseBase);
                if (FILAIR_UNLIKELY(ctx.failed)) {
                    break;
                }
                appendIndent(out, indent + 1u);
                out += "default: {\n";
                if (defBPlus1 != 0u) {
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
                const uint32_t bodyB = cur.readOpnd();
                const uint32_t contBPlus1 = cur.readOpnd();
                const uint32_t loopFlags = cur.readOpnd();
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
                            ScopedTmpMark tmpMark(ctx);
                            TextBuffer& contStep = pushTmp(ctx);
                            if (FILAIR_UNLIKELY(ctx.failed)) {
                                break;
                            }
                            emitBlock(ctx, contBPlus1 - 1u, 0u, contStep);
                            if (FILAIR_UNLIKELY(ctx.failed)) {
                                break;
                            }
                            while (!contStep.empty() &&
                                    (contStep.back() == ' ' || contStep.back() == '\n' ||
                                     contStep.back() == ';')) {
                                contStep.pop_back();
                            }
                            for (char& ch : contStep) {
                                if (ch == '\n') {
                                    ch = ' ';
                                } else if (ch == ';') {
                                    ch = ',';
                                }
                            }
                            if (!checkAddFit(ctx, out, contStep.size())) {
                                break;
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
                out += "return;\n";
                break;
            case IrOp::StmtReturnVal: {
                ExprTypePrec retTp{};
                if (FILAIR_UNLIKELY(ctx.isEntry || ctx.fn->retTypeId == TYPE_VOID) ||
                        !inferNextChecked(ctx, cur, retTp) ||
                        FILAIR_UNLIKELY(retTp.typeId != ctx.fn->retTypeId)) {
                    ctx.failed = true;
                    break;
                }
                ctx.sawReturnVal = true;
                appendIndent(out, indent);
                out += "return ";
                emitExpr(ctx, cur, 0u, out);
                out += ";\n";
                break;
            }
            case IrOp::StmtDiscard:
                if (FILAIR_UNLIKELY(ctx.entry.stage != 1u)) {
                    ctx.failed = true;
                    break;
                }
                appendIndent(out, indent);
                out += "discard;\n";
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

    shrinkVecTo(ctx.scratch.letIds, savedLetDepth);
    shrinkVecTo(ctx.scratch.letTypePrecs, savedLetDepth);
}

bool emitNativeSpecConsts(GlslEmitCtx& ctx, bool wantStructs, TextBuffer& outGlsl) {
    const UirPackageView& pkg = ctx.pkg;
    bool sawStruct = false;
    for (uint32_t c = kBuiltinConstCount;
            c < pkg.constCount() && checkSize(ctx, outGlsl); ++c) {
        if (!ctx.scratch.isSpecConst[c] || !ctx.scratch.usedConsts[c]) {
            continue;
        }
        const ConstRecord& cr = pkg.constant(uint16_t(c));
        const bool isStruct = typeBaseIsStruct(pkg, cr.typeId);
        if (isStruct != wantStructs) {
            sawStruct = sawStruct || isStruct;
            continue;
        }
        const ConstKind ck = ConstKind(cr.kind);
        const TypeRecord& tr = pkg.type(cr.typeId);
        if (ck != ConstKind::SpecBool && ck != ConstKind::SpecScalar &&
                ck != ConstKind::Composite && ck != ConstKind::SpecOp) {
            continue;
        }
        if (ck == ConstKind::SpecBool || ck == ConstKind::SpecScalar) {
            outGlsl += "#ifndef SPIRV_CROSS_CONSTANT_ID_";
            appendU32(outGlsl, cr.specIdOrOp);
            outGlsl += "\n#define SPIRV_CROSS_CONSTANT_ID_";
            appendU32(outGlsl, cr.specIdOrOp);
            outGlsl.push_back(' ');
            const uint32_t defVal = ctx.scratch.evalWords[c];
            if (TypeKind(tr.kind) == TypeKind::Bool) {
                outGlsl += (defVal != 0u) ? "true\n" : "false\n";
            } else if (TypeKind(tr.kind) == TypeKind::Int) {
                appendI32(outGlsl, int32_t(defVal), true);
                outGlsl.push_back('\n');
            } else if (TypeKind(tr.kind) == TypeKind::UInt) {
                appendU32(outGlsl, defVal);
                outGlsl += "u\n";
            } else {
                const uint32_t f32Bits = (tr.widthOrDim == 16u)
                        ? fp16ToFp32Bits(uint16_t(defVal)) : defVal;
                appendFloatLit(outGlsl, f32Bits, false, false);
                outGlsl.push_back('\n');
            }
            outGlsl += "#endif\n";
        }
        outGlsl += "const ";
        emitGlslType(ctx, cr.typeId, outGlsl, false);
        appendPrefixedU32(outGlsl, " _sc_", c);
        outGlsl += " = ";
        if (ck == ConstKind::SpecBool || ck == ConstKind::SpecScalar) {
            appendPrefixedU32(outGlsl, "SPIRV_CROSS_CONSTANT_ID_", cr.specIdOrOp);
            outGlsl += ";\n";
        } else if (ck == ConstKind::Composite) {
            emitGlslType(ctx, cr.typeId, outGlsl, false);
            outGlsl.push_back('(');
            const uint16_t arity = pkg.constArity(cr);
            for (uint16_t k = 0; k < arity && checkSizeAndWork(ctx, outGlsl); ++k) {
                if (k > 0u) {
                    outGlsl += ", ";
                }
                emitConstExpr(ctx, pkg.constChildOf(uint16_t(c), k), 0u, outGlsl);
            }
            outGlsl += ");\n";
        } else {
            ScopedTmpMark tmpMark(ctx);
            TextBuffer& aS = pushTmp(ctx);
            TextBuffer& bS = pushTmp(ctx);
            TextBuffer& cS = pushTmp(ctx);
            if (cr.arity >= 1u) {
                emitConstExpr(ctx, pkg.constChildOf(uint16_t(c), 0u), 0u, aS);
            }
            if (cr.arity >= 2u) {
                emitConstExpr(ctx, pkg.constChildOf(uint16_t(c), 1u), 0u, bS);
            }
            if (cr.arity >= 3u) {
                emitConstExpr(ctx, pkg.constChildOf(uint16_t(c), 2u), 0u, cS);
            }
            if (!checkSize(ctx, aS) || !checkSize(ctx, bS) || !checkSize(ctx, cS)) {
                return false;
            }
            const size_t opExtra = (spv::Op(cr.specIdOrOp) == spv::Op::OpSMod)
                    ? (4u * aS.size() + 5u * bS.size() + 128u)
                    : (aS.size() + bS.size() + cS.size() + 32u);
            if (!checkAddFit(ctx, outGlsl, opExtra)) {
                return false;
            }
            emitSpecConstOpExpr(cr.specIdOrOp, aS, bS, cS, outGlsl, TypeKind(tr.kind));
        }
    }
    return sawStruct;
}

} // namespace

bool rehydrateGlsl(const UirPackageView& pkg, uint32_t entryIdx,
        const RehydrateOptions& opts, TextBuffer& outGlsl) {
    outGlsl.clear();
    if (!pkg.valid() || entryIdx >= pkg.entryCount()) {
        return false;
    }
    const EntryRecord& entry = pkg.entry(entryIdx);
    if (entry.rootFuncId >= pkg.uniqueFuncCount()) {
        return false;
    }
    const FuncRecord& entryFn = pkg.func(entry.rootFuncId);
    if (FILAIR_UNLIKELY((entryFn.funcFlags & FUNC_EXTERNAL_IMPORT) != 0u ||
            entryFn.retTypeId != TYPE_VOID || entryFn.paramCount != 0u)) {
        return false;
    }

    const bool isEs = (entry.shaderModel == 1u) && !opts.forceDesktopGlsl;
    bool needsModernVer = opts.es310;
    bool hasExternalSampler = false;

    for (uint32_t i = 0; i < entry.ifaceCount; ++i) {
        const GlobalRecord& gr = pkg.global(pkg.ifaceGlobalId(entry.ifaceStart + i));
        const spv::StorageClass sc = spv::StorageClass(gr.storageClass);
        if (sc == spv::StorageClass::StorageBuffer) {
            needsModernVer = true;
        }
        if ((gr.flags & GF_EXTERNAL_2D) != 0u) {
            hasExternalSampler = true;
        }
        const TypeRecord& vt = pkg.type(gr.valueTypeId);
        if (TypeKind(vt.kind) == TypeKind::SampledImage || TypeKind(vt.kind) == TypeKind::Image) {
            const uint16_t imgTyId =
                    (TypeKind(vt.kind) == TypeKind::SampledImage) ? vt.subTypeId : gr.valueTypeId;
            if (pkg.isTypePresent(imgTyId) && (pkg.type(imgTyId).flags & TF_IMAGE_MS) != 0u) {
                needsModernVer = true;
            }
        }
    }

    static thread_local GlslScratch tlsScratch;
    tlsScratch.reset(pkg);

    auto bail = [&]() -> bool {
        outGlsl.clear();
        tlsScratch.clearForBail();
        return false;
    };

    const uint32_t blockCount = pkg.blockCount();
    const uint32_t entryLvStart = pkg.funcLocalVarStart(entry.rootFuncId);
    GlslEmitCtx ctx{
        pkg, entry, &entryFn, opts, tlsScratch,
        blockCount, entryLvStart, entry.rootFuncId,
        isEs, needsModernVer, /*isEntry=*/true,
    };
    const bool forceEmulateGather = (isEs && !needsModernVer) || opts.workaroundPowerVr;
    pkg.evaluateConstants(opts, /*flipRenderTargetY=*/false,
            ctx.scratch.evalWords.data(), ctx.scratch.isSpecConst.data(), forceEmulateGather);

    ctx.useFbf = isEs && entry.stage == 1u && opts.useFramebufferFetch;
    for (uint32_t i = 0; i < entry.ifaceCount; ++i) {
        const uint16_t gId = pkg.ifaceGlobalId(entry.ifaceStart + i);
        const GlobalRecord& gr = pkg.global(gId);
        const spv::StorageClass sc = spv::StorageClass(gr.storageClass);
        if (sc == spv::StorageClass::PushConstant) {
            ctx.pushConstTypeId = gr.valueTypeId;
        } else if (ctx.useFbf && sc == spv::StorageClass::Output &&
                (gr.flags & GF_HAS_BUILTIN) == 0u && (gr.flags & GF_HAS_LOC) != 0u &&
                gr.bindingOrLoc < 16u) {
            const TypeRecord& vt = pkg.type(gr.valueTypeId);
            if (!(TypeKind(vt.kind) == TypeKind::Struct && (vt.flags & TF_IS_BLOCK) != 0u)) {
                const uint32_t loc = gr.bindingOrLoc;
                const uint32_t span = fbfOutputLocationSpan(
                        pkg, ctx.scratch.evalWords.data(), gr.valueTypeId, 16u - loc);
                for (uint32_t s = loc; s < loc + span; ++s) {
                    const uint16_t bit = uint16_t(1u << s);
                    if ((ctx.fbfOutLocMask & bit) == 0u) {
                        ctx.fbfOutLocMask |= bit;
                        ctx.fbfOutGlobalForLoc[s] = gId;
                    } else if (ctx.fbfOutGlobalForLoc[s] != gId) {
                        ctx.fbfDupOutLocMask |= bit;
                    }
                }
            }
        }
    }

    auto emitFuncBody = [&](uint16_t fid, bool isEntryFn, TextBuffer& out) {
        const FuncRecord& f = pkg.func(fid);
        const uint32_t lvStart = pkg.funcLocalVarStart(fid);
        ctx.fn = &f;
        ctx.fnId = fid;
        ctx.fnLvStart = lvStart;
        ctx.isEntry = isEntryFn;
        ctx.sawReturnVal = false;
        ctx.nextLetId = 0u;
        ctx.nextLpId = 0u;
        for (uint32_t lv = f.paramCount; lv < f.localVarCount && checkSize(ctx, out); ++lv) {
            const LocalVarDecl& lvd = pkg.localVar(lvStart + lv);
            if (FILAIR_UNLIKELY(lvd.flags != uint8_t(LVF_LOCAL))) {
                ctx.failed = true;
                break;
            }
            out += "    ";
            out += precQual(ctx, PrecisionClass(lvd.precClass), lvd.valueTypeId);
            emitGlslDeclName(ctx, lvd.valueTypeId, "_l", lv, true, out);
            out += ";\n";
        }
        emitBlock(ctx, f.rootBlockId, 1u, out);
        if (!isEntryFn && f.retTypeId != TYPE_VOID && !ctx.sawReturnVal &&
                !ctx.failed && checkSize(ctx, out)) {
            out += "    return ";
            emitZeroInit(ctx, f.retTypeId, 0u, out);
            out += ";\n";
        }
        out += "}\n";
        FILAIR_ASSERT(ctx.scratch.letIds.empty());
        FILAIR_ASSERT(ctx.scratch.letTypePrecs.empty());
        FILAIR_ASSERT(ctx.scratch.callGraph.callPtrArgs.empty());
        FILAIR_ASSERT(ctx.breakDepth == 0u);
    };

    if (pkg.hasFuncExt()) {
        if (!collectReachableFuncs(pkg, entry.rootFuncId,
                ctx.scratch.evalWords.data(), ctx.scratch.isSpecConst.data(),
                ctx.scratch.callGraph, kMaxBlockVisits)) {
            return bail();
        }
        TextBuffer& helpersBuf = ctx.scratch.helpersBuf;
        for (const uint16_t fid : ctx.scratch.callGraph.topoOrder) {
            if (FILAIR_UNLIKELY(ctx.failed) || !checkSize(ctx, helpersBuf)) {
                break;
            }
            const FuncRecord& f = pkg.func(fid);
            const uint32_t lvStart = pkg.funcLocalVarStart(fid);
            helpersBuf += precQual(ctx, f.retPrec(), f.retTypeId);
            // emitGlslType() already emits array dimensions and marks non-block structs used.
            emitGlslType(ctx, f.retTypeId, helpersBuf);
            appendPrefixedU32(helpersBuf, " _fn", fid);
            helpersBuf.push_back('(');
            for (uint32_t p = 0u; p < f.paramCount && checkSize(ctx, helpersBuf); ++p) {
                if (p > 0u) {
                    helpersBuf += ", ";
                }
                const LocalVarDecl& lvd = pkg.localVar(lvStart + p);
                const uint8_t pf = lvd.flags;
                if (pf >= uint8_t(LVF_PARAM_IN) && pf <= uint8_t(LVF_PARAM_INOUT)) {
                    static constexpr const char* kParamQuals[3] = { "in ", "out ", "inout " };
                    helpersBuf += kParamQuals[pf - uint8_t(LVF_PARAM_IN)];
                }
                helpersBuf += precQual(ctx, PrecisionClass(lvd.precClass), lvd.valueTypeId);
                if (pf == uint8_t(LVF_PARAM_UC_EXT)) {
                    hasExternalSampler = true;
                    helpersBuf += ctx.isEs ? "samplerExternalOES " : "sampler2D ";
                    appendPrefixedU32(helpersBuf, "_l", p);
                } else if (pf == uint8_t(LVF_PARAM_UC)) {
                    emitGlslType(ctx, lvd.valueTypeId, helpersBuf, false);
                    appendPrefixedU32(helpersBuf, " _l", p);
                } else if (pf >= uint8_t(LVF_PARAM_VAL) && pf <= uint8_t(LVF_PARAM_INOUT)) {
                    // Intentionally no `const` on LVF_PARAM_VAL (Adreno #5294).
                    emitGlslDeclName(ctx, lvd.valueTypeId, "_l", p, true, helpersBuf);
                } else {
                    ctx.failed = true;
                    break;
                }
            }
            if (FILAIR_UNLIKELY(ctx.failed)) {
                break;
            }
            helpersBuf += ") {\n";
            emitFuncBody(fid, /*isEntryFn=*/false, helpersBuf);
        }
        if (FILAIR_UNLIKELY(ctx.failed || helpersBuf.size() > MAX_REHYDRATED_SHADER_SIZE)) {
            return bail();
        }
        ctx.maxOutBytes = MAX_REHYDRATED_SHADER_SIZE - helpersBuf.size();
    }

    ctx.scratch.bodyBuf += "void main() {\n";
    emitFuncBody(entry.rootFuncId, /*isEntryFn=*/true, ctx.scratch.bodyBuf);
    if (FILAIR_UNLIKELY(ctx.failed || ctx.scratch.bodyBuf.size() > ctx.maxOutBytes)) {
        return bail();
    }

    auto markTransitiveStructs = [&](uint16_t rootTy, uint32_t depth, auto& self) -> void {
        if (!enterTypeVisit(ctx, rootTy, depth)) {
            return;
        }
        const TypeRecord& tr = pkg.type(rootTy);
        const TypeKind tk = TypeKind(tr.kind);
        if (tk != TypeKind::Array && tk != TypeKind::RuntimeArray && tk != TypeKind::Struct) {
            return;
        }
        uint8_t& st = ctx.scratch.usedStructTypes[rootTy];
        if ((st & kStructVisiting) != 0u) {
            ctx.failed = true;
            return;
        }
        if (tk == TypeKind::Struct && (tr.flags & TF_IS_BLOCK) == 0u) {
            st |= kStructUsed;
        }
        if ((st & kStructScanned) != 0u) {
            return;
        }
        st |= kStructVisiting;
        if (tk == TypeKind::Struct) {
            for (uint32_t f = 0; f < tr.rowsOrFmt && !ctx.failed; ++f) {
                self(pkg.field(tr.subTypeId + f).fieldTypeId, depth + 1u, self);
            }
        } else {
            self(tr.subTypeId, depth + 1u, self);
        }
        st = uint8_t((st & ~kStructVisiting) | kStructScanned);
    };
    for (uint32_t i = 0; i < entry.ifaceCount && !ctx.failed; ++i) {
        const GlobalRecord& gr = pkg.global(pkg.ifaceGlobalId(entry.ifaceStart + i));
        markTransitiveStructs(gr.valueTypeId, 0u, markTransitiveStructs);
    }
    for (uint32_t i = kSharedTypeBase; i < pkg.typeCount() && !ctx.failed; ++i) {
        if ((ctx.scratch.usedStructTypes[i] & kStructUsed) != 0u) {
            markTransitiveStructs(uint16_t(i), 0u, markTransitiveStructs);
        }
    }
    auto propagateUsedConsts = [&]() -> void {
        // UirPackageView::parse() enforces ch < curCid, so a single reverse pass computes exact
        // transitive spec-const dependencies in O(V + E) with zero recursion.
        uint32_t edges = 0u;
        for (uint32_t c = pkg.constCount(); c-- > kBuiltinConstCount && !ctx.failed; ) {
            if (!ctx.scratch.usedConsts[c]) {
                continue;
            }
            const ConstRecord& cr = pkg.constant(uint16_t(c));
            const ConstKind ck = ConstKind(cr.kind);
            const uint16_t ar = (ck == ConstKind::Composite) ? pkg.constArity(cr)
                              : (ck == ConstKind::SpecOp) ? cr.arity : 0u;
            // Every used spec constant is emitted verbatim in emitNativeSpecConsts (>= 3 B/child).
            if (FILAIR_UNLIKELY(ar > 2u * kMaxExprVisits - edges)) {
                ctx.failed = true;
                return;
            }
            edges += ar;
            for (uint16_t k = 0; k < ar; ++k) {
                const uint16_t ch = pkg.constChildOf(uint16_t(c), k);
                if (ctx.scratch.isSpecConst[ch]) {
                    ctx.scratch.usedConsts[ch] = 1u;
                }
            }
        }
    };
    if (opts.specMode == SpecConstMode::NATIVE) {
        propagateUsedConsts();
        for (uint32_t c = kBuiltinConstCount; c < pkg.constCount() && !ctx.failed; ++c) {
            if (ctx.scratch.isSpecConst[c] && ctx.scratch.usedConsts[c]) {
                markTransitiveStructs(pkg.constant(uint16_t(c)).typeId, 0u, markTransitiveStructs);
            }
        }
        propagateUsedConsts();
    }
    if (FILAIR_UNLIKELY(ctx.failed)) {
        return bail();
    }

    const size_t codeBytes = ctx.scratch.helpersBuf.size() + ctx.scratch.bodyBuf.size();
    const size_t maxHeaderBytes = MAX_REHYDRATED_SHADER_SIZE - codeBytes;
    ctx.maxOutBytes = maxHeaderBytes;
    const size_t desiredCap = (codeBytes + 4096u <= MAX_REHYDRATED_SHADER_SIZE)
            ? (codeBytes + 4096u)
            : MAX_REHYDRATED_SHADER_SIZE;
    if (outGlsl.capacity() < desiredCap) {
        outGlsl.reserve(desiredCap);
    }

    if (ctx.isEs) {
        outGlsl += ctx.useModernVer ? "#version 310 es\n" : "#version 300 es\n";
        if (hasExternalSampler) {
            outGlsl += "#extension GL_OES_EGL_image_external_essl3 : require\n";
        }
        if ((ctx.extMask & 1u) != 0u) {
            outGlsl += "#extension GL_EXT_texture_query_lod : enable\n";
        }
        if ((ctx.extMask & 2u) != 0u || (entry.featureFlags & FEAT_USES_CLIP_DISTANCE) != 0u) {
            outGlsl += "#extension GL_EXT_clip_cull_distance : require\n";
        }
        if ((ctx.extMask & 16u) != 0u) {
            outGlsl += "#extension GL_EXT_shader_framebuffer_fetch : require\n";
        }
    } else {
        outGlsl += ctx.useModernVer ? "#version 430\n" : "#version 410\n";
        if (!ctx.useModernVer && !ctx.opts.emulateDesktopPacking) {
            outGlsl += "#extension GL_ARB_shading_language_packing : enable\n";
        }
        if (!ctx.useModernVer && ((ctx.extMask & 4u) != 0u ||
                (entry.featureFlags & FEAT_USES_IMAGE_QUERY) != 0u)) {
            outGlsl += "#extension GL_ARB_texture_query_levels : enable\n";
        }
    }
    if ((ctx.extMask & 8u) != 0u || (entry.featureFlags & FEAT_USES_MULTIVIEW) != 0u) {
        outGlsl += "#extension GL_OVR_multiview2 : require\n";
        if (entry.stage == 0u) {
            appendPrefixedU32(outGlsl, "layout(num_views = ", ctx.opts.multiviewViewCount);
            outGlsl += ") in;\n";
        }
    }
    if (ctx.isEs && entry.stage == 1u) {
        outGlsl += "precision mediump float;\nprecision mediump int;\n";
    }

    const bool hasDeferredSpecConsts = (opts.specMode == SpecConstMode::NATIVE)
            ? emitNativeSpecConsts(ctx, /*wantStructs=*/false, outGlsl) : false;

    // Topological post-order DFS emission for non-block structs (supports canonical IDs < material IDs).
    ctx.typeVisits = 0u;
    auto emitStructDefRec = [&](uint16_t tyId, uint32_t depth, auto& self) -> void {
        if (!enterTypeVisit(ctx, tyId, depth)) {
            return;
        }
        const TypeRecord& tr = pkg.type(tyId);
        const TypeKind tk = TypeKind(tr.kind);
        const bool isArr = (tk == TypeKind::Array || tk == TypeKind::RuntimeArray);
        if (!isArr && (tk != TypeKind::Struct || (tr.flags & TF_IS_BLOCK) != 0u ||
                (ctx.scratch.usedStructTypes[tyId] & kStructUsed) == 0u ||
                tyId == ctx.pushConstTypeId)) {
            return;
        }
        uint8_t& es = ctx.scratch.emittedStructTypes[tyId];
        if (es == kEmitDone) {
            return;
        }
        if (es == kEmitVisiting) {
            ctx.failed = true;
            return;
        }
        es = kEmitVisiting;
        if (isArr) {
            self(tr.subTypeId, depth + 1u, self);
            es = kEmitDone;
            return;
        }
        for (uint32_t f = 0; f < tr.rowsOrFmt && !ctx.failed; ++f) {
            self(pkg.field(tr.subTypeId + f).fieldTypeId, depth + 1u, self);
        }
        if (!checkSize(ctx, outGlsl)) {
            return;
        }
        outGlsl += "struct ";
        emitGlslType(ctx, tyId, outGlsl, false);
        outGlsl += " {\n";
        for (uint32_t f = 0; f < tr.rowsOrFmt && checkSize(ctx, outGlsl); ++f) {
            const StructFieldRecord& fr = pkg.field(tr.subTypeId + f);
            outGlsl += "    ";
            emitFieldPrecision(ctx, fr, outGlsl);
            emitGlslStructFieldDeclName(ctx, tyId, f, fr.fieldTypeId, outGlsl);
            outGlsl += ";\n";
        }
        outGlsl += "};\n";
        es = kEmitDone;
    };
    for (uint32_t i = kSharedTypeBase; i < pkg.typeCount() && !ctx.failed; ++i) {
        if ((ctx.scratch.usedStructTypes[i] & kStructUsed) != 0u) {
            emitStructDefRec(uint16_t(i), 0u, emitStructDefRec);
        }
    }
    if (hasDeferredSpecConsts) {
        emitNativeSpecConsts(ctx, /*wantStructs=*/true, outGlsl);
    }

    bool emittedPerVertexInv = false;
    uint16_t emittedStandaloneFbfMask = 0u;
    for (uint32_t i = 0; i < entry.ifaceCount && checkSize(ctx, outGlsl); ++i) {
        const uint16_t gId = pkg.ifaceGlobalId(entry.ifaceStart + i);
        if (ctx.scratch.emittedGlobals[gId] != 0u) {
            continue;
        }
        ctx.scratch.emittedGlobals[gId] = 1u;
        const GlobalRecord& gr = pkg.global(gId);
        if ((gr.flags & GF_HAS_BUILTIN) != 0u) {
            if ((gr.flags & GF_INVARIANT) != 0u &&
                    spv::BuiltIn(gr.builtIn()) == spv::BuiltIn::Position) {
                outGlsl += "invariant gl_Position;\n";
            }
            continue;
        }

        const spv::StorageClass sc = spv::StorageClass(gr.storageClass);
        const TypeRecord& vt = pkg.type(gr.valueTypeId);

        if (sc == spv::StorageClass::PushConstant) {
            if (TypeKind(vt.kind) != TypeKind::Struct) {
                ctx.failed = true;
                break;
            }
            outGlsl += "struct _PushConst {\n";
            for (uint32_t f = 0; f < vt.rowsOrFmt && checkSize(ctx, outGlsl); ++f) {
                const StructFieldRecord& fr = pkg.field(vt.subTypeId + f);
                outGlsl += "    ";
                emitFieldPrecision(ctx, fr, outGlsl);
                const char* fnm = pkg.getString(fr.stride);
                if (fnm && fnm[0]) {
                    emitGlslDeclName(ctx, fr.fieldTypeId, fnm, 0u, false, outGlsl, false);
                } else {
                    emitGlslDeclName(ctx, fr.fieldTypeId, "_pc", f, true, outGlsl, false);
                }
                outGlsl += ";\n";
            }
            outGlsl += "};\nuniform _PushConst ";
            emitGlobalName(ctx, gId, outGlsl);
            outGlsl += ";\n";
        } else if ((sc == spv::StorageClass::Uniform || sc == spv::StorageClass::StorageBuffer) &&
                TypeKind(vt.kind) == TypeKind::Struct && (vt.flags & TF_IS_BLOCK) != 0u) {
            if (sc == spv::StorageClass::Uniform) {
                outGlsl += "layout(std140) uniform ";
            } else {
                appendPrefixedU32(outGlsl, "layout(binding = ", gr.bindingOrLoc);
                outGlsl += ", std430) buffer ";
            }
            emitGlslType(ctx, gr.valueTypeId, outGlsl, false);
            outGlsl += " {\n";
            for (uint32_t f = 0; f < vt.rowsOrFmt && checkSize(ctx, outGlsl); ++f) {
                const StructFieldRecord& fr = pkg.field(vt.subTypeId + f);
                outGlsl += "    ";
                uint32_t d = 0u;
                const uint16_t baseTy = walkArrayBase(ctx, fr.fieldTypeId, d);
                if (!ctx.failed && TypeKind(pkg.type(baseTy).kind) == TypeKind::Matrix &&
                        (fr.flags & FF_COL_MAJOR) == 0u) {
                    outGlsl += "layout(row_major) ";
                }
                emitFieldPrecision(ctx, fr, outGlsl);
                emitGlslStructFieldDeclName(ctx, gr.valueTypeId, f, fr.fieldTypeId, outGlsl);
                outGlsl += ";\n";
            }
            outGlsl += "} ";
            emitGlobalName(ctx, gId, outGlsl);
            outGlsl += ";\n";
        } else if (sc == spv::StorageClass::UniformConstant) {
            if (ctx.useFbf) {
                if (const TypeRecord* subImg = findSubpassImageType(pkg, gr)) {
                    const uint32_t attIdx = (gr.flags & GF_HAS_INPUT_ATT) != 0u
                            ? uint32_t(gr.setOrBuiltIn >> 4u) : 0u;
                    const uint16_t bit = uint16_t(1u << attIdx);
                    if ((ctx.fbfUsedLocMask & bit) != 0u &&
                            (ctx.fbfOutLocMask & bit) == 0u &&
                            ctx.fbfSubpassGlobalForLoc[attIdx] == gId) {
                        emittedStandaloneFbfMask |= bit;
                        outGlsl += "layout(location = ";
                        appendU32(outGlsl, attIdx);
                        outGlsl += ") inout ";
                        outGlsl += precQual(ctx, PrecisionClass(gr.precClass));
                        outGlsl += (subImg->rowsOrFmt == 1u) ? "ivec4 "
                                 : (subImg->rowsOrFmt == 2u) ? "uvec4 " : "vec4 ";
                        emitGlobalName(ctx, gId, outGlsl);
                        outGlsl += ";\n";
                    }
                    continue;
                }
            }
            outGlsl += "uniform ";
            outGlsl += precQual(ctx, PrecisionClass(gr.precClass), gr.valueTypeId);
            if ((gr.flags & GF_EXTERNAL_2D) != 0u) {
                outGlsl += ctx.isEs ? "samplerExternalOES " : "sampler2D ";
                emitGlobalName(ctx, gId, outGlsl);
            } else {
                ScopedTmpMark tmpMark(ctx);
                TextBuffer& gnm = pushTmp(ctx);
                emitGlobalName(ctx, gId, gnm);
                emitGlslDeclName(ctx, gr.valueTypeId, gnm.c_str(), 0u, false, outGlsl, false);
            }
            outGlsl += ";\n";
        } else if (sc == spv::StorageClass::Input || sc == spv::StorageClass::Output ||
                sc == spv::StorageClass::Private) {
            if (sc == spv::StorageClass::Private) {
                const TypeKind vk = TypeKind(vt.kind);
                if (FILAIR_UNLIKELY(vk == TypeKind::Void || vk == TypeKind::RuntimeArray ||
                        vk == TypeKind::Image || vk == TypeKind::SampledImage ||
                        (vk == TypeKind::Struct && (vt.flags & TF_IS_BLOCK) != 0u))) {
                    ctx.failed = true;
                    break;
                }
            } else {
                if (TypeKind(vt.kind) == TypeKind::Struct && (vt.flags & TF_IS_BLOCK) != 0u) {
                    if (sc == spv::StorageClass::Output && !emittedPerVertexInv &&
                            isPerVertexStructType(pkg, gr.valueTypeId)) {
                        emittedPerVertexInv = true;
                        for (uint32_t f = 0; f < vt.rowsOrFmt && checkSize(ctx, outGlsl); ++f) {
                            const uint16_t ff = pkg.field(vt.subTypeId + f).flags;
                            if ((ff & FF_BUILTIN_POS) != 0u && (ff & FF_INVARIANT) != 0u) {
                                outGlsl += "invariant gl_Position;\n";
                            }
                        }
                    }
                    continue;
                }
                if ((gr.flags & GF_INVARIANT) != 0u &&
                        (!ctx.isEs || sc == spv::StorageClass::Output)) {
                    outGlsl += "invariant ";
                }
                const bool isVarying =
                        (entry.stage == 0u && sc == spv::StorageClass::Output) ||
                        (entry.stage == 1u && sc == spv::StorageClass::Input);
                const bool allowLoc = !(isVarying && (ctx.opts.omitVaryingLocations ||
                        (ctx.isEs && !ctx.useModernVer)));
                if ((gr.flags & GF_HAS_LOC) != 0u && allowLoc) {
                    outGlsl += "layout(location = ";
                    appendU32(outGlsl, gr.bindingOrLoc);
                    outGlsl += ") ";
                }
                if ((gr.flags & GF_FLAT) != 0u) {
                    outGlsl += "flat ";
                }
                if ((gr.flags & GF_CENTROID) != 0u) {
                    outGlsl += "centroid ";
                }
                const bool isFbfInout = ctx.useFbf && sc == spv::StorageClass::Output &&
                        (gr.flags & GF_HAS_LOC) != 0u && gr.bindingOrLoc < 16u &&
                        (ctx.fbfUsedLocMask & uint16_t(1u << gr.bindingOrLoc)) != 0u &&
                        (ctx.fbfOutLocMask & uint16_t(1u << gr.bindingOrLoc)) != 0u &&
                        ctx.fbfOutGlobalForLoc[gr.bindingOrLoc] == gId;
                outGlsl += (sc == spv::StorageClass::Input) ? "in "
                         : (isFbfInout ? "inout " : "out ");
            }
            outGlsl += precQual(ctx, PrecisionClass(gr.precClass), gr.valueTypeId);
            {
                ScopedTmpMark tmpMark(ctx);
                TextBuffer& gnm = pushTmp(ctx);
                emitGlobalName(ctx, gId, gnm);
                emitGlslDeclName(ctx, gr.valueTypeId, gnm.c_str(), 0u, false, outGlsl, false);
            }
            outGlsl += ";\n";
        }
    }
    if (FILAIR_UNLIKELY(ctx.useFbf &&
            (ctx.fbfUsedLocMask & ~ctx.fbfOutLocMask) != emittedStandaloneFbfMask)) {
        ctx.failed = true;
    }
    if (FILAIR_UNLIKELY(ctx.failed)) {
        return bail();
    }

    static constexpr const char* kGlslHelpers[10] = {
        "highp int _filair_bitCount(highp uint v) {\n"
        "    v = v - ((v >> 1u) & 0x55555555u);\n"
        "    v = (v & 0x33333333u) + ((v >> 2u) & 0x33333333u);\n"
        "    return int((((v + (v >> 4u)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24u);\n"
        "}\n"
        "highp int _filair_bitCount(highp int v) { return _filair_bitCount(uint(v)); }\n"
        "highp ivec2 _filair_bitCount(highp uvec2 v) { return ivec2(_filair_bitCount(v.x), _filair_bitCount(v.y)); }\n"
        "highp ivec3 _filair_bitCount(highp uvec3 v) { return ivec3(_filair_bitCount(v.x), _filair_bitCount(v.y), _filair_bitCount(v.z)); }\n"
        "highp ivec4 _filair_bitCount(highp uvec4 v) { return ivec4(_filair_bitCount(v.x), _filair_bitCount(v.y), _filair_bitCount(v.z), _filair_bitCount(v.w)); }\n"
        "highp ivec2 _filair_bitCount(highp ivec2 v) { return _filair_bitCount(uvec2(v)); }\n"
        "highp ivec3 _filair_bitCount(highp ivec3 v) { return _filair_bitCount(uvec3(v)); }\n"
        "highp ivec4 _filair_bitCount(highp ivec4 v) { return _filair_bitCount(uvec4(v)); }\n",

        "highp int _filair_smod(highp int a, highp int b) { highp int r = a % b; return (r != 0 && ((r < 0) != (b < 0))) ? (r + b) : r; }\n"
        "highp ivec2 _filair_smod(highp ivec2 a, highp ivec2 b) { return ivec2(_filair_smod(a.x, b.x), _filair_smod(a.y, b.y)); }\n"
        "highp ivec3 _filair_smod(highp ivec3 a, highp ivec3 b) { return ivec3(_filair_smod(a.x, b.x), _filair_smod(a.y, b.y), _filair_smod(a.z, b.z)); }\n"
        "highp ivec4 _filair_smod(highp ivec4 a, highp ivec4 b) { return ivec4(_filair_smod(a.x, b.x), _filair_smod(a.y, b.y), _filair_smod(a.z, b.z), _filair_smod(a.w, b.w)); }\n",

        "mediump vec4 _filair_gather2D(mediump sampler2D s, highp vec2 uv, int comp, highp ivec2 off) {\n"
        "    highp vec2 sz = vec2(textureSize(s, 0));\n"
        "    highp ivec2 base = ivec2(floor(uv * sz - 0.5)) + off;\n"
        "    highp ivec2 mx = ivec2(sz) - 1;\n"
        "    mediump vec4 c00 = texelFetch(s, clamp(base + ivec2(0, 1), ivec2(0), mx), 0);\n"
        "    mediump vec4 c10 = texelFetch(s, clamp(base + ivec2(1, 1), ivec2(0), mx), 0);\n"
        "    mediump vec4 c11 = texelFetch(s, clamp(base + ivec2(1, 0), ivec2(0), mx), 0);\n"
        "    mediump vec4 c01 = texelFetch(s, clamp(base + ivec2(0, 0), ivec2(0), mx), 0);\n"
        "    return vec4(c00[comp], c10[comp], c11[comp], c01[comp]);\n"
        "}\n",

        "mediump vec4 _filair_gather2DArr(mediump sampler2DArray s, highp vec3 uvw, int comp, highp ivec2 off) {\n"
        "    highp ivec3 sz = textureSize(s, 0);\n"
        "    highp ivec2 base = ivec2(floor(uvw.xy * vec2(sz.xy) - 0.5)) + off;\n"
        "    highp ivec2 mx = sz.xy - 1;\n"
        "    highp int l = clamp(int(floor(uvw.z + 0.5)), 0, sz.z - 1);\n"
        "    mediump vec4 c00 = texelFetch(s, ivec3(clamp(base + ivec2(0, 1), ivec2(0), mx), l), 0);\n"
        "    mediump vec4 c10 = texelFetch(s, ivec3(clamp(base + ivec2(1, 1), ivec2(0), mx), l), 0);\n"
        "    mediump vec4 c11 = texelFetch(s, ivec3(clamp(base + ivec2(1, 0), ivec2(0), mx), l), 0);\n"
        "    mediump vec4 c01 = texelFetch(s, ivec3(clamp(base + ivec2(0, 0), ivec2(0), mx), l), 0);\n"
        "    return vec4(c00[comp], c10[comp], c11[comp], c01[comp]);\n"
        "}\n",

        // Bit 4: _filair_packHalf2x16 (Desktop GL < 4.2 without ARB_shading_language_packing)
        "highp uint _filair_fp32tou16(highp float v) {\n"
        "    highp uint f = floatBitsToUint(v);\n"
        "    highp uint s = (f >> 16u) & 0x8000u;\n"
        "    highp uint m = f & 0x7FFFFFu;\n"
        "    highp int e = int((f >> 23u) & 0xFFu) - 127;\n"
        "    if (e == 128 && m != 0u) return s | 0x7E00u | (m >> 13u);\n"
        "    if (e > 15) return s | 0x7C00u;\n"
        "    if (e > -15) return s | (uint(e + 15) << 10u) | (m >> 13u);\n"
        "    if (e >= -24) return s | ((0x800000u | m) >> uint(-1 - e));\n"
        "    return s;\n"
        "}\n"
        "highp uint _filair_packHalf2x16(highp vec2 v) {\n"
        "    return (_filair_fp32tou16(v.y) << 16u) | _filair_fp32tou16(v.x);\n"
        "}\n",

        // Bit 5: _filair_unpackHalf2x16 (Desktop GL < 4.2 without ARB_shading_language_packing)
        "highp float _filair_u16tofp32(highp uint v) {\n"
        "    highp uint s = (v & 0x8000u) << 16u;\n"
        "    highp uint e = (v >> 10u) & 0x1Fu;\n"
        "    highp uint m = v & 0x3FFu;\n"
        "    if (e == 0u) return uintBitsToFloat(s | floatBitsToUint(float(m) * 5.9604645e-8));\n"
        "    if (e == 31u) return uintBitsToFloat(s | 0x7F800000u | (m << 13u));\n"
        "    return uintBitsToFloat(s | ((e + 112u) << 23u) | (m << 13u));\n"
        "}\n"
        "highp vec2 _filair_unpackHalf2x16(highp uint v) {\n"
        "    return vec2(_filair_u16tofp32(v), _filair_u16tofp32(v >> 16u));\n"
        "}\n",

        // Bit 6: _filair_packUnorm4x8 (ESSL 3.00 & Desktop GL < 4.2 without ext)
        "highp uint _filair_packUnorm4x8(highp vec4 v) {\n"
        "    highp uvec4 u = uvec4(round(clamp(v, 0.0, 1.0) * 255.0)) & 0xFFu;\n"
        "    return u.x | (u.y << 8u) | (u.z << 16u) | (u.w << 24u);\n"
        "}\n",

        // Bit 7: _filair_packSnorm4x8 (ESSL 3.00 & Desktop GL < 4.2 without ext)
        "highp uint _filair_packSnorm4x8(highp vec4 v) {\n"
        "    highp uvec4 u = uvec4(ivec4(round(clamp(v, -1.0, 1.0) * 127.0)) & 0xFF);\n"
        "    return u.x | (u.y << 8u) | (u.z << 16u) | (u.w << 24u);\n"
        "}\n",

        // Bit 8: _filair_unpackUnorm4x8 (ESSL 3.00 & Desktop GL < 4.2 without ext)
        "mediump vec4 _filair_unpackUnorm4x8(highp uint v) {\n"
        "    highp uvec4 u = (uvec4(v) >> uvec4(0u, 8u, 16u, 24u)) & 0xFFu;\n"
        "    return vec4(u) / 255.0;\n"
        "}\n",

        // Bit 9: _filair_unpackSnorm4x8 (ESSL 3.00 & Desktop GL < 4.2 without ext)
        "mediump vec4 _filair_unpackSnorm4x8(highp uint v) {\n"
        "    highp ivec4 s = ivec4(uvec4(v) << uvec4(24u, 16u, 8u, 0u)) >> 24;\n"
        "    return clamp(vec4(s) / 127.0, -1.0, 1.0);\n"
        "}\n",
    };
    for (uint32_t i = 0u; i < 10u; ++i) {
        if ((ctx.helperMask & (1u << i)) != 0u) {
            outGlsl += kGlslHelpers[i];
        }
    }

    if (FILAIR_UNLIKELY(ctx.failed || outGlsl.size() > maxHeaderBytes)) {
        return bail();
    }
    outGlsl += ctx.scratch.helpersBuf;
    outGlsl += ctx.scratch.bodyBuf;
    if (FILAIR_UNLIKELY(outGlsl.size() > MAX_REHYDRATED_SHADER_SIZE)) {
        return bail();
    }
    FILAIR_ASSERT(tlsScratch.tmpDepth == 0u);
    FILAIR_ASSERT(tlsScratch.liveTmpBytes == 0u);
    FILAIR_ASSERT(tlsScratch.letIds.empty());
    FILAIR_ASSERT(tlsScratch.letTypePrecs.empty());
    FILAIR_ASSERT(tlsScratch.switchCases.empty());
    FILAIR_ASSERT(tlsScratch.callGraph.callPtrArgs.empty());
    if (pkg.hasFuncExt()) {
        tlsScratch.callGraph.trim();
    }
    tlsScratch.trimTmpBuffers();
    return true;
}

} // namespace filair
