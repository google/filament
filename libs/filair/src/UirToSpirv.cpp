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

constexpr size_t   kSpvHeaderWords          = 5u;
constexpr size_t   kMaxSpirvWords           = MAX_REHYDRATED_SHADER_SIZE / sizeof(uint32_t);
constexpr size_t   kMaxDecodedBytecodeBytes = 2u * MAX_REHYDRATED_SHADER_SIZE;
constexpr uint32_t kVisitingSentinel        = 0xFFFFFFFFu;
constexpr uint32_t kPendingPtrTypeBit       = 0x80000000u;
constexpr uint32_t kMaxTypeNesting          = 32u;
constexpr uint32_t kMaxConstDepth           = 64u;
constexpr uint32_t kMaxTypeConstCallDepth   = 96u;
constexpr uint32_t kMaxBlockDepth           = 64u;
constexpr uint32_t kMaxBlockVisits          = 65536u;
constexpr uint32_t kMaxStmtVisits           = 524288u;
constexpr uint32_t kMaxExprVisits           = 2u * 1024u * 1024u;
constexpr uint32_t kMaxExprDepth            = 256u;

struct SpvWordStream {
    std::vector<uint32_t> words;
};

enum SpvSec : uint8_t {
    SPV_SEC_CAPS = 0,
    SPV_SEC_EXTS,
    SPV_SEC_IMPORTS,
    SPV_SEC_MEM_MODEL,
    SPV_SEC_ENTRY_PTS,
    SPV_SEC_EXEC_MODES,
    SPV_SEC_DEBUG_NAMES,
    SPV_SEC_DECORATIONS,
    SPV_SEC_TYPES_CONSTS_GLOBALS,
    SPV_SEC_FN_VARS,
    SPV_SEC_FN_BODY,
    SPV_SEC_COUNT,
};

constexpr uint16_t kSecMinCap[SPV_SEC_COUNT] = {
    32u, 16u, 16u, 8u, 64u, 16u, 256u, 1024u, 1024u, 128u, 4096u
};

enum SpvCapBit : uint32_t {
    CAP_SHADER              = 1u << 0,
    CAP_IMAGE_QUERY         = 1u << 1,
    CAP_CLIP_DISTANCE       = 1u << 2,
    CAP_INPUT_ATTACHMENT    = 1u << 3,
    CAP_SAMPLE_RATE         = 1u << 4,
    CAP_SAMPLED_1D          = 1u << 5,
    CAP_IMAGE_1D            = 1u << 6,
    CAP_SAMPLED_RECT        = 1u << 7,
    CAP_IMAGE_RECT          = 1u << 8,
    CAP_CUBE_ARRAY          = 1u << 9,
    CAP_IMAGE_CUBE_ARRAY    = 1u << 10,
    CAP_SAMPLED_BUFFER      = 1u << 11,
    CAP_IMAGE_BUFFER        = 1u << 12,
    CAP_IMAGE_MS_ARRAY      = 1u << 13,
    CAP_STORAGE_IMG_MS      = 1u << 14,
    CAP_STORAGE_IMG_EXT_FMT = 1u << 15,
    CAP_DERIV_CONTROL       = 1u << 16,
    CAP_IMAGE_GATHER_EXT    = 1u << 17,
    CAP_MIN_LOD             = 1u << 18,
    CAP_MULTIVIEW           = 1u << 19,
    CAP_FLOAT16             = 1u << 20,
    CAP_INT16               = 1u << 21,
    CAP_FRAG_DEPTH          = 1u << 22, // Flag only (not in kCapValues[22]): triggers DepthReplacing
};

constexpr uint16_t kCapValues[22] = {
    uint16_t(spv::Capability::Shader),
    uint16_t(spv::Capability::ImageQuery),
    uint16_t(spv::Capability::ClipDistance),
    uint16_t(spv::Capability::InputAttachment),
    uint16_t(spv::Capability::SampleRateShading),
    uint16_t(spv::Capability::Sampled1D),
    uint16_t(spv::Capability::Image1D),
    uint16_t(spv::Capability::SampledRect),
    uint16_t(spv::Capability::ImageRect),
    uint16_t(spv::Capability::SampledCubeArray),
    uint16_t(spv::Capability::ImageCubeArray),
    uint16_t(spv::Capability::SampledBuffer),
    uint16_t(spv::Capability::ImageBuffer),
    uint16_t(spv::Capability::ImageMSArray),
    uint16_t(spv::Capability::StorageImageMultisample),
    uint16_t(spv::Capability::StorageImageExtendedFormats),
    uint16_t(spv::Capability::DerivativeControl),
    uint16_t(spv::Capability::ImageGatherExtended),
    uint16_t(spv::Capability::MinLod),
    uint16_t(spv::Capability::MultiView),
    uint16_t(spv::Capability::Float16),
    uint16_t(spv::Capability::Int16),
};

struct ValRes {
    uint32_t spvId;
    uint16_t uirTypeId;
    bool     relaxed;
};

#if defined(__clang__) || defined(__GNUC__)
#define FILAIR_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#define FILAIR_NOINLINE __declspec(noinline)
#else
#define FILAIR_NOINLINE
#endif

struct BytecodeCursor {
    const uint8_t* opP;
    const uint8_t* opEnd;
    const uint8_t* tagP;
    const uint8_t* tagEnd;
    const uint8_t* opndP;
    const uint8_t* opndEnd;
    bool&          failed;

    FILAIR_NOINLINE uint32_t readOpnd() noexcept {
        return readUlebChecked(opndP, opndEnd, failed);
    }
    FILAIR_NOINLINE int32_t readOpndS() noexcept {
        return int32_t(readLebChecked(opndP, opndEnd, failed, true));
    }
    FILAIR_NOINLINE uint32_t readTag() noexcept {
        return readUlebChecked(tagP, tagEnd, failed);
    }
};

struct FlagDecoration {
    uint16_t        flagBit;
    spv::Decoration decoration;
};

constexpr FlagDecoration kMemberFlagDecorations[] = {
    { FF_RELAXED_PREC, spv::Decoration::RelaxedPrecision },
    { FF_READONLY,     spv::Decoration::NonWritable },
    { FF_WRITEONLY,    spv::Decoration::NonReadable },
    { FF_COHERENT,     spv::Decoration::Coherent },
    { FF_VOLATILE,     spv::Decoration::Volatile },
    { FF_INVARIANT,    spv::Decoration::Invariant },
};

constexpr FlagDecoration kGlobalFlagDecorations[] = {
    { GF_RELAXED,   spv::Decoration::RelaxedPrecision },
    { GF_FLAT,      spv::Decoration::Flat },
    { GF_CENTROID,  spv::Decoration::Centroid },
    { GF_INVARIANT, spv::Decoration::Invariant },
    { GF_READONLY,  spv::Decoration::NonWritable },
    { GF_WRITEONLY, spv::Decoration::NonReadable },
    { GF_COHERENT,  spv::Decoration::Coherent },
    { GF_VOLATILE,  spv::Decoration::Volatile },
    { GF_RESTRICT,  spv::Decoration::Restrict },
};

inline uint64_t makePtrTypeKey(spv::StorageClass sc, uint16_t pointeeUirTy) noexcept {
    return (uint64_t(uint32_t(sc)) << 16u) | uint64_t(pointeeUirTy);
}

struct FlatU64Map {
    // 4 uint32_t words per slot: [keyLo, keyHi, val, gen] (reuses vector<uint32_t> in -Oz).
    std::vector<uint32_t> slots;
    uint32_t count = 0;
    uint32_t gen = 0;

    static inline uint64_t hashKey(uint64_t k) noexcept {
        k ^= k >> 30u;
        k *= 0xBF58476D1CE4E5B9ull;
        k ^= k >> 27u;
        k *= 0x94D049BB133111EBull;
        k ^= k >> 31u;
        return k;
    }

    void reset() {
        count = 0u;
        if (FILAIR_UNLIKELY(slots.empty())) {
            slots.assign(128u * 4u, 0u);
            gen = 1u;
            return;
        }
        if (FILAIR_UNLIKELY(++gen == 0u)) {
            slots.assign(slots.size(), 0u);
            gen = 1u;
        }
    }

    uint32_t find(uint64_t key) const noexcept {
        const size_t cap = slots.size() >> 2u;
        if (FILAIR_UNLIKELY(cap == 0u)) {
            return 0u;
        }
        const size_t mask = cap - 1u;
        size_t idx = size_t(hashKey(key)) & mask;
        const uint32_t kLo = uint32_t(key);
        const uint32_t kHi = uint32_t(key >> 32u);
        while (slots[(idx << 2u) + 3u] == gen) {
            if (slots[idx << 2u] == kLo && slots[(idx << 2u) + 1u] == kHi) {
                return slots[(idx << 2u) + 2u];
            }
            idx = (idx + 1u) & mask;
        }
        return 0u;
    }

    void insert(uint64_t key, uint32_t val, bool overwrite = true) {
        if (FILAIR_UNLIKELY(slots.empty())) {
            slots.assign(128u * 4u, 0u);
            gen = 1u;
        }
        const uint32_t kLo = uint32_t(key);
        const uint32_t kHi = uint32_t(key >> 32u);
        size_t cap = slots.size() >> 2u;
        size_t mask = cap - 1u;
        size_t idx = size_t(hashKey(key)) & mask;
        while (slots[(idx << 2u) + 3u] == gen) {
            if (slots[idx << 2u] == kLo && slots[(idx << 2u) + 1u] == kHi) {
                if (overwrite) {
                    slots[(idx << 2u) + 2u] = val;
                }
                return;
            }
            idx = (idx + 1u) & mask;
        }
        if (FILAIR_UNLIKELY((size_t(count) + 1u) * 2u >= cap)) {
            rehash(cap * 2u);
            cap = slots.size() >> 2u;
            mask = cap - 1u;
            idx = size_t(hashKey(key)) & mask;
            while (slots[(idx << 2u) + 3u] == gen) {
                idx = (idx + 1u) & mask;
            }
        }
        const size_t base = idx << 2u;
        slots[base + 0u] = kLo;
        slots[base + 1u] = kHi;
        slots[base + 2u] = val;
        slots[base + 3u] = gen;
        ++count;
    }

    void rehash(size_t newCap) {
        std::vector<uint32_t> tmpSlots;
        tmpSlots.swap(slots);
        const uint32_t oldGen = gen;
        slots.assign(newCap * 4u, 0u);
        gen = 1u;
        count = 0u;
        const size_t mask = newCap - 1u;
        const size_t oldCap = tmpSlots.size() >> 2u;
        for (size_t i = 0u; i < oldCap; ++i) {
            const size_t ob = i << 2u;
            if (tmpSlots[ob + 3u] != oldGen) {
                continue;
            }
            const uint64_t k = uint64_t(tmpSlots[ob]) | (uint64_t(tmpSlots[ob + 1u]) << 32u);
            size_t idx = size_t(hashKey(k)) & mask;
            while (slots[(idx << 2u) + 3u] == gen) {
                idx = (idx + 1u) & mask;
            }
            const size_t nb = idx << 2u;
            slots[nb + 0u] = tmpSlots[ob + 0u];
            slots[nb + 1u] = tmpSlots[ob + 1u];
            slots[nb + 2u] = tmpSlots[ob + 2u];
            slots[nb + 3u] = gen;
            ++count;
        }
    }
};

template <typename T>
void resetZeroed(std::vector<T>& v, size_t count, size_t minCap) {
    const size_t need = (count > minCap) ? count : minCap;
    if (FILAIR_UNLIKELY(v.capacity() < need)) {
        v.assign(need, T{});
    }
    v.assign(count, T{});
}

void resetEmptyU32(std::vector<uint32_t>& v, size_t minCap, bool trim = false) {
    if (FILAIR_UNLIKELY(trim && v.capacity() > 65536u)) {
        std::vector<uint32_t>().swap(v);
    }
    if (FILAIR_UNLIKELY(v.capacity() < minCap)) {
        v.assign(minCap, 0u);
    }
    v.clear();
}

struct VecFrameGuard {
    std::vector<uint32_t>& vec;
    const size_t           base;

    explicit VecFrameGuard(std::vector<uint32_t>& v) noexcept : vec(v), base(v.size()) {}
    ~VecFrameGuard() {
        while (vec.size() > base) {
            vec.pop_back();
        }
    }

    VecFrameGuard(const VecFrameGuard&) = delete;
    VecFrameGuard& operator=(const VecFrameGuard&) = delete;
    VecFrameGuard(VecFrameGuard&&) = delete;
    VecFrameGuard& operator=(VecFrameGuard&&) = delete;
};

struct DepthGuard {
    uint32_t& depth;

    explicit DepthGuard(uint32_t& d) noexcept : depth(d) { ++depth; }
    ~DepthGuard() { --depth; }

    DepthGuard(const DepthGuard&) = delete;
    DepthGuard& operator=(const DepthGuard&) = delete;
    DepthGuard(DepthGuard&&) = delete;
    DepthGuard& operator=(DepthGuard&&) = delete;
};

struct SpvScratch {
    SpvScratch() = default;
    ~SpvScratch() = default;

    SpvScratch(const SpvScratch&) = delete;
    SpvScratch& operator=(const SpvScratch&) = delete;
    SpvScratch(SpvScratch&&) = delete;
    SpvScratch& operator=(SpvScratch&&) = delete;

    // 6 per-ID / evaluated constant vectors (always .assign(n, 0) on reset!)
    std::vector<uint32_t> evalWords;
    std::vector<uint8_t>  isSpecConst;
    std::vector<uint32_t> typeIds;
    std::vector<uint32_t> constIds;
    std::vector<uint32_t> globalIds;
    std::vector<uint32_t> localVarIds;

    // Generation-stamped pointer-type cache
    FlatU64Map ptrTypeCache;

    // 3 control stacks + 3 scratch vectors (all uint32_t to minimize template instantiations)
    std::vector<uint32_t> letStack;            // packed pairs: [spvId, (uirTypeId << 1) | relaxed]
    std::vector<uint32_t> breakTargetStack;
    std::vector<uint32_t> continueTargetStack;
    std::vector<uint32_t> entryIfaceSpvIds;
    std::vector<uint32_t> wordArgs;
    std::vector<uint32_t> switchCases;         // packed triples: [literal, blockIdPlus1, labelId]

    // 11 SPIR-V 1.3 section streams indexed by SpvSec
    SpvWordStream sec[SPV_SEC_COUNT];

    // Multi-function scratch (all default/zero-initialized for 0 B __emutls_t; minCap=0 so
    // single-function !hasFuncExt() shaders allocate 0 bytes for these vectors).
    CallGraphScratch      callGraph;
    SpvWordStream         emittedFuncs;
    std::vector<uint32_t> spvFuncIds;
    std::vector<uint32_t> fnTypeSigWords; // flat [retSpvTy, param0SpvTy, ...]
    std::vector<uint32_t> fnTypeEntries;  // packed quads: [sigOffset, sigLen, spvFnTyId, sigHash]

    FILAIR_NOINLINE void resetEmptyVecs(bool trim) {
        struct EmptyField {
            std::vector<uint32_t> SpvScratch::* mem;
            uint16_t minCap;
        };
        static constexpr EmptyField kEmptyFields[] = {
            { &SpvScratch::letStack,            512u },
            { &SpvScratch::switchCases,         96u  },
            { &SpvScratch::breakTargetStack,    32u  },
            { &SpvScratch::continueTargetStack, 32u  },
            { &SpvScratch::entryIfaceSpvIds,    64u  },
            { &SpvScratch::wordArgs,            128u },
            { &SpvScratch::spvFuncIds,          0u   },
            { &SpvScratch::fnTypeSigWords,      0u   },
            { &SpvScratch::fnTypeEntries,       0u   },
        };
        for (const EmptyField& f : kEmptyFields) {
            resetEmptyU32(this->*f.mem, f.minCap, trim);
        }
        for (uint32_t s = 0u; s < SPV_SEC_COUNT; ++s) {
            resetEmptyU32(sec[s].words, kSecMinCap[s], trim);
        }
        resetEmptyU32(emittedFuncs.words, 0u, trim);
        if (FILAIR_UNLIKELY(trim)) {
            callGraph.trim();
            if (ptrTypeCache.slots.capacity() > 65536u) {
                resetEmptyU32(ptrTypeCache.slots, 0u, true);
            }
        }
    }

    void reset(const UirPackageView& pkg) {
        struct ZeroedU32Spec {
            std::vector<uint32_t>* vec;
            size_t count;
            size_t minCap;
        };
        const ZeroedU32Spec zeroedU32s[] = {
            { &evalWords,   pkg.constCount(),  256u },
            { &typeIds,     pkg.typeCount(),   256u },
            { &constIds,    pkg.constCount(),  256u },
            { &globalIds,   pkg.globalCount(), 128u },
        };
        for (const ZeroedU32Spec& spec : zeroedU32s) {
            resetZeroed(*spec.vec, spec.count, spec.minCap);
        }
        resetZeroed(isSpecConst, pkg.constCount(), 256u);

        ptrTypeCache.reset();
        resetEmptyVecs(false);
    }
};

struct SpvEmitCtx {
    const UirPackageView&   pkg;
    const EntryRecord&      entry;
    const FuncRecord*       fn;
    uint16_t                fnId;
    uint32_t                fnLvStart;
    bool                    isEntry;
    const RehydrateOptions& opts;
    SpvScratch&             scratch;
    const uint32_t          blockCount;

    SpvEmitCtx(const UirPackageView& p, const EntryRecord& e, const FuncRecord* f,
            uint16_t fId, const RehydrateOptions& o, SpvScratch& s) noexcept
            : pkg(p),
              entry(e),
              fn(f),
              fnId(fId),
              fnLvStart(p.funcLocalVarStart(fId)),
              isEntry(true),
              opts(o),
              scratch(s),
              blockCount(p.blockCount()) {}

    uint32_t nextId = 1u;
    uint32_t extInstImportId = 0u;
    uint32_t entryFnId = 0u;
    uint32_t activeTypeConstDepth = 0u;
    uint32_t blockVisits = 0u;
    uint32_t stmtVisits = 0u;
    uint32_t exprVisits = 0u;
    uint32_t capBits = CAP_SHADER;
    uint16_t pushConstTypeId = 0xFFFFu;

    size_t   totalEmittedWords = kSpvHeaderWords;
    size_t   decodedBytecodeBytes = 0u;
    bool     overflowed = false;
    bool     blockTerminated = false;
    bool     ptrTypesIndexed = false;

    void fail() noexcept { overflowed = true; }
    bool failed() const noexcept { return overflowed; }

    bool chargeBytecodeBytes(size_t n) noexcept {
        if (FILAIR_UNLIKELY(overflowed ||
                n > kMaxDecodedBytecodeBytes - decodedBytecodeBytes)) {
            overflowed = true;
            return false;
        }
        decodedBytecodeBytes += n;
        return true;
    }

    uint32_t allocId() noexcept {
        if (FILAIR_UNLIKELY(overflowed || nextId >= kPendingPtrTypeBit)) {
            overflowed = true;
            return 0u;
        }
        return nextId++;
    }

    bool isValidType(uint32_t ty32) const noexcept {
        return ty32 < pkg.typeCount() && pkg.isTypePresent(uint16_t(ty32));
    }

    bool isValidGlobal(uint32_t gIdx) const noexcept {
        return gIdx < pkg.globalCount() && pkg.isGlobalPresent(uint16_t(gIdx)) &&
                scratch.globalIds[gIdx] != 0u;
    }

    bool isValidLocal(uint32_t lv) const noexcept {
        return lv < fn->localVarCount && scratch.localVarIds[lv] != 0u;
    }

    bool reserveWords(size_t addWords) noexcept {
        if (FILAIR_UNLIKELY(overflowed)) {
            return false;
        }
        if (FILAIR_UNLIKELY(addWords > kMaxSpirvWords - totalEmittedWords)) {
            overflowed = true;
            return false;
        }
        totalEmittedWords += addWords;
        return true;
    }

    void emitOp(SpvWordStream& s, spv::Op op, const uint32_t* args, uint32_t count) {
        if (FILAIR_UNLIKELY(overflowed)) {
            return;
        }
        if (FILAIR_UNLIKELY(count >= 0xFFFFu)) {
            overflowed = true;
            return;
        }
        const uint32_t wordCount = count + 1u;
        if (FILAIR_UNLIKELY(!reserveWords(wordCount))) {
            return;
        }
        pushU32(s.words, (wordCount << 16u) | uint32_t(op));
        for (uint32_t i = 0; i < count; ++i) {
            pushU32(s.words, args[i]);
        }
    }

    void emit0(SpvWordStream& s, spv::Op op) {
        emitOp(s, op, nullptr, 0u);
    }
    void emit1(SpvWordStream& s, spv::Op op, uint32_t a) {
        emitOp(s, op, &a, 1u);
    }
    void emit2(SpvWordStream& s, spv::Op op, uint32_t a, uint32_t b) {
        const uint32_t v[2] = { a, b };
        emitOp(s, op, v, 2u);
    }
    void emit3(SpvWordStream& s, spv::Op op, uint32_t a, uint32_t b, uint32_t c) {
        const uint32_t v[3] = { a, b, c };
        emitOp(s, op, v, 3u);
    }
    void emit4(SpvWordStream& s, spv::Op op, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
        const uint32_t v[4] = { a, b, c, d };
        emitOp(s, op, v, 4u);
    }
    void emit5(SpvWordStream& s, spv::Op op, uint32_t a, uint32_t b, uint32_t c, uint32_t d,
            uint32_t e) {
        const uint32_t v[5] = { a, b, c, d, e };
        emitOp(s, op, v, 5u);
    }

    void emitPrefixedStringOp(SpvWordStream& s, spv::Op op, const uint32_t* prefix,
            uint32_t prefixCount, const char* str) {
        if (FILAIR_UNLIKELY(overflowed)) {
            return;
        }
        const size_t len = str ? std::strlen(str) : 0u;
        const size_t strWords = (len / 4u) + 1u;
        const size_t headerWords = 1u + size_t(prefixCount);
        if (FILAIR_UNLIKELY(strWords > 0xFFFFu - headerWords)) {
            overflowed = true;
            return;
        }
        const uint32_t wordCount = uint32_t(headerWords + strWords);
        if (FILAIR_UNLIKELY(!reserveWords(wordCount))) {
            return;
        }
        pushU32(s.words, (wordCount << 16u) | uint32_t(op));
        for (uint32_t i = 0; i < prefixCount; ++i) {
            pushU32(s.words, prefix[i]);
        }
        const uint8_t* const bytes = str ? reinterpret_cast<const uint8_t*>(str) : nullptr;
        for (size_t w = 0; w < strWords; ++w) {
            uint32_t word = 0u;
            const size_t off = w * 4u;
            for (size_t b = 0; b < 4u && (off + b) < len; ++b) {
                word |= uint32_t(bytes[off + b]) << (b * 8u);
            }
            pushU32(s.words, word);
        }
    }

    void emitStringOp(SpvWordStream& s, spv::Op op, uint32_t targetId, const char* str) {
        const uint32_t prefixCount = (op != spv::Op::OpExtension) ? 1u : 0u;
        emitPrefixedStringOp(s, op, &targetId, prefixCount, str);
    }

    void emitMemberStringOp(SpvWordStream& s, uint32_t structId, uint32_t memberIdx,
            const char* str) {
        const uint32_t prefix[2] = { structId, memberIdx };
        emitPrefixedStringOp(s, spv::Op::OpMemberName, prefix, 2u, str);
    }

    void decorateRelaxed(uint32_t id) {
        emit2(scratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpDecorate, id,
                uint32_t(spv::Decoration::RelaxedPrecision));
    }

    uint32_t needType(uint16_t uirTy, uint32_t storedDepth = 0u);
    uint32_t needPtrType(spv::StorageClass sc, uint16_t pointeeUirTy, uint32_t storedDepth = 0u);
    uint32_t resolveParamSpvType(const LocalVarDecl& lvd);
    uint32_t needFuncType(const FuncRecord& f, uint32_t lvStart);
    uint32_t emitCompositeConst(uint16_t uirConstId, uint32_t spvTy, uint16_t arity,
            spv::Op op, uint32_t depth);
    uint32_t needConst(uint16_t uirConstId, uint32_t depth = 0u);
};

uint32_t SpvEmitCtx::needPtrType(spv::StorageClass sc, uint16_t pointeeUirTy,
        uint32_t storedDepth) {
    if (FILAIR_UNLIKELY(overflowed)) {
        return 0u;
    }
    const uint64_t key = makePtrTypeKey(sc, pointeeUirTy);
    uint32_t cached = scratch.ptrTypeCache.find(key);
    if (cached == 0u && !ptrTypesIndexed) {
        ptrTypesIndexed = true;
        const uint32_t tc = pkg.typeCount();
        for (uint32_t i = kSharedTypeBase; i < tc; ++i) {
            const uint16_t tid = uint16_t(i);
            if (!pkg.isTypePresent(tid)) {
                continue;
            }
            const TypeRecord& tr = pkg.type(tid);
            if (TypeKind(tr.kind) == TypeKind::Pointer) {
                const uint64_t pKey = makePtrTypeKey(
                        spv::StorageClass(tr.widthOrDim), tr.subTypeId);
                scratch.ptrTypeCache.insert(pKey, kPendingPtrTypeBit | uint32_t(tid), false);
            }
        }
        cached = scratch.ptrTypeCache.find(key);
    }
    if (cached != 0u) {
        if ((cached & kPendingPtrTypeBit) == 0u) {
            return cached;
        }
        const uint16_t tid = uint16_t(cached & 0x7FFFFFFFu);
        const uint32_t id = needType(tid, storedDepth);
        if (FILAIR_UNLIKELY(overflowed || id == 0u)) {
            return 0u;
        }
        scratch.ptrTypeCache.insert(key, id);
        return id;
    }
    const uint32_t pointeeSpv = needType(pointeeUirTy, storedDepth);
    if (FILAIR_UNLIKELY(overflowed)) {
        return 0u;
    }
    const uint32_t id = allocId();
    emit3(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypePointer, id, uint32_t(sc), pointeeSpv);
    if (FILAIR_UNLIKELY(overflowed)) {
        return 0u;
    }
    scratch.ptrTypeCache.insert(key, id);
    return id;
}

uint32_t hashFnTypeSig(const uint32_t* words, uint32_t len) noexcept {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0u; i < len; ++i) {
        h = (h ^ words[i]) * 16777619u;
    }
    return h;
}

void registerFuncType(SpvScratch& sc, const uint32_t* sig, uint32_t sigLen, uint32_t fnTyId) {
    const uint32_t off = uint32_t(sc.fnTypeSigWords.size());
    const uint32_t h = hashFnTypeSig(sig, sigLen);
    for (uint32_t i = 0u; i < sigLen; ++i) {
        pushU32(sc.fnTypeSigWords, sig[i]);
    }
    pushU32(sc.fnTypeEntries, off);
    pushU32(sc.fnTypeEntries, sigLen);
    pushU32(sc.fnTypeEntries, fnTyId);
    pushU32(sc.fnTypeEntries, h);
}

uint32_t SpvEmitCtx::resolveParamSpvType(const LocalVarDecl& lvd) {
    const uint8_t pf = lvd.flags;
    if (pf == uint8_t(LVF_PARAM_VAL)) {
        return needType(lvd.valueTypeId);
    }
    if (pf >= uint8_t(LVF_PARAM_IN) && pf <= uint8_t(LVF_PARAM_INOUT)) {
        return needPtrType(spv::StorageClass::Function, lvd.valueTypeId);
    }
    if (pf == uint8_t(LVF_PARAM_UC) || pf == uint8_t(LVF_PARAM_UC_EXT)) {
        return needPtrType(spv::StorageClass::UniformConstant, lvd.valueTypeId);
    }
    fail();
    return 0u;
}

uint32_t SpvEmitCtx::needFuncType(const FuncRecord& f, uint32_t lvStart) {
    if (FILAIR_UNLIKELY(overflowed)) {
        return 0u;
    }
    const uint32_t retSpvTy = needType(f.retTypeId);
    if (FILAIR_UNLIKELY(overflowed)) {
        return 0u;
    }
    const VecFrameGuard frame(scratch.wordArgs);
    pushU32(scratch.wordArgs, 0u); // placeholder for result fnTyId
    pushU32(scratch.wordArgs, retSpvTy);
    for (uint32_t p = 0u; p < f.paramCount; ++p) {
        const uint32_t pSpvTy = resolveParamSpvType(pkg.localVar(lvStart + p));
        if (FILAIR_UNLIKELY(overflowed)) {
            return 0u;
        }
        pushU32(scratch.wordArgs, pSpvTy);
    }
    const uint32_t sigLen = uint32_t(f.paramCount) + 1u;
    const uint32_t* const sig = scratch.wordArgs.data() + frame.base + 1u;
    const uint32_t h = hashFnTypeSig(sig, sigLen);
    const size_t nEnt = scratch.fnTypeEntries.size();
    for (size_t i = 0u; i < nEnt; i += 4u) {
        if (scratch.fnTypeEntries[i + 1u] == sigLen &&
                scratch.fnTypeEntries[i + 3u] == h &&
                std::memcmp(scratch.fnTypeSigWords.data() + scratch.fnTypeEntries[i],
                        sig, size_t(sigLen) * sizeof(uint32_t)) == 0) {
            return scratch.fnTypeEntries[i + 2u];
        }
    }
    const uint32_t fnTyId = allocId();
    if (FILAIR_UNLIKELY(overflowed)) {
        return 0u;
    }
    scratch.wordArgs[frame.base] = fnTyId;
    emitOp(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypeFunction,
            scratch.wordArgs.data() + frame.base, sigLen + 1u);
    if (FILAIR_UNLIKELY(overflowed)) {
        return 0u;
    }
    registerFuncType(scratch, scratch.wordArgs.data() + frame.base + 1u, sigLen, fnTyId);
    return fnTyId;
}

inline bool isExtendedStorageImageFormat(uint32_t fmt) noexcept {
    return (fmt >= uint32_t(spv::ImageFormat::Rg32f) &&
            fmt <= uint32_t(spv::ImageFormat::R8Snorm)) ||
           (fmt >= uint32_t(spv::ImageFormat::Rg32i) &&
            fmt <= uint32_t(spv::ImageFormat::R8i)) ||
           (fmt >= uint32_t(spv::ImageFormat::Rgb10a2ui) &&
            fmt <= uint32_t(spv::ImageFormat::R8ui));
}

uint32_t emittedStructFieldCount(const SpvEmitCtx& ctx, const TypeRecord& tr,
        bool* outIsPerVertex = nullptr) noexcept {
    const bool isPerVertexBlock = (tr.rowsOrFmt > 0u) &&
            (ctx.pkg.field(tr.subTypeId).flags &
                    (FF_BUILTIN_POS | FF_BUILTIN_PTSZ | FF_BUILTIN_CLIP)) != 0u;
    if (outIsPerVertex != nullptr) {
        *outIsPerVertex = isPerVertexBlock;
    }
    if (!isPerVertexBlock) {
        return tr.rowsOrFmt;
    }
    uint32_t emitFields = 0u;
    for (uint32_t f = 0; f < tr.rowsOrFmt; ++f) {
        const uint16_t ff = ctx.pkg.field(tr.subTypeId + f).flags;
        if ((ff & (FF_BUILTIN_POS | FF_BUILTIN_PTSZ)) != 0u ||
                ((ff & FF_BUILTIN_CLIP) != 0u &&
                        (ctx.entry.featureFlags & FEAT_USES_CLIP_DISTANCE) != 0u)) {
            emitFields = f + 1u;
        } else {
            break;
        }
    }
    return emitFields;
}

uint16_t walkCompositeLitPath(const SpvEmitCtx& ctx, uint16_t curTy,
        const uint32_t* lits, uint32_t numLit) noexcept {
    for (uint32_t i = 0; i < numLit; ++i) {
        if (FILAIR_UNLIKELY(!ctx.isValidType(curTy))) {
            return TYPE_VOID;
        }
        const TypeRecord& ct = ctx.pkg.type(curTy);
        const uint32_t fLim = (TypeKind(ct.kind) == TypeKind::Struct)
                ? emittedStructFieldCount(ctx, ct) : 0xFFFFFFFFu;
        curTy = stepCompositeLitIndex(ctx.pkg, curTy, lits[i],
                ctx.scratch.evalWords.data(), ctx.scratch.isSpecConst.data(), fLim);
        if (FILAIR_UNLIKELY(curTy == TYPE_VOID)) {
            return TYPE_VOID;
        }
    }
    return curTy;
}

uint16_t canonicalAliasTypeId(const UirPackageView& pkg, const TypeRecord& tr) noexcept {
    static constexpr uint16_t kCanon[11] = {
        TYPE_VOID, TYPE_BOOL, TYPE_INT, TYPE_UINT, TYPE_FLOAT,
        0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu, TYPE_SAMPLER
    };
    const TypeKind k = TypeKind(tr.kind);
    if (tr.kind <= 10u && kCanon[tr.kind] != 0xFFFFu) {
        return (tr.kind < 2u || tr.kind == 10u || tr.widthOrDim != 16u) ? kCanon[tr.kind] : 0xFFFFu;
    }
    if (k == TypeKind::Vector) {
        const uint16_t sub = canonicalAliasTypeId(pkg, pkg.type(tr.subTypeId));
        const uint16_t v = (sub != 0xFFFFu) ? makeVectorType(sub, tr.widthOrDim) : TYPE_VOID;
        return (v != TYPE_VOID) ? v : 0xFFFFu;
    }
    if (k == TypeKind::Matrix && pkg.type(pkg.type(tr.subTypeId).subTypeId).widthOrDim != 16u) {
        return uint16_t(TYPE_MAT2X2 + (tr.widthOrDim - 2u) * 3u + (tr.rowsOrFmt - 2u));
    }
    return 0xFFFFu;
}

uint32_t SpvEmitCtx::needType(uint16_t uirTy, uint32_t storedDepth) {
    if (FILAIR_UNLIKELY(overflowed)) {
        return 0u;
    }
    if (FILAIR_UNLIKELY(!isValidType(uirTy))) {
        fail();
        return 0u;
    }
    const uint32_t existing = scratch.typeIds[uirTy];
    if (existing != 0u) {
        if (FILAIR_UNLIKELY(existing == kVisitingSentinel)) {
            fail();
            return 0u;
        }
        return existing;
    }
    const bool isStored = (uirTy >= kBuiltinTypeCount);
    if (FILAIR_UNLIKELY((isStored && storedDepth >= kMaxTypeNesting) ||
            activeTypeConstDepth >= kMaxTypeConstCallDepth)) {
        fail();
        return 0u;
    }
    const DepthGuard callGuard(activeTypeConstDepth);
    const uint32_t nextDepth = isStored ? (storedDepth + 1u) : storedDepth;
    scratch.typeIds[uirTy] = kVisitingSentinel;

    const TypeRecord& tr = pkg.type(uirTy);
    uint32_t id = 0u;
    if (isStored) {
        const uint16_t alias = canonicalAliasTypeId(pkg, tr);
        if (alias != 0xFFFFu) {
            id = needType(alias, storedDepth);
            scratch.typeIds[uirTy] = overflowed ? 0u : id;
            return overflowed ? 0u : id;
        }
    }
    switch (TypeKind(tr.kind)) {
        case TypeKind::Void:
            id = allocId();
            emit1(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypeVoid, id);
            break;
        case TypeKind::Bool:
            id = allocId();
            emit1(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypeBool, id);
            break;
        case TypeKind::Int:
        case TypeKind::UInt: {
            const uint32_t bits = tr.widthOrDim ? tr.widthOrDim : 32u;
            if (bits == 16u) {
                capBits |= CAP_INT16;
            }
            id = allocId();
            emit3(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypeInt, id,
                    bits, (TypeKind(tr.kind) == TypeKind::Int) ? 1u : 0u);
            break;
        }
        case TypeKind::Float: {
            const uint32_t bits = tr.widthOrDim ? tr.widthOrDim : 32u;
            if (bits == 16u) {
                capBits |= CAP_FLOAT16;
            }
            id = allocId();
            emit2(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypeFloat, id, bits);
            break;
        }
        case TypeKind::Vector:
        case TypeKind::Matrix: {
            const uint32_t sub = needType(tr.subTypeId, nextDepth);
            if (!overflowed) {
                id = allocId();
                const spv::Op op = (TypeKind(tr.kind) == TypeKind::Vector)
                        ? spv::Op::OpTypeVector : spv::Op::OpTypeMatrix;
                emit3(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], op, id, sub, tr.widthOrDim);
            }
            break;
        }
        case TypeKind::Array:
        case TypeKind::RuntimeArray: {
            const bool isFixed = (TypeKind(tr.kind) == TypeKind::Array);
            if (isFixed) {
                if (FILAIR_UNLIKELY(!pkg.isConstPresent(tr.countOrNameId))) {
                    fail();
                    break;
                }
                const ConstRecord& lcr = pkg.constant(tr.countOrNameId);
                const TypeKind ltk = TypeKind(pkg.type(lcr.typeId).kind);
                const uint32_t lv = scratch.evalWords[tr.countOrNameId];
                const bool badLen = (ltk != TypeKind::Int && ltk != TypeKind::UInt) ||
                        (ltk == TypeKind::Int ? (int32_t(lv) < 1) : (lv < 1u));
                if (FILAIR_UNLIKELY(badLen)) {
                    fail();
                    break;
                }
            }
            const uint32_t elem = needType(tr.subTypeId, nextDepth);
            const uint32_t lenId = isFixed ? needConst(tr.countOrNameId) : 0u;
            if (!overflowed) {
                id = allocId();
                if (isFixed) {
                    emit3(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypeArray,
                            id, elem, lenId);
                } else {
                    emit2(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypeRuntimeArray,
                            id, elem);
                }
                const uint32_t stride = pkg.arrayStride(tr);
                if (stride != 0u) {
                    emit3(scratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpDecorate, id,
                            uint32_t(spv::Decoration::ArrayStride), stride);
                }
            }
            break;
        }
        case TypeKind::Struct: {
            bool isPerVertexBlock = false;
            const uint32_t emitFields = emittedStructFieldCount(*this, tr, &isPerVertexBlock);
            {
                VecFrameGuard frame(scratch.wordArgs);
                pushU32(scratch.wordArgs, 0u);
                for (uint32_t f = 0; f < emitFields; ++f) {
                    const StructFieldRecord& fr = pkg.field(tr.subTypeId + f);
                    const uint32_t fieldSpv = needType(fr.fieldTypeId, nextDepth);
                    if (FILAIR_UNLIKELY(overflowed)) {
                        break;
                    }
                    pushU32(scratch.wordArgs, fieldSpv);
                }
                if (!overflowed) {
                    id = allocId();
                    scratch.wordArgs[frame.base] = id;
                    emitOp(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypeStruct,
                            scratch.wordArgs.data() + frame.base,
                            uint32_t(scratch.wordArgs.size() - frame.base));
                }
            }
            if (FILAIR_UNLIKELY(overflowed)) {
                break;
            }

            const char* const sname = pkg.getString(tr.countOrNameId);
            if (sname && sname[0] != '\0') {
                emitStringOp(scratch.sec[SPV_SEC_DEBUG_NAMES], spv::Op::OpName, id, sname);
            }

            for (uint32_t f = 0; f < emitFields && !overflowed; ++f) {
                const StructFieldRecord& fr = pkg.field(tr.subTypeId + f);
                if (const char* const fname = resolveStructFieldName(opts, uirTy, f)) {
                    emitMemberStringOp(scratch.sec[SPV_SEC_DEBUG_NAMES], id, f, fname);
                }
                if (fr.flags & FF_BUILTIN_POS) {
                    emit4(scratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpMemberDecorate, id, f,
                            uint32_t(spv::Decoration::BuiltIn), uint32_t(spv::BuiltIn::Position));
                }
                if (fr.flags & FF_BUILTIN_PTSZ) {
                    emit4(scratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpMemberDecorate, id, f,
                            uint32_t(spv::Decoration::BuiltIn), uint32_t(spv::BuiltIn::PointSize));
                }
                if (fr.flags & FF_BUILTIN_CLIP) {
                    capBits |= CAP_CLIP_DISTANCE;
                    emit4(scratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpMemberDecorate, id, f,
                            uint32_t(spv::Decoration::BuiltIn),
                            uint32_t(spv::BuiltIn::ClipDistance));
                }
                if (fr.byteOffset != 0xFFFFu) {
                    emit4(scratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpMemberDecorate, id, f,
                            uint32_t(spv::Decoration::Offset), fr.byteOffset);
                }
                if (uirTy != pushConstTypeId && fr.stride != 0u && fr.byteOffset != 0xFFFFu) {
                    uint16_t baseElemTy = fr.fieldTypeId;
                    bool hasMatrix = false;
                    for (uint32_t d = 0; d < kMaxTypeNesting; ++d) {
                        if (FILAIR_UNLIKELY(!isValidType(baseElemTy))) {
                            break;
                        }
                        const TypeRecord& ct = pkg.type(baseElemTy);
                        const TypeKind ck = TypeKind(ct.kind);
                        if (ck == TypeKind::Matrix) {
                            hasMatrix = true;
                            break;
                        }
                        if (ck == TypeKind::Array || ck == TypeKind::RuntimeArray) {
                            baseElemTy = ct.subTypeId;
                        } else {
                            break;
                        }
                    }
                    if (hasMatrix) {
                        emit4(scratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpMemberDecorate, id, f,
                                uint32_t(spv::Decoration::MatrixStride), fr.stride);
                        emit3(scratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpMemberDecorate, id, f,
                                uint32_t((fr.flags & FF_COL_MAJOR)
                                        ? spv::Decoration::ColMajor : spv::Decoration::RowMajor));
                    }
                }
                for (const FlagDecoration& fd : kMemberFlagDecorations) {
                    if (fr.flags & fd.flagBit) {
                        emit3(scratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpMemberDecorate, id, f,
                                uint32_t(fd.decoration));
                    }
                }
            }
            if ((tr.flags & TF_IS_BLOCK) || isPerVertexBlock) {
                emit2(scratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpDecorate, id,
                        uint32_t(spv::Decoration::Block));
            }
            break;
        }
        case TypeKind::Image: {
            const uint16_t sampScalarUir = (tr.rowsOrFmt == 1u) ? TYPE_INT :
                    (tr.rowsOrFmt == 2u) ? TYPE_UINT : TYPE_FLOAT;
            const uint32_t sampSpv = needType(sampScalarUir, nextDepth);
            if (!overflowed) {
                id = allocId();
                const uint32_t depth = (tr.flags & TF_IMAGE_DEPTH) ? 1u : 0u;
                const uint32_t arrayed = (tr.flags & TF_IMAGE_ARRAYED) ? 1u : 0u;
                const uint32_t ms = (tr.flags & TF_IMAGE_MS) ? 1u : 0u;
                const bool isStorage = (tr.flags & TF_IMAGE_STORAGE) != 0u;
                const uint32_t sampled =
                        (tr.flags & (TF_IMAGE_SUBPASS | TF_IMAGE_STORAGE)) ? 2u : 1u;
                const uint32_t imgFormat = isStorage
                        ? uint32_t(tr.subTypeId) : uint32_t(spv::ImageFormat::Unknown);
                const spv::Dim dim = spv::Dim(tr.widthOrDim);
                if (dim == spv::Dim::Dim1D) {
                    capBits |= isStorage ? CAP_IMAGE_1D : CAP_SAMPLED_1D;
                } else if (dim == spv::Dim::Rect) {
                    capBits |= isStorage ? CAP_IMAGE_RECT : CAP_SAMPLED_RECT;
                } else if (dim == spv::Dim::Cube && arrayed != 0u) {
                    capBits |= isStorage ? CAP_IMAGE_CUBE_ARRAY : CAP_CUBE_ARRAY;
                } else if (dim == spv::Dim::Buffer) {
                    capBits |= isStorage ? CAP_IMAGE_BUFFER : CAP_SAMPLED_BUFFER;
                } else if (dim == spv::Dim::SubpassData) {
                    capBits |= CAP_INPUT_ATTACHMENT;
                }
                if ((tr.flags & TF_IMAGE_SUBPASS) != 0u) {
                    capBits |= CAP_INPUT_ATTACHMENT;
                }
                if (ms != 0u && arrayed != 0u) {
                    capBits |= CAP_IMAGE_MS_ARRAY;
                }
                if (isStorage && ms != 0u) {
                    capBits |= CAP_STORAGE_IMG_MS;
                }
                if (isStorage && isExtendedStorageImageFormat(imgFormat)) {
                    capBits |= CAP_STORAGE_IMG_EXT_FMT;
                }
                const uint32_t args[8] = {
                    id, sampSpv, tr.widthOrDim, depth, arrayed, ms, sampled, imgFormat
                };
                emitOp(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypeImage, args, 8u);
            }
            break;
        }
        case TypeKind::Sampler:
            id = allocId();
            emit1(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypeSampler, id);
            break;
        case TypeKind::SampledImage: {
            const uint32_t imgSpv = needType(tr.subTypeId, nextDepth);
            if (!overflowed) {
                id = allocId();
                emit2(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypeSampledImage, id, imgSpv);
            }
            break;
        }
        case TypeKind::Pointer: {
            const uint64_t pKey = makePtrTypeKey(spv::StorageClass(tr.widthOrDim), tr.subTypeId);
            if (pkg.hasFuncExt()) {
                const uint32_t cached = scratch.ptrTypeCache.find(pKey);
                if (cached != 0u && (cached & kPendingPtrTypeBit) == 0u) {
                    id = cached;
                    break;
                }
            }
            const uint32_t sub = needType(tr.subTypeId, nextDepth);
            if (!overflowed) {
                id = allocId();
                emit3(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypePointer, id,
                        tr.widthOrDim, sub);
                if (!overflowed) {
                    scratch.ptrTypeCache.insert(pKey, id);
                }
            }
            break;
        }
        default:
            fail();
            break;
    }

    if (FILAIR_UNLIKELY(overflowed)) {
        scratch.typeIds[uirTy] = 0u;
        return 0u;
    }
    scratch.typeIds[uirTy] = id;
    return id;
}

uint32_t SpvEmitCtx::emitCompositeConst(uint16_t uirConstId, uint32_t spvTy, uint16_t arity,
        spv::Op op, uint32_t depth) {
    const size_t wordCount = size_t(arity) + 3u;
    if (FILAIR_UNLIKELY(wordCount > 0xFFFFu || wordCount > kMaxSpirvWords - totalEmittedWords)) {
        fail();
        return 0u;
    }
    uint32_t id = 0u;
    {
        VecFrameGuard frame(scratch.wordArgs);
        pushU32(scratch.wordArgs, spvTy);
        pushU32(scratch.wordArgs, 0u);
        for (uint16_t i = 0; i < arity; ++i) {
            const uint32_t cid = needConst(pkg.constChildOf(uirConstId, i), depth + 1u);
            if (FILAIR_UNLIKELY(overflowed)) {
                return 0u;
            }
            pushU32(scratch.wordArgs, cid);
        }
        id = allocId();
        if (FILAIR_UNLIKELY(overflowed)) {
            return 0u;
        }
        scratch.wordArgs[frame.base + 1u] = id;
        emitOp(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], op,
                scratch.wordArgs.data() + frame.base,
                uint32_t(scratch.wordArgs.size() - frame.base));
    }
    return overflowed ? 0u : id;
}

uint32_t SpvEmitCtx::needConst(uint16_t uirConstId, uint32_t depth) {
    if (FILAIR_UNLIKELY(overflowed)) {
        return 0u;
    }
    if (FILAIR_UNLIKELY(!pkg.isConstPresent(uirConstId) || depth >= kMaxConstDepth ||
            activeTypeConstDepth >= kMaxTypeConstCallDepth)) {
        fail();
        return 0u;
    }
    if (scratch.constIds[uirConstId] != 0u) {
        return scratch.constIds[uirConstId];
    }
    const DepthGuard callGuard(activeTypeConstDepth);

    const ConstRecord& cr = pkg.constant(uirConstId);
    const uint32_t spvTy = needType(cr.typeId);
    if (FILAIR_UNLIKELY(overflowed)) {
        return 0u;
    }
    const TypeRecord& tr = pkg.type(cr.typeId);
    const ConstKind ck = ConstKind(cr.kind);

    if (!scratch.isSpecConst[uirConstId]) {
        uint32_t id = 0u;
        if (ck == ConstKind::Null) {
            id = allocId();
            emit2(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpConstantNull, spvTy, id);
        } else if (ck == ConstKind::Composite) {
            id = emitCompositeConst(uirConstId, spvTy, pkg.constArity(cr),
                    spv::Op::OpConstantComposite, depth);
        } else {
            const uint32_t w = scratch.evalWords[uirConstId];
            id = allocId();
            if (TypeKind(tr.kind) == TypeKind::Bool) {
                emit2(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS],
                        w ? spv::Op::OpConstantTrue : spv::Op::OpConstantFalse, spvTy, id);
            } else {
                emit3(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpConstant, spvTy, id, w);
            }
        }
        if (FILAIR_UNLIKELY(overflowed)) {
            return 0u;
        }
        scratch.constIds[uirConstId] = id;
        return id;
    }

    // Native Specialization Constant emission
    uint32_t id = 0u;
    if (ck == ConstKind::SpecBool) {
        id = allocId();
        emit2(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS],
                scratch.evalWords[uirConstId]
                        ? spv::Op::OpSpecConstantTrue : spv::Op::OpSpecConstantFalse,
                spvTy, id);
        emit3(scratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpDecorate, id,
                uint32_t(spv::Decoration::SpecId), cr.specIdOrOp);
    } else if (ck == ConstKind::SpecScalar) {
        id = allocId();
        emit3(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpSpecConstant, spvTy, id,
                scratch.evalWords[uirConstId]);
        emit3(scratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpDecorate, id,
                uint32_t(spv::Decoration::SpecId), cr.specIdOrOp);
    } else if (ck == ConstKind::Composite) {
        id = emitCompositeConst(uirConstId, spvTy, pkg.constArity(cr),
                spv::Op::OpSpecConstantComposite, depth);
    } else if (ck == ConstKind::SpecOp) {
        if (FILAIR_UNLIKELY(cr.arity > 5u)) {
            fail();
            return 0u;
        }
        uint32_t args[8];
        args[0] = spvTy;
        args[2] = cr.specIdOrOp;
        for (uint16_t i = 0; i < cr.arity; ++i) {
            args[3u + i] = needConst(pkg.constChildOf(uirConstId, i), depth + 1u);
            if (FILAIR_UNLIKELY(overflowed)) {
                return 0u;
            }
        }
        id = allocId();
        args[1] = id;
        emitOp(scratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpSpecConstantOp, args,
                3u + uint32_t(cr.arity));
    } else {
        fail();
        return 0u;
    }

    if (FILAIR_UNLIKELY(overflowed)) {
        return 0u;
    }
    scratch.constIds[uirConstId] = id;
    return id;
}

bool tryEvalConstBool(SpvEmitCtx& ctx, BytecodeCursor& cur, bool& outVal) noexcept {
    return filair::tryEvalConstBool(ctx.pkg, ctx.scratch.evalWords.data(),
            ctx.scratch.isSpecConst.data(), cur.opP, cur.opEnd, cur.opndP, cur.opndEnd,
            cur.failed, outVal);
}

ValRes emitExpr(SpvEmitCtx& ctx, BytecodeCursor& cur, uint32_t exprDepth);

uint32_t emitAccessChain(SpvEmitCtx& ctx, uint32_t baseVarSpvId, uint16_t baseValueUirTy,
        spv::StorageClass sc, uint32_t numIdx, BytecodeCursor& cur,
        uint16_t& outFinalValueUirTy, uint32_t exprDepth) {
    outFinalValueUirTy = baseValueUirTy;
    if (FILAIR_UNLIKELY(ctx.failed() || numIdx > 0xFFFFu - 4u ||
            numIdx > size_t(cur.opEnd - cur.opP) ||
            size_t(numIdx) + 4u > kMaxSpirvWords - ctx.totalEmittedWords)) {
        ctx.fail();
        return 0u;
    }

    uint16_t curTy = baseValueUirTy;
    uint32_t chainId = 0u;
    {
        VecFrameGuard frame(ctx.scratch.wordArgs);
        pushU32(ctx.scratch.wordArgs, 0u);
        pushU32(ctx.scratch.wordArgs, 0u);
        pushU32(ctx.scratch.wordArgs, baseVarSpvId);

        for (uint32_t i = 0; i < numIdx; ++i) {
            if (FILAIR_UNLIKELY(!ctx.isValidType(curTy))) {
                ctx.fail();
                return 0u;
            }
            const TypeRecord& ct = ctx.pkg.type(curTy);
            const TypeKind ck = TypeKind(ct.kind);
            uint32_t structFieldIdx = 0u;
            if (ck == TypeKind::Struct) {
                if (FILAIR_UNLIKELY(cur.opP >= cur.opEnd || IrOp(*cur.opP) != IrOp::ExprConst)) {
                    ctx.fail();
                    return 0u;
                }
                const uint8_t* peekOpnd = cur.opndP;
                const uint32_t raw = readUlebChecked(peekOpnd, cur.opndEnd, cur.failed);
                if (FILAIR_UNLIKELY(cur.failed || !readValidatedStructFieldIdx(
                        ctx.pkg, ctx.scratch.evalWords.data(), ctx.scratch.isSpecConst.data(),
                        raw, emittedStructFieldCount(ctx, ct), structFieldIdx))) {
                    ctx.fail();
                    return 0u;
                }
            }
            const ValRes idxVal = emitExpr(ctx, cur, exprDepth + 1u);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return 0u;
            }
            pushU32(ctx.scratch.wordArgs, idxVal.spvId);

            if (ck == TypeKind::Struct) {
                curTy = ctx.pkg.field(ct.subTypeId + structFieldIdx).fieldTypeId;
            } else if (ck == TypeKind::Vector || ck == TypeKind::Matrix ||
                    ck == TypeKind::Array || ck == TypeKind::RuntimeArray) {
                curTy = ct.subTypeId;
            } else {
                ctx.fail();
                return 0u;
            }
        }

        if (FILAIR_UNLIKELY(!ctx.isValidType(curTy))) {
            ctx.fail();
            return 0u;
        }
        outFinalValueUirTy = curTy;
        const uint32_t ptrSpvTy = ctx.needPtrType(sc, curTy);
        chainId = ctx.allocId();
        if (FILAIR_UNLIKELY(ctx.failed())) {
            return 0u;
        }
        ctx.scratch.wordArgs[frame.base + 0u] = ptrSpvTy;
        ctx.scratch.wordArgs[frame.base + 1u] = chainId;
        ctx.emitOp(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpAccessChain,
                ctx.scratch.wordArgs.data() + frame.base,
                uint32_t(ctx.scratch.wordArgs.size() - frame.base));
    }
    return ctx.failed() ? 0u : chainId;
}

inline bool isBoolOrBVec(uint16_t tyId) noexcept {
    return tyId >= TYPE_BOOL && tyId <= TYPE_BVEC4;
}

bool isRelaxedDecoratableType(const UirPackageView& pkg, uint16_t typeId,
        bool allowImage = false) noexcept {
    const TypeRecord* const tr = tryGetType(pkg, typeId);
    if (tr == nullptr) {
        return false;
    }
    switch (TypeKind(tr->kind)) {
        case TypeKind::Int:
        case TypeKind::UInt:
        case TypeKind::Float:
            return tr->widthOrDim != 16u;
        case TypeKind::Vector: {
            const TypeRecord* const sub = tryGetType(pkg, tr->subTypeId);
            if (sub == nullptr) {
                return false;
            }
            const TypeKind sk = TypeKind(sub->kind);
            return (sk == TypeKind::Int || sk == TypeKind::UInt ||
                    sk == TypeKind::Float) && sub->widthOrDim != 16u;
        }
        case TypeKind::Matrix: {
            const TypeRecord* const col = tryGetType(pkg, tr->subTypeId);
            const TypeRecord* const sub = (col != nullptr)
                    ? tryGetType(pkg, col->subTypeId) : nullptr;
            return sub != nullptr && TypeKind(sub->kind) == TypeKind::Float &&
                    sub->widthOrDim != 16u;
        }
        case TypeKind::Image:
        case TypeKind::SampledImage:
            return allowImage;
        default:
            return false;
    }
}

inline bool isVectorScalarType(uint16_t tyId) noexcept {
    return tyId == TYPE_BOOL || tyId == TYPE_INT || tyId == TYPE_UINT || tyId == TYPE_FLOAT;
}

inline ValRes failExpr(SpvEmitCtx& ctx) noexcept {
    ctx.fail();
    return { 0u, 0u, false };
}

uint32_t loadTexOrImg(SpvEmitCtx& ctx, uint32_t sampRef, uint32_t imgUirTy32,
        bool takesRawImg, bool decRelaxed) {
    ResolvedSamplerRef sref{};
    if (FILAIR_UNLIKELY(!resolveSamplerRef(ctx.pkg, *ctx.fn, ctx.fnLvStart, sampRef, sref))) {
        ctx.fail();
        return 0u;
    }
    const uint32_t ptrSpvId = sref.isParam
            ? (ctx.isValidLocal(sref.idx) ? ctx.scratch.localVarIds[sref.idx] : 0u)
            : (ctx.isValidGlobal(sref.idx) ? ctx.scratch.globalIds[sref.idx] : 0u);
    if (FILAIR_UNLIKELY(ptrSpvId == 0u)) {
        ctx.fail();
        return 0u;
    }
    const TypeRecord& gtr = ctx.pkg.type(sref.valueTypeId);
    const TypeKind gk = TypeKind(gtr.kind);
    if (FILAIR_UNLIKELY(gk != TypeKind::SampledImage && (!takesRawImg || gk != TypeKind::Image))) {
        ctx.fail();
        return 0u;
    }
    if (FILAIR_UNLIKELY(sref.isParam && !isValidParamImageType(ctx.pkg, sref, imgUirTy32))) {
        ctx.fail();
        return 0u;
    }
    const uint32_t sampTypeSpv = ctx.needType(sref.valueTypeId);
    const uint32_t loadedSampId = ctx.allocId();
    ctx.emit3(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpLoad, sampTypeSpv, loadedSampId,
            ptrSpvId);
    if (decRelaxed && sref.isRelaxed) {
        ctx.decorateRelaxed(loadedSampId);
    }
    if (takesRawImg && gk == TypeKind::SampledImage) {
        if (FILAIR_UNLIKELY(imgUirTy32 != gtr.subTypeId)) {
            ctx.fail();
            return 0u;
        }
        const uint32_t imgSpvTy = ctx.needType(gtr.subTypeId);
        const uint32_t extractedImgId = ctx.allocId();
        ctx.emit3(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpImage, imgSpvTy, extractedImgId,
                loadedSampId);
        return extractedImgId;
    }
    return loadedSampId;
}

ValRes emitLoadAndDecorate(SpvEmitCtx& ctx, uint16_t resTy, uint32_t ptrId, bool rel) {
    const uint32_t spvTy = ctx.needType(resTy);
    const uint32_t id = ctx.allocId();
    ctx.emit3(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpLoad, spvTy, id, ptrId);
    if (rel) {
        ctx.decorateRelaxed(id);
    }
    return { id, resTy, rel };
}

ValRes emitCall(SpvEmitCtx& ctx, BytecodeCursor& cur, bool isExpr, uint32_t exprDepth) {
    const VecFrameGuard ptrArgGuard(ctx.scratch.callGraph.callPtrArgs);
    CallHeader hdr{};
    if (FILAIR_UNLIKELY(ctx.failed() || !readAndValidateCallHeader(
            ctx.pkg, *ctx.fn, ctx.fnLvStart, isExpr, ctx.scratch.callGraph,
            cur.opndP, cur.opndEnd, ctx.scratch.callGraph.callPtrArgs, hdr))) {
        return failExpr(ctx);
    }
    if (FILAIR_UNLIKELY(hdr.calleeId >= ctx.scratch.spvFuncIds.size() ||
            ctx.scratch.spvFuncIds[hdr.calleeId] == 0u)) {
        return failExpr(ctx);
    }
    const FuncRecord& callee = ctx.pkg.func(hdr.calleeId);
    const uint32_t calleeLvStart = ctx.pkg.funcLocalVarStart(hdr.calleeId);
    const uint32_t calleeSpvFnId = ctx.scratch.spvFuncIds[hdr.calleeId];
    // SPIR-V requires %resultType == callee's return type even for StmtCall discarding a value.
    const uint32_t retSpvTy = ctx.needType(callee.retTypeId);
    if (FILAIR_UNLIKELY(ctx.failed())) {
        return { 0u, 0u, false };
    }
    const uint32_t childDepth = isExpr ? (exprDepth + 1u) : 0u;
    uint32_t resId = 0u;
    {
        const VecFrameGuard wordFrame(ctx.scratch.wordArgs);
        pushU32(ctx.scratch.wordArgs, retSpvTy);
        pushU32(ctx.scratch.wordArgs, 0u); // placeholder for resId
        pushU32(ctx.scratch.wordArgs, calleeSpvFnId);

        uint32_t ptrIdx = 0u;
        uint32_t valIdx = 0u;
        for (uint32_t p = 0u; p < callee.paramCount; ++p) {
            const LocalVarDecl& param = ctx.pkg.localVar(calleeLvStart + p);
            const uint8_t pf = param.flags;
            if (pf == uint8_t(LVF_PARAM_VAL)) {
                if (FILAIR_UNLIKELY(valIdx >= hdr.valCnt)) {
                    return failExpr(ctx);
                }
                ++valIdx;
                const ValRes arg = emitExpr(ctx, cur, childDepth);
                if (FILAIR_UNLIKELY(ctx.failed() || arg.uirTypeId != param.valueTypeId)) {
                    return failExpr(ctx);
                }
                pushU32(ctx.scratch.wordArgs, arg.spvId);
            } else if (pf >= uint8_t(LVF_PARAM_IN) && pf <= uint8_t(LVF_PARAM_INOUT)) {
                const uint32_t localIdx =
                        ctx.scratch.callGraph.callPtrArgs[hdr.ptrArgsBase + ptrIdx++];
                if (FILAIR_UNLIKELY(!ctx.isValidLocal(localIdx))) {
                    return failExpr(ctx);
                }
                pushU32(ctx.scratch.wordArgs, ctx.scratch.localVarIds[localIdx]);
            } else {
                const uint32_t raw =
                        ctx.scratch.callGraph.callPtrArgs[hdr.ptrArgsBase + ptrIdx++];
                const uint32_t id = raw >> 1u;
                const uint32_t argSpvId = ((raw & 1u) != 0u)
                        ? (ctx.isValidLocal(id) ? ctx.scratch.localVarIds[id] : 0u)
                        : (ctx.isValidGlobal(id) ? ctx.scratch.globalIds[id] : 0u);
                if (FILAIR_UNLIKELY(argSpvId == 0u)) {
                    return failExpr(ctx);
                }
                pushU32(ctx.scratch.wordArgs, argSpvId);
            }
        }

        resId = ctx.allocId();
        if (FILAIR_UNLIKELY(ctx.failed())) {
            return { 0u, 0u, false };
        }
        ctx.scratch.wordArgs[wordFrame.base + 1u] = resId;
        ctx.emitOp(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpFunctionCall,
                ctx.scratch.wordArgs.data() + wordFrame.base,
                uint32_t(ctx.scratch.wordArgs.size() - wordFrame.base));
    }
    const bool rel = callee.retTypeId != TYPE_VOID &&
            callee.retPrec() != PrecisionClass::High32 &&
            isRelaxedDecoratableType(ctx.pkg, callee.retTypeId);
    if (rel) {
        ctx.decorateRelaxed(resId);
    }
    return { resId, callee.retTypeId, rel };
}

ValRes emitExpr(SpvEmitCtx& ctx, BytecodeCursor& cur, uint32_t exprDepth) {
    if (FILAIR_UNLIKELY(ctx.failed() || cur.opP >= cur.opEnd ||
            exprDepth >= kMaxExprDepth || ++ctx.exprVisits > kMaxExprVisits)) {
        return failExpr(ctx);
    }
    const IrOp op = IrOp(*cur.opP++);
    switch (op) {
        case IrOp::ExprLocalLet: {
            const uint32_t dist = cur.readOpnd();
            const size_t nLets = ctx.scratch.letStack.size() / 2u;
            if (FILAIR_UNLIKELY(dist >= nLets)) {
                return failExpr(ctx);
            }
            const size_t slot = (nLets - 1u - dist) * 2u;
            const uint32_t spvId = ctx.scratch.letStack[slot];
            const uint32_t meta = ctx.scratch.letStack[slot + 1u];
            return { spvId, uint16_t(meta >> 1u), (meta & 1u) != 0u };
        }
        case IrOp::ExprConst: {
            const uint32_t raw = cur.readOpnd();
            const uint32_t cIdx32 = raw >> 1u;
            if (FILAIR_UNLIKELY(ctx.failed() || cIdx32 >= ctx.pkg.constCount() ||
                    !ctx.pkg.isConstPresent(uint16_t(cIdx32)))) {
                return failExpr(ctx);
            }
            const uint16_t cIdx = uint16_t(cIdx32);
            const bool isHalf = (raw & 1u) != 0u;
            const uint32_t cid = ctx.needConst(cIdx);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }
            return { cid, ctx.pkg.constant(cIdx).typeId, isHalf };
        }
        case IrOp::ExprLoadLocal:
        case IrOp::ExprLoadGlobal:
        case IrOp::ExprLoadChainLocal:
        case IrOp::ExprLoadChainGlobal: {
            const bool isLocal = (op == IrOp::ExprLoadLocal || op == IrOp::ExprLoadChainLocal);
            const bool isChain =
                    (op == IrOp::ExprLoadChainLocal || op == IrOp::ExprLoadChainGlobal);
            const uint32_t w0 = cur.readOpnd();
            const uint32_t w1 = isChain ? cur.readOpnd() : w0;
            const uint32_t idx = isChain ? w0 : (w0 >> 2u);
            if (FILAIR_UNLIKELY(ctx.failed() ||
                    (isLocal ? !ctx.isValidLocal(idx) : !ctx.isValidGlobal(idx)))) {
                return failExpr(ctx);
            }
            const bool rel = PrecisionClass(w1 & 3u) != PrecisionClass::High32;
            uint32_t ptrId = isLocal ? ctx.scratch.localVarIds[idx] : ctx.scratch.globalIds[idx];
            uint16_t resTy = 0u;
            if (isLocal) {
                const LocalVarDecl& lvd = ctx.pkg.localVar(ctx.fnLvStart + idx);
                if (FILAIR_UNLIKELY(isChain
                        ? !isChainLoadableLocalFlag(lvd.flags)
                        : !isReadableLocalFlag(lvd.flags))) {
                    return failExpr(ctx);
                }
                resTy = lvd.valueTypeId;
                if (!isChain && lvd.flags == uint8_t(LVF_PARAM_VAL)) {
                    return { ptrId, resTy, rel }; // SSA OpFunctionParameter directly — no OpLoad
                }
            } else {
                resTy = ctx.pkg.global(uint16_t(idx)).valueTypeId;
            }
            if (isChain) {
                const spv::StorageClass sc = isLocal ? spv::StorageClass::Function
                        : spv::StorageClass(ctx.pkg.global(uint16_t(idx)).storageClass);
                uint16_t finalTy = 0u;
                ptrId = emitAccessChain(ctx, ptrId, resTy, sc, w1 >> 2u, cur, finalTy, exprDepth);
                if (FILAIR_UNLIKELY(ctx.failed())) {
                    return { 0u, 0u, false };
                }
                resTy = finalTy;
            }
            return emitLoadAndDecorate(ctx, resTy, ptrId, rel);
        }
        case IrOp::ExprWidthCast: {
            (void)cur.readTag();
            return emitExpr(ctx, cur, exprDepth + 1u);
        }
        case IrOp::ExprConstruct: {
            const uint32_t rawTag = cur.readTag();
            const uint32_t resTy32 = rawTag >> 2u;
            const bool rel = PrecisionClass(rawTag & 3u) != PrecisionClass::High32;
            const uint32_t arity = cur.readOpnd();
            if (FILAIR_UNLIKELY(!ctx.isValidType(resTy32) || arity > 0xFFFFu - 3u ||
                    arity > size_t(cur.opEnd - cur.opP) ||
                    size_t(arity) + 3u > kMaxSpirvWords - ctx.totalEmittedWords)) {
                return failExpr(ctx);
            }
            const uint16_t resTy = uint16_t(resTy32);
            const TypeKind rk = TypeKind(ctx.pkg.type(resTy).kind);
            if (FILAIR_UNLIKELY((arity == 0u && rk != TypeKind::Struct) ||
                    (rk != TypeKind::Vector && rk != TypeKind::Matrix &&
                     rk != TypeKind::Array && rk != TypeKind::Struct))) {
                return failExpr(ctx);
            }
            const uint32_t resSpvTy = ctx.needType(resTy);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }
            uint32_t id = 0u;
            {
                VecFrameGuard frame(ctx.scratch.wordArgs);
                pushU32(ctx.scratch.wordArgs, resSpvTy);
                pushU32(ctx.scratch.wordArgs, 0u);
                for (uint32_t i = 0; i < arity; ++i) {
                    const ValRes arg = emitExpr(ctx, cur, exprDepth + 1u);
                    if (FILAIR_UNLIKELY(ctx.failed())) {
                        return { 0u, 0u, false };
                    }
                    pushU32(ctx.scratch.wordArgs, arg.spvId);
                }
                id = ctx.allocId();
                if (FILAIR_UNLIKELY(ctx.failed())) {
                    return { 0u, 0u, false };
                }
                ctx.scratch.wordArgs[frame.base + 1u] = id;
                ctx.emitOp(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpCompositeConstruct,
                        ctx.scratch.wordArgs.data() + frame.base,
                        uint32_t(ctx.scratch.wordArgs.size() - frame.base));
            }
            if (rel) {
                ctx.decorateRelaxed(id);
            }
            return { id, resTy, rel };
        }
        case IrOp::ExprExtract: {
            const uint32_t np = cur.readOpnd();
            const uint32_t numLit = np >> 2u;
            const bool rel = PrecisionClass(np & 3u) != PrecisionClass::High32;
            if (FILAIR_UNLIKELY(numLit == 0u || numLit > 8u)) {
                return failExpr(ctx);
            }
            uint32_t args[11];
            for (uint32_t i = 0; i < numLit; ++i) {
                args[3u + i] = cur.readOpnd();
            }
            const ValRes comp = emitExpr(ctx, cur, exprDepth + 1u);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }
            const uint16_t curTy = walkCompositeLitPath(ctx, comp.uirTypeId, &args[3], numLit);
            if (FILAIR_UNLIKELY(curTy == TYPE_VOID)) {
                return failExpr(ctx);
            }
            args[0] = ctx.needType(curTy);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }
            const uint32_t id = ctx.allocId();
            args[1] = id;
            args[2] = comp.spvId;
            ctx.emitOp(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpCompositeExtract, args, 3u + numLit);
            if (rel) {
                ctx.decorateRelaxed(id);
            }
            return { id, curTy, rel };
        }
        case IrOp::ExprInsert: {
            const uint32_t rawTag = cur.readTag();
            const uint32_t resTy32 = rawTag >> 2u;
            const bool rel = PrecisionClass(rawTag & 3u) != PrecisionClass::High32;
            const uint32_t numLit = cur.readOpnd();
            if (FILAIR_UNLIKELY(!ctx.isValidType(resTy32) || numLit == 0u || numLit > 8u)) {
                return failExpr(ctx);
            }
            const uint16_t resTy = uint16_t(resTy32);
            uint32_t args[12];
            args[0] = ctx.needType(resTy);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }
            for (uint32_t i = 0; i < numLit; ++i) {
                args[4u + i] = cur.readOpnd();
            }
            if (FILAIR_UNLIKELY(ctx.failed() ||
                    walkCompositeLitPath(ctx, resTy, &args[4], numLit) == TYPE_VOID)) {
                return failExpr(ctx);
            }
            const ValRes val = emitExpr(ctx, cur, exprDepth + 1u);
            const ValRes comp = emitExpr(ctx, cur, exprDepth + 1u);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }
            const uint32_t id = ctx.allocId();
            args[1] = id;
            args[2] = val.spvId;
            args[3] = comp.spvId;
            ctx.emitOp(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpCompositeInsert, args, 4u + numLit);
            if (rel) {
                ctx.decorateRelaxed(id);
            }
            return { id, resTy, rel };
        }
        case IrOp::ExprSwizzle: {
            const uint32_t lf = cur.readOpnd();
            const uint8_t maskLen = uint8_t(lf & 0x07u);
            const bool rel = PrecisionClass((lf >> 3u) & 3u) != PrecisionClass::High32;
            const bool sameVec = (lf & 0x20u) != 0u;
            if (FILAIR_UNLIKELY(maskLen == 0u || maskLen > 4u)) {
                return failExpr(ctx);
            }
            uint32_t args[8];
            if (sameVec) {
                const uint32_t packed = cur.readOpnd();
                for (uint32_t i = 0; i < maskLen; ++i) {
                    args[4u + i] = (packed >> (i * 2u)) & 3u;
                }
            } else {
                for (uint32_t i = 0; i < maskLen; ++i) {
                    args[4u + i] = cur.readOpnd();
                }
            }
            const ValRes v1 = emitExpr(ctx, cur, exprDepth + 1u);
            const ValRes v2 = sameVec ? v1 : emitExpr(ctx, cur, exprDepth + 1u);
            uint16_t elemTy = TYPE_VOID;
            uint32_t v1Len = 0u;
            if (FILAIR_UNLIKELY(ctx.failed() || !validateSwizzle(ctx.pkg, v1.uirTypeId,
                    v2.uirTypeId, sameVec, &args[4], maskLen, &elemTy, &v1Len))) {
                return failExpr(ctx);
            }
            const uint16_t canonElem = (elemTy >= kBuiltinTypeCount)
                    ? canonicalAliasTypeId(ctx.pkg, ctx.pkg.type(elemTy)) : elemTy;
            if (FILAIR_UNLIKELY(maskLen > 1u && !isVectorScalarType(canonElem))) {
                return failExpr(ctx);
            }
            const uint16_t resTy = (maskLen == 1u) ? elemTy : makeVectorType(canonElem, maskLen);
            args[0] = ctx.needType(resTy);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }
            const uint32_t id = ctx.allocId();
            if (maskLen == 1u) {
                const uint32_t m = args[4];
                if (m == 0xFFFFFFFFu) {
                    ctx.emit2(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpUndef, args[0], id);
                } else {
                    const bool inV1 = (m < v1Len);
                    ctx.emit4(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpCompositeExtract,
                            args[0], id, inV1 ? v1.spvId : v2.spvId,
                            inV1 ? m : (m - v1Len));
                }
            } else {
                args[1] = id;
                args[2] = v1.spvId;
                args[3] = v2.spvId;
                ctx.emitOp(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpVectorShuffle, args,
                        4u + uint32_t(maskLen));
            }
            if (rel) {
                ctx.decorateRelaxed(id);
            }
            return { id, resTy, rel };
        }
        case IrOp::ExprVecDynExtract: {
            const bool rel = PrecisionClass(cur.readOpnd() & 3u) != PrecisionClass::High32;
            const ValRes v = emitExpr(ctx, cur, exprDepth + 1u);
            const ValRes idx = emitExpr(ctx, cur, exprDepth + 1u);
            if (FILAIR_UNLIKELY(ctx.failed() || !ctx.isValidType(v.uirTypeId) ||
                    TypeKind(ctx.pkg.type(v.uirTypeId).kind) != TypeKind::Vector)) {
                return failExpr(ctx);
            }
            const uint16_t resTy = ctx.pkg.type(v.uirTypeId).subTypeId;
            const uint32_t spvTy = ctx.needType(resTy);
            const uint32_t id = ctx.allocId();
            ctx.emit4(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpVectorExtractDynamic,
                    spvTy, id, v.spvId, idx.spvId);
            if (rel) {
                ctx.decorateRelaxed(id);
            }
            return { id, resTy, rel };
        }
        case IrOp::ExprVecDynInsert: {
            const bool rel = PrecisionClass(cur.readOpnd() & 3u) != PrecisionClass::High32;
            const ValRes v = emitExpr(ctx, cur, exprDepth + 1u);
            const ValRes val = emitExpr(ctx, cur, exprDepth + 1u);
            const ValRes idx = emitExpr(ctx, cur, exprDepth + 1u);
            if (FILAIR_UNLIKELY(ctx.failed() || !ctx.isValidType(v.uirTypeId) ||
                    TypeKind(ctx.pkg.type(v.uirTypeId).kind) != TypeKind::Vector)) {
                return failExpr(ctx);
            }
            const uint16_t resTy = v.uirTypeId;
            const uint32_t spvTy = ctx.needType(resTy);
            const uint32_t id = ctx.allocId();
            ctx.emit5(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpVectorInsertDynamic,
                    spvTy, id, v.spvId, val.spvId, idx.spvId);
            if (rel) {
                ctx.decorateRelaxed(id);
            }
            return { id, resTy, rel };
        }
        case IrOp::ExprSpvUnary: {
            const uint32_t rawOp = cur.readOpnd();
            const uint32_t uOp = rawOp >> 2u;
            bool rel = PrecisionClass(rawOp & 3u) != PrecisionClass::High32;
            if (FILAIR_UNLIKELY(uOp >= UOP_COUNT)) {
                return failExpr(ctx);
            }
            if (uOp >= UOP_DPDX_FINE && uOp <= UOP_FWIDTH_COARSE) {
                ctx.capBits |= CAP_DERIV_CONTROL;
            }
            uint16_t resTy = 0u;
            const bool tagged = opNeedsExplicitTag(IrOp::ExprSpvUnary, uOp);
            if (tagged) {
                const uint32_t rawTag = cur.readTag();
                const uint32_t resTy32 = rawTag >> 2u;
                if (FILAIR_UNLIKELY(!ctx.isValidType(resTy32))) {
                    return failExpr(ctx);
                }
                resTy = uint16_t(resTy32);
                rel = PrecisionClass(rawTag & 3u) != PrecisionClass::High32;
            }
            const ValRes a = emitExpr(ctx, cur, exprDepth + 1u);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }
            if (!tagged) {
                if (FILAIR_UNLIKELY(!ctx.isValidType(a.uirTypeId))) {
                    return failExpr(ctx);
                }
                if (uOp == UOP_ANY || uOp == UOP_ALL) {
                    resTy = TYPE_BOOL;
                } else if (uOp == UOP_IS_NAN || uOp == UOP_IS_INF) {
                    resTy = makeBoolLikeType(ctx.pkg, a.uirTypeId);
                } else if (uOp == UOP_TRANSPOSE) {
                    const TypeRecord& atr = ctx.pkg.type(a.uirTypeId);
                    if (FILAIR_UNLIKELY(TypeKind(atr.kind) != TypeKind::Matrix ||
                            atr.rowsOrFmt < 2u || atr.rowsOrFmt > 4u ||
                            atr.widthOrDim < 2u || atr.widthOrDim > 4u)) {
                        return failExpr(ctx);
                    }
                    resTy = makeTransposedMatType(atr);
                } else {
                    resTy = a.uirTypeId;
                }
            }
            const spv::Op spvOp = spv::Op(kUnaryOpTable[uOp].spvOp);
            const uint32_t spvTy = ctx.needType(resTy);
            const uint32_t id = ctx.allocId();
            ctx.emit3(ctx.scratch.sec[SPV_SEC_FN_BODY], spvOp, spvTy, id, a.spvId);
            if (rel && !isBoolOrBVec(resTy)) {
                ctx.decorateRelaxed(id);
            }
            return { id, resTy, rel };
        }
        case IrOp::ExprSpvBinary: {
            const uint32_t rawOp = cur.readOpnd();
            const uint32_t bOp = rawOp >> 2u;
            bool rel = PrecisionClass(rawOp & 3u) != PrecisionClass::High32;
            if (FILAIR_UNLIKELY(bOp >= BOP_COUNT)) {
                return failExpr(ctx);
            }
            uint16_t resTy = 0u;
            const bool tagged = opNeedsExplicitTag(IrOp::ExprSpvBinary, bOp);
            if (tagged) {
                const uint32_t rawTag = cur.readTag();
                const uint32_t resTy32 = rawTag >> 2u;
                if (FILAIR_UNLIKELY(!ctx.isValidType(resTy32))) {
                    return failExpr(ctx);
                }
                resTy = uint16_t(resTy32);
                rel = PrecisionClass(rawTag & 3u) != PrecisionClass::High32;
            }
            const ValRes a = emitExpr(ctx, cur, exprDepth + 1u);
            const ValRes b = emitExpr(ctx, cur, exprDepth + 1u);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }
            if (!tagged) {
                if (FILAIR_UNLIKELY(!ctx.isValidType(a.uirTypeId))) {
                    return failExpr(ctx);
                }
                if (kBinaryOpTable[bOp].flags & BOF_CMP) {
                    resTy = makeBoolLikeType(ctx.pkg, a.uirTypeId);
                } else if (bOp == BOP_DOT || bOp == BOP_MAT_TIMES_V) {
                    const TypeRecord& atr = ctx.pkg.type(a.uirTypeId);
                    const TypeKind wantKind = (bOp == BOP_DOT)
                            ? TypeKind::Vector : TypeKind::Matrix;
                    if (FILAIR_UNLIKELY(TypeKind(atr.kind) != wantKind)) {
                        return failExpr(ctx);
                    }
                    resTy = atr.subTypeId;
                } else {
                    resTy = a.uirTypeId;
                }
            }
            const spv::Op spvOp = spv::Op(kBinaryOpTable[bOp].spvOp);
            const uint32_t spvTy = ctx.needType(resTy);
            const uint32_t id = ctx.allocId();
            ctx.emit4(ctx.scratch.sec[SPV_SEC_FN_BODY], spvOp, spvTy, id, a.spvId, b.spvId);
            if (rel && !isBoolOrBVec(resTy)) {
                ctx.decorateRelaxed(id);
            }
            return { id, resTy, rel };
        }
        case IrOp::ExprSelect: {
            const uint32_t rawTag = cur.readTag();
            const uint32_t resTy32 = rawTag >> 2u;
            const bool rel = PrecisionClass(rawTag & 3u) != PrecisionClass::High32;
            if (FILAIR_UNLIKELY(!ctx.isValidType(resTy32))) {
                return failExpr(ctx);
            }
            const uint16_t resTy = uint16_t(resTy32);

            bool constCond = false;
            if (tryEvalConstBool(ctx, cur, constCond)) {
                if (constCond) {
                    const ValRes t = emitExpr(ctx, cur, exprDepth + 1u);
                    skipExprSubtree(cur.opP, cur.opEnd, cur.tagP, cur.tagEnd,
                            cur.opndP, cur.opndEnd);
                    return t;
                }
                skipExprSubtree(cur.opP, cur.opEnd, cur.tagP, cur.tagEnd,
                        cur.opndP, cur.opndEnd);
                return emitExpr(ctx, cur, exprDepth + 1u);
            }

            const ValRes c = emitExpr(ctx, cur, exprDepth + 1u);
            const ValRes t = emitExpr(ctx, cur, exprDepth + 1u);
            const ValRes f = emitExpr(ctx, cur, exprDepth + 1u);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }
            const TypeRecord* const ctr = tryGetType(ctx.pkg, c.uirTypeId);
            if (FILAIR_UNLIKELY(ctr == nullptr)) {
                return failExpr(ctx);
            }
            uint32_t condId = c.spvId;
            const TypeRecord& rtr = ctx.pkg.type(resTy);
            if (TypeKind(ctr->kind) == TypeKind::Bool) {
                if (TypeKind(rtr.kind) == TypeKind::Vector) {
                    if (FILAIR_UNLIKELY(rtr.widthOrDim < 2u || rtr.widthOrDim > 4u)) {
                        return failExpr(ctx);
                    }
                    const uint32_t bvecSpv = ctx.needType(makeVectorType(TYPE_BOOL, rtr.widthOrDim));
                    const uint32_t splatId = ctx.allocId();
                    const uint32_t splatArgs[6] = {
                        bvecSpv, splatId, condId, condId, condId, condId
                    };
                    ctx.emitOp(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpCompositeConstruct,
                            splatArgs, 2u + uint32_t(rtr.widthOrDim));
                    condId = splatId;
                }
            } else if (FILAIR_UNLIKELY(TypeKind(ctr->kind) != TypeKind::Vector ||
                    TypeKind(rtr.kind) != TypeKind::Vector ||
                    ctr->widthOrDim != rtr.widthOrDim ||
                    TypeKind(ctx.pkg.type(ctr->subTypeId).kind) != TypeKind::Bool)) {
                return failExpr(ctx);
            }
            const uint32_t spvTy = ctx.needType(resTy);
            const uint32_t id = ctx.allocId();
            ctx.emit5(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpSelect, spvTy, id, condId, t.spvId,
                    f.spvId);
            if (rel && !isBoolOrBVec(resTy)) {
                ctx.decorateRelaxed(id);
            }
            return { id, resTy, rel };
        }
        case IrOp::ExprExtInst: {
            const uint32_t rawOp = cur.readOpnd();
            const uint32_t eOp = rawOp >> 2u;
            bool rel = PrecisionClass(rawOp & 3u) != PrecisionClass::High32;
            if (FILAIR_UNLIKELY(eOp >= EOP_COUNT)) {
                return failExpr(ctx);
            }
            uint16_t resTy = 0u;
            const bool tagged = opNeedsExplicitTag(IrOp::ExprExtInst, eOp);
            if (tagged) {
                const uint32_t rawTag = cur.readTag();
                const uint32_t resTy32 = rawTag >> 2u;
                if (FILAIR_UNLIKELY(!ctx.isValidType(resTy32))) {
                    return failExpr(ctx);
                }
                resTy = uint16_t(resTy32);
                rel = PrecisionClass(rawTag & 3u) != PrecisionClass::High32;
            }
            const ExtOpInfo& info = kExtOpTable[eOp];
            const uint32_t arity = info.arity;
            if (FILAIR_UNLIKELY(arity > 4u || (arity == 0u && !tagged &&
                    ExtRetRule(info.retRule) == ER_SAME))) {
                return failExpr(ctx);
            }
            uint32_t args[8];
            ValRes ch[4];
            for (uint32_t i = 0; i < arity; ++i) {
                ch[i] = emitExpr(ctx, cur, exprDepth + 1u);
                if (FILAIR_UNLIKELY(ctx.failed())) {
                    return { 0u, 0u, false };
                }
                args[4u + i] = ch[i].spvId;
            }
            if (!tagged) {
                switch (ExtRetRule(info.retRule)) {
                    case ER_FLOAT: resTy = TYPE_FLOAT; break;
                    case ER_UINT:  resTy = TYPE_UINT;  break;
                    case ER_VEC2:  resTy = TYPE_VEC2;  break;
                    case ER_VEC4:  resTy = TYPE_VEC4;  break;
                    default:       resTy = ch[0].uirTypeId; break;
                }
            }
            args[0] = ctx.needType(resTy);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }
            const uint32_t id = ctx.allocId();
            args[1] = id;
            args[2] = ctx.extInstImportId;
            args[3] = info.glsl450Op;
            ctx.emitOp(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpExtInst, args, 4u + arity);
            if (rel) {
                ctx.decorateRelaxed(id);
            }
            return { id, resTy, rel };
        }
        case IrOp::ExprTexOp: {
            const uint32_t rawTag = cur.readTag();
            const uint32_t resTy32 = rawTag >> 2u;
            const bool rel = PrecisionClass(rawTag & 3u) != PrecisionClass::High32;
            const uint32_t rawSpvOp = cur.readOpnd();
            const uint32_t mask = cur.readOpnd();
            const uint32_t sampGlob = cur.readOpnd();
            const uint32_t imgUirTy32 = cur.readOpnd();
            const uint32_t extraCount = cur.readOpnd();

            if (FILAIR_UNLIKELY(ctx.failed() || !ctx.isValidType(resTy32) ||
                    rawSpvOp < uint32_t(spv::Op::OpImageSampleImplicitLod) ||
                    rawSpvOp > uint32_t(spv::Op::OpImageRead) ||
                    (mask & ~0xFFu) != 0u || extraCount > 8u ||
                    (rawSpvOp <= uint32_t(spv::Op::OpImageSampleProjDrefExplicitLod) &&
                            (rawSpvOp & 1u) == 0u &&
                            (mask & (uint32_t(spv::ImageOperandsMask::Lod) |
                                     uint32_t(spv::ImageOperandsMask::Grad))) == 0u))) {
                return failExpr(ctx);
            }
            uint32_t expectedExtras = 0u;
            for (uint32_t bit = 1u; bit <= 0x80u; bit <<= 1u) {
                if ((mask & bit) != 0u) {
                    expectedExtras += (bit == uint32_t(spv::ImageOperandsMask::Grad)) ? 2u : 1u;
                }
            }
            if (FILAIR_UNLIKELY(extraCount != expectedExtras)) {
                return failExpr(ctx);
            }
            const uint16_t resTy = uint16_t(resTy32);
            const spv::Op spvOp = spv::Op(rawSpvOp);
            if (FILAIR_UNLIKELY(spvOp == spv::Op::OpImageRead && sampGlob >= kSamplerParamFlag)) {
                return failExpr(ctx);
            }
            const bool takesRawImg =
                    (spvOp == spv::Op::OpImageFetch || spvOp == spv::Op::OpImageRead);
            const uint32_t targetImgOrSampId =
                    loadTexOrImg(ctx, sampGlob, imgUirTy32, takesRawImg, true);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }

            const ValRes coord = emitExpr(ctx, cur, exprDepth + 1u);
            const bool hasDrefOrComp = texOpHasDrefOrGather(rawSpvOp);
            uint32_t drefOrCompId = 0u;
            if (hasDrefOrComp) {
                drefOrCompId = emitExpr(ctx, cur, exprDepth + 1u).spvId;
            }
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }

            // Adreno workaround (b): strip Bias/ConstOffset/Offset strictly on non-explicit-LOD
            const bool stripBiasOff = ctx.opts.stripTextureBiasOffset &&
                    isImplicitLodTexOp(uint32_t(spvOp));
            uint32_t emitMask = mask;
            uint32_t keptExtras[8];
            uint32_t keptCount = 0u;
            if (!stripBiasOff) {
                for (uint32_t i = 0; i < extraCount; ++i) {
                    const ValRes ex = emitExpr(ctx, cur, exprDepth + 1u);
                    if (FILAIR_UNLIKELY(ctx.failed())) {
                        return { 0u, 0u, false };
                    }
                    keptExtras[keptCount++] = ex.spvId;
                }
            } else {
                const uint32_t stripBits = uint32_t(spv::ImageOperandsMask::Bias) |
                        uint32_t(spv::ImageOperandsMask::ConstOffset) |
                        uint32_t(spv::ImageOperandsMask::Offset);
                uint32_t consumed = 0u;
                for (uint32_t bit = 1u; bit <= 0x80u && consumed < extraCount; bit <<= 1u) {
                    if ((mask & bit) == 0u) {
                        continue;
                    }
                    const uint32_t nIds =
                            (bit == uint32_t(spv::ImageOperandsMask::Grad)) ? 2u : 1u;
                    if (bit & stripBits) {
                        emitMask &= ~bit;
                        for (uint32_t k = 0; k < nIds && consumed < extraCount; ++k) {
                            skipExprSubtree(cur.opP, cur.opEnd, cur.tagP, cur.tagEnd,
                                    cur.opndP, cur.opndEnd);
                            consumed++;
                        }
                    } else {
                        for (uint32_t k = 0; k < nIds && consumed < extraCount; ++k) {
                            const ValRes ex = emitExpr(ctx, cur, exprDepth + 1u);
                            if (FILAIR_UNLIKELY(ctx.failed())) {
                                return { 0u, 0u, false };
                            }
                            keptExtras[keptCount++] = ex.spvId;
                            consumed++;
                        }
                    }
                }
            }

            uint32_t args[16];
            uint32_t nArgs = 0u;
            args[nArgs++] = ctx.needType(resTy);
            const uint32_t id = ctx.allocId();
            args[nArgs++] = id;
            args[nArgs++] = targetImgOrSampId;
            args[nArgs++] = coord.spvId;
            if (hasDrefOrComp) {
                args[nArgs++] = drefOrCompId;
            }
            if (emitMask != 0u) {
                if ((emitMask & uint32_t(spv::ImageOperandsMask::MinLod)) != 0u) {
                    ctx.capBits |= CAP_MIN_LOD;
                }
                if ((emitMask & (uint32_t(spv::ImageOperandsMask::Offset) |
                        uint32_t(spv::ImageOperandsMask::ConstOffsets))) != 0u) {
                    ctx.capBits |= CAP_IMAGE_GATHER_EXT;
                }
                args[nArgs++] = emitMask;
                for (uint32_t i = 0; i < keptCount; ++i) {
                    args[nArgs++] = keptExtras[i];
                }
            }
            ctx.emitOp(ctx.scratch.sec[SPV_SEC_FN_BODY], spvOp, args, nArgs);
            if (rel) {
                ctx.decorateRelaxed(id);
            }
            return { id, resTy, rel };
        }
        case IrOp::ExprImageQuery: {
            ctx.capBits |= CAP_IMAGE_QUERY;
            const uint32_t rawTag = cur.readTag();
            const uint32_t resTy32 = rawTag >> 2u;
            const bool rel = PrecisionClass(rawTag & 3u) != PrecisionClass::High32;
            const uint32_t rawQOp = cur.readOpnd();
            const uint32_t sampGlob = cur.readOpnd();
            const uint32_t imgUirTy32 = cur.readOpnd();
            const uint32_t hasLod = cur.readOpnd();

            if (FILAIR_UNLIKELY(ctx.failed() || !ctx.isValidType(resTy32) ||
                    rawQOp < uint32_t(spv::Op::OpImageQuerySizeLod) ||
                    rawQOp > uint32_t(spv::Op::OpImageQuerySamples))) {
                return failExpr(ctx);
            }
            const uint16_t resTy = uint16_t(resTy32);
            const spv::Op qOp = spv::Op(rawQOp);
            const bool wantArg = (qOp == spv::Op::OpImageQuerySizeLod ||
                    qOp == spv::Op::OpImageQueryLod);
            if (FILAIR_UNLIKELY(hasLod != uint32_t(wantArg))) {
                return failExpr(ctx);
            }
            const uint32_t imgId = loadTexOrImg(
                    ctx, sampGlob, imgUirTy32, qOp != spv::Op::OpImageQueryLod, false);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return { 0u, 0u, false };
            }

            uint32_t id = 0u;
            if (hasLod != 0u) {
                const ValRes lod = emitExpr(ctx, cur, exprDepth + 1u);
                if (FILAIR_UNLIKELY(ctx.failed())) {
                    return { 0u, 0u, false };
                }
                const uint32_t spvTy = ctx.needType(resTy);
                id = ctx.allocId();
                ctx.emit4(ctx.scratch.sec[SPV_SEC_FN_BODY], qOp, spvTy, id, imgId, lod.spvId);
            } else {
                const uint32_t spvTy = ctx.needType(resTy);
                id = ctx.allocId();
                ctx.emit3(ctx.scratch.sec[SPV_SEC_FN_BODY], qOp, spvTy, id, imgId);
            }
            if (rel) {
                ctx.decorateRelaxed(id);
            }
            return { id, resTy, rel };
        }
        case IrOp::ExprClipSpaceFixup: {
            (void)cur.readOpnd();
            (void)cur.readOpnd();
            const ValRes pos = emitExpr(ctx, cur, exprDepth + 1u);
            if (FILAIR_UNLIKELY(ctx.failed() || !ctx.isValidType(pos.uirTypeId))) {
                return failExpr(ctx);
            }
            const TypeRecord& ptr = ctx.pkg.type(pos.uirTypeId);
            if (FILAIR_UNLIKELY(TypeKind(ptr.kind) != TypeKind::Vector || ptr.widthOrDim != 4u ||
                    TypeKind(ctx.pkg.type(ptr.subTypeId).kind) != TypeKind::Float)) {
                return failExpr(ctx);
            }
            const uint32_t f32Spv = ctx.needType(TYPE_FLOAT);
            const uint32_t vec4Spv = ctx.needType(TYPE_VEC4);
            const uint32_t yId = ctx.allocId();
            ctx.emit4(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpCompositeExtract, f32Spv, yId,
                    pos.spvId, 1u);
            const uint32_t negYId = ctx.allocId();
            ctx.emit3(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpFNegate, f32Spv, negYId, yId);
            const uint32_t resId = ctx.allocId();
            ctx.emit5(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpCompositeInsert, vec4Spv, resId,
                    negYId, pos.spvId, 1u);
            return { resId, TYPE_VEC4, false };
        }
        case IrOp::ExprCall:
            return emitCall(ctx, cur, /*isExpr=*/true, exprDepth);
        default:
            return failExpr(ctx);
    }
}

void emitBlock(SpvEmitCtx& ctx, uint32_t blockId, uint32_t blockDepth);

void emitLabeledSubBlock(SpvEmitCtx& ctx, uint32_t lblId, uint32_t bPlus1,
        uint32_t mergeLbl, uint32_t blockDepth) {
    ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpLabel, lblId);
    ctx.blockTerminated = false;
    if (bPlus1 != 0u) {
        emitBlock(ctx, bPlus1 - 1u, blockDepth + 1u);
    }
    if (!ctx.blockTerminated && !ctx.failed()) {
        ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpBranch, mergeLbl);
    }
}

void emitBlock(SpvEmitCtx& ctx, uint32_t blockId, uint32_t blockDepth) {
    if (FILAIR_UNLIKELY(ctx.failed() || blockId >= ctx.blockCount ||
            blockDepth >= kMaxBlockDepth || ++ctx.blockVisits > kMaxBlockVisits)) {
        ctx.fail();
        return;
    }

    const UirPackageView::BlockView bv = ctx.pkg.block(blockId);
    BytecodeCursor cur = {
        bv.opPtr, bv.opPtr + bv.opCount,
        bv.tagPtr, bv.tagEnd,
        bv.opndPtr, bv.opndEnd,
        ctx.overflowed,
    };

    const VecFrameGuard letGuard(ctx.scratch.letStack);
    const uint8_t* prevOpP = cur.opP;
    const uint8_t* prevTagP = cur.tagP;
    const uint8_t* prevOpndP = cur.opndP;
    auto chargeCursor = [&]() noexcept -> bool {
        const size_t dOp = size_t(cur.opP - prevOpP);
        const size_t dTag = size_t(cur.tagP - prevTagP);
        const size_t dOpnd = size_t(cur.opndP - prevOpndP);
        prevOpP = cur.opP;
        prevTagP = cur.tagP;
        prevOpndP = cur.opndP;
        return ctx.chargeBytecodeBytes(dOp) &&
                ctx.chargeBytecodeBytes(dTag) &&
                ctx.chargeBytecodeBytes(dOpnd);
    };

    while (cur.opP < cur.opEnd && !ctx.blockTerminated && !ctx.failed()) {
        if (FILAIR_UNLIKELY(++ctx.stmtVisits > kMaxStmtVisits)) {
            ctx.fail();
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
                if (FILAIR_UNLIKELY(ctx.failed() ||
                        (isLoc ? !ctx.isValidLocal(idx) : !ctx.isValidGlobal(idx)))) {
                    ctx.fail();
                    break;
                }
                uint32_t ptrId = isLoc ? ctx.scratch.localVarIds[idx] : ctx.scratch.globalIds[idx];
                uint16_t baseTy = 0u;
                if (isLoc) {
                    const LocalVarDecl& lvd = ctx.pkg.localVar(ctx.fnLvStart + idx);
                    if (FILAIR_UNLIKELY(!isWritableLocalFlag(lvd.flags))) {
                        ctx.fail();
                        break;
                    }
                    baseTy = lvd.valueTypeId;
                } else {
                    baseTy = ctx.pkg.global(uint16_t(idx)).valueTypeId;
                }
                if (isChain) {
                    const spv::StorageClass sc = isLoc ? spv::StorageClass::Function
                            : spv::StorageClass(ctx.pkg.global(uint16_t(idx)).storageClass);
                    uint16_t finalTy = 0u;
                    ptrId = emitAccessChain(ctx, ptrId, baseTy, sc, numIdx, cur, finalTy, 0u);
                }
                const ValRes val = emitExpr(ctx, cur, 0u);
                if (!ctx.failed()) {
                    ctx.emit2(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpStore, ptrId, val.spvId);
                }
                break;
            }
            case IrOp::StmtLet: {
                const ValRes rhs = emitExpr(ctx, cur, 0u);
                if (!ctx.failed()) {
                    pushU32(ctx.scratch.letStack, rhs.spvId);
                    pushU32(ctx.scratch.letStack,
                            (uint32_t(rhs.uirTypeId) << 1u) | (rhs.relaxed ? 1u : 0u));
                }
                break;
            }
            case IrOp::StmtIfElse: {
                const uint32_t thenBPlus1 = cur.readOpnd();
                const uint32_t elseBPlus1 = cur.readOpnd();

                bool constCond = false;
                if (tryEvalConstBool(ctx, cur, constCond)) {
                    if (FILAIR_UNLIKELY(!chargeCursor())) {
                        break;
                    }
                    const uint32_t chosen = constCond ? thenBPlus1 : elseBPlus1;
                    if (chosen != 0u) {
                        emitBlock(ctx, chosen - 1u, blockDepth + 1u);
                    }
                    break;
                }

                const ValRes cond = emitExpr(ctx, cur, 0u);
                const TypeRecord* const condTr = tryGetType(ctx.pkg, cond.uirTypeId);
                if (FILAIR_UNLIKELY(ctx.failed() || !chargeCursor() ||
                        condTr == nullptr || TypeKind(condTr->kind) != TypeKind::Bool)) {
                    ctx.fail();
                    break;
                }
                const uint32_t thenLbl = thenBPlus1 ? ctx.allocId() : 0u;
                const uint32_t elseLbl = elseBPlus1 ? ctx.allocId() : 0u;
                const uint32_t mergeLbl = ctx.allocId();

                ctx.emit2(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpSelectionMerge, mergeLbl, 0u);
                ctx.emit3(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpBranchConditional, cond.spvId,
                        thenBPlus1 ? thenLbl : mergeLbl,
                        elseBPlus1 ? elseLbl : mergeLbl);

                if (thenBPlus1 != 0u && !ctx.failed()) {
                    emitLabeledSubBlock(ctx, thenLbl, thenBPlus1, mergeLbl, blockDepth);
                }
                if (elseBPlus1 != 0u && !ctx.failed()) {
                    emitLabeledSubBlock(ctx, elseLbl, elseBPlus1, mergeLbl, blockDepth);
                }
                if (!ctx.failed()) {
                    ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpLabel, mergeLbl);
                    ctx.blockTerminated = false;
                }
                break;
            }
            case IrOp::StmtSwitch: {
                const uint32_t defBPlus1 = cur.readOpnd();
                const uint32_t caseCount = cur.readOpnd();
                if (FILAIR_UNLIKELY(caseCount > (0xFFFFu - 3u) / 2u ||
                        caseCount > size_t(cur.opndEnd - cur.opndP) / 2u ||
                        3u + size_t(caseCount) * 2u > kMaxSpirvWords - ctx.totalEmittedWords)) {
                    ctx.fail();
                    break;
                }

                VecFrameGuard caseFrame(ctx.scratch.switchCases);
                for (uint32_t i = 0; i < caseCount; ++i) {
                    const int32_t val = cur.readOpndS();
                    const uint32_t bPlus1 = cur.readOpnd();
                    pushU32(ctx.scratch.switchCases, uint32_t(val));
                    pushU32(ctx.scratch.switchCases, bPlus1);
                    pushU32(ctx.scratch.switchCases, 0u);
                }

                const ValRes sel = emitExpr(ctx, cur, 0u);
                const TypeRecord* const selTr = tryGetType(ctx.pkg, sel.uirTypeId);
                if (FILAIR_UNLIKELY(ctx.failed() || !chargeCursor() || selTr == nullptr ||
                        (TypeKind(selTr->kind) != TypeKind::Int &&
                         TypeKind(selTr->kind) != TypeKind::UInt))) {
                    ctx.fail();
                    break;
                }

                const uint32_t mergeLbl = ctx.allocId();
                const uint32_t defLbl = ctx.allocId();
                for (uint32_t i = 0; i < caseCount; ++i) {
                    ctx.scratch.switchCases[caseFrame.base + size_t(i) * 3u + 2u] = ctx.allocId();
                }
                if (FILAIR_UNLIKELY(ctx.failed())) {
                    break;
                }

                ctx.emit2(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpSelectionMerge,
                        mergeLbl, 0u);
                {
                    VecFrameGuard swFrame(ctx.scratch.wordArgs);
                    pushU32(ctx.scratch.wordArgs, sel.spvId);
                    pushU32(ctx.scratch.wordArgs, defLbl);
                    for (uint32_t i = 0; i < caseCount; ++i) {
                        const size_t off = caseFrame.base + size_t(i) * 3u;
                        pushU32(ctx.scratch.wordArgs, ctx.scratch.switchCases[off]);
                        pushU32(ctx.scratch.wordArgs, ctx.scratch.switchCases[off + 2u]);
                    }
                    ctx.emitOp(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpSwitch,
                            ctx.scratch.wordArgs.data() + swFrame.base,
                            uint32_t(ctx.scratch.wordArgs.size() - swFrame.base));
                }
                if (FILAIR_UNLIKELY(ctx.failed())) {
                    break;
                }

                {
                    VecFrameGuard breakGuard(ctx.scratch.breakTargetStack);
                    pushU32(ctx.scratch.breakTargetStack, mergeLbl);
                    for (uint32_t i = 0; i < caseCount && !ctx.failed(); ++i) {
                        const size_t off = caseFrame.base + size_t(i) * 3u;
                        emitLabeledSubBlock(ctx, ctx.scratch.switchCases[off + 2u],
                                ctx.scratch.switchCases[off + 1u], mergeLbl, blockDepth);
                    }
                    while (ctx.scratch.switchCases.size() > caseFrame.base) {
                        ctx.scratch.switchCases.pop_back();
                    }
                    if (!ctx.failed()) {
                        emitLabeledSubBlock(ctx, defLbl, defBPlus1, mergeLbl, blockDepth);
                    }
                }

                if (!ctx.failed()) {
                    ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpLabel, mergeLbl);
                    ctx.blockTerminated = false;
                }
                break;
            }
            case IrOp::StmtLoop: {
                const uint32_t bodyB = cur.readOpnd();
                const uint32_t contBPlus1 = cur.readOpnd();
                (void)cur.readOpnd();
                if (FILAIR_UNLIKELY(!chargeCursor())) {
                    break;
                }

                const uint32_t hdrLbl = ctx.allocId();
                const uint32_t bodyLbl = ctx.allocId();
                const uint32_t contLbl = ctx.allocId();
                const uint32_t mergeLbl = ctx.allocId();

                ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpBranch, hdrLbl);
                ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpLabel, hdrLbl);
                ctx.emit3(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpLoopMerge, mergeLbl, contLbl, 0u);
                ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpBranch, bodyLbl);

                ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpLabel, bodyLbl);
                ctx.blockTerminated = false;
                {
                    VecFrameGuard breakGuard(ctx.scratch.breakTargetStack);
                    VecFrameGuard contGuard(ctx.scratch.continueTargetStack);
                    pushU32(ctx.scratch.breakTargetStack, mergeLbl);
                    pushU32(ctx.scratch.continueTargetStack, contLbl);
                    emitBlock(ctx, bodyB, blockDepth + 1u);
                }
                if (FILAIR_UNLIKELY(ctx.failed())) {
                    break;
                }
                if (!ctx.blockTerminated) {
                    ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpBranch, contLbl);
                }

                ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpLabel, contLbl);
                ctx.blockTerminated = false;
                if (contBPlus1 != 0u) {
                    emitBlock(ctx, contBPlus1 - 1u, blockDepth + 1u);
                }
                if (FILAIR_UNLIKELY(ctx.failed())) {
                    break;
                }
                if (!ctx.blockTerminated) {
                    ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpBranch, hdrLbl);
                }

                ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpLabel, mergeLbl);
                ctx.blockTerminated = false;
                break;
            }
            case IrOp::StmtBreak:
                if (FILAIR_UNLIKELY(ctx.scratch.breakTargetStack.empty())) {
                    ctx.fail();
                    break;
                }
                ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpBranch,
                        ctx.scratch.breakTargetStack.back());
                ctx.blockTerminated = true;
                break;
            case IrOp::StmtContinue:
                if (FILAIR_UNLIKELY(ctx.scratch.continueTargetStack.empty())) {
                    ctx.fail();
                    break;
                }
                ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpBranch,
                        ctx.scratch.continueTargetStack.back());
                ctx.blockTerminated = true;
                break;
            case IrOp::StmtReturn:
                if (FILAIR_UNLIKELY(ctx.fn->retTypeId != TYPE_VOID)) {
                    ctx.fail();
                    break;
                }
                ctx.emit0(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpReturn);
                ctx.blockTerminated = true;
                break;
            case IrOp::StmtReturnVal: {
                if (FILAIR_UNLIKELY(ctx.isEntry || ctx.fn->retTypeId == TYPE_VOID)) {
                    ctx.fail();
                    break;
                }
                const ValRes val = emitExpr(ctx, cur, 0u);
                if (FILAIR_UNLIKELY(ctx.failed() || val.uirTypeId != ctx.fn->retTypeId)) {
                    ctx.fail();
                    break;
                }
                ctx.emit1(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpReturnValue, val.spvId);
                ctx.blockTerminated = true;
                break;
            }
            case IrOp::StmtDiscard:
                if (FILAIR_UNLIKELY(ctx.entry.stage != 1u)) {
                    ctx.fail();
                    break;
                }
                ctx.emit0(ctx.scratch.sec[SPV_SEC_FN_BODY], spv::Op::OpKill);
                ctx.blockTerminated = true;
                break;
            case IrOp::StmtCall:
                (void)emitCall(ctx, cur, /*isExpr=*/false, 0u);
                break;
            default:
                ctx.fail();
                break;
        }
        if (FILAIR_UNLIKELY(!ctx.failed() && !chargeCursor())) {
            break;
        }
    }
}

} // namespace

bool rehydrateSpirv(const UirPackageView& pkg, uint32_t entryIdx,
        const RehydrateOptions& opts, std::vector<uint32_t>& outSpirv) {
    if (FILAIR_UNLIKELY(!pkg.valid() || entryIdx >= pkg.entryCount())) {
        outSpirv.clear();
        return false;
    }
    const EntryRecord& entry = pkg.entry(entryIdx);
    if (FILAIR_UNLIKELY(entry.stage > 2u || entry.rootFuncId >= pkg.uniqueFuncCount())) {
        outSpirv.clear();
        return false;
    }

    const FuncRecord& entryFn = pkg.func(entry.rootFuncId);
    if (FILAIR_UNLIKELY((entryFn.funcFlags & FUNC_EXTERNAL_IMPORT) != 0u ||
            entryFn.retTypeId != TYPE_VOID || entryFn.paramCount != 0u)) {
        outSpirv.clear();
        return false;
    }

    static thread_local SpvScratch sScratch;
    sScratch.reset(pkg);

    SpvEmitCtx ctx{ pkg, entry, &entryFn, entry.rootFuncId, opts, sScratch };
    pkg.evaluateConstants(opts, /*flipRenderTargetY=*/true,
            sScratch.evalWords.data(), sScratch.isSpecConst.data(),
            /*forceEmulateGather=*/false);

    const bool hasFuncExt = pkg.hasFuncExt();
    if (hasFuncExt && FILAIR_UNLIKELY(!collectReachableFuncs(pkg, entry.rootFuncId,
            sScratch.evalWords.data(), sScratch.isSpecConst.data(), sScratch.callGraph))) {
        sScratch.resetEmptyVecs(true);
        outSpirv.clear();
        return false;
    }

    ctx.extInstImportId = ctx.allocId();
    ctx.emitStringOp(sScratch.sec[SPV_SEC_IMPORTS], spv::Op::OpExtInstImport,
            ctx.extInstImportId, "GLSL.std.450");
    ctx.emit2(sScratch.sec[SPV_SEC_MEM_MODEL], spv::Op::OpMemoryModel,
            uint32_t(spv::AddressingModel::Logical), uint32_t(spv::MemoryModel::GLSL450));

    const uint32_t voidSpvTy = ctx.needType(TYPE_VOID);
    const uint32_t voidFnTypeId = ctx.allocId();
    ctx.emit2(sScratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpTypeFunction, voidFnTypeId,
            voidSpvTy);
    if (hasFuncExt && !ctx.failed()) {
        registerFuncType(sScratch, &voidSpvTy, 1u, voidFnTypeId);
    }

    ctx.entryFnId = ctx.allocId();

    for (uint32_t i = 0; i < entry.ifaceCount; ++i) {
        const GlobalRecord& gr = pkg.global(pkg.ifaceGlobalId(entry.ifaceStart + i));
        if (spv::StorageClass(gr.storageClass) == spv::StorageClass::PushConstant) {
            ctx.pushConstTypeId = gr.valueTypeId;
            break;
        }
    }
    bool emittedPushConstNames = false;

    for (uint32_t i = 0; i < entry.ifaceCount && !ctx.failed(); ++i) {
        const uint16_t gIdx = pkg.ifaceGlobalId(entry.ifaceStart + i);
        if (sScratch.globalIds[gIdx] != 0u) {
            continue;
        }
        const GlobalRecord& gr = pkg.global(gIdx);
        if (FILAIR_UNLIKELY(gr.storageClass > 12u || ((1u << gr.storageClass) & 0x1E7Fu) == 0u)) {
            ctx.fail();
            break;
        }
        const spv::StorageClass sc = spv::StorageClass(gr.storageClass);

        const uint32_t ptrSpv = (!hasFuncExt && ctx.isValidType(gr.ptrTypeId) &&
                TypeKind(pkg.type(gr.ptrTypeId).kind) == TypeKind::Pointer)
                ? ctx.needType(gr.ptrTypeId)
                : ctx.needPtrType(sc, gr.valueTypeId);
        if (FILAIR_UNLIKELY(ctx.failed())) {
            break;
        }
        const uint32_t gid = ctx.allocId();
        sScratch.globalIds[gIdx] = gid;
        ctx.emit3(sScratch.sec[SPV_SEC_TYPES_CONSTS_GLOBALS], spv::Op::OpVariable,
                ptrSpv, gid, uint32_t(sc));

        const char* const gname = pkg.getString(gr.abiNameStrId);
        if (gname && gname[0] != '\0') {
            ctx.emitStringOp(sScratch.sec[SPV_SEC_DEBUG_NAMES], spv::Op::OpName, gid, gname);
        }

        if (sc == spv::StorageClass::PushConstant && !emittedPushConstNames) {
            emittedPushConstNames = true;
            const uint32_t stSpvId = ctx.needType(gr.valueTypeId);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                break;
            }
            const TypeRecord& stTr = pkg.type(gr.valueTypeId);
            if (TypeKind(stTr.kind) == TypeKind::Struct) {
                const uint32_t fieldCount = emittedStructFieldCount(ctx, stTr);
                for (uint32_t f = 0; f < fieldCount && !ctx.failed(); ++f) {
                    if (resolveStructFieldName(opts, gr.valueTypeId, f) != nullptr) {
                        continue;
                    }
                    const StructFieldRecord& fr = pkg.field(stTr.subTypeId + f);
                    const char* const fnm = pkg.getString(fr.stride);
                    if (fnm && fnm[0] != '\0') {
                        ctx.emitMemberStringOp(sScratch.sec[SPV_SEC_DEBUG_NAMES], stSpvId, f, fnm);
                    }
                }
            }
        }

        if (gr.flags & GF_HAS_BUILTIN) {
            const spv::BuiltIn bi = spv::BuiltIn(gr.builtIn());
            if (bi == spv::BuiltIn::SampleId || bi == spv::BuiltIn::SamplePosition) {
                ctx.capBits |= CAP_SAMPLE_RATE;
            } else if (bi == spv::BuiltIn::ClipDistance) {
                ctx.capBits |= CAP_CLIP_DISTANCE;
            } else if (bi == spv::BuiltIn::ViewIndex) {
                ctx.capBits |= CAP_MULTIVIEW;
            } else if (bi == spv::BuiltIn::FragDepth) {
                ctx.capBits |= CAP_FRAG_DEPTH;
            }
            ctx.emit3(sScratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpDecorate, gid,
                    uint32_t(spv::Decoration::BuiltIn), uint32_t(gr.builtIn()));
        }
        if (gr.flags & GF_HAS_LOC) {
            ctx.emit3(sScratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpDecorate, gid,
                    uint32_t(spv::Decoration::Location), gr.bindingOrLoc);
        }
        if (gr.flags & GF_HAS_SET_BND) {
            ctx.emit3(sScratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpDecorate, gid,
                    uint32_t(spv::Decoration::DescriptorSet), gr.setOrBuiltIn & 0xFu);
            ctx.emit3(sScratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpDecorate, gid,
                    uint32_t(spv::Decoration::Binding), gr.bindingOrLoc);
        }
        if (gr.flags & GF_HAS_INPUT_ATT) {
            ctx.capBits |= CAP_INPUT_ATTACHMENT;
            ctx.emit3(sScratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpDecorate, gid,
                    uint32_t(spv::Decoration::InputAttachmentIndex), gr.setOrBuiltIn >> 4u);
        }
        for (const FlagDecoration& fd : kGlobalFlagDecorations) {
            if (gr.flags & fd.flagBit) {
                ctx.emit2(sScratch.sec[SPV_SEC_DECORATIONS], spv::Op::OpDecorate, gid,
                        uint32_t(fd.decoration));
            }
        }

        if (sc == spv::StorageClass::Input || sc == spv::StorageClass::Output) {
            pushU32(sScratch.entryIfaceSpvIds, gid);
        }
    }

    if (!ctx.failed()) {
        const spv::ExecutionModel execModel =
                (entry.stage == 0u) ? spv::ExecutionModel::Vertex :
                (entry.stage == 1u) ? spv::ExecutionModel::Fragment :
                                      spv::ExecutionModel::GLCompute;
        if (FILAIR_UNLIKELY(sScratch.entryIfaceSpvIds.size() > 0xFFFFu - 5u)) {
            ctx.fail();
        } else {
            VecFrameGuard epFrame(sScratch.wordArgs);
            pushU32(sScratch.wordArgs, uint32_t(execModel));
            pushU32(sScratch.wordArgs, ctx.entryFnId);
            pushU32(sScratch.wordArgs, 0x6E69616Du); // "main"
            pushU32(sScratch.wordArgs, 0u);
            for (const uint32_t id : sScratch.entryIfaceSpvIds) {
                pushU32(sScratch.wordArgs, id);
            }
            ctx.emitOp(sScratch.sec[SPV_SEC_ENTRY_PTS], spv::Op::OpEntryPoint,
                    sScratch.wordArgs.data() + epFrame.base,
                    uint32_t(sScratch.wordArgs.size() - epFrame.base));
        }

        if (entry.stage == 1u) {
            ctx.emit2(sScratch.sec[SPV_SEC_EXEC_MODES], spv::Op::OpExecutionMode, ctx.entryFnId,
                    uint32_t(spv::ExecutionMode::OriginUpperLeft));
            if ((ctx.capBits & CAP_FRAG_DEPTH) != 0u ||
                    (entry.featureFlags & FEAT_USES_FRAG_DEPTH) != 0u) {
                ctx.emit2(sScratch.sec[SPV_SEC_EXEC_MODES], spv::Op::OpExecutionMode, ctx.entryFnId,
                        uint32_t(spv::ExecutionMode::DepthReplacing));
            }
        } else if (entry.stage == 2u) {
            uint32_t gs[3] = { 1u, 1u, 1u };
            if (pkg.getComputeGroupSize(entryIdx, opts, gs)) {
                if (FILAIR_UNLIKELY(gs[0] == 0u || gs[1] == 0u || gs[2] == 0u)) {
                    ctx.fail();
                } else {
                    ctx.emit5(sScratch.sec[SPV_SEC_EXEC_MODES], spv::Op::OpExecutionMode, ctx.entryFnId,
                            uint32_t(spv::ExecutionMode::LocalSize), gs[0], gs[1], gs[2]);
                }
            }
        }
    }

    auto emitSingleFunction = [&](uint16_t fid, uint32_t spvFnId, bool isEntry) {
        const FuncRecord& f = pkg.func(fid);
        const uint32_t lvStart = pkg.funcLocalVarStart(fid);
        ctx.fn = &f;
        ctx.fnId = fid;
        ctx.fnLvStart = lvStart;
        ctx.isEntry = isEntry;

        const uint32_t retSpvTy = isEntry ? voidSpvTy : ctx.needType(f.retTypeId);
        const uint32_t fnTyId = isEntry ? voidFnTypeId : ctx.needFuncType(f, lvStart);
        if (FILAIR_UNLIKELY(ctx.failed())) {
            return;
        }
        const uint32_t fnCtrl = (!isEntry && (f.funcFlags & FUNC_NOINLINE) != 0u)
                ? uint32_t(spv::FunctionControlMask::DontInline) : 0u;
        // Allocate entryLabelId before OpFunction when paramCount == 0 (preserves exact M2 ID
        // numbering on !hasFuncExt() entries; params take IDs before entryLabelId).
        const uint32_t labelBeforeParams = (f.paramCount == 0u) ? ctx.allocId() : 0u;
        ctx.emit4(sScratch.sec[SPV_SEC_FN_VARS], spv::Op::OpFunction, retSpvTy, spvFnId,
                fnCtrl, fnTyId);
        if (!isEntry && f.retTypeId != TYPE_VOID &&
                f.retPrec() != PrecisionClass::High32 &&
                isRelaxedDecoratableType(pkg, f.retTypeId)) {
            ctx.decorateRelaxed(spvFnId);
        }

        resetZeroed(sScratch.localVarIds, f.localVarCount, 64u);
        for (uint32_t p = 0u; p < f.paramCount && !ctx.failed(); ++p) {
            const LocalVarDecl& lvd = pkg.localVar(lvStart + p);
            const uint32_t paramSpvTy = ctx.resolveParamSpvType(lvd);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return;
            }
            const uint32_t pid = ctx.allocId();
            sScratch.localVarIds[p] = pid;
            ctx.emit2(sScratch.sec[SPV_SEC_FN_VARS], spv::Op::OpFunctionParameter,
                    paramSpvTy, pid);
            const bool isUc = (lvd.flags == uint8_t(LVF_PARAM_UC) ||
                    lvd.flags == uint8_t(LVF_PARAM_UC_EXT));
            if (PrecisionClass(lvd.precClass) != PrecisionClass::High32 &&
                    isRelaxedDecoratableType(pkg, lvd.valueTypeId, isUc)) {
                ctx.decorateRelaxed(pid);
            }
        }

        const uint32_t entryLabelId = (f.paramCount == 0u) ? labelBeforeParams : ctx.allocId();
        ctx.emit1(sScratch.sec[SPV_SEC_FN_VARS], spv::Op::OpLabel, entryLabelId);

        for (uint32_t lv = f.paramCount; lv < f.localVarCount && !ctx.failed(); ++lv) {
            const LocalVarDecl& lvd = pkg.localVar(lvStart + lv);
            if (FILAIR_UNLIKELY(lvd.flags != uint8_t(LVF_LOCAL))) {
                ctx.fail();
                return;
            }
            const uint32_t ptrSpv = (!hasFuncExt && ctx.isValidType(lvd.ptrTypeId) &&
                    TypeKind(pkg.type(lvd.ptrTypeId).kind) == TypeKind::Pointer)
                    ? ctx.needType(lvd.ptrTypeId)
                    : ctx.needPtrType(spv::StorageClass::Function, lvd.valueTypeId);
            if (FILAIR_UNLIKELY(ctx.failed())) {
                return;
            }
            const uint32_t vid = ctx.allocId();
            sScratch.localVarIds[lv] = vid;
            ctx.emit3(sScratch.sec[SPV_SEC_FN_VARS], spv::Op::OpVariable, ptrSpv, vid,
                    uint32_t(spv::StorageClass::Function));
            if (PrecisionClass(lvd.precClass) != PrecisionClass::High32) {
                ctx.decorateRelaxed(vid);
            }
        }
        if (FILAIR_UNLIKELY(ctx.failed())) {
            return;
        }

        ctx.blockTerminated = false;
        emitBlock(ctx, f.rootBlockId, 0u);
        if (!ctx.blockTerminated && !ctx.failed()) {
            ctx.emit0(sScratch.sec[SPV_SEC_FN_BODY],
                    (f.retTypeId == TYPE_VOID) ? spv::Op::OpReturn : spv::Op::OpUnreachable);
        }
        ctx.emit0(sScratch.sec[SPV_SEC_FN_BODY], spv::Op::OpFunctionEnd);

        if (!isEntry && !ctx.failed()) {
            // Move helper words into emittedFuncs without calling reserveWords() (already
            // accounted in ctx.totalEmittedWords). Reuse pushU32 to keep -Oz footprint minimal.
            auto flushTo = [&](SpvWordStream& src) {
                for (const uint32_t w : src.words) {
                    pushU32(sScratch.emittedFuncs.words, w);
                }
                src.words.clear();
            };
            flushTo(sScratch.sec[SPV_SEC_FN_VARS]);
            flushTo(sScratch.sec[SPV_SEC_FN_BODY]);
        }
    };

    if (!ctx.failed()) {
        if (hasFuncExt && !sScratch.callGraph.topoOrder.empty()) {
            resetZeroed(sScratch.spvFuncIds, pkg.uniqueFuncCount(), 0u);
            for (const uint16_t fid : sScratch.callGraph.topoOrder) {
                sScratch.spvFuncIds[fid] = ctx.allocId();
            }
            for (const uint16_t fid : sScratch.callGraph.topoOrder) {
                if (FILAIR_UNLIKELY(ctx.failed())) {
                    break;
                }
                emitSingleFunction(fid, sScratch.spvFuncIds[fid], /*isEntry=*/false);
            }
        }
        if (!ctx.failed()) {
            emitSingleFunction(entry.rootFuncId, ctx.entryFnId, /*isEntry=*/true);
        }
    }

    if (!ctx.failed()) {
        uint32_t bits = ctx.capBits;
        if ((entry.featureFlags & FEAT_USES_IMAGE_QUERY) != 0u) {
            bits |= CAP_IMAGE_QUERY;
        }
        if ((entry.featureFlags & FEAT_USES_CLIP_DISTANCE) != 0u) {
            bits |= CAP_CLIP_DISTANCE;
        }
        if ((entry.featureFlags & FEAT_USES_SUBPASS) != 0u) {
            bits |= CAP_INPUT_ATTACHMENT;
        }
        if ((entry.featureFlags & FEAT_USES_MULTIVIEW) != 0u) {
            bits |= CAP_MULTIVIEW;
        }
        // Image* capabilities imply their Sampled* counterparts.
        if ((bits & CAP_IMAGE_1D) != 0u) {
            bits &= ~CAP_SAMPLED_1D;
        }
        if ((bits & CAP_IMAGE_RECT) != 0u) {
            bits &= ~CAP_SAMPLED_RECT;
        }
        if ((bits & CAP_IMAGE_CUBE_ARRAY) != 0u) {
            bits &= ~CAP_CUBE_ARRAY;
        }
        if ((bits & CAP_IMAGE_BUFFER) != 0u) {
            bits &= ~CAP_SAMPLED_BUFFER;
        }
        for (uint32_t i = 0u; i < 22u; ++i) {
            if ((bits & (1u << i)) != 0u) {
                ctx.emit1(sScratch.sec[SPV_SEC_CAPS], spv::Op::OpCapability, kCapValues[i]);
            }
        }
        if ((bits & CAP_MULTIVIEW) != 0u) {
            ctx.emitStringOp(sScratch.sec[SPV_SEC_EXTS], spv::Op::OpExtension, 0u,
                    "SPV_KHR_multiview");
        }
    }

    FILAIR_ASSERT(sScratch.wordArgs.empty() &&
            sScratch.switchCases.empty() &&
            sScratch.letStack.empty() &&
            sScratch.breakTargetStack.empty() &&
            sScratch.continueTargetStack.empty() &&
            sScratch.callGraph.callPtrArgs.empty());

    if (FILAIR_UNLIKELY(ctx.failed())) {
        sScratch.resetEmptyVecs(true);
        outSpirv.clear();
        return false;
    }

    const size_t emittedFnWords = sScratch.emittedFuncs.words.size();
    if (FILAIR_UNLIKELY(emittedFnWords > kMaxSpirvWords - kSpvHeaderWords)) {
        sScratch.resetEmptyVecs(true);
        outSpirv.clear();
        return false;
    }
    size_t totalWords = kSpvHeaderWords + emittedFnWords;
    for (uint32_t s = 0u; s < SPV_SEC_COUNT; ++s) {
        const size_t n = sScratch.sec[s].words.size();
        if (FILAIR_UNLIKELY(n > kMaxSpirvWords - totalWords)) {
            sScratch.resetEmptyVecs(true);
            outSpirv.clear();
            return false;
        }
        totalWords += n;
    }
    FILAIR_ASSERT(totalWords == ctx.totalEmittedWords);

    outSpirv.assign(totalWords, 0u);
    uint32_t* dst = outSpirv.data();
    dst[0] = 0x07230203u;
    dst[1] = 0x00010300u;
    dst[2] = 0x46554952u;
    dst[3] = ctx.nextId;
    dst[4] = 0u;
    dst += kSpvHeaderWords;

    for (uint32_t s = 0u; s < SPV_SEC_COUNT; ++s) {
        if (s == SPV_SEC_FN_VARS && emittedFnWords != 0u) {
            std::memcpy(dst, sScratch.emittedFuncs.words.data(),
                    emittedFnWords * sizeof(uint32_t));
            dst += emittedFnWords;
        }
        const std::vector<uint32_t>& w = sScratch.sec[s].words;
        if (!w.empty()) {
            std::memcpy(dst, w.data(), w.size() * sizeof(uint32_t));
            dst += w.size();
        }
    }
    if (hasFuncExt) {
        sScratch.callGraph.trim();
    }
    return true;
}

} // namespace filair
