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

#if defined(FILAIR_HAS_FILABRIDGE)
#include <filament/MaterialChunkType.h>
#endif

#include <filair/Format.h>
#include <filair/Reader.h>
#include <filair/Rehydrate.h>

#if defined(FILAIR_HAS_GLSLANG)
#include <glslang/Include/PoolAlloc.h>
#endif
#if defined(FILAIR_HAS_GLSLANG)
#include <glslang/Public/ShaderLang.h>
#endif
#include <gtest/gtest.h>
#if defined(_WIN32)
#include <malloc.h>
#endif
#if defined(FILAIR_HAS_SPIRV_TOOLS)
#include <spirv-tools/libspirv.hpp>
#endif
#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp11>

#include <algorithm>
#include <cfloat>
#include <climits>
#include <clocale>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <utility>
#include <vector>

// ============================================================================
// Portable 20-Overload Global ::operator new / ::operator delete Hook
// Verified across Debug, Release (-O2), and -DFILAMENT_ENABLE_ASAN_UBSAN=ON.
// ============================================================================
namespace {

thread_local bool gTrackHeapAllocs = false;
thread_local uint64_t gHeapAllocCount = 0;
volatile uintptr_t gAllocSink = 0;

struct LiveAllocEntry {
    void* ptr;
    std::size_t sz;
};
constexpr std::size_t kMaxTrackedLiveAllocs = 1024u;
thread_local bool gTrackLiveBytes = false;
thread_local uint64_t gLiveHeapBytes = 0;
thread_local uint64_t gPeakHeapBytes = 0;
thread_local LiveAllocEntry gLiveAllocs[kMaxTrackedLiveAllocs] = {};

void recordTrackedAlloc(void* p, std::size_t sz) noexcept {
    if (!gTrackLiveBytes || p == nullptr) {
        return;
    }
    for (std::size_t i = 0u; i < kMaxTrackedLiveAllocs; ++i) {
        if (gLiveAllocs[i].ptr == nullptr) {
            gLiveAllocs[i] = { p, sz };
            gLiveHeapBytes += sz;
            if (gLiveHeapBytes > gPeakHeapBytes) {
                gPeakHeapBytes = gLiveHeapBytes;
            }
            return;
        }
    }
}

void recordTrackedFree(void* p) noexcept {
    if (!gTrackLiveBytes || p == nullptr) {
        return;
    }
    for (std::size_t i = 0u; i < kMaxTrackedLiveAllocs; ++i) {
        if (gLiveAllocs[i].ptr == p) {
            gLiveHeapBytes -= gLiveAllocs[i].sz;
            gLiveAllocs[i] = { nullptr, 0u };
            return;
        }
    }
}

void* allocTracked(std::size_t sz) noexcept {
    if (gTrackHeapAllocs) {
        ++gHeapAllocCount;
    }
    const std::size_t n = sz ? sz : 1u;
    void* p = std::malloc(n);
    recordTrackedAlloc(p, n);
    return p;
}

void freeTracked(void* p) noexcept {
    recordTrackedFree(p);
    std::free(p);
}

#if defined(__cpp_aligned_new)
void* allocAlignedTracked(std::size_t sz, std::align_val_t al) noexcept {
    if (gTrackHeapAllocs) {
        ++gHeapAllocCount;
    }
    std::size_t align = static_cast<std::size_t>(al);
    if (align < sizeof(void*)) {
        align = sizeof(void*);
    }
    const std::size_t n = sz ? sz : 1u;
#if defined(_WIN32)
    void* p = _aligned_malloc(n, align);
    recordTrackedAlloc(p, n);
    return p;
#else
    void* p = nullptr;
    if (posix_memalign(&p, align, n) != 0) {
        return nullptr;
    }
    recordTrackedAlloc(p, n);
    return p;
#endif
}

void freeAligned(void* p) noexcept {
    recordTrackedFree(p);
#if defined(_WIN32)
    _aligned_free(p);
#else
    std::free(p);
#endif
}
#endif

struct ScopedAllocTracker {
    ScopedAllocTracker() noexcept {
        gHeapAllocCount = 0;
        gTrackHeapAllocs = true;
    }
    ~ScopedAllocTracker() noexcept {
        gTrackHeapAllocs = false;
    }
    uint64_t stop() noexcept {
        gTrackHeapAllocs = false;
        return gHeapAllocCount;
    }
};

struct ScopedByteTracker {
    ScopedByteTracker() noexcept {
        gHeapAllocCount = 0;
        gLiveHeapBytes = 0;
        gPeakHeapBytes = 0;
        std::memset(gLiveAllocs, 0, sizeof(gLiveAllocs));
        gTrackHeapAllocs = true;
        gTrackLiveBytes = true;
    }
    ~ScopedByteTracker() noexcept {
        gTrackLiveBytes = false;
        gTrackHeapAllocs = false;
    }
    void stop(uint64_t& outAllocs, uint64_t& outPeakBytes, uint64_t& outRetainedBytes) noexcept {
        gTrackLiveBytes = false;
        gTrackHeapAllocs = false;
        outAllocs = gHeapAllocCount;
        outPeakBytes = gPeakHeapBytes;
        outRetainedBytes = gLiveHeapBytes;
    }
};

} // namespace

void* operator new(std::size_t sz) {
    void* p = allocTracked(sz);
    if (!p) {
        std::abort();
    }
    return p;
}

void* operator new[](std::size_t sz) {
    void* p = allocTracked(sz);
    if (!p) {
        std::abort();
    }
    return p;
}

void* operator new(std::size_t sz, const std::nothrow_t&) noexcept {
    return allocTracked(sz);
}

void* operator new[](std::size_t sz, const std::nothrow_t&) noexcept {
    return allocTracked(sz);
}

void operator delete(void* p) noexcept {
    freeTracked(p);
}

void operator delete[](void* p) noexcept {
    freeTracked(p);
}

void operator delete(void* p, std::size_t) noexcept {
    freeTracked(p);
}

void operator delete[](void* p, std::size_t) noexcept {
    freeTracked(p);
}

void operator delete(void* p, const std::nothrow_t&) noexcept {
    freeTracked(p);
}

void operator delete[](void* p, const std::nothrow_t&) noexcept {
    freeTracked(p);
}

#if defined(__cpp_aligned_new)
void* operator new(std::size_t sz, std::align_val_t al) {
    void* p = allocAlignedTracked(sz, al);
    if (!p) {
        std::abort();
    }
    return p;
}

void* operator new[](std::size_t sz, std::align_val_t al) {
    void* p = allocAlignedTracked(sz, al);
    if (!p) {
        std::abort();
    }
    return p;
}

void* operator new(std::size_t sz, std::align_val_t al, const std::nothrow_t&) noexcept {
    return allocAlignedTracked(sz, al);
}

void* operator new[](std::size_t sz, std::align_val_t al, const std::nothrow_t&) noexcept {
    return allocAlignedTracked(sz, al);
}

void operator delete(void* p, std::align_val_t) noexcept {
    freeAligned(p);
}

void operator delete[](void* p, std::align_val_t) noexcept {
    freeAligned(p);
}

void operator delete(void* p, std::size_t, std::align_val_t) noexcept {
    freeAligned(p);
}

void operator delete[](void* p, std::size_t, std::align_val_t) noexcept {
    freeAligned(p);
}

void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept {
    freeAligned(p);
}

void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept {
    freeAligned(p);
}
#endif

namespace {

using namespace filair;

std::string toStdString(const TextBuffer& buf) {
    return std::string(buf.data(), buf.size());
}

#if defined(FILAIR_ENABLE_GLSL)
bool rehydrateGlsl(const UirPackageView& pkg, uint32_t entryIdx,
        const RehydrateOptions& opts, std::string& outGlsl) {
    TextBuffer buf;
    if (!outGlsl.empty()) {
        buf.assign(outGlsl.data(), outGlsl.size());
    }
    const bool ok = filair::rehydrateGlsl(pkg, entryIdx, opts, buf);
    outGlsl.assign(buf.data(), buf.size());
    return ok;
}
#endif

#if defined(FILAIR_ENABLE_MSL)
bool rehydrateMsl(const UirPackageView& pkg, uint32_t entryIdx,
        const RehydrateOptions& opts, std::string& outMsl) {
    TextBuffer buf;
    if (!outMsl.empty()) {
        buf.assign(outMsl.data(), outMsl.size());
    }
    const bool ok = filair::rehydrateMsl(pkg, entryIdx, opts, buf);
    outMsl.assign(buf.data(), buf.size());
    return ok;
}
#endif

// Test-local shared-slot assignments. They stand in for an encoder dictionary; filair attaches no
// meaning to any shared slot.
enum TestSharedTypeSlot : uint8_t {
    TSTRUCT_FRAME_UNIFORMS = 1,
    TSTRUCT_PUSH_CONSTANTS = 2,
    TSTRUCT_LAST           = kSharedTypeCount - 1u,
};
enum TestSharedGlobalSlot : uint8_t {
    TGLOB_FRAME_UNIFORMS = SGLOB_FIRST_RESOURCE,
    TGLOB_PUSH_CONSTANTS = SGLOB_FIRST_RESOURCE + 1u,
    TGLOB_LAST           = kSharedGlobalCount - 1u,
};

// ============================================================================
// Aligned Buffer Helpers (Deterministic 8B / 4B Alignment & EIFF Pad Prefixes)
// ============================================================================

struct AlignedBuffer {
    std::vector<uint8_t> storage;
    size_t offset = 0;
    size_t length = 0;

    const uint8_t* data() const noexcept {
        return storage.empty() ? nullptr : (storage.data() + offset);
    }
    uint8_t* mutableData() noexcept {
        return storage.empty() ? nullptr : (storage.data() + offset);
    }
    size_t size() const noexcept { return length; }
};

AlignedBuffer makeAlignedBuffer(const std::vector<uint8_t>& src, size_t align,
        size_t misalignShift = 0, uint8_t padByte = 0u, bool includePadInView = false) {
    AlignedBuffer out;
    out.storage.assign(src.size() + align * 2u + misalignShift + 16u, padByte);
    const uintptr_t base = reinterpret_cast<uintptr_t>(out.storage.data());
    const size_t alignedOff = (align - (base % align)) % align;
    if (includePadInView) {
        // Place payload at (alignedOff + align), start view `misalignShift` bytes earlier
        // so `misalignShift` leading pad bytes precede the aligned payload.
        const size_t payloadOff = alignedOff + align;
        std::memcpy(out.storage.data() + payloadOff, src.data(), src.size());
        out.offset = payloadOff - misalignShift;
        out.length = src.size() + misalignShift;
    } else {
        const size_t payloadOff = alignedOff + misalignShift;
        std::memcpy(out.storage.data() + payloadOff, src.data(), src.size());
        out.offset = payloadOff;
        out.length = src.size();
    }
    return out;
}

uint32_t floatToBits(float f) noexcept {
    uint32_t bits = 0u;
    std::memcpy(&bits, &f, 4);
    return bits;
}

// ============================================================================
// SPIR-V Structural Inspector & Live SPIR-V 1.3 Validator
// ============================================================================

#if defined(FILAIR_ENABLE_SPIRV)

struct SpirvMemberName {
    uint32_t structId;
    uint32_t memberIdx;
    std::string name;
};

struct SpirvInspection {
    bool validHeader = false;
    bool malformed = false;
    bool validSectionOrder = true;
    uint32_t idBound = 0;
    uint32_t localSize[3] = { 0, 0, 0 };
    bool hasLocalSize = false;
    std::vector<uint32_t> capabilities;
    std::vector<uint32_t> executionModes;
    std::vector<uint32_t> specIds;
    std::vector<uint32_t> arrayStrides;
    std::vector<uint32_t> matrixStrides;
    std::vector<uint32_t> invariantGlobals;
    std::vector<uint32_t> invariantMembers;
    std::vector<SpirvMemberName> memberNames;
    std::vector<uint16_t> opcodes;
    std::vector<std::pair<uint16_t, uint32_t>> imageOpMasks;
    std::vector<uint32_t> functionControls;
    std::vector<uint32_t> functionIds;
    std::vector<uint32_t> paramIds;
    std::vector<uint32_t> callIds;
    std::vector<uint32_t> loadIds;
    std::vector<uint32_t> loadPtrIds;
    std::vector<uint32_t> relaxedIds;
    std::vector<uint32_t> entryPointIfaceIds;

    bool hasCapability(spv::Capability c) const {
        return std::find(capabilities.begin(), capabilities.end(), uint32_t(c)) !=
                capabilities.end();
    }
    bool hasExecutionMode(spv::ExecutionMode m) const {
        return std::find(executionModes.begin(), executionModes.end(), uint32_t(m)) !=
                executionModes.end();
    }
    bool hasSpecId(uint32_t id) const {
        return std::find(specIds.begin(), specIds.end(), id) != specIds.end();
    }
    bool hasArrayStride(uint32_t s) const {
        return std::find(arrayStrides.begin(), arrayStrides.end(), s) != arrayStrides.end();
    }
    bool hasMatrixStride(uint32_t s) const {
        return std::find(matrixStrides.begin(), matrixStrides.end(), s) != matrixStrides.end();
    }
    bool hasOpcode(spv::Op op) const {
        return std::find(opcodes.begin(), opcodes.end(), uint16_t(op)) != opcodes.end();
    }
    size_t countOpcode(spv::Op op) const {
        return size_t(std::count(opcodes.begin(), opcodes.end(), uint16_t(op)));
    }
    bool isRelaxedId(uint32_t id) const {
        return std::find(relaxedIds.begin(), relaxedIds.end(), id) != relaxedIds.end();
    }
    bool hasMemberName(const char* name) const {
        for (const auto& mn : memberNames) {
            if (mn.name == name) {
                return true;
            }
        }
        return false;
    }
    bool hasImageOperandBit(spv::Op imgOp, spv::ImageOperandsMask bit) const {
        for (const auto& p : imageOpMasks) {
            if (p.first == uint16_t(imgOp) && (p.second & uint32_t(bit)) != 0u) {
                return true;
            }
        }
        return false;
    }
};

std::string decodeSpvString(const uint32_t* words, size_t wordCount) {
    std::string out;
    for (size_t i = 0; i < wordCount; ++i) {
        const uint32_t w = words[i];
        for (int b = 0; b < 4; ++b) {
            const char c = char((w >> (b * 8)) & 0xFFu);
            if (c == '\0') {
                return out;
            }
            out.push_back(c);
        }
    }
    return out;
}

int spvSectionRank(spv::Op op) noexcept {
    switch (op) {
        case spv::Op::OpCapability:         return 0;
        case spv::Op::OpExtension:          return 1;
        case spv::Op::OpExtInstImport:      return 2;
        case spv::Op::OpMemoryModel:        return 3;
        case spv::Op::OpEntryPoint:         return 4;
        case spv::Op::OpExecutionMode:      return 5;
        case spv::Op::OpName:
        case spv::Op::OpMemberName:         return 6;
        case spv::Op::OpDecorate:
        case spv::Op::OpMemberDecorate:     return 7;
        case spv::Op::OpTypeVoid:
        case spv::Op::OpTypeBool:
        case spv::Op::OpTypeInt:
        case spv::Op::OpTypeFloat:
        case spv::Op::OpTypeVector:
        case spv::Op::OpTypeMatrix:
        case spv::Op::OpTypeImage:
        case spv::Op::OpTypeSampler:
        case spv::Op::OpTypeSampledImage:
        case spv::Op::OpTypeArray:
        case spv::Op::OpTypeRuntimeArray:
        case spv::Op::OpTypeStruct:
        case spv::Op::OpTypePointer:
        case spv::Op::OpTypeFunction:
        case spv::Op::OpConstantTrue:
        case spv::Op::OpConstantFalse:
        case spv::Op::OpConstant:
        case spv::Op::OpConstantComposite:
        case spv::Op::OpConstantNull:
        case spv::Op::OpSpecConstantTrue:
        case spv::Op::OpSpecConstantFalse:
        case spv::Op::OpSpecConstant:
        case spv::Op::OpSpecConstantComposite:
        case spv::Op::OpSpecConstantOp:     return 8;
        case spv::Op::OpVariable:           return -1; // valid in section 8 (global) or 9 (function)
        case spv::Op::OpFunction:           return 9;
        default:                            return 9;
    }
}

SpirvInspection inspectSpirv(const std::vector<uint32_t>& words) {
    SpirvInspection info;
    if (words.size() < 5u) {
        info.malformed = true;
        return info;
    }
    info.validHeader = (words[0] == spv::MagicNumber) &&
            (words[1] == 0x00010300u) &&
            (words[3] > 0u) &&
            (words[4] == 0u);
    info.idBound = words[3];
    int curSection = 0;
    size_t idx = 5u;
    while (idx < words.size()) {
        const uint32_t header = words[idx];
        const uint32_t wc = header >> 16u;
        const uint16_t rawOp = uint16_t(header & 0xFFFFu);
        if (wc == 0u || idx + wc > words.size()) {
            info.malformed = true;
            break;
        }
        const spv::Op op = spv::Op(rawOp);
        info.opcodes.push_back(rawOp);
        const int rank = spvSectionRank(op);
        if (rank >= 0) {
            if (rank < curSection) {
                info.validSectionOrder = false;
            } else {
                curSection = rank;
            }
        }
        if (op == spv::Op::OpCapability && wc >= 2u) {
            info.capabilities.push_back(words[idx + 1u]);
        } else if (op == spv::Op::OpExecutionMode && wc >= 3u) {
            info.executionModes.push_back(words[idx + 2u]);
            if (wc >= 6u && words[idx + 2u] == uint32_t(spv::ExecutionMode::LocalSize)) {
                info.hasLocalSize = true;
                info.localSize[0] = words[idx + 3u];
                info.localSize[1] = words[idx + 4u];
                info.localSize[2] = words[idx + 5u];
            }
        } else if (op == spv::Op::OpDecorate && wc >= 3u) {
            const auto dec = spv::Decoration(words[idx + 2u]);
            if (dec == spv::Decoration::SpecId && wc >= 4u) {
                info.specIds.push_back(words[idx + 3u]);
            } else if (dec == spv::Decoration::ArrayStride && wc >= 4u) {
                info.arrayStrides.push_back(words[idx + 3u]);
            } else if (dec == spv::Decoration::Invariant) {
                info.invariantGlobals.push_back(words[idx + 1u]);
            } else if (dec == spv::Decoration::RelaxedPrecision) {
                info.relaxedIds.push_back(words[idx + 1u]);
            }
        } else if (op == spv::Op::OpFunction && wc >= 5u) {
            info.functionIds.push_back(words[idx + 2u]);
            info.functionControls.push_back(words[idx + 3u]);
        } else if (op == spv::Op::OpFunctionParameter && wc >= 3u) {
            info.paramIds.push_back(words[idx + 2u]);
        } else if (op == spv::Op::OpFunctionCall && wc >= 4u) {
            info.callIds.push_back(words[idx + 2u]);
        } else if (op == spv::Op::OpLoad && wc >= 4u) {
            info.loadIds.push_back(words[idx + 2u]);
            info.loadPtrIds.push_back(words[idx + 3u]);
        } else if (op == spv::Op::OpEntryPoint && wc >= 4u) {
            size_t k = 3u;
            while (k < wc) {
                const uint32_t w = words[idx + k++];
                if ((w & 0xFFu) == 0u || ((w >> 8u) & 0xFFu) == 0u ||
                        ((w >> 16u) & 0xFFu) == 0u || ((w >> 24u) & 0xFFu) == 0u) {
                    break;
                }
            }
            while (k < wc) {
                info.entryPointIfaceIds.push_back(words[idx + k++]);
            }
        } else if (op == spv::Op::OpMemberDecorate && wc >= 4u) {
            const auto dec = spv::Decoration(words[idx + 3u]);
            if (dec == spv::Decoration::Invariant) {
                info.invariantMembers.push_back(words[idx + 2u]);
            } else if (dec == spv::Decoration::MatrixStride && wc >= 5u) {
                info.matrixStrides.push_back(words[idx + 4u]);
            }
        } else if (op == spv::Op::OpMemberName && wc >= 4u) {
            info.memberNames.push_back({
                words[idx + 1u],
                words[idx + 2u],
                decodeSpvString(words.data() + idx + 3u, wc - 3u),
            });
        } else if (op == spv::Op::OpImageSampleImplicitLod ||
                op == spv::Op::OpImageSampleExplicitLod ||
                op == spv::Op::OpImageSampleProjImplicitLod ||
                op == spv::Op::OpImageFetch) {
            const uint32_t mask = (wc >= 6u) ? words[idx + 5u] : 0u;
            info.imageOpMasks.push_back({ rawOp, mask });
        }
        idx += wc;
    }
    return info;
}

bool validateSpirv13(const std::vector<uint32_t>& words, std::string& diag) {
    diag.clear();
    const SpirvInspection info = inspectSpirv(words);
    if (!info.validHeader || info.malformed || !info.validSectionOrder) {
        diag = "Structural SPIR-V 1.3 check failed";
        return false;
    }
#if defined(FILAIR_HAS_SPIRV_TOOLS)
    spvtools::SpirvTools tools(SPV_ENV_UNIVERSAL_1_3);
    tools.SetMessageConsumer([&diag](spv_message_level_t, const char*,
            const spv_position_t& pos, const char* msg) {
        diag += "word " + std::to_string(pos.index) + ": " + (msg ? msg : "") + "\n";
    });
    if (!tools.Validate(words)) {
        return false;
    }
#endif
    return true;
}

bool validateSpirvVk11(const std::vector<uint32_t>& words, std::string& diag) {
    diag.clear();
    const SpirvInspection info = inspectSpirv(words);
    if (!info.validHeader || info.malformed || !info.validSectionOrder) {
        diag = "Structural SPIR-V 1.3 check failed";
        return false;
    }
#if defined(FILAIR_HAS_SPIRV_TOOLS)
    spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_1);
    tools.SetMessageConsumer([&diag](spv_message_level_t, const char*,
            const spv_position_t& pos, const char* msg) {
        diag += "word " + std::to_string(pos.index) + ": " + (msg ? msg : "") + "\n";
    });
    if (!tools.Validate(words)) {
        return false;
    }
#endif
    return true;
}

#endif // defined(FILAIR_ENABLE_SPIRV)

// ============================================================================
// Pure-Wire Self-Contained UirTestBuilder
// ============================================================================

struct BuiltPackage {
    AlignedBuffer mainBuf;
    AlignedBuffer sidebandBuf;

    bool parseInto(UirPackageView& pkg) const & noexcept {
        return pkg.parse(mainBuf.data(), mainBuf.size(),
                sidebandBuf.size() > 0u ? sidebandBuf.data() : nullptr,
                sidebandBuf.size());
    }
    bool parseInto(UirPackageView&) const && = delete;
};

class UirTestBuilder {
public:
    UirTestBuilder() {
        mStrings.push_back(0u); // offset 0 == ""
    }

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
            uint16_t fieldStart, uint8_t fieldCount, uint16_t nameStrId = 0u) {
        const uint8_t b = slot;
        mSharedTypeMask |= (1u << b);
        TypeRecord tr{};
        tr.kind = uint8_t(TypeKind::Struct);
        tr.rowsOrFmt = fieldCount;
        tr.flags = flags;
        tr.subTypeId = fieldStart;
        tr.countOrNameId = nameStrId;
        mSharedTypes[b] = tr;
        return uint16_t(kSharedTypeBase + b);
    }

    uint16_t addType(const TypeRecord& tr) {
        const uint16_t id = uint16_t(kMaterialTypeBase + mMatTypes.size());
        mMatTypes.push_back(tr);
        return id;
    }

    uint16_t addPtrType(spv::StorageClass sc, uint16_t pointeeTy) {
        TypeRecord tr{};
        tr.kind = uint8_t(TypeKind::Pointer);
        tr.widthOrDim = uint8_t(sc);
        tr.subTypeId = pointeeTy;
        return addType(tr);
    }

    uint16_t addVectorType(uint16_t elemTy, uint8_t dim) {
        TypeRecord tr{};
        tr.kind = uint8_t(TypeKind::Vector);
        tr.widthOrDim = dim;
        tr.subTypeId = elemTy;
        return addType(tr);
    }

    uint16_t addMatrixType(uint16_t colVecTy, uint8_t cols, uint8_t rows) {
        TypeRecord tr{};
        tr.kind = uint8_t(TypeKind::Matrix);
        tr.widthOrDim = cols;
        tr.rowsOrFmt = rows;
        tr.subTypeId = colVecTy;
        return addType(tr);
    }

    uint16_t addImageType(spv::Dim dim, uint8_t flags, uint8_t sampledType = 0u,
            uint16_t storageFmt = 0u) {
        TypeRecord tr{};
        tr.kind = uint8_t(TypeKind::Image);
        tr.widthOrDim = uint8_t(dim);
        tr.rowsOrFmt = sampledType;
        tr.flags = flags;
        tr.subTypeId = storageFmt;
        return addType(tr);
    }

    uint16_t addSampledImageType(uint16_t imgTy) {
        TypeRecord tr{};
        tr.kind = uint8_t(TypeKind::SampledImage);
        tr.subTypeId = imgTy;
        return addType(tr);
    }

    uint16_t addStructType(uint8_t flags, uint16_t fieldStart, uint8_t fieldCount,
            uint16_t nameStrId = 0u) {
        TypeRecord tr{};
        tr.kind = uint8_t(TypeKind::Struct);
        tr.rowsOrFmt = fieldCount;
        tr.flags = flags;
        tr.subTypeId = fieldStart;
        tr.countOrNameId = nameStrId;
        return addType(tr);
    }

    uint16_t addArrayTypeInline(uint16_t elemTy, uint16_t lenConstId, uint32_t strideBytes,
            uint8_t extraFlags = 0u) {
        TypeRecord tr{};
        tr.kind = uint8_t(TypeKind::Array);
        tr.flags = extraFlags;
        tr.subTypeId = elemTy;
        tr.countOrNameId = lenConstId;
        if (strideBytes > 0u) {
            tr.setInlineArrayStride(strideBytes);
        }
        return addType(tr);
    }

    uint16_t addArrayTypeEscaped(uint16_t elemTy, uint16_t lenConstId, uint16_t litIdx,
            uint8_t extraFlags = 0u) {
        TypeRecord tr{};
        tr.kind = uint8_t(TypeKind::Array);
        tr.flags = extraFlags;
        tr.subTypeId = elemTy;
        tr.countOrNameId = lenConstId;
        tr.setEscapedArrayStride(litIdx);
        return addType(tr);
    }

    uint16_t addRuntimeArrayType(uint16_t elemTy, uint32_t strideBytes,
            bool forceEscape = false, uint8_t extraFlags = 0u) {
        TypeRecord tr{};
        tr.kind = uint8_t(TypeKind::RuntimeArray);
        tr.flags = extraFlags;
        tr.subTypeId = elemTy;
        if (!forceEscape && strideBytes <= 0xFFFFu) {
            tr.countOrNameId = uint16_t(strideBytes);
        } else {
            const uint16_t litIdx = addLit32(strideBytes);
            tr.setEscapedArrayStride(litIdx);
        }
        return addType(tr);
    }

    uint16_t addField(uint16_t fieldTy, uint16_t byteOffset = 0xFFFFu, uint16_t stride = 0u,
            uint16_t flags = FF_NONE) {
        const uint16_t idx = uint16_t(mFields.size());
        mFields.push_back({ fieldTy, byteOffset, stride, flags });
        return idx;
    }

    uint16_t addLit32(uint32_t w) {
        const uint16_t idx = uint16_t(mConstLit32.size());
        mConstLit32.push_back(w);
        return idx;
    }

    uint16_t addConst(const ConstRecord& cr) {
        const uint16_t id = uint16_t(kBuiltinConstCount + mConsts.size());
        mConsts.push_back(cr);
        return id;
    }

    uint16_t addConstBool(bool v) {
        return addConst({ uint8_t(ConstKind::Bool), 0u, TYPE_BOOL, 0u, uint16_t(v ? 1u : 0u) });
    }

    uint16_t addConstScalar32(uint16_t ty, uint32_t w) {
        return addConst({ uint8_t(ConstKind::Scalar32), 0u, ty, 0u, addLit32(w) });
    }

    uint16_t addConstFloat(float f) {
        return addConstScalar32(TYPE_FLOAT, floatToBits(f));
    }

    uint16_t addConstNull(uint16_t ty) {
        return addConst({ uint8_t(ConstKind::Null), 0u, ty, 0u, 0u });
    }

    uint16_t addSpecBool(uint16_t specId, bool def) {
        return addConst({
            uint8_t(ConstKind::SpecBool), 0u, TYPE_BOOL, specId, uint16_t(def ? 1u : 0u)
        });
    }

    uint16_t addSpecScalar(uint16_t ty, uint16_t specId, uint32_t defWord) {
        return addConst({ uint8_t(ConstKind::SpecScalar), 0u, ty, specId, addLit32(defWord) });
    }

    uint16_t addSpecFloat(uint16_t specId, float def) {
        return addSpecScalar(TYPE_FLOAT, specId, floatToBits(def));
    }

    uint16_t addSpecOp(uint16_t ty, spv::Op op, std::initializer_list<uint16_t> children) {
        const uint16_t start = uint16_t(mConstChildren.size());
        mConstChildren.insert(mConstChildren.end(), children.begin(), children.end());
        return addConst({
            uint8_t(ConstKind::SpecOp), uint8_t(children.size()), ty, uint16_t(op), start
        });
    }

    uint16_t addComposite(uint16_t ty, const std::vector<uint16_t>& children) {
        const uint16_t start = uint16_t(mConstChildren.size());
        mConstChildren.insert(mConstChildren.end(), children.begin(), children.end());
        const uint8_t ar = (children.size() > 254u) ? 255u : uint8_t(children.size());
        const uint16_t bigAr = (children.size() > 254u) ? uint16_t(children.size()) : 0u;
        return addConst({ uint8_t(ConstKind::Composite), ar, ty, bigAr, start });
    }

    uint16_t addSharedGlobal(uint8_t slot, const GlobalRecord& gr) {
        const uint8_t b = slot;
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
            uint16_t extraFlags = GF_NONE, const char* name = nullptr,
            PrecisionClass pc = PrecisionClass::High32) {
        GlobalRecord gr{};
        gr.storageClass = uint8_t(sc);
        gr.bindingOrLoc = loc;
        gr.precClass = uint8_t(pc);
        gr.valueTypeId = valTy;
        gr.ptrTypeId = addPtrType(sc, valTy);
        gr.abiNameStrId = name ? addString(name) : 0u;
        gr.flags = uint16_t(GF_HAS_LOC | extraFlags);
        return addGlobal(gr);
    }

    uint16_t addSetBndGlobal(spv::StorageClass sc, uint16_t valTy, uint8_t set, uint8_t bnd,
            const char* name, uint16_t extraFlags = GF_NONE,
            PrecisionClass pc = PrecisionClass::High32) {
        GlobalRecord gr{};
        gr.storageClass = uint8_t(sc);
        gr.setOrBuiltIn = set & 0xFu;
        gr.bindingOrLoc = bnd;
        gr.precClass = uint8_t(pc);
        gr.valueTypeId = valTy;
        gr.ptrTypeId = addPtrType(sc, valTy);
        gr.abiNameStrId = addString(name);
        gr.flags = uint16_t(GF_HAS_SET_BND | extraFlags);
        return addGlobal(gr);
    }

    uint16_t addBuiltInGlobal(uint8_t slot, spv::StorageClass sc, uint16_t valTy,
            spv::BuiltIn bi, uint16_t extraFlags = GF_NONE) {
        GlobalRecord gr{};
        gr.storageClass = uint8_t(sc);
        gr.setBuiltIn(uint16_t(bi));
        gr.precClass = uint8_t(PrecisionClass::High32);
        gr.valueTypeId = valTy;
        gr.ptrTypeId = addPtrType(sc, valTy);
        gr.flags = uint16_t(GF_HAS_BUILTIN | extraFlags);
        return addSharedGlobal(slot, gr);
    }

    // Appends ConstIds to the SEC_CONSTS u16 child pool and points entry `entryIdx`'s spec-constant
    // slice at them.
    void setEntrySpecConsts(uint32_t entryIdx, const std::vector<uint16_t>& cids) {
        mEntries[entryIdx].specConstStart = uint32_t(mConstChildren.size());
        mEntries[entryIdx].specConstCount = uint16_t(cids.size());
        mConstChildren.insert(mConstChildren.end(), cids.begin(), cids.end());
    }

    uint32_t addIfaceSlice(const std::vector<uint16_t>& gids) {
        const uint32_t start = uint32_t(mIfaceGlobals.size());
        mIfaceGlobals.insert(mIfaceGlobals.end(), gids.begin(), gids.end());
        return start;
    }

    void setHeaderFlags(uint16_t flags) { mHeaderFlags = flags; }
    void enableFuncExt() { mHeaderFlags = uint16_t(mHeaderFlags | HDR_HAS_FUNC_EXT); }
    static constexpr uint32_t ucGlobalArg(uint16_t gid) { return uint32_t(gid) << 1u; }
    static constexpr uint32_t ucParamArg(uint8_t pIdx) {
        return (uint32_t(pIdx) << 1u) | 1u;
    }

    uint16_t addLocalVar(uint16_t valTy, PrecisionClass pc = PrecisionClass::High32) {
        const uint16_t idx = uint16_t(mLocalVars.size());
        const uint16_t ptrTy = addPtrType(spv::StorageClass::Function, valTy);
        mLocalVars.push_back({ valTy, ptrTy, uint8_t(pc), LVF_LOCAL, { 0u, 0u } });
        return idx;
    }

    uint32_t addLocalVarEx(uint16_t valTy, LocalVarFlags flags,
            PrecisionClass pc = PrecisionClass::High32) {
        const uint32_t idx = uint32_t(mLocalVars.size());
        uint16_t ptrTy = 0u;
        if (flags == LVF_PARAM_UC || flags == LVF_PARAM_UC_EXT) {
            ptrTy = addPtrType(spv::StorageClass::UniformConstant, valTy);
        } else if (flags != LVF_PARAM_VAL) {
            ptrTy = addPtrType(spv::StorageClass::Function, valTy);
        }
        mLocalVars.push_back({ valTy, ptrTy, uint8_t(pc), uint8_t(flags), { 0u, 0u } });
        return idx;
    }

    uint16_t addFunc(uint32_t rootBlockId, uint16_t localVarStart = 0u,
            uint16_t localVarCount = 0u, uint16_t retTy = TYPE_VOID) {
        const uint16_t id = uint16_t(mFuncs.size());
        mFuncs.push_back({ retTy, 0u, FUNC_ENTRY, localVarStart, localVarCount, rootBlockId, 0u });
        return id;
    }

    uint16_t addHelperFunc(uint32_t rootBlockId, uint16_t retTy, uint8_t paramCount,
            uint32_t localVarStart32, uint16_t localVarCount, uint8_t funcFlags = FUNC_NONE,
            PrecisionClass retPrec = PrecisionClass::High32, uint32_t ifaceStart = 0u,
            uint16_t ifaceCount = 0u) {
        enableFuncExt();
        const uint16_t id = uint16_t(mFuncs.size());
        FuncRecord fr{};
        fr.retTypeId = retTy;
        fr.paramCount = paramCount;
        fr.funcFlags = funcFlags;
        fr.setRetPrec(retPrec);
        fr.localVarStart = uint16_t(localVarStart32 & 0xFFFFu);
        fr.localVarCount = localVarCount;
        fr.rootBlockId = rootBlockId;
        mFuncs.push_back(fr);
        if (mFuncExt.size() < id) {
            mFuncExt.resize(id, FuncExtMeta{ 0u, 0u, 0u });
        }
        mFuncExt.push_back({ ifaceStart, ifaceCount, uint16_t(localVarStart32 >> 16u) });
        return id;
    }

    void setFuncExtMeta(uint16_t fnId, uint32_t ifaceStart, uint16_t ifaceCount,
            uint16_t lvStartHi = 0u) {
        enableFuncExt();
        if (mFuncExt.size() <= fnId) {
            mFuncExt.resize(size_t(fnId) + 1u, FuncExtMeta{ 0u, 0u, 0u });
        }
        mFuncExt[fnId] = { ifaceStart, ifaceCount, lvStartHi };
    }

    uint16_t addComputeMeta(uint32_t x, uint32_t y, uint32_t z, uint8_t isSpecMask) {
        const uint16_t idx = uint16_t(mComputeMeta.size());
        mComputeMeta.push_back({ { x, y, z }, isSpecMask, { 0u, 0u, 0u } });
        return idx;
    }

    uint32_t addEntry(uint8_t model, uint8_t stage, uint8_t variant, uint16_t rootFuncId,
            uint32_t ifaceStart, uint16_t ifaceCount, uint32_t featureFlags = FEAT_NONE,
            uint16_t auxMetaIdx = 0xFFFFu, uint8_t mslProfileIdx = 0u) {
        EntryRecord e{};
        e.shaderModel = model;
        e.stage = stage;
        e.variant = variant;
        e.supportedApiMask = uint8_t(0x07u | ((mslProfileIdx & 0x0Fu) << 4u));
        e.rootFuncId = rootFuncId;
        e.ifaceCount = ifaceCount;
        e.ifaceStart = ifaceStart;
        e.featureFlags = featureFlags;
        e.auxMetaIdx = auxMetaIdx;
        const uint32_t idx = uint32_t(mEntries.size());
        mEntries.push_back(e);
        return idx;
    }

    uint8_t addMslProfile(const std::vector<MslSidebandDesc>& descs) {
        const uint8_t idx = uint8_t(mMslProfiles.size());
        const uint16_t start = uint16_t(mMslDescs.size());
        mMslDescs.insert(mMslDescs.end(), descs.begin(), descs.end());
        mMslProfiles.push_back({ start, uint16_t(descs.size()) });
        return idx;
    }

    // ---- SoA BlockWriter ----
    uint32_t beginBlock() {
        mCurBlock = {};
        mCurBlock.opStart = uint32_t(mOpcodes.size());
        mCurBlock.tagStart = uint32_t(mTags.size());
        mCurBlock.opndStart = uint32_t(mOperands.size());
        return uint32_t(mBlocks.size());
    }

    uint32_t endBlock() {
        mCurBlock.opCount = uint16_t(mOpcodes.size() - mCurBlock.opStart);
        const uint32_t id = uint32_t(mBlocks.size());
        mBlocks.push_back(mCurBlock);
        return id;
    }

    void emitOp(IrOp op) { mOpcodes.push_back(uint8_t(op)); }
    void emitTag(uint16_t ty, PrecisionClass pc = PrecisionClass::High32) {
        writeUleb(mTags, (uint32_t(ty) << 2u) | uint32_t(pc));
    }
    void emitUleb(uint32_t v) { writeUleb(mOperands, v); }
    void emitSleb(int32_t v) { writeSleb(mOperands, v); }

    void stmtStoreLocal(uint32_t lv) {
        emitOp(IrOp::StmtStoreLocal);
        emitUleb(lv);
    }
    void stmtStoreGlobal(uint32_t gid) {
        emitOp(IrOp::StmtStoreGlobal);
        emitUleb(gid);
    }
    void stmtStoreChainLocal(uint32_t lv, uint32_t numIdx) {
        emitOp(IrOp::StmtStoreChainLocal);
        emitUleb(lv);
        emitUleb(numIdx);
    }
    void stmtStoreChainGlobal(uint32_t gid, uint32_t numIdx) {
        emitOp(IrOp::StmtStoreChainGlobal);
        emitUleb(gid);
        emitUleb(numIdx);
    }
    void stmtIfElse(uint32_t thenBPlus1, uint32_t elseBPlus1) {
        emitOp(IrOp::StmtIfElse);
        emitUleb(thenBPlus1);
        emitUleb(elseBPlus1);
    }
    void stmtLoop(uint32_t bodyB, uint32_t contBPlus1, uint32_t flags = 0u) {
        emitOp(IrOp::StmtLoop);
        emitUleb(bodyB);
        emitUleb(contBPlus1);
        emitUleb(flags);
    }
    void stmtSwitch(uint32_t defBPlus1,
            const std::vector<std::pair<int32_t, uint32_t>>& cases) {
        emitOp(IrOp::StmtSwitch);
        emitUleb(defBPlus1);
        emitUleb(uint32_t(cases.size()));
        for (const auto& c : cases) {
            emitSleb(c.first);
            emitUleb(c.second);
        }
    }
    void stmtBreak() { emitOp(IrOp::StmtBreak); }
    void stmtContinue() { emitOp(IrOp::StmtContinue); }
    void stmtReturn() { emitOp(IrOp::StmtReturn); }
    void stmtReturnVal() { emitOp(IrOp::StmtReturnVal); }
    void stmtDiscard() { emitOp(IrOp::StmtDiscard); }
    void stmtLet() { emitOp(IrOp::StmtLet); }
    void stmtCall(uint16_t funcId, std::initializer_list<uint32_t> ptrArgs,
            uint8_t valArgCount) {
        emitOp(IrOp::StmtCall);
        emitUleb(funcId);
        emitUleb(uint32_t(ptrArgs.size()));
        emitUleb(valArgCount);
        for (uint32_t a : ptrArgs) {
            emitUleb(a);
        }
    }
    void exprCall(uint16_t funcId, std::initializer_list<uint32_t> ptrArgs,
            uint8_t valArgCount) {
        emitOp(IrOp::ExprCall);
        emitUleb(funcId);
        emitUleb(uint32_t(ptrArgs.size()));
        emitUleb(valArgCount);
        for (uint32_t a : ptrArgs) {
            emitUleb(a);
        }
    }

    void exprWidthCast(uint16_t resTy, PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprWidthCast);
        emitTag(resTy, pc);
    }

    void exprLocalLet(uint32_t dist) {
        emitOp(IrOp::ExprLocalLet);
        emitUleb(dist);
    }
    void exprConst(uint16_t cid, bool isHalf = false) {
        emitOp(IrOp::ExprConst);
        emitUleb((uint32_t(cid) << 1u) | (isHalf ? 1u : 0u));
    }
    void exprLoadLocal(uint32_t lv, PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprLoadLocal);
        emitUleb((lv << 2u) | uint32_t(pc));
    }
    void exprLoadGlobal(uint32_t gid, PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprLoadGlobal);
        emitUleb((gid << 2u) | uint32_t(pc));
    }
    void exprLoadChainLocal(uint32_t lv, uint32_t numIdx,
            PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprLoadChainLocal);
        emitUleb(lv);
        emitUleb((numIdx << 2u) | uint32_t(pc));
    }
    void exprLoadChainGlobal(uint32_t gid, uint32_t numIdx,
            PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprLoadChainGlobal);
        emitUleb(gid);
        emitUleb((numIdx << 2u) | uint32_t(pc));
    }
    void exprConstruct(uint16_t resTy, uint32_t arity,
            PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprConstruct);
        emitTag(resTy, pc);
        emitUleb(arity);
    }
    void exprExtract(std::initializer_list<uint32_t> lits,
            PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprExtract);
        emitUleb((uint32_t(lits.size()) << 2u) | uint32_t(pc));
        for (uint32_t lit : lits) {
            emitUleb(lit);
        }
    }
    void exprInsert(uint16_t resTy, std::initializer_list<uint32_t> lits,
            PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprInsert);
        emitTag(resTy, pc);
        emitUleb(uint32_t(lits.size()));
        for (uint32_t lit : lits) {
            emitUleb(lit);
        }
    }
    void exprSwizzleSame(std::initializer_list<uint32_t> comps,
            PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprSwizzle);
        const uint32_t len = uint32_t(comps.size());
        emitUleb((len & 0x07u) | (uint32_t(pc) << 3u) | 0x20u);
        uint32_t packed = 0u;
        uint32_t i = 0u;
        for (uint32_t c : comps) {
            packed |= (c & 3u) << (i * 2u);
            ++i;
        }
        emitUleb(packed);
    }
    void exprSwizzle2Vec(std::initializer_list<uint32_t> comps,
            PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprSwizzle);
        const uint32_t len = uint32_t(comps.size());
        emitUleb((len & 0x07u) | (uint32_t(pc) << 3u));
        for (uint32_t c : comps) {
            emitUleb(c);
        }
    }
    void exprVecDynExtract(PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprVecDynExtract);
        emitUleb(uint32_t(pc));
    }
    void exprVecDynInsert(PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprVecDynInsert);
        emitUleb(uint32_t(pc));
    }
    void exprSelect(uint16_t resTy, PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprSelect);
        emitTag(resTy, pc);
    }
    void exprUnary(UirUnaryOp uOp, PrecisionClass pc = PrecisionClass::High32,
            uint16_t explicitTagTy = TYPE_VOID) {
        emitOp(IrOp::ExprSpvUnary);
        if (opNeedsExplicitTag(IrOp::ExprSpvUnary, uOp)) {
            emitTag(explicitTagTy, pc);
        }
        emitUleb((uint32_t(uOp) << 2u) | uint32_t(pc));
    }
    void exprBinary(UirBinaryOp bOp, PrecisionClass pc = PrecisionClass::High32,
            uint16_t explicitTagTy = TYPE_VOID) {
        emitOp(IrOp::ExprSpvBinary);
        if (opNeedsExplicitTag(IrOp::ExprSpvBinary, bOp)) {
            emitTag(explicitTagTy, pc);
        }
        emitUleb((uint32_t(bOp) << 2u) | uint32_t(pc));
    }
    void exprExtInst(UirExtOp eOp, PrecisionClass pc = PrecisionClass::High32,
            uint16_t explicitTagTy = TYPE_VOID) {
        emitOp(IrOp::ExprExtInst);
        if (opNeedsExplicitTag(IrOp::ExprExtInst, eOp)) {
            emitTag(explicitTagTy, pc);
        }
        emitUleb((uint32_t(eOp) << 2u) | uint32_t(pc));
    }
    void exprTexOp(uint16_t resTy, spv::Op spvImgOp, uint32_t imgMask,
            uint32_t sampGlob, uint16_t imgTy, uint32_t extraCnt,
            PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprTexOp);
        emitTag(resTy, pc);
        emitUleb(uint32_t(spvImgOp));
        emitUleb(imgMask);
        emitUleb(sampGlob);
        emitUleb(imgTy);
        emitUleb(extraCnt);
    }
    void exprImageQuery(uint16_t resTy, spv::Op qOp, uint32_t sampGlob, uint16_t imgTy,
            uint32_t hasLod, PrecisionClass pc = PrecisionClass::High32) {
        emitOp(IrOp::ExprImageQuery);
        emitTag(resTy, pc);
        emitUleb(uint32_t(qOp));
        emitUleb(sampGlob);
        emitUleb(imgTy);
        emitUleb(hasLod);
    }
    void exprClipSpaceFixup(uint32_t uboGlobPlus1, uint32_t vec4FieldIdx) {
        emitOp(IrOp::ExprClipSpaceFixup);
        emitUleb(uboGlobPlus1);
        emitUleb(vec4FieldIdx);
    }

    // Mutate raw pools before finalize() for adversarial/malformed tests.
    std::vector<TypeRecord>& rawMatTypes() { return mMatTypes; }
    EntryRecord& rawEntry(uint32_t idx) { return mEntries[idx]; }
    std::vector<StructFieldRecord>& rawFields() { return mFields; }
    std::vector<ConstRecord>& rawConsts() { return mConsts; }
    std::vector<uint32_t>& rawConstLit32() { return mConstLit32; }
    std::vector<uint16_t>& rawConstChildren() { return mConstChildren; }
    std::vector<GlobalRecord>& rawMatGlobals() { return mMatGlobals; }
    std::vector<uint16_t>& rawIfaceGlobals() { return mIfaceGlobals; }
    std::vector<EntryRecord>& rawEntries() { return mEntries; }
    std::vector<FuncRecord>& rawFuncs() { return mFuncs; }
    std::vector<LocalVarDecl>& rawLocalVars() { return mLocalVars; }
    std::vector<FuncExtMeta>& rawFuncExt() { return mFuncExt; }
    std::vector<RawBlockRecord>& rawBlocks() { return mBlocks; }
    std::vector<uint8_t>& rawStrings() { return mStrings; }
    std::vector<uint8_t>& rawOpcodes() { return mOpcodes; }
    std::vector<uint8_t>& rawTags() { return mTags; }
    std::vector<uint8_t>& rawOperands() { return mOperands; }

    BuiltPackage finalize() const {
        std::vector<uint8_t> out(sizeof(UirHeader), 0u);
        auto alignTo = [&](size_t a) {
            while ((out.size() % a) != 0u) {
                out.push_back(0u);
            }
        };
        auto appendBytes = [&](const void* p, size_t n) {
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

        // 0: SEC_STRINGS
        hdr.sections[SEC_STRINGS] = { uint32_t(out.size()), uint32_t(mStrings.size()) };
        appendBytes(mStrings.data(), mStrings.size());

        // 1: SEC_TYPES (align 4)
        alignTo(4u);
        const uint32_t typesStart = uint32_t(out.size());
        uint32_t sharedTypeCnt = 0u;
        for (uint32_t b = 0; b < kSharedTypeCount; ++b) {
            if (mSharedTypeMask & (1u << b)) {
                ++sharedTypeCnt;
            }
        }
        const uint32_t storedTypeCnt = uint32_t(sharedTypeCnt + mMatTypes.size());
        appendBytes(&mSharedTypeMask, 4u);
        appendBytes(&storedTypeCnt, 4u);
        for (uint32_t b = 0; b < kSharedTypeCount; ++b) {
            if (mSharedTypeMask & (1u << b)) {
                appendBytes(&mSharedTypes[b], sizeof(TypeRecord));
            }
        }
        appendBytes(mMatTypes.data(), mMatTypes.size() * sizeof(TypeRecord));
        appendBytes(mFields.data(), mFields.size() * sizeof(StructFieldRecord));
        hdr.sections[SEC_TYPES] = { typesStart, uint32_t(out.size() - typesStart) };

        // 2: SEC_CONSTS (align 4)
        alignTo(4u);
        const uint32_t constsStart = uint32_t(out.size());
        const uint32_t litCnt = uint32_t(mConstLit32.size());
        const uint32_t childCnt = uint32_t(mConstChildren.size());
        appendBytes(&litCnt, 4u);
        appendBytes(&childCnt, 4u);
        appendBytes(mConsts.data(), mConsts.size() * sizeof(ConstRecord));
        appendBytes(mConstLit32.data(), mConstLit32.size() * sizeof(uint32_t));
        appendBytes(mConstChildren.data(), mConstChildren.size() * sizeof(uint16_t));
        hdr.sections[SEC_CONSTS] = { constsStart, uint32_t(out.size() - constsStart) };

        // 3: SEC_GLOBALS (align 4)
        alignTo(4u);
        const uint32_t globsStart = uint32_t(out.size());
        uint32_t sharedGlobCnt = 0u;
        for (uint32_t b = 0; b < kSharedGlobalCount; ++b) {
            if (mSharedGlobalMask & (uint64_t(1u) << b)) {
                ++sharedGlobCnt;
            }
        }
        const uint32_t storedGlobCnt = sharedGlobCnt + uint32_t(mMatGlobals.size());
        appendBytes(&mSharedGlobalMask, 8u);
        appendBytes(&storedGlobCnt, 4u);
        for (uint32_t b = 0; b < kSharedGlobalCount; ++b) {
            if (mSharedGlobalMask & (uint64_t(1u) << b)) {
                appendBytes(&mSharedGlobals[b], sizeof(GlobalRecord));
            }
        }
        appendBytes(mMatGlobals.data(), mMatGlobals.size() * sizeof(GlobalRecord));
        appendBytes(mIfaceGlobals.data(), mIfaceGlobals.size() * sizeof(uint16_t));
        hdr.sections[SEC_GLOBALS] = { globsStart, uint32_t(out.size() - globsStart) };

        // 4: SEC_ENTRIES (align 8), sorted by (shaderModel, variant, stage)
        alignTo(8u);
        const uint32_t entriesStart = uint32_t(out.size());
        std::vector<EntryRecord> sortedEntries = mEntries;
        std::sort(sortedEntries.begin(), sortedEntries.end(),
                [](const EntryRecord& a, const EntryRecord& b) {
                    const uint32_t ka = (uint32_t(a.shaderModel) << 16u) |
                            (uint32_t(a.variant) << 8u) | uint32_t(a.stage);
                    const uint32_t kb = (uint32_t(b.shaderModel) << 16u) |
                            (uint32_t(b.variant) << 8u) | uint32_t(b.stage);
                    return ka < kb;
                });
        appendBytes(sortedEntries.data(), sortedEntries.size() * sizeof(EntryRecord));
        if (!mComputeMeta.empty()) {
            appendBytes(mComputeMeta.data(), mComputeMeta.size() * sizeof(ComputeEntryMeta));
        }
        hdr.sections[SEC_ENTRIES] = { entriesStart, uint32_t(out.size() - entriesStart) };

        // 5: SEC_FUNCS (align 4)
        alignTo(4u);
        const uint32_t funcsStart = uint32_t(out.size());
        if ((mHeaderFlags & HDR_HAS_FUNC_EXT) != 0u) {
            const uint32_t lvCnt = uint32_t(mLocalVars.size());
            appendBytes(&lvCnt, sizeof(lvCnt));
            appendBytes(mFuncs.data(), mFuncs.size() * sizeof(FuncRecord));
            appendBytes(mLocalVars.data(), mLocalVars.size() * sizeof(LocalVarDecl));
            std::vector<FuncExtMeta> paddedExt = mFuncExt;
            if (paddedExt.size() < mFuncs.size()) {
                paddedExt.resize(mFuncs.size(), FuncExtMeta{ 0u, 0u, 0u });
            }
            appendBytes(paddedExt.data(), mFuncs.size() * sizeof(FuncExtMeta));
        } else {
            appendBytes(mFuncs.data(), mFuncs.size() * sizeof(FuncRecord));
            appendBytes(mLocalVars.data(), mLocalVars.size() * sizeof(LocalVarDecl));
        }
        hdr.sections[SEC_FUNCS] = { funcsStart, uint32_t(out.size() - funcsStart) };

        // 6: SEC_BLOCKS (align 4)
        alignTo(4u);
        const uint32_t blocksStart = uint32_t(out.size());
        appendBytes(mBlocks.data(), mBlocks.size() * sizeof(RawBlockRecord));
        hdr.sections[SEC_BLOCKS] = { blocksStart, uint32_t(out.size() - blocksStart) };

        // 7..9: SoA streams
        hdr.sections[SEC_OPCODES] = { uint32_t(out.size()), uint32_t(mOpcodes.size()) };
        appendBytes(mOpcodes.data(), mOpcodes.size());
        hdr.sections[SEC_TYPETAGS] = { uint32_t(out.size()), uint32_t(mTags.size()) };
        appendBytes(mTags.data(), mTags.size());
        hdr.sections[SEC_OPERANDS] = { uint32_t(out.size()), uint32_t(mOperands.size()) };
        appendBytes(mOperands.data(), mOperands.size());

        std::memcpy(out.data(), &hdr, sizeof(hdr));

        BuiltPackage pkg;
        pkg.mainBuf = makeAlignedBuffer(out, 8u);
        if (!mMslProfiles.empty() || !mMslDescs.empty()) {
            std::vector<uint8_t> sb;
            const uint16_t pCnt = uint16_t(mMslProfiles.size());
            const uint16_t dCnt = uint16_t(mMslDescs.size());
            auto sbAppend = [&](const void* p, size_t n) {
                if (n > 0u) {
                    const auto* b = reinterpret_cast<const uint8_t*>(p);
                    sb.insert(sb.end(), b, b + n);
                }
            };
            sbAppend(&pCnt, 2u);
            sbAppend(&dCnt, 2u);
            sbAppend(mMslProfiles.data(), mMslProfiles.size() * sizeof(MslProfileSlice));
            sbAppend(mMslDescs.data(), mMslDescs.size() * sizeof(MslSidebandDesc));
            pkg.sidebandBuf = makeAlignedBuffer(sb, 4u);
        }
        return pkg;
    }

private:
    std::vector<uint8_t> mStrings;
    uint32_t mSharedTypeMask = 0u;
    TypeRecord mSharedTypes[kSharedTypeCount] = {};
    std::vector<TypeRecord> mMatTypes;
    std::vector<StructFieldRecord> mFields;
    std::vector<ConstRecord> mConsts;
    std::vector<uint32_t> mConstLit32;
    std::vector<uint16_t> mConstChildren;
    uint64_t mSharedGlobalMask = 0u;
    GlobalRecord mSharedGlobals[kSharedGlobalCount] = {};
    std::vector<GlobalRecord> mMatGlobals;
    std::vector<uint16_t> mIfaceGlobals;
    std::vector<EntryRecord> mEntries;
    std::vector<ComputeEntryMeta> mComputeMeta;
    uint16_t mHeaderFlags = HDR_NONE;
    std::vector<FuncRecord> mFuncs;
    std::vector<LocalVarDecl> mLocalVars;
    std::vector<FuncExtMeta> mFuncExt;
    std::vector<RawBlockRecord> mBlocks;
    RawBlockRecord mCurBlock = {};
    std::vector<uint8_t> mOpcodes;
    std::vector<uint8_t> mTags;
    std::vector<uint8_t> mOperands;
    std::vector<MslProfileSlice> mMslProfiles;
    std::vector<MslSidebandDesc> mMslDescs;
};

// Shared minimal valid VS builder
BuiltPackage buildMinimalVsPackage() {
    UirTestBuilder b;
    const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
            spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);
    b.beginBlock();
    b.stmtStoreGlobal(glPos);
    b.exprConst(CONST_VEC4_0001);
    const uint32_t blk = b.endBlock();
    const uint16_t fn = b.addFunc(blk);
    const uint32_t ifs = b.addIfaceSlice({ glPos });
    b.addEntry(1u, 0u, 0u, fn, ifs, 1u);
    return b.finalize();
}

// Shared builder for Tests 1a / 1b / 1c (SPEC_ID_EMULATE_TEXTURE_GATHER)
BuiltPackage buildEmulateGatherPackage() {
    UirTestBuilder b;
    const uint16_t texName = b.addString("materialParams_tex");
    const uint16_t texG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
            TYPE_SIMG_2D, 2u, 0u, "materialParams_tex", GF_RELAXED,
            PrecisionClass::RelaxedHalf16);
    const uint16_t uvG = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u, GF_NONE, "uv");
    const uint16_t outG = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE,
            "fragColor");

    const uint16_t scEmul = b.addSpecBool(SPEC_ID_EMULATE_TEXTURE_GATHER, false);
    const uint16_t scUser = b.addSpecBool(5u, false);
    const uint16_t scOr = b.addSpecOp(TYPE_BOOL, spv::Op::OpLogicalOr, { scEmul, scUser });
    const uint16_t offConst = b.addComposite(TYPE_IVEC2, { CONST_I1, CONST_I0 });

    const uint32_t thenB = b.beginBlock();
    b.stmtStoreGlobal(outG);
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleExplicitLod,
            uint32_t(spv::ImageOperandsMask::Lod) | uint32_t(spv::ImageOperandsMask::ConstOffset),
            texG, TYPE_IMG_2D, 2u);
    b.exprLoadGlobal(uvG);
    b.exprConst(CONST_F0);
    b.exprConst(offConst);
    b.endBlock();

    const uint32_t elseB = b.beginBlock();
    b.stmtStoreGlobal(outG);
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageGather, 0u, texG, TYPE_IMG_2D, 0u);
    b.exprLoadGlobal(uvG);
    b.exprConst(CONST_I0);
    b.endBlock();

    const uint32_t rootB = b.beginBlock();
    b.stmtIfElse(thenB + 1u, elseB + 1u);
    b.exprConst(scOr);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    const uint32_t ifs = b.addIfaceSlice({ texG, uvG, outG });
    const uint8_t prof = b.addMslProfile({
        { 2u, 0u, 0x03u, 2u, texName, 0u },
    });
    b.addEntry(1u, 1u, 0u, fn, ifs, 3u, FEAT_USES_TEX_GATHER, 0xFFFFu, prof);
    return b.finalize();
}

// ============================================================================
// Group A — All 14 Adversarial Checks Ported 1-to-1 from break_it_test.cpp
// ============================================================================

#if defined(FILAIR_ENABLE_GLSL)
TEST(FilairTest, SpecIdEmulateGatherGlslEs300Native) {
    const BuiltPackage bp = buildEmulateGatherPackage();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    RehydrateOptions opts{};
    opts.specMode = SpecConstMode::NATIVE;
    opts.es310 = false;
    std::string glsl;
    ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
    EXPECT_EQ(glsl.find("_filair_gather2D"), std::string::npos);
    EXPECT_EQ(glsl.find("textureGather"), std::string::npos);
    EXPECT_EQ(glsl.find("SPIRV_CROSS_CONSTANT_ID_2045"), std::string::npos);
    EXPECT_NE(glsl.find("textureLodOffset("), std::string::npos);
}
#endif

#if defined(FILAIR_ENABLE_MSL)
TEST(FilairTest, SpecIdEmulateGatherMslNative) {
    const BuiltPackage bp = buildEmulateGatherPackage();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    RehydrateOptions opts{};
    opts.specMode = SpecConstMode::NATIVE;
    std::string msl;
    ASSERT_TRUE(rehydrateMsl(pkg, 0u, opts, msl));
    EXPECT_EQ(msl.find("function_constant(2045)"), std::string::npos);
    EXPECT_NE(msl.find("function_constant(5)"), std::string::npos);
}
#endif

#if defined(FILAIR_ENABLE_SPIRV)
TEST(FilairTest, SpecIdEmulateGatherSpirvNative) {
    const BuiltPackage bp = buildEmulateGatherPackage();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    RehydrateOptions opts{};
    opts.specMode = SpecConstMode::NATIVE;
    std::vector<uint32_t> spv;
    ASSERT_TRUE(rehydrateSpirv(pkg, 0u, opts, spv));
    std::string diag;
    EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
    const SpirvInspection info = inspectSpirv(spv);
    EXPECT_FALSE(info.hasSpecId(SPEC_ID_EMULATE_TEXTURE_GATHER));
    EXPECT_TRUE(info.hasSpecId(5u));
}
#endif

TEST(FilairTest, OpFUnordNanSemantics) {
    UirTestBuilder b;
    const uint16_t inA = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u, GF_NONE, "inA");
    const uint16_t inB = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 1u, GF_NONE, "inB");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");

    const uint32_t rootB = b.beginBlock();
    b.stmtLet(); b.exprLoadGlobal(inA); // dist 1 after second let
    b.stmtLet(); b.exprLoadGlobal(inB); // dist 0

    b.stmtStoreGlobal(outC);
    b.exprConstruct(TYPE_VEC4, 3u);
    // scalar: OpFUnordEqual(a.x, b.x) ? 1.0 : 0.0
    b.exprSelect(TYPE_FLOAT);
    b.exprBinary(BOP_FUNORD_EQ);
    b.exprSwizzleSame({ 0u }); b.exprLocalLet(1u);
    b.exprSwizzleSame({ 0u }); b.exprLocalLet(0u);
    b.exprConst(CONST_F1);
    b.exprConst(CONST_F0);
    // scalar: OpFUnordLessThan(a.y, b.y) ? 1.0 : 0.0
    b.exprSelect(TYPE_FLOAT);
    b.exprBinary(BOP_FUNORD_LT);
    b.exprSwizzleSame({ 1u }); b.exprLocalLet(1u);
    b.exprSwizzleSame({ 1u }); b.exprLocalLet(0u);
    b.exprConst(CONST_F1);
    b.exprConst(CONST_F0);
    // vector: OpFUnordLessThan(a, b) & OpFUnordEqual(a, b) -> select(vec2)
    b.exprSelect(TYPE_VEC2);
    b.exprBinary(BOP_LOGICAL_AND);
    b.exprBinary(BOP_FUNORD_LT); b.exprLocalLet(1u); b.exprLocalLet(0u);
    b.exprBinary(BOP_FUNORD_EQ); b.exprLocalLet(1u); b.exprLocalLet(0u);
    b.exprConst(CONST_VEC2_1);
    b.exprConst(CONST_VEC2_0);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    const uint32_t ifs = b.addIfaceSlice({ inA, inB, outC });
    b.addEntry(1u, 1u, 0u, fn, ifs, 3u);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_MSL) || defined(FILAIR_ENABLE_SPIRV)
    const RehydrateOptions opts{};
#endif

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_EQ(glsl.find("not(notEqual("), std::string::npos);
        EXPECT_NE(glsl.find("not(greaterThanEqual("), std::string::npos);
        EXPECT_NE(glsl.find("equal(lessThan("), std::string::npos);
        EXPECT_NE(glsl.find("!("), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, opts, msl));
        EXPECT_NE(msl.find("!("), std::string::npos);
        EXPECT_NE(msl.find(" < "), std::string::npos);
        EXPECT_NE(msl.find(" > "), std::string::npos);
        EXPECT_NE(msl.find(">="), std::string::npos);
        EXPECT_EQ(msl.find("!= "), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, opts, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_TRUE(info.hasOpcode(spv::Op::OpFUnordEqual));
        EXPECT_TRUE(info.hasOpcode(spv::Op::OpFUnordLessThan));
    }
#endif
}

TEST(FilairTest, MslExtInstAndSmodSignCasts) {
    UirTestBuilder b;
    const uint16_t inA = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 0u, GF_FLAT, "inA");
    const uint16_t inB = b.addIoGlobal(spv::StorageClass::Input, TYPE_UINT, 1u, GF_FLAT, "inB");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_INT, 0u, GF_NONE, "outC");

    const uint32_t rootB = b.beginBlock();
    b.stmtStoreGlobal(outC);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
    // EOP_UMIN(a, b) with int result tag
    b.exprExtInst(EOP_UMIN, PrecisionClass::High32, TYPE_INT);
    b.exprLoadGlobal(inA);
    b.exprLoadGlobal(inB);
    // EOP_SABS(b)
    b.exprExtInst(EOP_SABS, PrecisionClass::High32, TYPE_INT);
    b.exprLoadGlobal(inB);
    // EOP_SSIGN(b)
    b.exprExtInst(EOP_SSIGN, PrecisionClass::High32, TYPE_INT);
    b.exprLoadGlobal(inB);
    // BOP_SMOD(a, b) with uint result tag (converted to int by outer BOP_IADD)
    b.exprBinary(BOP_SMOD, PrecisionClass::High32, TYPE_UINT);
    b.exprLoadGlobal(inA);
    b.exprLoadGlobal(inB);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    const uint32_t ifs = b.addIfaceSlice({ inA, inB, outC });
    b.addEntry(1u, 1u, 0u, fn, ifs, 3u, FEAT_USES_SMOD);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_MSL) || defined(FILAIR_ENABLE_SPIRV)
    const RehydrateOptions opts{};
#endif

#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, opts, msl));
        EXPECT_EQ(msl.find("min(in."), std::string::npos);
        EXPECT_EQ(msl.find("abs(in."), std::string::npos);
        EXPECT_NE(msl.find("_filair_ssign(int("), std::string::npos);
        EXPECT_NE(msl.find("uint("), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("_filair_smod("), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        // SPIR-V allows mixed-sign OpSMod/UMin/SAbs/SSign on identical 32-bit integer widths.
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, opts, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_TRUE(info.hasOpcode(spv::Op::OpSMod));
    }
#endif
}

TEST(FilairTest, MslTextureProjVec3DividesByZ) {
    UirTestBuilder b;
    const uint16_t texName = b.addString("materialParams_projTex");
    const uint16_t texG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
            TYPE_SIMG_2D, 2u, 0u, "materialParams_projTex");
    const uint16_t uvwG = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC3, 0u, GF_NONE, "uvw");
    const uint16_t outG = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE,
            "fragColor");

    const uint32_t rootB = b.beginBlock();
    b.stmtStoreGlobal(outG);
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleProjImplicitLod, 0u, texG, TYPE_IMG_2D, 0u);
    b.exprLoadGlobal(uvwG);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    const uint32_t ifs = b.addIfaceSlice({ texG, uvwG, outG });
    const uint8_t prof = b.addMslProfile({
        { 2u, 0u, 0x03u, 2u, texName, 0u },
    });
    b.addEntry(1u, 1u, 0u, fn, ifs, 3u, FEAT_NONE, 0xFFFFu, prof);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_MSL) || defined(FILAIR_ENABLE_SPIRV)
    const RehydrateOptions opts{};
#endif

#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, opts, msl));
        EXPECT_EQ(msl.find(".w)"), std::string::npos);
        EXPECT_NE(msl.find(".xy / "), std::string::npos);
        EXPECT_NE(msl.find(".z)"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("textureProj("), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, opts, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        EXPECT_TRUE(inspectSpirv(spv).hasOpcode(spv::Op::OpImageSampleProjImplicitLod));
    }
#endif
}

TEST(FilairTest, MalformedSpecOpCycleAndOobIndicesRejected) {
    // (a) Self-cycle cid 32 -> (32, 32)
    {
        UirTestBuilder b;
        b.addSpecOp(TYPE_INT, spv::Op::OpIAdd, { 32u, 32u });
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
        EXPECT_FALSE(pkg.valid());
    }
    // (b) Forward reference cid 32 -> (33, CONST_I1)
    {
        UirTestBuilder b;
        b.addSpecOp(TYPE_INT, spv::Op::OpIAdd, { 33u, CONST_I1 });
        b.addSpecScalar(TYPE_INT, 1u, 7u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
        EXPECT_FALSE(pkg.valid());
    }
    // (c) OOB EntryRecord::rootFuncId
    {
        UirTestBuilder b;
        const uint32_t blk = b.beginBlock();
        b.stmtReturn();
        b.endBlock();
        b.addFunc(blk);
        b.addEntry(1u, 0u, 0u, 999u, 0u, 0u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
        EXPECT_FALSE(pkg.valid());
    }
    // (d) OOB FuncRecord::rootBlockId
    {
        UirTestBuilder b;
        const uint32_t blk = b.beginBlock();
        b.stmtReturn();
        b.endBlock();
        (void)blk;
        const uint16_t fn = b.addFunc(999u);
        b.addEntry(1u, 0u, 0u, fn, 0u, 0u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
        EXPECT_FALSE(pkg.valid());
    }
    // (e) Unsupported SpecOp opcode (OpFAdd)
    {
        UirTestBuilder b;
        b.addSpecOp(TYPE_FLOAT, spv::Op::OpFAdd, { CONST_F1, CONST_F2 });
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
        EXPECT_FALSE(pkg.valid());
    }
}

TEST(FilairTest, MalformedUnalignedBasePointerRejected) {
    const BuiltPackage bp = buildMinimalVsPackage();
    const std::vector<uint8_t> raw(bp.mainBuf.data(), bp.mainBuf.data() + bp.mainBuf.size());

    UirPackageView pkg;
    EXPECT_FALSE(pkg.parse(nullptr, raw.size()));
    EXPECT_FALSE(pkg.valid());
    EXPECT_FALSE(pkg.parse(bp.mainBuf.data(), sizeof(UirHeader) - 1u));
    EXPECT_FALSE(pkg.valid());

    // Non-zero unaligned offsets +1..+7 MUST be rejected.
    for (size_t shift = 1u; shift <= 7u; ++shift) {
        AlignedBuffer unaligned = makeAlignedBuffer(raw, 8u, shift, 0x5Au, true);
        EXPECT_FALSE(pkg.parse(unaligned.data(), unaligned.size())) << "shift=" << shift;
        EXPECT_FALSE(pkg.valid());
    }
    // 1..7 leading 0x00 EIFF alignment-padding bytes to an 8B boundary MUST be accepted.
    for (size_t pad = 1u; pad <= 7u; ++pad) {
        AlignedBuffer padded = makeAlignedBuffer(raw, 8u, pad, 0x00u, true);
        EXPECT_TRUE(pkg.parse(padded.data(), padded.size())) << "pad=" << pad;
        EXPECT_TRUE(pkg.valid());
    }
}

TEST(FilairTest, BlockStructPreservesHasHighpMember) {
    UirTestBuilder b;
    const uint16_t f0 = b.addField(TYPE_VEC4, 0u, 0u, FF_NONE);
    const uint16_t highUbo = b.addStructType(TF_IS_BLOCK | TF_HAS_HIGHP_MEMBER, f0, 1u,
            b.addString("MyUbo"));
    const uint16_t f1 = b.addField(TYPE_VEC4, 0u, 0u, FF_RELAXED_PREC);
    const uint16_t medUbo = b.addStructType(TF_IS_BLOCK, f1, 1u, b.addString("MedUbo"));

    const uint16_t highG = b.addSetBndGlobal(spv::StorageClass::Uniform, highUbo, 0u, 0u, "myUbo");
    const uint16_t medG = b.addSetBndGlobal(spv::StorageClass::Uniform, medUbo, 0u, 1u, "medUbo");
    const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
            spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);

    const uint32_t rootB = b.beginBlock();
    b.stmtStoreGlobal(glPos);
    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(highG, 1u); b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(medG, 1u); b.exprConst(CONST_I0);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    const uint32_t ifs = b.addIfaceSlice({ highG, medG, glPos });
    b.addEntry(1u, 0u, 0u, fn, ifs, 3u);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    EXPECT_EQ(pkg.type(highUbo).flags & (TF_IS_BLOCK | TF_HAS_HIGHP_MEMBER),
            uint8_t(TF_IS_BLOCK | TF_HAS_HIGHP_MEMBER));
    EXPECT_EQ(pkg.type(medUbo).flags & (TF_IS_BLOCK | TF_HAS_HIGHP_MEMBER),
            uint8_t(TF_IS_BLOCK));

#if defined(FILAIR_ENABLE_GLSL)
    for (bool scal : { false, true }) {
        RehydrateOptions opts{};
        opts.scalarizeHighpStructs = scal;
        std::string glsl;
        EXPECT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("MyUbo"), std::string::npos);
        EXPECT_NE(glsl.find("MedUbo"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
    }
#endif
}

TEST(FilairTest, NestedNonBlockStructHighpFlagIndependent) {
    UirTestBuilder b;
    const uint16_t mf0 = b.addField(TYPE_VEC4, 0u, 0u, FF_RELAXED_PREC);
    const uint16_t medInner = b.addStructType(TF_NONE, mf0, 1u, b.addString("MedInner"));
    const uint16_t mf1 = b.addField(medInner, 0u, 0u, FF_RELAXED_PREC);
    const uint16_t medOuter = b.addStructType(TF_NONE, mf1, 1u, b.addString("MedOuter"));

    const uint16_t hf0 = b.addField(TYPE_VEC4, 0u, 0u, FF_NONE);
    const uint16_t highInner = b.addStructType(TF_HAS_HIGHP_MEMBER, hf0, 1u,
            b.addString("HighInner"));
    const uint16_t hf1 = b.addField(highInner, 0u, 0u, FF_NONE);
    const uint16_t highOuter = b.addStructType(TF_HAS_HIGHP_MEMBER, hf1, 1u,
            b.addString("HighOuter"));

    const uint16_t uboF0 = b.addField(medOuter, 0u, 0u, FF_RELAXED_PREC);
    b.addField(highOuter, 16u, 0u, FF_NONE);
    const uint16_t uboName = b.addString("NestedUbo");
    const uint16_t uboTy = b.addStructType(TF_IS_BLOCK | TF_HAS_HIGHP_MEMBER, uboF0, 2u, uboName);

    const uint16_t uboFieldNm = b.addString("nestedUbo");
    const uint16_t uboG = b.addSetBndGlobal(spv::StorageClass::Uniform, uboTy, 0u, 0u, "nestedUbo");
    const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
            spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);

    const uint32_t rootB = b.beginBlock();
    b.stmtStoreGlobal(glPos);
    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(uboG, 3u); b.exprConst(CONST_I0); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(uboG, 3u); b.exprConst(CONST_I1); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    const uint32_t ifs = b.addIfaceSlice({ uboG, glPos });
    const uint8_t prof = b.addMslProfile({ { 0u, 0u, 0x03u, 0u, uboFieldNm, uboName } });
    b.addEntry(1u, 0u, 0u, fn, ifs, 2u, FEAT_NONE, 0xFFFFu, prof);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    EXPECT_EQ(pkg.type(medOuter).flags & TF_HAS_HIGHP_MEMBER, 0u);
    EXPECT_NE(pkg.type(highOuter).flags & TF_HAS_HIGHP_MEMBER, 0u);

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        EXPECT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        EXPECT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
    }
#endif
}

TEST(FilairTest, InvariantGlobalAndPerVertexPreserved) {
    UirTestBuilder b;
    const uint16_t pvF0 = b.addField(TYPE_VEC4, 0xFFFFu, 0u, FF_BUILTIN_POS | FF_INVARIANT);
    const uint16_t pvTy = b.addSharedStruct(kSharedTypeSlotPerVertex, TF_IS_BLOCK, pvF0, 1u,
            b.addString("gl_PerVertex"));
    GlobalRecord pvGr{};
    pvGr.storageClass = uint8_t(spv::StorageClass::Output);
    pvGr.precClass = uint8_t(PrecisionClass::High32);
    pvGr.valueTypeId = pvTy;
    pvGr.ptrTypeId = b.addPtrType(spv::StorageClass::Output, pvTy);
    const uint16_t pvG = b.addSharedGlobal(SGLOB_POSITION, pvGr);
    const uint16_t outV = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
            GF_INVARIANT, "outV");

    const uint32_t rootB = b.beginBlock();
    b.stmtStoreChainGlobal(pvG, 1u);
    b.exprConst(CONST_I0);
    b.exprConst(CONST_VEC4_0001);
    b.stmtStoreGlobal(outV);
    b.exprConst(CONST_VEC4_1);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    const uint32_t ifs = b.addIfaceSlice({ pvG, outV });
    b.addEntry(1u, 0u, 0u, fn, ifs, 2u);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        EXPECT_NE(glsl.find("invariant gl_Position;"), std::string::npos);
        EXPECT_NE(glsl.find("invariant out "), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_FALSE(info.invariantGlobals.empty());
        EXPECT_FALSE(info.invariantMembers.empty());
    }
#endif
}

TEST(FilairTest, ComputeGroupSizeSpecOp) {
    UirTestBuilder b;
    const uint16_t scX = b.addSpecScalar(TYPE_UINT, 10u, 8u);
    const uint16_t scMul = b.addSpecOp(TYPE_UINT, spv::Op::OpIMul, { scX, CONST_U2 });
    const uint32_t rootB = b.beginBlock();
    b.stmtReturn();
    b.endBlock();
    const uint16_t fn = b.addFunc(rootB);
    const uint16_t cm = b.addComputeMeta(scMul, 4u, 1u, 0x01u);
    b.addEntry(2u, 2u, 0u, fn, 0u, 0u, FEAT_NONE, cm);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

    uint32_t gs[3] = {};
    RehydrateOptions opts{};
    ASSERT_TRUE(pkg.getComputeGroupSize(0u, opts, gs));
    EXPECT_EQ(gs[0], 16u);
    EXPECT_EQ(gs[1], 4u);
    EXPECT_EQ(gs[2], 1u);

    const SpecConstOverride ov = { 10u, uint32_t(12u) };
    opts.specOverrides = &ov;
    opts.specOverrideCount = 1u;
    ASSERT_TRUE(pkg.getComputeGroupSize(0u, opts, gs));
    EXPECT_EQ(gs[0], 24u);
    EXPECT_EQ(gs[1], 4u);
    EXPECT_EQ(gs[2], 1u);

#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_TRUE(info.hasLocalSize);
        EXPECT_EQ(info.localSize[0], 16u);
        EXPECT_EQ(info.localSize[1], 4u);
        EXPECT_EQ(info.localSize[2], 1u);

        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, opts, spv));
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection infoOv = inspectSpirv(spv);
        EXPECT_EQ(infoOv.localSize[0], 24u);
    }
#endif

    // Malformed OOB auxMetaIdx & OOB spec constId rejected by parse().
    {
        UirTestBuilder bad1;
        const uint32_t b0 = bad1.beginBlock(); bad1.stmtReturn(); bad1.endBlock();
        bad1.addEntry(2u, 2u, 0u, bad1.addFunc(b0), 0u, 0u, FEAT_NONE, 5u);
        const BuiltPackage badBp = bad1.finalize();
        UirPackageView badPkg;
        EXPECT_FALSE(badBp.parseInto(badPkg));
    }
    {
        UirTestBuilder bad2;
        const uint32_t b0 = bad2.beginBlock(); bad2.stmtReturn(); bad2.endBlock();
        const uint16_t badCm = bad2.addComputeMeta(999u, 1u, 1u, 0x01u);
        bad2.addEntry(2u, 2u, 0u, bad2.addFunc(b0), 0u, 0u, FEAT_NONE, badCm);
        const BuiltPackage badBp = bad2.finalize();
        UirPackageView badPkg;
        EXPECT_FALSE(badBp.parseInto(badPkg));
    }
}

TEST(FilairTest, SpecConstantCompositeNativeAndFold) {
    UirTestBuilder b;
    const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
            spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);
    const uint16_t scX = b.addSpecFloat(10u, 1.0f);
    const uint16_t scVec = b.addComposite(TYPE_VEC4, { scX, CONST_F0, CONST_F0, scX });

    const uint32_t rootB = b.beginBlock();
    b.stmtStoreGlobal(glPos);
    b.exprConst(scVec);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    const uint32_t ifs = b.addIfaceSlice({ glPos });
    b.addEntry(1u, 0u, 0u, fn, ifs, 1u);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

    RehydrateOptions nativeOpts{};
    nativeOpts.specMode = SpecConstMode::NATIVE;

    const SpecConstOverride ov = { 10u, 2.0f };
    RehydrateOptions foldOpts{};
    foldOpts.specMode = SpecConstMode::FOLD_AND_PRUNE;
    foldOpts.specOverrides = &ov;
    foldOpts.specOverrideCount = 1u;

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glslNat, glslFold;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, nativeOpts, glslNat));
        EXPECT_NE(glslNat.find("SPIRV_CROSS_CONSTANT_ID_10"), std::string::npos);
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, foldOpts, glslFold));
        EXPECT_NE(glslFold.find("2.0"), std::string::npos);
        EXPECT_EQ(glslFold.find("SPIRV_CROSS_CONSTANT_ID_10"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string mslNat, mslFold;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, nativeOpts, mslNat));
        EXPECT_NE(mslNat.find("function_constant(10)"), std::string::npos);
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, foldOpts, mslFold));
        EXPECT_NE(mslFold.find("2.0f"), std::string::npos);
        EXPECT_EQ(mslFold.find("function_constant(10)"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spvNat, spvFold;
        std::string diag;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, nativeOpts, spvNat));
        EXPECT_TRUE(validateSpirv13(spvNat, diag)) << diag;
        const SpirvInspection inNat = inspectSpirv(spvNat);
        EXPECT_TRUE(inNat.hasSpecId(10u));
        EXPECT_TRUE(inNat.hasOpcode(spv::Op::OpSpecConstantComposite));

        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, foldOpts, spvFold));
        EXPECT_TRUE(validateSpirv13(spvFold, diag)) << diag;
        const SpirvInspection inFold = inspectSpirv(spvFold);
        EXPECT_TRUE(inFold.hasOpcode(spv::Op::OpConstantComposite));
        EXPECT_FALSE(inFold.hasOpcode(spv::Op::OpSpecConstant));
    }
#endif
}

TEST(FilairTest, AppendFloatLitRoundTripAndLocaleSafety) {
    struct LocaleGuard {
        std::string saved;
        LocaleGuard() {
            const char* cur = std::setlocale(LC_NUMERIC, nullptr);
            if (cur) {
                saved = cur;
            }
        }
        ~LocaleGuard() {
            if (!saved.empty()) {
                std::setlocale(LC_NUMERIC, saved.c_str());
            } else {
                std::setlocale(LC_NUMERIC, "C");
            }
        }
    } localeGuard;

    const float kEdgeFloats[] = {
        0.0f, -0.0f, 1.0f, -1.0f, 0.5f, -0.5f, 2.0f,
        1e-6f, 1e-30f, 1e30f, 3.1415927f, 0.33333334f, 0.1f,
        0.00012345679f, 16777216.0f, -16777215.0f,
        FLT_MIN, FLT_MAX, 1.1754942e-38f,
    };

    const char* kTryLocales[] = { "C", "de_DE.UTF-8", "fr_FR.UTF-8", "es_ES.UTF-8" };
    for (const char* loc : kTryLocales) {
        if (std::setlocale(LC_NUMERIC, loc) == nullptr) {
            continue;
        }
        for (float f : kEdgeFloats) {
            const uint32_t bits = floatToBits(f);
            TextBuffer bufGlsl;
            appendFloatLit(bufGlsl, bits, /*isMsl=*/false, /*asHalf=*/false);
            const std::string sGlsl = toStdString(bufGlsl);
            EXPECT_EQ(sGlsl.find(','), std::string::npos) << "loc=" << loc << " str=" << sGlsl;
            EXPECT_NE(sGlsl.find_first_of(".eE"), std::string::npos) << "str=" << sGlsl;

            // Round-trip under "C" locale to verify exact IEEE-754 bit pattern.
            std::setlocale(LC_NUMERIC, "C");
            char* endPtr = nullptr;
            const float parsed = std::strtof(sGlsl.c_str(), &endPtr);
            EXPECT_EQ(endPtr, sGlsl.c_str() + sGlsl.size());
            EXPECT_EQ(floatToBits(parsed), bits) << "str=" << sGlsl;
            std::setlocale(LC_NUMERIC, loc);

            TextBuffer bufMslF, bufMslH;
            appendFloatLit(bufMslF, bits, true, false);
            appendFloatLit(bufMslH, bits, true, true);
            const std::string sMslF = toStdString(bufMslF);
            const std::string sMslH = toStdString(bufMslH);
            EXPECT_EQ(sMslF.back(), 'f');
            EXPECT_EQ(sMslH.back(), 'h');
            EXPECT_EQ(sMslF.find(','), std::string::npos);
        }
    }

    // NaN / +Inf / -Inf
    const uint32_t nanBits = 0x7FC00000u;
    const uint32_t posInfBits = 0x7F800000u;
    const uint32_t negInfBits = 0xFF800000u;
    TextBuffer out;
    appendFloatLit(out, nanBits, true, false);
    EXPECT_EQ(toStdString(out), "NAN");
    out.clear(); appendFloatLit(out, nanBits, true, true);
    EXPECT_EQ(toStdString(out), "half(NAN)");
    out.clear(); appendFloatLit(out, posInfBits, true, false);
    EXPECT_EQ(toStdString(out), "INFINITY");
    out.clear(); appendFloatLit(out, negInfBits, true, false);
    EXPECT_EQ(toStdString(out), "(-INFINITY)");
    out.clear(); appendFloatLit(out, nanBits, false, false);
    EXPECT_EQ(toStdString(out), "(0.0 / 0.0)");
    out.clear(); appendFloatLit(out, posInfBits, false, false);
    EXPECT_EQ(toStdString(out), "(1.0 / 0.0)");
    out.clear(); appendFloatLit(out, negInfBits, false, false);
    EXPECT_EQ(toStdString(out), "(-1.0 / 0.0)");
}

// ============================================================================
// Group B — Mandatory M1A_5 Feature & Security Test Cases
// ============================================================================

TEST(FilairTest, ArrayStrideInlineExtendedAndEscaped) {
    UirTestBuilder b;
    const uint16_t len2 = CONST_U2;

    // 1. Inline <= 1020 B (16 B, 1020 B — verify widthOrDim == 0 byte-compat with v1)
    const uint16_t arr16 = b.addArrayTypeInline(TYPE_FLOAT, len2, 16u);
    const uint16_t arr1020 = b.addArrayTypeInline(TYPE_FLOAT, len2, 1020u);

    // 2. Extended inline 1024..262,140 B
    const uint16_t arr1024 = b.addArrayTypeInline(TYPE_FLOAT, len2, 1024u);
    const uint16_t arr1040 = b.addArrayTypeInline(TYPE_FLOAT, len2, 1040u);
    const uint16_t arr2048 = b.addArrayTypeInline(TYPE_FLOAT, len2, 2048u);
    const uint16_t arrMaxInline = b.addArrayTypeInline(TYPE_FLOAT, len2, kMaxInlineArrayStride);

    // 3. Escaped TF_ARRAY_STRIDE_LIT32 (> 262,140 B, non-4B multiple 2 B, and 1040 B escaped)
    const uint16_t lit300k = b.addLit32(300000u);
    const uint16_t arr300k = b.addArrayTypeEscaped(TYPE_FLOAT, len2, lit300k);
    const uint16_t lit2 = b.addLit32(2u);
    TypeRecord f16Tr{};
    f16Tr.kind = uint8_t(TypeKind::Float);
    f16Tr.widthOrDim = 16u;
    const uint16_t f16Ty = b.addType(f16Tr);
    const uint16_t arrHalf2 = b.addArrayTypeEscaped(f16Ty, len2, lit2);
    const uint16_t lit1040 = b.addLit32(1040u);
    const uint16_t arr1040Esc = b.addArrayTypeEscaped(TYPE_FLOAT, len2, lit1040);

    // 4. RuntimeArray inline (65532 B) and escaped (131072 B > 65,535 B)
    const uint16_t rarrInline = b.addRuntimeArrayType(TYPE_FLOAT, 65532u, false, TF_STD430);
    const uint16_t rarrEsc = b.addRuntimeArrayType(TYPE_FLOAT, 131072u, false, TF_STD430);

    // Place each array at byteOffset = 0 in its own SSBO/UBO block so every byteOffset fits u16
    // and passes strict SPIR-V 1.3 validation!
    auto makeBlockGlobal = [&](uint16_t arrTy, const char* typeNm, const char* globNm,
            uint8_t bnd, bool isUbo) -> uint16_t {
        const uint16_t fIdx = b.addField(arrTy, 0u, 0u, FF_NONE);
        const uint16_t stTy = b.addStructType(
                isUbo ? TF_IS_BLOCK : uint8_t(TF_IS_BLOCK | TF_STD430),
                fIdx, 1u, b.addString(typeNm));
        return b.addSetBndGlobal(
                isUbo ? spv::StorageClass::Uniform : spv::StorageClass::StorageBuffer,
                stTy, 0u, bnd, globNm);
    };

    const uint16_t g16 = makeBlockGlobal(arr16, "Ubo16", "ubo16", 0u, true);
    const uint16_t g1020 = makeBlockGlobal(arr1020, "Ssbo1020", "ssbo1020", 1u, false);
    const uint16_t g1024 = makeBlockGlobal(arr1024, "Ssbo1024", "ssbo1024", 2u, false);
    const uint16_t g1040 = makeBlockGlobal(arr1040, "Ubo1040", "ubo1040", 3u, true);
    const uint16_t g2048 = makeBlockGlobal(arr2048, "Ubo2048", "ubo2048", 4u, true);
    const uint16_t gMaxI = makeBlockGlobal(arrMaxInline, "SsboMaxI", "ssboMaxI", 5u, false);
    const uint16_t g300k = makeBlockGlobal(arr300k, "Ubo300k", "ubo300k", 6u, true);
    const uint16_t gRarrI = makeBlockGlobal(rarrInline, "SsboRarrI", "ssboRarrI", 7u, false);
    const uint16_t gRarrE = makeBlockGlobal(rarrEsc, "SsboRarrE", "ssboRarrE", 8u, false);
    const uint16_t outG = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");

    const uint32_t rootB = b.beginBlock();
    b.stmtStoreGlobal(outG);
    b.exprConstruct(TYPE_VEC4, 4u);
    // Sum elements across all 9 blocks so every array type is emitted in SPIR-V and MSL!
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(g16, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(g1020, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(g1024, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);

    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(g1040, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(g2048, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);

    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(gMaxI, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(g300k, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);

    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(gRarrI, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(gRarrE, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    const uint32_t ifs = b.addIfaceSlice({
        g16, g1020, g1024, g1040, g2048, gMaxI, g300k, gRarrI, gRarrE, outG
    });
    const uint8_t prof = b.addMslProfile({
        { 0u, 0u, 0x03u, 0u, b.addString("ubo16"), b.addString("Ubo16") },
        { 0u, 1u, 0x03u, 1u, b.addString("ssbo1020"), b.addString("Ssbo1020") },
        { 0u, 2u, 0x03u, 1u, b.addString("ssbo1024"), b.addString("Ssbo1024") },
        { 0u, 3u, 0x03u, 0u, b.addString("ubo1040"), b.addString("Ubo1040") },
        { 0u, 4u, 0x03u, 0u, b.addString("ubo2048"), b.addString("Ubo2048") },
        { 0u, 5u, 0x03u, 1u, b.addString("ssboMaxI"), b.addString("SsboMaxI") },
        { 0u, 6u, 0x03u, 0u, b.addString("ubo300k"), b.addString("Ubo300k") },
        { 0u, 7u, 0x03u, 1u, b.addString("ssboRarrI"), b.addString("SsboRarrI") },
        { 0u, 8u, 0x03u, 1u, b.addString("ssboRarrE"), b.addString("SsboRarrE") },
    });
    b.addEntry(2u, 1u, 0u, fn, ifs, 10u, FEAT_NONE, 0xFFFFu, prof);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

    EXPECT_EQ(pkg.type(arr16).widthOrDim, 0u);
    EXPECT_EQ(pkg.type(arr1020).widthOrDim, 0u);
    EXPECT_EQ(pkg.arrayStride(pkg.type(arr16)), 16u);
    EXPECT_EQ(pkg.arrayStride(pkg.type(arr1020)), 1020u);
    EXPECT_EQ(pkg.arrayStride(pkg.type(arr1024)), 1024u);
    EXPECT_EQ(pkg.arrayStride(pkg.type(arr1040)), 1040u);
    EXPECT_EQ(pkg.arrayStride(pkg.type(arr2048)), 2048u);
    EXPECT_EQ(pkg.arrayStride(pkg.type(arrMaxInline)), 262140u);
    EXPECT_EQ(pkg.arrayStride(pkg.type(arr300k)), 300000u);
    EXPECT_EQ(pkg.arrayStride(pkg.type(arrHalf2)), 2u);
    EXPECT_EQ(pkg.arrayStride(pkg.type(arr1040Esc)), 1040u);
    EXPECT_EQ(pkg.arrayStride(pkg.type(rarrInline)), 65532u);
    EXPECT_EQ(pkg.arrayStride(pkg.type(rarrEsc)), 131072u);

#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_TRUE(info.hasArrayStride(16u));
        EXPECT_TRUE(info.hasArrayStride(1020u));
        EXPECT_TRUE(info.hasArrayStride(1024u));
        EXPECT_TRUE(info.hasArrayStride(1040u));
        EXPECT_TRUE(info.hasArrayStride(2048u));
        EXPECT_TRUE(info.hasArrayStride(262140u));
        EXPECT_TRUE(info.hasArrayStride(300000u));
        EXPECT_TRUE(info.hasArrayStride(65532u));
        EXPECT_TRUE(info.hasArrayStride(131072u));
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("spvPaddedStd140<float>"), std::string::npos);
        EXPECT_NE(msl.find("spvPaddedArrayElement<float, 1040>"), std::string::npos);
        EXPECT_NE(msl.find("spvPaddedArrayElement<float, 2048>"), std::string::npos);
        EXPECT_NE(msl.find("spvPaddedArrayElement<float, 300000>"), std::string::npos);
    }
#endif
}

TEST(FilairTest, ArrayStrideMalformedAndTypeCyclesRejected) {
    // (1) OOB litIdx
    {
        UirTestBuilder b;
        b.addArrayTypeEscaped(TYPE_FLOAT, CONST_U2, 0u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
        EXPECT_FALSE(pkg.valid());
    }
    // (2) Escaped stride == 0
    {
        UirTestBuilder b;
        b.addArrayTypeEscaped(TYPE_FLOAT, CONST_U2, b.addLit32(0u));
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
    // (3) Escaped stride > 16 MiB
    {
        UirTestBuilder b;
        b.addArrayTypeEscaped(TYPE_FLOAT, CONST_U2, b.addLit32(kMaxArrayStrideBytes + 4u));
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
    // (4) RuntimeArray escaped OOB / 0 / > 16 MiB
    for (uint32_t badStride : { 0u, kMaxArrayStrideBytes + 4u }) {
        UirTestBuilder b;
        b.addRuntimeArrayType(TYPE_FLOAT, badStride, true);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
    {
        UirTestBuilder b;
        TypeRecord tr{};
        tr.kind = uint8_t(TypeKind::RuntimeArray);
        tr.subTypeId = TYPE_FLOAT;
        tr.setEscapedArrayStride(0u); // litIdx 0 OOB
        b.addType(tr);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
    // (5) 1-hop Array & RuntimeArray self-cycle
    {
        UirTestBuilder b;
        b.addArrayTypeInline(kMaterialTypeBase, CONST_U2, 16u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
    {
        UirTestBuilder b;
        b.addRuntimeArrayType(kMaterialTypeBase, 16u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
    // (6) 2-hop Struct A -> Struct B -> Struct A cycle
    {
        UirTestBuilder b;
        const uint16_t fA = b.addField(kMaterialTypeBase + 1u);
        const uint16_t fB = b.addField(kMaterialTypeBase);
        b.addStructType(TF_NONE, fA, 1u);
        b.addStructType(TF_NONE, fB, 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
    // (7) 3-hop Struct A -> Array B -> Struct C -> Struct A cycle
    {
        UirTestBuilder b;
        const uint16_t fA = b.addField(kMaterialTypeBase + 1u); // -> Array B
        const uint16_t fC = b.addField(kMaterialTypeBase);      // -> Struct A
        b.addStructType(TF_NONE, fA, 1u);                       // 80: A
        b.addArrayTypeInline(kMaterialTypeBase + 2u, CONST_U2, 16u); // 81: B -> C
        b.addStructType(TF_NONE, fC, 1u);                       // 82: C -> A
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
    // (8) Valid non-cyclic 3-hop out-of-order DAG ACCEPTED (A -> B, A -> C -> B)
    {
        UirTestBuilder b;
        const uint16_t fA0 = b.addField(kMaterialTypeBase + 2u); // -> B (82)
        b.addField(kMaterialTypeBase + 1u);                      // -> C (81)
        const uint16_t fC0 = b.addField(kMaterialTypeBase + 2u); // -> B (82)
        const uint16_t fB0 = b.addField(TYPE_VEC4);
        b.addStructType(TF_NONE, fA0, 2u); // 80: A
        b.addStructType(TF_NONE, fC0, 1u); // 81: C
        b.addStructType(TF_NONE, fB0, 1u); // 82: B
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_TRUE(bp.parseInto(pkg));
        EXPECT_TRUE(pkg.valid());
    }
    // (9) Excessive nesting chain depth 33 > kMaxTypeNesting (32) REJECTED
    {
        UirTestBuilder b;
        uint16_t prev = TYPE_FLOAT;
        for (int i = 0; i < 33; ++i) {
            prev = b.addArrayTypeInline(prev, CONST_U1, 4u);
        }
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
}

TEST(FilairTest, ComputeGroupSizeFullSemanticsAndGraphicsZeroOverhead) {
    // (1) Graphics-only VS + FS: 0 B ComputeEntryMeta overhead
    {
        UirTestBuilder b;
        const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
                spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t vsB = b.beginBlock();
        b.stmtStoreGlobal(glPos); b.exprConst(CONST_VEC4_0001);
        b.endBlock();
        const uint32_t fsB = b.beginBlock();
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint16_t vsF = b.addFunc(vsB);
        const uint16_t fsF = b.addFunc(fsB);
        b.addEntry(1u, 0u, 0u, vsF, b.addIfaceSlice({ glPos }), 1u);
        b.addEntry(1u, 1u, 0u, fsF, b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        EXPECT_EQ(pkg.header()->sections[SEC_ENTRIES].countOrByteLen, 2u * sizeof(EntryRecord));
        uint32_t gs[3] = {};
        EXPECT_FALSE(pkg.getComputeGroupSize(0u, {}, gs));
        EXPECT_FALSE(pkg.getComputeGroupSize(1u, {}, gs));
        EXPECT_FALSE(pkg.getComputeGroupSize(0u, {}, nullptr));
        EXPECT_FALSE(pkg.getComputeGroupSize(99u, {}, gs));
    }

    // (2)-(6) Literal, SpecScalar overrides, Null -> 0, Lazy OpSelect, Exponential DAG budget
    {
        UirTestBuilder b;
        const uint32_t emptyB = b.beginBlock();
        b.stmtReturn();
        b.endBlock();
        const uint16_t fn = b.addFunc(emptyB);

        const uint16_t scX = b.addSpecScalar(TYPE_UINT, 1u, 8u);
        const uint16_t scY = b.addSpecScalar(TYPE_INT, 2u, 4u);
        const uint16_t scZ = b.addSpecBool(3u, true);
        const uint16_t cNull = b.addConstNull(TYPE_UINT);

        // Exponential 20-level diamond DAG (2^20 paths)
        uint16_t dag = CONST_U1;
        for (int i = 0; i < 20; ++i) {
            dag = b.addSpecOp(TYPE_UINT, spv::Op::OpIAdd, { dag, dag });
        }
        // Lazy OpSelect short-circuits untaken deep DAG arm
        const uint16_t lazyT = b.addSpecOp(TYPE_UINT, spv::Op::OpSelect,
                { CONST_TRUE, CONST_U2, dag });
        const uint16_t lazyF = b.addSpecOp(TYPE_UINT, spv::Op::OpSelect,
                { CONST_FALSE, dag, CONST_U3 });

        const uint16_t cmLit = b.addComputeMeta(8u, 4u, 2u, 0x00u);
        const uint16_t cmSpec = b.addComputeMeta(scX, scY, scZ, 0x07u);
        const uint16_t cmNull = b.addComputeMeta(cNull, 1u, 1u, 0x01u);
        const uint16_t cmLazy = b.addComputeMeta(lazyT, lazyF, dag, 0x07u);

        b.addEntry(2u, 2u, 0u, fn, 0u, 0u, FEAT_NONE, cmLit);
        b.addEntry(2u, 2u, 1u, fn, 0u, 0u, FEAT_NONE, cmSpec);
        b.addEntry(2u, 2u, 2u, fn, 0u, 0u, FEAT_NONE, cmNull);
        b.addEntry(2u, 2u, 3u, fn, 0u, 0u, FEAT_NONE, cmLazy);

        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

        uint32_t gs[3] = {};
        ASSERT_TRUE(pkg.getComputeGroupSize(0u, {}, gs));
        EXPECT_EQ(gs[0], 8u); EXPECT_EQ(gs[1], 4u); EXPECT_EQ(gs[2], 2u);

        const SpecConstOverride ovs[3] = {
            { 1u, uint32_t(16u) },
            { 2u, int32_t(32) },
            { 3u, true },
        };
        RehydrateOptions opts{};
        opts.specOverrides = ovs;
        opts.specOverrideCount = 3u;
        ASSERT_TRUE(pkg.getComputeGroupSize(1u, opts, gs));
        EXPECT_EQ(gs[0], 16u); EXPECT_EQ(gs[1], 32u); EXPECT_EQ(gs[2], 1u);

        ASSERT_TRUE(pkg.getComputeGroupSize(2u, {}, gs));
        EXPECT_EQ(gs[0], 0u);
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv = { 0xDEADu };
            EXPECT_FALSE(rehydrateSpirv(pkg, 2u, {}, spv));
            EXPECT_TRUE(spv.empty());
        }
#endif

        // Lazy OpSelect returns exact 2 and 3; exponential DAG terminates via budget without hang!
        ASSERT_TRUE(pkg.getComputeGroupSize(3u, {}, gs));
        EXPECT_EQ(gs[0], 2u);
        EXPECT_EQ(gs[1], 3u);
        EXPECT_GE(gs[2], 1u);
    }
}

TEST(FilairTest, Std140AndStd430LayoutsAndPushConstants) {
    UirTestBuilder b;
    const uint16_t len4 = b.addConstScalar32(TYPE_UINT, 4u);
    const uint16_t arrMat2 = b.addArrayTypeInline(TYPE_MAT2X2, CONST_U2, 32u);
    const uint16_t arrF4 = b.addArrayTypeInline(TYPE_FLOAT, len4, 16u);
    const uint16_t arrV2 = b.addArrayTypeInline(TYPE_VEC2, CONST_U3, 16u);
    const uint16_t arrV4 = b.addArrayTypeInline(TYPE_VEC4, CONST_U3, 16u);

    const uint16_t tinyF0 = b.addField(TYPE_FLOAT, 0u);
    b.addField(TYPE_FLOAT, 4u);
    const uint16_t tinyTy = b.addStructType(TF_NONE, tinyF0, 2u, b.addString("Tiny"));

    const uint16_t boneF0 = b.addField(arrV4, 0u);
    b.addField(TYPE_VEC3, 48u);
    b.addField(TYPE_UINT, 60u);
    const uint16_t boneTy = b.addStructType(TF_NONE, boneF0, 3u, b.addString("BoneLike"));

    const uint16_t uboF0 = b.addField(TYPE_MAT2X2, 0u, 16u, FF_COL_MAJOR);
    b.addField(TYPE_MAT3X2, 32u, 16u, FF_COL_MAJOR);
    b.addField(TYPE_MAT4X2, 80u, 16u, FF_COL_MAJOR);
    b.addField(arrMat2, 144u, 16u, FF_COL_MAJOR);
    b.addField(arrF4, 208u);
    b.addField(arrV2, 272u);
    b.addField(tinyTy, 320u);
    b.addField(boneTy, 336u);
    const uint16_t uboTypeNm = b.addString("Std140Ubo");
    const uint16_t uboTy = b.addStructType(TF_IS_BLOCK, uboF0, 8u, uboTypeNm);
    const uint16_t uboGlobNm = b.addString("std140Ubo");
    const uint16_t uboG = b.addSetBndGlobal(spv::StorageClass::Uniform, uboTy, 1u, 0u, "std140Ubo");

    // std430 SSBO with RuntimeArray of float stride 4
    const uint16_t rarrF = b.addRuntimeArrayType(TYPE_FLOAT, 4u, false, TF_STD430);
    const uint16_t ssboF0 = b.addField(rarrF, 0u);
    const uint16_t ssboTypeNm = b.addString("Std430Ssbo");
    const uint16_t ssboTy = b.addStructType(TF_IS_BLOCK | TF_STD430, ssboF0, 1u, ssboTypeNm);
    const uint16_t ssboGlobNm = b.addString("std430Ssbo");
    const uint16_t ssboG = b.addSetBndGlobal(spv::StorageClass::StorageBuffer, ssboTy,
            1u, 1u, "std430Ssbo");

    // PushConstants
    const uint16_t pcFieldNm = b.addString("morphOffset");
    const uint16_t pcF0 = b.addField(TYPE_VEC4, 0u, pcFieldNm, FF_NONE);
    const uint16_t pcTy = b.addSharedStruct(TSTRUCT_PUSH_CONSTANTS, TF_IS_BLOCK, pcF0, 1u,
            b.addString("PushConstants"));
    GlobalRecord pcGr{};
    pcGr.storageClass = uint8_t(spv::StorageClass::PushConstant);
    pcGr.valueTypeId = pcTy;
    pcGr.ptrTypeId = b.addPtrType(spv::StorageClass::PushConstant, pcTy);
    pcGr.abiNameStrId = b.addString("pushConstants");
    const uint16_t pcG = b.addSharedGlobal(TGLOB_PUSH_CONSTANTS, pcGr);

    const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
            spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);

    const uint32_t rootB = b.beginBlock();
    b.stmtLet(); b.exprLoadChainGlobal(uboG, 1u); b.exprConst(CONST_I0); // mat2 (let dist 0)
    b.stmtStoreGlobal(glPos);
    b.exprInsert(TYPE_VEC4, { 0u });
    // val = float from mat2[0].x + arrF4[0] + ssbo[0] + bone.vec3.x + tiny.f0
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD);
    b.exprExtract({ 0u, 0u }); b.exprLocalLet(0u);
    b.exprLoadChainGlobal(uboG, 2u); b.exprConst(b.addConstScalar32(TYPE_INT, 4u)); b.exprConst(CONST_I0);
    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(ssboG, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(uboG, 3u); b.exprConst(b.addConstScalar32(TYPE_INT, 7u)); b.exprConst(CONST_I1); b.exprConst(CONST_I0);
    // comp = pushConstants.morphOffset
    b.exprLoadChainGlobal(pcG, 1u); b.exprConst(CONST_I0);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    const uint32_t ifs = b.addIfaceSlice({ uboG, ssboG, pcG, glPos });
    const uint8_t prof = b.addMslProfile({
        { 1u, 0u, 0x03u, 0u, uboGlobNm, uboTypeNm },
        { 1u, 1u, 0x03u, 1u, ssboGlobNm, ssboTypeNm },
    });
    b.addEntry(2u, 0u, 0u, fn, ifs, 4u, FEAT_NONE, 0xFFFFu, prof);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("packed_float3"), std::string::npos);
        EXPECT_NE(msl.find("spvPaddedStd140<float2>"), std::string::npos);
        EXPECT_NE(msl.find("spvPaddedStd140<float>"), std::string::npos);
        EXPECT_NE(msl.find("alignas(16)"), std::string::npos);
        EXPECT_NE(msl.find("device "), std::string::npos);
        EXPECT_NE(msl.find("constant PushConstants& pushConstants [[buffer(20)]]"),
                std::string::npos);
        EXPECT_NE(msl.find(".morphOffset"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_GLSL)
    {
        RehydrateOptions glOpts{};
        glOpts.es310 = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, glOpts, glsl));
        EXPECT_NE(glsl.find("layout(std140) uniform"), std::string::npos);
        EXPECT_NE(glsl.find("std430) buffer"), std::string::npos);
        EXPECT_NE(glsl.find("struct _PushConst"), std::string::npos);
        EXPECT_NE(glsl.find("morphOffset"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_TRUE(info.hasOpcode(spv::Op::OpCompositeInsert));
        EXPECT_TRUE(info.hasMatrixStride(16u));
        EXPECT_TRUE(info.hasMemberName("morphOffset"));
    }
#endif
}

TEST(FilairTest, SymbolResolverAllSitesAndFallback) {
    UirTestBuilder b;
    // 1. FrameUniforms UBO with 3 fields (0: viewFromWorld + clipControl, 1: nullptr -> _f1, 2: "" -> _f2)
    const uint16_t fuF0 = b.addField(TYPE_VEC4, 0u);
    b.addField(TYPE_VEC4, 16u);
    b.addField(TYPE_VEC4, 32u);
    const uint16_t fuTypeNm = b.addString("FrameUniforms");
    const uint16_t fuTy = b.addSharedStruct(TSTRUCT_FRAME_UNIFORMS, TF_IS_BLOCK, fuF0, 3u,
            fuTypeNm);
    const uint16_t fuGlobNm = b.addString("frameUniforms");
    GlobalRecord fuGr{};
    fuGr.storageClass = uint8_t(spv::StorageClass::Uniform);
    fuGr.setOrBuiltIn = 0u;
    fuGr.bindingOrLoc = 0u;
    fuGr.valueTypeId = fuTy;
    fuGr.ptrTypeId = b.addPtrType(spv::StorageClass::Uniform, fuTy);
    fuGr.abiNameStrId = fuGlobNm;
    fuGr.flags = GF_HAS_SET_BND;
    const uint16_t fuG = b.addSharedGlobal(TGLOB_FRAME_UNIFORMS, fuGr);

    // 2. SSBO with 2 fields (0: ssboData, 1: nullptr -> _f1)
    const uint16_t ssF0 = b.addField(TYPE_VEC4, 0u);
    b.addField(TYPE_VEC4, 16u);
    const uint16_t ssTypeNm = b.addString("DataSsbo");
    const uint16_t ssTy = b.addStructType(TF_IS_BLOCK | TF_STD430, ssF0, 2u, ssTypeNm);
    const uint16_t ssGlobNm = b.addString("dataSsbo");
    const uint16_t ssG = b.addSetBndGlobal(spv::StorageClass::StorageBuffer, ssTy, 0u, 1u,
            "dataSsbo");

    // 3. Non-block value struct with 2 fields (0: localAlpha, 1: "" -> _f1)
    const uint16_t locF0 = b.addField(TYPE_FLOAT);
    b.addField(TYPE_FLOAT);
    const uint16_t locStTy = b.addStructType(TF_NONE, locF0, 2u, b.addString("LocalPair"));
    const uint16_t lv0 = b.addLocalVar(locStTy);

    // 4. PushConstants (MSL intentionally preserves pcField via fr.stride, NOT SymbolResolver!)
    const uint16_t pcF0 = b.addField(TYPE_VEC4, 0u, b.addString("pcField"));
    const uint16_t pcTy = b.addSharedStruct(TSTRUCT_PUSH_CONSTANTS, TF_IS_BLOCK, pcF0, 1u,
            b.addString("PushConstants"));
    GlobalRecord pcGr{};
    pcGr.storageClass = uint8_t(spv::StorageClass::PushConstant);
    pcGr.valueTypeId = pcTy;
    pcGr.ptrTypeId = b.addPtrType(spv::StorageClass::PushConstant, pcTy);
    pcGr.abiNameStrId = b.addString("pushConstants");
    const uint16_t pcG = b.addSharedGlobal(TGLOB_PUSH_CONSTANTS, pcGr);

    const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
            spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);

    const uint32_t rootB = b.beginBlock();
    // Local struct: ExprInsert (field 0) -> StmtStoreLocal -> ExprExtract (field 0 & 1) + LoadChainLocal
    b.stmtStoreLocal(lv0);
    b.exprInsert(locStTy, { 0u });
    b.exprConst(CONST_F1);
    b.exprConstruct(locStTy, 2u);
    b.exprConst(CONST_F0);
    b.exprConst(CONST_F2);

    b.stmtStoreGlobal(glPos);
    b.exprClipSpaceFixup(fuG + 1u, 0u); // reads .xy of vec4 field 0 (resolved as "viewFromWorld")
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(fuG, 1u); b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(fuG, 1u); b.exprConst(CONST_I1);
    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(fuG, 1u); b.exprConst(CONST_I2);
    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(ssG, 1u); b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(ssG, 1u); b.exprConst(CONST_I1);
    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(pcG, 1u); b.exprConst(CONST_I0);
    b.exprConstruct(TYPE_VEC4, 4u);
    b.exprExtract({ 0u }); b.exprLoadLocal(lv0);
    b.exprExtract({ 1u }); b.exprLoadLocal(lv0);
    b.exprLoadChainLocal(lv0, 1u); b.exprConst(CONST_I0);
    b.exprLoadChainLocal(lv0, 1u); b.exprConst(CONST_I1);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB, 0u, 1u);
    const uint32_t ifs = b.addIfaceSlice({ fuG, ssG, pcG, glPos });
    const uint8_t prof = b.addMslProfile({
        { 0u, 0u, 0x03u, 0u, fuGlobNm, fuTypeNm },
        { 0u, 1u, 0x03u, 1u, ssGlobNm, ssTypeNm },
    });
    b.addEntry(2u, 0u, 0u, fn, ifs, 4u, FEAT_NONE, 0xFFFFu, prof);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

    struct ResolverCtx {
        uint16_t fuTy;
        uint16_t ssTy;
        uint16_t locStTy;
    } rctx{ fuTy, ssTy, locStTy };

    SymbolResolver resolver{};
    resolver.user = &rctx;
    resolver.resolveFieldName = [](void* user, uint16_t stTy, uint32_t fIdx) noexcept -> const char* {
        const auto* c = static_cast<const ResolverCtx*>(user);
        if (stTy == c->fuTy) {
            if (fIdx == 0u) return "viewFromWorld";
            if (fIdx == 1u) return nullptr;
            if (fIdx == 2u) return "";
        } else if (stTy == c->ssTy) {
            if (fIdx == 0u) return "ssboData";
            return nullptr;
        } else if (stTy == c->locStTy) {
            if (fIdx == 0u) return "localAlpha";
            return "";
        }
        return nullptr;
    };

    RehydrateOptions optsWith{};
    optsWith.es310 = true;
    optsWith.symbolResolver = &resolver;
    RehydrateOptions optsWithout{};
    optsWithout.es310 = true;

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl, glslNo;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, optsWith, glsl));
        EXPECT_NE(glsl.find("viewFromWorld"), std::string::npos);
        EXPECT_NE(glsl.find(".viewFromWorld.x"), std::string::npos);
        EXPECT_NE(glsl.find(".viewFromWorld.y"), std::string::npos);
        EXPECT_NE(glsl.find("ssboData"), std::string::npos);
        EXPECT_NE(glsl.find("localAlpha"), std::string::npos);
        EXPECT_NE(glsl.find("_f1"), std::string::npos);
        EXPECT_NE(glsl.find("_f2"), std::string::npos);

        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, optsWithout, glslNo));
        EXPECT_EQ(glslNo.find("viewFromWorld"), std::string::npos);
        EXPECT_NE(glslNo.find("_f0"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl, mslNo;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, optsWith, msl));
        EXPECT_NE(msl.find("viewFromWorld"), std::string::npos);
        EXPECT_NE(msl.find("ssboData"), std::string::npos);
        EXPECT_NE(msl.find("localAlpha"), std::string::npos);
        EXPECT_NE(msl.find(".pcField"), std::string::npos);
        EXPECT_NE(msl.find("_f1"), std::string::npos);
        EXPECT_NE(msl.find("_f2"), std::string::npos);

        ASSERT_TRUE(rehydrateMsl(pkg, 0u, optsWithout, mslNo));
        EXPECT_EQ(mslNo.find("viewFromWorld"), std::string::npos);
        EXPECT_NE(mslNo.find("_f0"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv, spvNo;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, optsWith, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_TRUE(info.hasMemberName("viewFromWorld"));
        EXPECT_TRUE(info.hasMemberName("ssboData"));
        EXPECT_TRUE(info.hasMemberName("localAlpha"));
        EXPECT_TRUE(info.hasMemberName("pcField"));
        EXPECT_FALSE(info.hasMemberName("_f1"));
        EXPECT_FALSE(info.hasMemberName("_f2"));

        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, optsWithout, spvNo));
        EXPECT_TRUE(validateSpirv13(spvNo, diag)) << diag;
        const SpirvInspection infoNo = inspectSpirv(spvNo);
        EXPECT_FALSE(infoNo.hasMemberName("viewFromWorld"));
        EXPECT_TRUE(infoNo.hasMemberName("pcField"));
    }
#endif
}

// Helper: builds a compact valid package that exceeds MAX_REHYDRATED_SHADER_SIZE (4 MiB)
// across GLSL, MSL, and SPIR-V via a 14-level binary DAG of StmtIfElse(CONST_TRUE, ...).
BuiltPackage buildOversized4MiBPackage() {
    UirTestBuilder b;
    const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
            spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);

    // Leaf block: 40 statements of StmtStoreGlobal(glPos, ExprConstruct(vec4, 1, 1, 1, 1))
    // (~1.2 KB text / ~280 SPIR-V words per leaf invocation).
    const uint32_t leafB = b.beginBlock();
    for (int i = 0; i < 40; ++i) {
        b.stmtStoreGlobal(glPos);
        b.exprConstruct(TYPE_VEC4, 4u);
        b.exprConst(CONST_F1);
        b.exprConst(CONST_F1);
        b.exprConst(CONST_F1);
        b.exprConst(CONST_F1);
    }
    b.endBlock();

    // 13-level DAG: 2^13 = 8,192 leaf invocations -> ~9.8 MiB text / ~9.1 MiB SPIR-V
    // while total block visits = 16,383 (well below kMaxBlockVisits = 65,536).
    uint32_t prevB = leafB;
    for (int lvl = 0; lvl < 13; ++lvl) {
        const uint32_t curB = b.beginBlock();
        b.stmtIfElse(prevB + 1u, 0u);
        b.exprConst(CONST_TRUE);
        b.stmtIfElse(prevB + 1u, 0u);
        b.exprConst(CONST_TRUE);
        b.endBlock();
        prevB = curB;
    }

    const uint16_t fn = b.addFunc(prevB);
    const uint32_t ifs = b.addIfaceSlice({ glPos });
    b.addEntry(1u, 0u, 0u, fn, ifs, 1u);
    return b.finalize();
}

TEST(FilairTest, MaxRehydratedShaderSize4MiBCapAndRecovery) {
    const BuiltPackage bigBp = buildOversized4MiBPackage();
    const BuiltPackage smallBp = buildMinimalVsPackage();
    UirPackageView bigPkg, smallPkg;
    ASSERT_TRUE(bigBp.parseInto(bigPkg));
    ASSERT_TRUE(smallBp.parseInto(smallPkg));

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string golden;
        ASSERT_TRUE(rehydrateGlsl(smallPkg, 0u, {}, golden));
        std::string out = "stale";
        EXPECT_FALSE(rehydrateGlsl(bigPkg, 0u, {}, out));
        EXPECT_TRUE(out.empty());
        ASSERT_TRUE(rehydrateGlsl(smallPkg, 0u, {}, out));
        EXPECT_EQ(out, golden);
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string golden;
        ASSERT_TRUE(rehydrateMsl(smallPkg, 0u, {}, golden));
        std::string out = "stale";
        EXPECT_FALSE(rehydrateMsl(bigPkg, 0u, {}, out));
        EXPECT_TRUE(out.empty());
        ASSERT_TRUE(rehydrateMsl(smallPkg, 0u, {}, out));
        EXPECT_EQ(out, golden);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> golden;
        ASSERT_TRUE(rehydrateSpirv(smallPkg, 0u, {}, golden));
        std::vector<uint32_t> out = { 0xDEADu };
        EXPECT_FALSE(rehydrateSpirv(bigPkg, 0u, {}, out));
        EXPECT_TRUE(out.empty());
        ASSERT_TRUE(rehydrateSpirv(smallPkg, 0u, {}, out));
        EXPECT_EQ(out, golden);
    }
#endif
}

TEST(FilairTest, Int32MinSpecOpAndDivZeroSafety) {
    UirTestBuilder b;
    const uint16_t scMin = b.addSpecScalar(TYPE_INT, 0u, uint32_t(INT32_MIN));
    const uint16_t scNeg1 = b.addSpecScalar(TYPE_INT, 1u, uint32_t(-1));
    const uint16_t scMax = b.addSpecScalar(TYPE_INT, 2u, uint32_t(INT32_MAX));
    const uint16_t scZero = b.addSpecScalar(TYPE_INT, 3u, 0u);
    const uint16_t scUZero = b.addSpecScalar(TYPE_UINT, 4u, 0u);

    const uint16_t cNeg = b.addSpecOp(TYPE_INT, spv::Op::OpSNegate, { scMin });
    const uint16_t cDiv = b.addSpecOp(TYPE_INT, spv::Op::OpSDiv, { scMin, scNeg1 });
    const uint16_t cRem = b.addSpecOp(TYPE_INT, spv::Op::OpSRem, { scMin, scNeg1 });
    const uint16_t cMod = b.addSpecOp(TYPE_INT, spv::Op::OpSMod, { scMin, scNeg1 });
    const uint16_t cAdd = b.addSpecOp(TYPE_INT, spv::Op::OpIAdd, { scMax, scMax });
    const uint16_t cSub = b.addSpecOp(TYPE_INT, spv::Op::OpISub, { scMin, scMax });
    const uint16_t cMul = b.addSpecOp(TYPE_INT, spv::Op::OpIMul, { scMin, scNeg1 });
    const uint16_t cDiv0 = b.addSpecOp(TYPE_INT, spv::Op::OpSDiv, { scMax, scZero });
    const uint16_t cUDiv0 = b.addSpecOp(TYPE_UINT, spv::Op::OpUDiv, { CONST_U1, scUZero });
    const uint16_t cUMod0 = b.addSpecOp(TYPE_UINT, spv::Op::OpUMod, { CONST_U1, scUZero });
    const uint16_t cSRem0 = b.addSpecOp(TYPE_INT, spv::Op::OpSRem, { scMax, scZero });
    const uint16_t cSMod0 = b.addSpecOp(TYPE_INT, spv::Op::OpSMod, { scMax, scZero });

    const uint16_t outI = b.addIoGlobal(spv::StorageClass::Output, TYPE_INT, 0u, GF_NONE, "outI");
    const uint32_t rootB = b.beginBlock();
    b.stmtStoreGlobal(outI);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
    b.exprConst(cNeg);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
    b.exprConst(cDiv);
    b.exprConst(cRem);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    b.addEntry(1u, 1u, 0u, fn, b.addIfaceSlice({ outI }), 1u);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

    std::vector<uint32_t> words(pkg.constCount(), 0u);
    std::vector<uint8_t> isSpec(pkg.constCount(), 0u);
    for (SpecConstMode mode : { SpecConstMode::FOLD_AND_PRUNE, SpecConstMode::NATIVE }) {
        RehydrateOptions opts{};
        opts.specMode = mode;
        pkg.evaluateConstants(opts, true, words.data(), isSpec.data(), false);
        EXPECT_EQ(words[cNeg], 0x80000000u);
        EXPECT_EQ(words[cDiv], 0x80000000u);
        EXPECT_EQ(words[cRem], 0u);
        EXPECT_EQ(words[cMod], 0u);
        EXPECT_EQ(words[cAdd], uint32_t(INT32_MAX) + uint32_t(INT32_MAX));
        EXPECT_EQ(words[cSub], uint32_t(INT32_MIN) - uint32_t(INT32_MAX));
        EXPECT_EQ(words[cMul], 0x80000000u);
        EXPECT_EQ(words[cDiv0], 0u);
        EXPECT_EQ(words[cUDiv0], 0u);
        EXPECT_EQ(words[cUMod0], 0u);
        EXPECT_EQ(words[cSRem0], 0u);
        EXPECT_EQ(words[cSMod0], 0u);
    }

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        EXPECT_NE(glsl.find("(-2147483647 - 1)"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        EXPECT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
    }
#endif
}

TEST(FilairTest, UirHeader32BitOverflowAndOverlongLeb128) {
    // 1. 32-bit section end wraparound & header count bounds
    {
        const BuiltPackage bp = buildMinimalVsPackage();
        std::vector<uint8_t> raw(bp.mainBuf.data(), bp.mainBuf.data() + bp.mainBuf.size());

        auto checkBadHdr = [&](auto mutator) {
            std::vector<uint8_t> copy = raw;
            UirHeader hdr{};
            std::memcpy(&hdr, copy.data(), sizeof(hdr));
            mutator(hdr);
            std::memcpy(copy.data(), &hdr, sizeof(hdr));
            AlignedBuffer ab = makeAlignedBuffer(copy, 8u);
            UirPackageView pkg;
            EXPECT_FALSE(pkg.parse(ab.data(), ab.size()));
            EXPECT_FALSE(pkg.valid());
        };

        checkBadHdr([](UirHeader& h) { h.sections[SEC_STRINGS] = { 112u, 0xFFFFFFF0u }; });
        checkBadHdr([](UirHeader& h) { h.typeCount = 0x10000u; });
        checkBadHdr([](UirHeader& h) { h.constCount = 0x10000u; });
        checkBadHdr([](UirHeader& h) { h.globalCount = 0x10000u; });
        checkBadHdr([](UirHeader& h) { h.typeCount = 79u; });
        checkBadHdr([](UirHeader& h) { h.sections[SEC_ENTRIES].byteOffset += 4u; });
    }
    // Non-NUL-terminated SEC_STRINGS & non-monotonic RawBlockRecord offsets
    {
        UirTestBuilder b;
        b.rawStrings() = { 'a', 'b', 'c' };
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
    {
        UirTestBuilder b;
        b.beginBlock(); b.exprConst(CONST_I0); b.endBlock();
        b.beginBlock(); b.exprConst(CONST_I1); b.endBlock();
        b.rawBlocks()[1].opndStart = 0u;
        b.rawBlocks()[0].opndStart = 1u;
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }

    // 2. ULEB128 / SLEB128 exact round-trip across 1..5 byte boundaries
    const uint32_t kUlebVals[] = {
        0u, 1u, 127u, 128u, 16383u, 16384u, (1u << 28u) - 1u, 1u << 28u, 0xFFFFFFFFu
    };
    for (uint32_t v : kUlebVals) {
        std::vector<uint8_t> buf;
        writeUleb(buf, v);
        ASSERT_LE(buf.size(), 5u);
        const uint8_t* p = buf.data();
        EXPECT_EQ(readUleb(p, buf.data() + buf.size()), v);
        EXPECT_EQ(p, buf.data() + buf.size());
    }

    const int32_t kSlebVals[] = {
        0, 1, -1, 63, -64, 64, -65, -(1 << 27), (1 << 27) - 1, INT32_MAX, INT32_MIN
    };
    for (int32_t v : kSlebVals) {
        std::vector<uint8_t> buf;
        writeSleb(buf, v);
        ASSERT_LE(buf.size(), 5u);
        const uint8_t* p = buf.data();
        EXPECT_EQ(readSleb(p, buf.data() + buf.size()), v);
        EXPECT_EQ(p, buf.data() + buf.size());
    }

    // 3. Overlong 12-byte continuation run consumes strictly <= 5 bytes (no shift UB, O(1) DoS cap)
    const uint8_t overlong[12] = {
        0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x7Fu, 0x00u
    };
    {
        const uint8_t* p = overlong;
        (void)readUleb(p, overlong + sizeof(overlong));
        EXPECT_EQ(p - overlong, 5);
    }
    {
        const uint8_t* p = overlong;
        (void)readSleb(p, overlong + sizeof(overlong));
        EXPECT_EQ(p - overlong, 5);
    }
    const uint8_t trunc[2] = { 0x80u, 0x80u };
    {
        const uint8_t* p = trunc;
        (void)readUleb(p, trunc + 2);
        EXPECT_EQ(p - trunc, 2);
        p = trunc;
        (void)readSleb(p, trunc + 2);
        EXPECT_EQ(p - trunc, 2);
    }
}

TEST(FilairTest, SidebandMatUirs4ByteAlignmentAndValidation) {
    const BuiltPackage bp = buildEmulateGatherPackage();
    const std::vector<uint8_t> sbRaw(bp.sidebandBuf.data(),
            bp.sidebandBuf.data() + bp.sidebandBuf.size());

    UirPackageView pkg;
    // (1) Valid 4-byte aligned sideband
    ASSERT_TRUE(pkg.parse(bp.mainBuf.data(), bp.mainBuf.size(),
            bp.sidebandBuf.data(), bp.sidebandBuf.size()));
    EXPECT_EQ(pkg.mslProfileCount(), 1u);
    EXPECT_EQ(pkg.mslDescCount(), 1u);

    // (2) Valid 1, 2, 3 leading 0x00 EIFF alignment-padding bytes to a 4-byte boundary
    for (size_t pad = 1u; pad <= 3u; ++pad) {
        AlignedBuffer padded = makeAlignedBuffer(sbRaw, 4u, pad, 0x00u, true);
        EXPECT_TRUE(pkg.parse(bp.mainBuf.data(), bp.mainBuf.size(),
                padded.data(), padded.size())) << "pad=" << pad;
        EXPECT_EQ(pkg.mslProfileCount(), 1u);
    }

    // (3) Invalid 1..3 non-zero prefix bytes (unaligned)
    for (size_t pad = 1u; pad <= 3u; ++pad) {
        AlignedBuffer unaligned = makeAlignedBuffer(sbRaw, 4u, pad, 0x5Au, true);
        EXPECT_FALSE(pkg.parse(bp.mainBuf.data(), bp.mainBuf.size(),
                unaligned.data(), unaligned.size())) << "pad=" << pad;
        EXPECT_FALSE(pkg.valid());
    }

    // (4) sidebandSize 1, 2, 3 (< 4 B) rejected
    for (size_t sz = 1u; sz <= 3u; ++sz) {
        EXPECT_FALSE(pkg.parse(bp.mainBuf.data(), bp.mainBuf.size(), bp.sidebandBuf.data(), sz));
    }

    // (5) nullptr with non-zero sidebandSize rejected
    EXPECT_FALSE(pkg.parse(bp.mainBuf.data(), bp.mainBuf.size(), nullptr, 4u));

    // (6) MslProfileSlice start + count > descCount rejected
    {
        std::vector<uint8_t> badSb = sbRaw;
        MslProfileSlice badSlice{ 0u, 99u };
        std::memcpy(badSb.data() + 4u, &badSlice, sizeof(badSlice));
        AlignedBuffer ab = makeAlignedBuffer(badSb, 4u);
        EXPECT_FALSE(pkg.parse(bp.mainBuf.data(), bp.mainBuf.size(), ab.data(), ab.size()));
    }

    // (7) OOB nameStrId / typeNameStrId rejected
    {
        std::vector<uint8_t> badSb = sbRaw;
        MslSidebandDesc badDesc{};
        std::memcpy(&badDesc, badSb.data() + 8u, sizeof(badDesc));
        badDesc.nameStrId = 9999u;
        std::memcpy(badSb.data() + 8u, &badDesc, sizeof(badDesc));
        AlignedBuffer ab = makeAlignedBuffer(badSb, 4u);
        EXPECT_FALSE(pkg.parse(bp.mainBuf.data(), bp.mainBuf.size(), ab.data(), ab.size()));
    }
    {
        std::vector<uint8_t> badSb = sbRaw;
        MslSidebandDesc badDesc{};
        std::memcpy(&badDesc, badSb.data() + 8u, sizeof(badDesc));
        badDesc.typeNameStrId = 9999u;
        std::memcpy(badSb.data() + 8u, &badDesc, sizeof(badDesc));
        AlignedBuffer ab = makeAlignedBuffer(badSb, 4u);
        EXPECT_FALSE(pkg.parse(bp.mainBuf.data(), bp.mainBuf.size(), ab.data(), ab.size()));
    }
}

TEST(FilairTest, AdrenoStripTextureBiasOffsetScoping) {
    UirTestBuilder b;
    const uint16_t texG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
            TYPE_SIMG_2D, 2u, 0u, "materialParams_tex");
    const uint16_t uvG = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u, GF_NONE, "uv");
    const uint16_t outG = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE,
            "fragColor");

    const uint16_t cBias = b.addConstFloat(1.5f);
    const uint16_t cOff = b.addComposite(TYPE_IVEC2, { CONST_I1, CONST_I0 });

    const uint32_t rootB = b.beginBlock();
    b.stmtStoreGlobal(outG);
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD);
    // (a) ImplicitLod with Bias (MUST be stripped)
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod,
            uint32_t(spv::ImageOperandsMask::Bias), texG, TYPE_IMG_2D, 1u);
    b.exprLoadGlobal(uvG);
    b.exprConst(cBias);
    // (b) ImplicitLod with ConstOffset (MUST be stripped)
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod,
            uint32_t(spv::ImageOperandsMask::ConstOffset), texG, TYPE_IMG_2D, 1u);
    b.exprLoadGlobal(uvG);
    b.exprConst(cOff);

    b.exprBinary(BOP_FADD);
    // (c) ExplicitLod with Lod | ConstOffset (MUST be preserved!)
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleExplicitLod,
            uint32_t(spv::ImageOperandsMask::Lod) | uint32_t(spv::ImageOperandsMask::ConstOffset),
            texG, TYPE_IMG_2D, 2u);
    b.exprLoadGlobal(uvG);
    b.exprConst(CONST_F0);
    b.exprConst(cOff);
    // (d) ImageFetch with Lod | ConstOffset (MUST be preserved!)
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageFetch,
            uint32_t(spv::ImageOperandsMask::Lod) | uint32_t(spv::ImageOperandsMask::ConstOffset),
            texG, TYPE_IMG_2D, 2u);
    b.exprConst(CONST_IVEC2_0);
    b.exprConst(CONST_I0);
    b.exprConst(cOff);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB);
    b.addEntry(1u, 1u, 0u, fn, b.addIfaceSlice({ texG, uvG, outG }), 3u);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_SPIRV)
    RehydrateOptions normalOpts{};
    RehydrateOptions stripOpts{};
    stripOpts.stripTextureBiasOffset = true;
#endif

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string normalGlsl, stripGlsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, normalOpts, normalGlsl));
        EXPECT_NE(normalGlsl.find("textureOffset("), std::string::npos);
        EXPECT_NE(normalGlsl.find("textureLodOffset("), std::string::npos);
        EXPECT_NE(normalGlsl.find("texelFetchOffset("), std::string::npos);
        EXPECT_NE(normalGlsl.find("1.5"), std::string::npos);

        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, stripOpts, stripGlsl));
        EXPECT_EQ(stripGlsl.find("textureOffset("), std::string::npos);
        EXPECT_EQ(stripGlsl.find("1.5"), std::string::npos);
        EXPECT_NE(stripGlsl.find("textureLodOffset("), std::string::npos);
        EXPECT_NE(stripGlsl.find("texelFetchOffset("), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> normalSpv, stripSpv;
        std::string diag;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, normalOpts, normalSpv));
        EXPECT_TRUE(validateSpirv13(normalSpv, diag)) << diag;
        const SpirvInspection nInfo = inspectSpirv(normalSpv);
        EXPECT_TRUE(nInfo.hasImageOperandBit(spv::Op::OpImageSampleImplicitLod,
                spv::ImageOperandsMask::Bias));
        EXPECT_TRUE(nInfo.hasImageOperandBit(spv::Op::OpImageSampleImplicitLod,
                spv::ImageOperandsMask::ConstOffset));

        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, stripOpts, stripSpv));
        EXPECT_TRUE(validateSpirv13(stripSpv, diag)) << diag;
        const SpirvInspection sInfo = inspectSpirv(stripSpv);
        EXPECT_FALSE(sInfo.hasImageOperandBit(spv::Op::OpImageSampleImplicitLod,
                spv::ImageOperandsMask::Bias));
        EXPECT_FALSE(sInfo.hasImageOperandBit(spv::Op::OpImageSampleImplicitLod,
                spv::ImageOperandsMask::ConstOffset));
        EXPECT_TRUE(sInfo.hasImageOperandBit(spv::Op::OpImageSampleExplicitLod,
                spv::ImageOperandsMask::ConstOffset));
        EXPECT_TRUE(sInfo.hasImageOperandBit(spv::Op::OpImageFetch,
                spv::ImageOperandsMask::ConstOffset));
    }
#endif
}

TEST(FilairTest, ExternalSamplerAndPowerVrInstanceIdAndDeepNesting) {
    // (1) External sampler (MOBILE vs DESKTOP)
    {
        UirTestBuilder b;
        const uint16_t extG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_2D, 2u, 0u, "materialParams_extTex", GF_EXTERNAL_2D);
        const uint16_t uvG = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u);
        const uint16_t outG = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outG);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, extG, TYPE_IMG_2D, 0u);
        b.exprLoadGlobal(uvG);
        b.endBlock();
        const uint16_t fn = b.addFunc(rootB);
        const uint32_t ifs = b.addIfaceSlice({ extG, uvG, outG });
        b.addEntry(1u, 1u, 0u, fn, ifs, 3u); // MOBILE
        b.addEntry(2u, 1u, 0u, fn, ifs, 3u); // DESKTOP

        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string mobGlsl, dskGlsl, forcedDsk;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, mobGlsl));
            EXPECT_NE(mobGlsl.find("GL_OES_EGL_image_external_essl3"), std::string::npos);
            EXPECT_NE(mobGlsl.find("samplerExternalOES "), std::string::npos);

            ASSERT_TRUE(rehydrateGlsl(pkg, 1u, {}, dskGlsl));
            EXPECT_EQ(dskGlsl.find("GL_OES_EGL_image_external_essl3"), std::string::npos);
            EXPECT_NE(dskGlsl.find("sampler2D "), std::string::npos);

            RehydrateOptions fOpts{};
            fOpts.forceDesktopGlsl = true;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, fOpts, forcedDsk));
            EXPECT_EQ(forcedDsk.find("GL_OES_EGL_image_external_essl3"), std::string::npos);
            EXPECT_NE(forcedDsk.find("sampler2D "), std::string::npos);
        }
#endif
    }

    // (2) PowerVR InstanceIndex workaround + (3) Deep nesting > 70 concurrent pushTmp slots
    {
        UirTestBuilder b;
        const uint16_t instG = b.addBuiltInGlobal(SGLOB_INSTANCE_INDEX,
                spv::StorageClass::Input, TYPE_INT, spv::BuiltIn::InstanceIndex);
        const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
                spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);

        const uint32_t rootB = b.beginBlock();
        b.stmtLet();
        b.exprBinary(BOP_SGT);
        b.exprLoadGlobal(instG);
        b.exprConst(CONST_I0);

        b.stmtStoreGlobal(glPos);
        // 30 nested vector ExprSelects (each pushes 3 tmps = 90 concurrent slots > 64 inline!)
        const uint16_t cBvec4 = b.addComposite(TYPE_BVEC4,
                { CONST_TRUE, CONST_FALSE, CONST_TRUE, CONST_FALSE });
        const int kDepth = 30;
        for (int i = 0; i < kDepth; ++i) {
            b.exprSelect(TYPE_VEC4);
            b.exprConst(cBvec4);
            b.exprConst(CONST_VEC4_1);
        }
        b.exprSelect(TYPE_VEC4);
        b.exprLocalLet(0u);
        b.exprConst(CONST_VEC4_0001);
        b.exprConst(CONST_VEC4_0);
        b.endBlock();

        const uint16_t fn = b.addFunc(rootB);
        b.addEntry(1u, 0u, 0u, fn, b.addIfaceSlice({ instG, glPos }), 2u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

        RehydrateOptions pvrOpts{};
        pvrOpts.workaroundPowerVr = true;
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, pvrOpts, glsl));
            EXPECT_NE(glsl.find("((1 + gl_InstanceID) - 1)"), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            EXPECT_TRUE(rehydrateMsl(pkg, 0u, pvrOpts, msl));
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, pvrOpts, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        }
#endif
    }
}

#if defined(FILAIR_HAS_FILABRIDGE)
TEST(FilairTest, EiffChunkTagConstants) {
    using filamat::ChunkType;
    using filamat::charTo64bitNum;

    EXPECT_EQ(uint64_t(ChunkType::MaterialUir), charTo64bitNum("MAT_UIR "));
    EXPECT_EQ(uint64_t(ChunkType::MaterialUirSideband), charTo64bitNum("MAT_UIRS"));
    EXPECT_EQ(uint64_t(ChunkType::MaterialUirDebug), charTo64bitNum("MAT_UDBG"));
    EXPECT_EQ(uint64_t(ChunkType::MaterialOverride), charTo64bitNum("MAT_OVRD"));

    const uint64_t allTags[] = {
        uint64_t(ChunkType::MaterialUir),
        uint64_t(ChunkType::MaterialUirSideband),
        uint64_t(ChunkType::MaterialUirDebug),
        uint64_t(ChunkType::MaterialOverride),
        uint64_t(ChunkType::MaterialGlsl),
        uint64_t(ChunkType::MaterialSpirv),
        uint64_t(ChunkType::MaterialMetal),
        uint64_t(ChunkType::MaterialWgsl),
    };
    for (size_t i = 0; i < sizeof(allTags) / sizeof(allTags[0]); ++i) {
        for (size_t j = i + 1u; j < sizeof(allTags) / sizeof(allTags[0]); ++j) {
            EXPECT_NE(allTags[i], allTags[j]);
        }
    }
}
#endif

// ============================================================================
// Group C — Cross-Layer Hardening Regression Tests
// ============================================================================

TEST(FilairTest, HardeningExplicit16SwizzleAndInvalidSwizzleMask) {
    // Direct makeVectorType hardening check
    EXPECT_EQ(makeVectorType(TYPE_FLOAT, 0u), TYPE_VOID);
    EXPECT_EQ(makeVectorType(TYPE_FLOAT, 5u), TYPE_VOID);
    EXPECT_EQ(makeVectorType(kMaterialTypeBase, 2u), TYPE_VOID);
    EXPECT_EQ(makeVectorType(TYPE_FLOAT, 2u), TYPE_VEC2);

    // (a) Valid Explicit16 half4 with nested -half4.xy (no FILAIR_ASSERT!)
    {
        UirTestBuilder b;
        TypeRecord f16{};
        f16.kind = uint8_t(TypeKind::Float);
        f16.widthOrDim = 16u;
        const uint16_t halfTy = b.addType(f16);
        TypeRecord h4{};
        h4.kind = uint8_t(TypeKind::Vector);
        h4.widthOrDim = 4u;
        h4.subTypeId = halfTy;
        const uint16_t half4Ty = b.addType(h4);

        const uint16_t lv0 = b.addLocalVar(half4Ty, PrecisionClass::Explicit16);
        const uint16_t outG = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);

        const uint32_t rootB = b.beginBlock();
        b.stmtLet();
        b.exprUnary(UOP_FNEGATE, PrecisionClass::High32);
        b.exprSwizzleSame({ 0u, 1u }, PrecisionClass::High32);
        b.exprLoadLocal(lv0, PrecisionClass::Explicit16);
        b.stmtStoreGlobal(outG);
        b.exprConst(CONST_VEC4_1);
        b.endBlock();

        const uint16_t fn = b.addFunc(rootB, 0u, 1u);
        b.addEntry(1u, 1u, 0u, fn, b.addIfaceSlice({ outG }), 1u);

        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

        // Direct white-box inferExprTypeAndPrec verification: -half4.xy -> { TYPE_VEC2, Explicit16 }
        const UirPackageView::BlockView bv = pkg.block(rootB);
        bool failed = false;
        const ExprTypePrec tp = inferExprTypeAndPrec(
                pkg, pkg.func(fn), nullptr, 0u, nullptr,
                bv.opPtr + 1u, bv.opPtr + bv.opCount, // skip StmtLet
                bv.tagPtr, bv.tagEnd, bv.opndPtr, bv.opndEnd, &failed);
        EXPECT_FALSE(failed);
        EXPECT_EQ(tp.typeId, TYPE_VEC2);
        EXPECT_EQ(tp.prec, PrecisionClass::Explicit16);

#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_NE(msl.find("half2 _t0"), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            // SPIR-V does not have built-in half2; must fail cleanly without FILAIR_ASSERT/crash.
            std::vector<uint32_t> spv;
            (void)rehydrateSpirv(pkg, 0u, {}, spv);
        }
#endif
    }

    // (b) Malformed ExprSwizzle maskLen = 6 (> 4) -> clean false + empty output across all emitters
    {
        UirTestBuilder b;
        const uint16_t outG = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet();
        b.emitOp(IrOp::ExprSwizzle);
        b.emitUleb(6u | 0x20u); // maskLen = 6 (invalid!)
        b.emitUleb(0u);
        b.exprConst(CONST_VEC4_1);
        b.stmtStoreGlobal(outG);
        b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outG }), 1u);

        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
#if defined(FILAIR_ENABLE_GLSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_MSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        { std::vector<uint32_t> v = { 1u }; EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, v)); EXPECT_TRUE(v.empty()); }
#endif
    }
}

TEST(FilairTest, HardeningTransposeNonMatrixRejected) {
    // Direct makeTransposedMatType checks
    TypeRecord badMat{};
    badMat.kind = uint8_t(TypeKind::Float);
    EXPECT_EQ(makeTransposedMatType(badMat), TYPE_VOID);
    badMat.kind = uint8_t(TypeKind::Matrix);
    badMat.widthOrDim = 5u;
    badMat.rowsOrFmt = 1u;
    EXPECT_EQ(makeTransposedMatType(badMat), TYPE_VOID);

    // (a) UOP_TRANSPOSE on scalar float -> clean false across all enabled emitters
    UirTestBuilder b;
    const uint16_t outG = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
    const uint32_t rootB = b.beginBlock();
    b.stmtLet();
    b.exprUnary(UOP_TRANSPOSE);
    b.exprConst(CONST_F1);
    b.stmtStoreGlobal(outG);
    b.exprConst(CONST_VEC4_1);
    b.endBlock();
    b.addEntry(1u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outG }), 1u);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
#if defined(FILAIR_ENABLE_GLSL)
    { std::string s = "X"; EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_MSL)
    { std::string s = "X"; EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    { std::vector<uint32_t> v = { 1u }; EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, v)); EXPECT_TRUE(v.empty()); }
#endif
}

TEST(FilairTest, HardeningInferExprOobIndicesRejected) {
    auto runCase = [](auto emitBadRhs) {
        UirTestBuilder b;
        const uint16_t outG = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet();
        emitBadRhs(b);
        b.stmtStoreGlobal(outG);
        b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint16_t fn = b.addFunc(rootB);
        b.addEntry(1u, 1u, 0u, fn, b.addIfaceSlice({ outG }), 1u);

        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

        // Direct inferExprTypeAndPrec must set outFailed = true cleanly (no heap-buffer-overflow!)
        const UirPackageView::BlockView bv = pkg.block(rootB);
        bool failed = false;
        (void)inferExprTypeAndPrec(pkg, pkg.func(fn), nullptr, 0u, nullptr,
                bv.opPtr + 1u, bv.opPtr + bv.opCount,
                bv.tagPtr, bv.tagEnd, bv.opndPtr, bv.opndEnd, &failed);
        EXPECT_TRUE(failed);

#if defined(FILAIR_ENABLE_GLSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_MSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        { std::vector<uint32_t> v = { 1u }; EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, v)); EXPECT_TRUE(v.empty()); }
#endif
    };

    // (1) OOB ExprConst cid = 500
    runCase([](UirTestBuilder& b) { b.exprConst(500u); });
    // (2) OOB ExprLoadLocal lv = 10 (localVarCount = 0)
    runCase([](UirTestBuilder& b) { b.exprLoadLocal(10u); });
    // (3) Unpopulated canonical global 0 & OOB global 500
    runCase([](UirTestBuilder& b) { b.exprLoadGlobal(0u); });
    runCase([](UirTestBuilder& b) { b.exprLoadGlobal(500u); });
    // (4) OOB ExprLoadChainGlobal gIdx = 500
    runCase([](UirTestBuilder& b) { b.exprLoadChainGlobal(500u, 1u); b.exprConst(CONST_I0); });
    // (5) ExprVecDynExtract on non-Vector & BOP_DOT on scalar
    runCase([](UirTestBuilder& b) {
        b.emitOp(IrOp::ExprVecDynExtract); b.emitUleb(0u);
        b.exprConst(CONST_F1); b.exprConst(CONST_I0);
    });
    runCase([](UirTestBuilder& b) {
        b.exprBinary(BOP_DOT); b.exprConst(CONST_F1); b.exprConst(CONST_F1);
    });
}

TEST(FilairTest, HardeningExprExtractOobAndScalarSubTypeRejected) {
    // (a) ExprExtract OOB struct field index 99
    {
        UirTestBuilder b;
        const uint16_t f0 = b.addField(TYPE_FLOAT);
        const uint16_t stTy = b.addStructType(TF_NONE, f0, 1u);
        const uint16_t lv0 = b.addLocalVar(stTy);
        const uint16_t outG = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet();
        b.exprExtract({ 99u });
        b.exprLoadLocal(lv0);
        b.stmtStoreGlobal(outG); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ outG }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
#if defined(FILAIR_ENABLE_GLSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_MSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        { std::vector<uint32_t> v = { 1u }; EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, v)); EXPECT_TRUE(v.empty()); }
#endif
    }

    // (b) ExprExtract on scalar float (2 literal steps)
    {
        UirTestBuilder b;
        const uint16_t outG = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet();
        b.exprExtract({ 0u, 0u });
        b.exprConst(CONST_F1);
        b.stmtStoreGlobal(outG); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outG }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
#if defined(FILAIR_ENABLE_GLSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_MSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        { std::vector<uint32_t> v = { 1u }; EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, v)); EXPECT_TRUE(v.empty()); }
#endif
    }

    // (c) Leaf subTypeId validation in UirReader::parse()
    // Valid storage Image formats 0..41 MUST pass
    {
        UirTestBuilder b;
        for (uint16_t fmt = 0u; fmt <= uint16_t(spv::ImageFormat::R64i); ++fmt) {
            TypeRecord img{};
            img.kind = uint8_t(TypeKind::Image);
            img.widthOrDim = uint8_t(spv::Dim::Dim2D);
            img.flags = TF_IMAGE_STORAGE;
            img.subTypeId = fmt;
            b.addType(img);
        }
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_TRUE(bp.parseInto(pkg));
    }
    // Invalid storage Image format 42 MUST fail
    {
        UirTestBuilder b;
        TypeRecord img{};
        img.kind = uint8_t(TypeKind::Image);
        img.widthOrDim = uint8_t(spv::Dim::Dim2D);
        img.flags = TF_IMAGE_STORAGE;
        img.subTypeId = uint16_t(spv::ImageFormat::R64i) + 1u;
        b.addType(img);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
    // Non-storage Image with non-zero subTypeId MUST fail
    {
        UirTestBuilder b;
        TypeRecord img{};
        img.kind = uint8_t(TypeKind::Image);
        img.widthOrDim = uint8_t(spv::Dim::Dim2D);
        img.subTypeId = 999u;
        b.addType(img);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
    // Scalar TypeKind::Float with non-zero subTypeId MUST fail
    {
        UirTestBuilder b;
        TypeRecord fl{};
        fl.kind = uint8_t(TypeKind::Float);
        fl.widthOrDim = 32u;
        fl.subTypeId = 0xBEEFu;
        b.addType(fl);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
}

TEST(FilairTest, HardeningAppendI32IntMinSafe) {
    TextBuffer out;
    appendI32(out, INT32_MIN, true);  EXPECT_EQ(toStdString(out), "(-2147483647 - 1)");
    out.clear(); appendI32(out, INT32_MIN, false); EXPECT_EQ(toStdString(out), "-2147483648");
    out.clear(); appendI32(out, -1, true);         EXPECT_EQ(toStdString(out), "-1");
    out.clear(); appendI32(out, 0, true);          EXPECT_EQ(toStdString(out), "0");
    out.clear(); appendI32(out, 1, true);          EXPECT_EQ(toStdString(out), "1");
    out.clear(); appendI32(out, INT32_MAX, true);  EXPECT_EQ(toStdString(out), "2147483647");

    // Also verify emitSpecConstOpExpr null opStr fallback does not crash!
    out.clear();
    TextBuffer a, b, c;
    a.assign("a");
    b.assign("b");
    c.assign("c");
    emitSpecConstOpExpr(uint16_t(spv::Op::OpNop), a, b, c, out);
    EXPECT_EQ(toStdString(out), "0;\n");
}

TEST(FilairTest, HardeningReaderFanOutGuards) {
    // 1. Valid 50k-field explicit struct (100k <= kMaxTotalStructFieldRefs = 131,072) MUST pass!
    {
        UirTestBuilder b;
        for (int i = 0; i < 200; ++i) {
            b.addField(TYPE_FLOAT, uint16_t(i * 4));
        }
        for (int i = 0; i < 250; ++i) { // 250 * 200 = 50,000 refs
            b.addStructType(TF_NONE, 0u, 200u);
        }
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_TRUE(bp.parseInto(pkg));
    }

    // 2. Adversarial StructFieldRecord fan-out (> 131,072 refs) MUST be rejected by parse()!
    {
        UirTestBuilder b;
        for (int i = 0; i < 255; ++i) {
            b.addField(TYPE_FLOAT);
        }
        for (int i = 0; i < 600; ++i) { // 600 * 255 = 153,000 > 131,072
            b.addStructType(TF_NONE, 0u, 255u);
        }
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
        EXPECT_FALSE(pkg.valid());
    }

    // 3. Adversarial mConstChildren Composite fan-out (> 262,144 refs) MUST be rejected!
    {
        UirTestBuilder b;
        std::vector<uint16_t> kids(255u, CONST_I0);
        const uint16_t firstComp = b.addComposite(TYPE_VEC4, kids);
        (void)firstComp;
        for (int i = 0; i < 1100; ++i) { // 1101 * 255 = 280,755 > 262,144
            // Share payloadIdx = 0 slice
            b.rawConsts().push_back({
                uint8_t(ConstKind::Composite), 255u, TYPE_VEC4, 255u, 0u
            });
        }
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
        EXPECT_FALSE(pkg.valid());
    }
}

#if defined(FILAIR_ENABLE_SPIRV)
TEST(FilairTest, HardeningSpirvPushConstantsStrideAlias) {
    // 1. Valid PushConstant vec4 + non-PushConstant UBO mat4 passes live SPIR-V 1.3 validation!
    {
        UirTestBuilder b;
        const uint16_t pcF0 = b.addField(TYPE_VEC4, 0u, b.addString("pcVec"));
        const uint16_t pcTy = b.addSharedStruct(TSTRUCT_PUSH_CONSTANTS, TF_IS_BLOCK, pcF0, 1u,
                b.addString("PushConstants"));
        GlobalRecord pcGr{};
        pcGr.storageClass = uint8_t(spv::StorageClass::PushConstant);
        pcGr.valueTypeId = pcTy;
        pcGr.ptrTypeId = b.addPtrType(spv::StorageClass::PushConstant, pcTy);
        const uint16_t pcG = b.addSharedGlobal(TGLOB_PUSH_CONSTANTS, pcGr);

        const uint16_t uboF0 = b.addField(TYPE_MAT4X4, 0u, 16u, FF_COL_MAJOR);
        const uint16_t uboTy = b.addStructType(TF_IS_BLOCK, uboF0, 1u, b.addString("MatUbo"));
        const uint16_t uboG = b.addSetBndGlobal(spv::StorageClass::Uniform, uboTy, 0u, 0u,
                "matUbo");
        const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
                spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(glPos);
        b.exprBinary(BOP_MAT_TIMES_V);
        b.exprLoadChainGlobal(uboG, 1u); b.exprConst(CONST_I0);
        b.exprLoadChainGlobal(pcG, 1u); b.exprConst(CONST_I0);
        b.endBlock();

        b.addEntry(1u, 0u, 0u, b.addFunc(rootB), b.addIfaceSlice({ pcG, uboG, glPos }), 3u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_TRUE(info.hasMatrixStride(16u));
        EXPECT_TRUE(info.hasMemberName("pcVec"));
    }

    // 2. Synthetic PushConstant mat4 with odd fr.stride = nameStrId (e.g., 7):
    //    MUST NOT emit bogus OpMemberDecorate MatrixStride 7, and MUST emit OpMemberName "pcMat"
    //    (deduplicated even with duplicate PushConstant iface globals)!
    {
        UirTestBuilder b;
        const uint16_t pcVecStr = b.addString("pcVec"); // off = 1 ("pcVec\0" = 6 B)
        const uint16_t pcMatStr = b.addString("pcMat"); // off = 7 (odd non-16!)
        ASSERT_EQ(pcMatStr, 7u);
        const uint16_t pcF0 = b.addField(TYPE_VEC4, 0u, pcVecStr, FF_NONE);
        b.addField(TYPE_MAT4X4, 16u, pcMatStr, FF_COL_MAJOR);
        const uint16_t pcTy = b.addSharedStruct(TSTRUCT_PUSH_CONSTANTS, TF_IS_BLOCK, pcF0, 2u,
                b.addString("PushConstants"));
        GlobalRecord pcGr{};
        pcGr.storageClass = uint8_t(spv::StorageClass::PushConstant);
        pcGr.valueTypeId = pcTy;
        pcGr.ptrTypeId = b.addPtrType(spv::StorageClass::PushConstant, pcTy);
        const uint16_t pcG = b.addSharedGlobal(TGLOB_PUSH_CONSTANTS, pcGr);
        const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
                spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(glPos);
        b.exprBinary(BOP_MAT_TIMES_V);
        b.exprLoadChainGlobal(pcG, 1u); b.exprConst(CONST_I1);
        b.exprLoadChainGlobal(pcG, 1u); b.exprConst(CONST_I0);
        b.endBlock();

        // Include pcG twice in ifaceGlobals to verify OpMemberName deduplication too.
        b.addEntry(1u, 0u, 0u, b.addFunc(rootB), b.addIfaceSlice({ pcG, pcG, glPos }), 3u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_TRUE(info.validHeader);
        EXPECT_FALSE(info.malformed);
        EXPECT_TRUE(info.validSectionOrder);
        EXPECT_FALSE(info.hasMatrixStride(7u));
        EXPECT_TRUE(info.hasMemberName("pcVec"));
        EXPECT_TRUE(info.hasMemberName("pcMat"));
        size_t pcMatNameCount = 0u;
        for (const auto& mn : info.memberNames) {
            if (mn.name == "pcMat") {
                ++pcMatNameCount;
            }
        }
        EXPECT_EQ(pcMatNameCount, 1u);
    }
}
#endif

// ============================================================================
// Group D — Zero-Warm-Allocation Hooked ::operator new Test
// ============================================================================

BuiltPackage buildComplexWarmShader(uint32_t variantTag) {
    UirTestBuilder b;
    const uint16_t len20 = b.addConstScalar32(TYPE_UINT, 20u);
    const uint16_t arr20 = b.addArrayTypeInline(TYPE_FLOAT, len20, 16u);

    // Nested non-block struct
    const uint16_t nsF0 = b.addField(TYPE_VEC4);
    b.addField(TYPE_FLOAT);
    const uint16_t nsTy = b.addStructType(TF_NONE, nsF0, 2u, b.addString("InnerVal"));

    // UBO with distinct fields & array
    const uint16_t uboF0 = b.addField(TYPE_VEC4, 0u);
    b.addField(TYPE_MAT4X4, 16u, 16u, FF_COL_MAJOR);
    b.addField(arr20, 80u);
    const uint16_t uboTypeNm = b.addString(variantTag == 0u ? "WarmUboA" : "WarmUboB");
    const uint16_t uboTy = b.addStructType(TF_IS_BLOCK, uboF0, 3u, uboTypeNm);
    const uint16_t uboGlobNm = b.addString(variantTag == 0u ? "warmUboA" : "warmUboB");
    const uint16_t uboG = b.addSetBndGlobal(spv::StorageClass::Uniform, uboTy, 0u, 0u,
            variantTag == 0u ? "warmUboA" : "warmUboB");

    const uint16_t texName = b.addString("warmTex");
    const uint16_t texG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
            TYPE_SIMG_2D, 2u, 0u, "warmTex");

    const uint16_t inSel = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 0u, GF_FLAT, "inSel");
    const uint16_t inUv = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 1u, GF_NONE, "inUv");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");

    // Multiple local vars (differing count between A and B to test localVarIds .assign reset!)
    const uint16_t lvAcc = b.addLocalVar(TYPE_VEC4);
    const uint16_t lvCnt = b.addLocalVar(TYPE_INT);
    const uint16_t lvArr = b.addLocalVar(arr20);
    const uint16_t lvSt = b.addLocalVar(nsTy);
    if (variantTag == 1u) {
        (void)b.addLocalVar(TYPE_FLOAT);
    }
    const uint16_t lvCount = (variantTag == 1u) ? 5u : 4u;

    const uint16_t cVal = b.addConstFloat(variantTag == 0u ? 0.25f : 0.75f);
    const uint16_t cLimit = b.addConstScalar32(TYPE_INT, variantTag == 0u ? 4u : 6u);

    // Inner nested switch case blocks
    const uint32_t innerCase0 = b.beginBlock();
    b.stmtStoreLocal(lvAcc); b.exprConst(CONST_VEC4_1);
    b.endBlock();

    const uint32_t innerDef = b.beginBlock();
    b.stmtStoreLocal(lvAcc); b.exprConst(CONST_VEC4_0001);
    b.endBlock();

    // Outer switch case blocks (6 cases + default, with case 0 containing nested StmtSwitch!)
    std::vector<std::pair<int32_t, uint32_t>> outerCases;
    for (int k = 0; k < 6; ++k) {
        const uint32_t cb = b.beginBlock();
        if (k == 0) {
            b.stmtSwitch(innerDef + 1u, { { int32_t(variantTag + 10u), innerCase0 + 1u } });
            b.exprLoadGlobal(inSel);
        } else {
            b.stmtStoreChainLocal(lvSt, 1u);
            b.exprConst(CONST_I1);
            b.exprConst(cVal);
        }
        b.endBlock();
        outerCases.push_back({ int32_t(k + int(variantTag) * 10), cb + 1u });
    }
    const uint32_t outerDef = b.beginBlock();
    b.stmtStoreLocal(lvAcc);
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, texG, TYPE_IMG_2D, 0u);
    b.exprLoadGlobal(inUv);
    b.endBlock();

    // Loop with StmtIfElse + StmtBreak + StmtContinue
    const uint32_t breakB = b.beginBlock(); b.stmtBreak(); b.endBlock();
    const uint32_t contB = b.beginBlock(); b.stmtContinue(); b.endBlock();
    const uint32_t loopStepB = b.beginBlock();
    b.stmtStoreLocal(lvCnt);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
    b.exprLoadLocal(lvCnt);
    b.exprConst(CONST_I1);
    b.endBlock();

    const uint32_t loopBodyB = b.beginBlock();
    b.stmtIfElse(breakB + 1u, 0u);
    b.exprBinary(BOP_SGE); b.exprLoadLocal(lvCnt); b.exprConst(cLimit);
    b.stmtIfElse(contB + 1u, 0u);
    b.exprBinary(BOP_IEQ); b.exprLoadLocal(lvCnt); b.exprConst(CONST_I1);
    b.stmtStoreChainLocal(lvAcc, 1u);
    b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(uboG, 2u); b.exprConst(CONST_I2); b.exprLoadLocal(lvCnt);
    b.endBlock();

    // Root block exercising wordArgs (> 16), switchCases, letStack, FlatU64Map, extraTmp (> 64)
    const uint32_t rootB = b.beginBlock();
    // 20-arg ExprConstruct (> 16 -> exercises SpvScratch::wordArgs!)
    b.stmtStoreLocal(lvArr);
    b.exprConstruct(arr20, 20u);
    for (int i = 0; i < 20; ++i) {
        b.exprConst(cVal);
    }
    b.stmtStoreLocal(lvSt);
    b.exprInsert(nsTy, { 1u });
    b.exprConst(cVal);
    b.exprConstruct(nsTy, 2u);
    b.exprLoadChainGlobal(uboG, 1u); b.exprConst(CONST_I0);
    b.exprConst(CONST_F1);

    b.stmtLet(); b.exprLoadChainGlobal(uboG, 1u); b.exprConst(CONST_I1); // mat4 (dist 0)
    b.stmtStoreLocal(lvCnt); b.exprConst(CONST_I0);
    b.stmtSwitch(outerDef + 1u, outerCases);
    b.exprLoadGlobal(inSel);
    b.stmtLoop(loopBodyB, loopStepB + 1u, 0x03u);

    // Nested vector selects pushing > 70 concurrent tmp slots (> 64 inline -> extraTmp!)
    const uint16_t cBvec4 = b.addComposite(TYPE_BVEC4,
            { CONST_TRUE, CONST_FALSE, CONST_TRUE, CONST_FALSE });
    b.stmtStoreGlobal(outC);
    for (int i = 0; i < 26; ++i) {
        b.exprSelect(TYPE_VEC4);
        b.exprConst(cBvec4);
        b.exprLoadLocal(lvAcc);
    }
    b.exprBinary(BOP_MAT_TIMES_V);
    b.exprLocalLet(0u);
    b.exprExtract({ 0u });
    b.exprLoadLocal(lvSt);
    b.endBlock();

    const uint16_t fn = b.addFunc(rootB, 0u, lvCount);
    const uint32_t ifs = b.addIfaceSlice({ uboG, texG, inSel, inUv, outC });
    const uint8_t prof = b.addMslProfile({
        { 0u, 0u, 0x03u, 0u, uboGlobNm, uboTypeNm },
        { 2u, 0u, 0x03u, 2u, texName, 0u },
    });
    b.addEntry(2u, 1u, uint8_t(variantTag), fn, ifs, 5u, FEAT_NONE, 0xFFFFu, prof);
    return b.finalize();
}

TEST(FilairTest, ZeroWarmHeapAllocations) {
    // 1. Non-vacuous control probe (proves global ::operator new hook is live even at -O2 & ASan!)
    uint64_t controlAllocs = 0u;
    {
        ScopedAllocTracker tracker;
        std::vector<uint32_t> ctrlVec;
        ctrlVec.reserve(256u);
        ctrlVec.push_back(42u);
        gAllocSink = reinterpret_cast<uintptr_t>(ctrlVec.data()) ^ ctrlVec[0];
        void* raw = ::operator new(64u);
        gAllocSink ^= reinterpret_cast<uintptr_t>(raw);
        ::operator delete(raw);
        controlAllocs = tracker.stop();
    }
    ASSERT_GE(controlAllocs, 1u) << "Global ::operator new hook was elided or bypassed!";

    // 2. Build TWO distinct complex valid packages + 4 MiB oversized package
    const BuiltPackage bpA = buildComplexWarmShader(0u);
    const BuiltPackage bpB = buildComplexWarmShader(1u);
    const BuiltPackage bpBig = buildOversized4MiBPackage();

    UirPackageView pkgA, pkgB, pkgBig;
    ASSERT_TRUE(bpA.parseInto(pkgA));
    ASSERT_TRUE(bpB.parseInto(pkgB));
    ASSERT_TRUE(bpBig.parseInto(pkgBig));

#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_MSL) || defined(FILAIR_ENABLE_SPIRV)
    const RehydrateOptions opts{};
#endif
#if defined(FILAIR_ENABLE_GLSL)
    TextBuffer goldenGlslA, goldenGlslB, reuseGlsl;
    ASSERT_TRUE(filair::rehydrateGlsl(pkgA, 0u, opts, goldenGlslA));
    ASSERT_TRUE(filair::rehydrateGlsl(pkgB, 0u, opts, goldenGlslB));
    EXPECT_NE(toStdString(goldenGlslA), toStdString(goldenGlslB));
    reuseGlsl.reserve(std::max(goldenGlslA.size(), goldenGlslB.size()) + 8192u);
#endif
#if defined(FILAIR_ENABLE_MSL)
    TextBuffer goldenMslA, goldenMslB, reuseMsl;
    ASSERT_TRUE(filair::rehydrateMsl(pkgA, 0u, opts, goldenMslA));
    ASSERT_TRUE(filair::rehydrateMsl(pkgB, 0u, opts, goldenMslB));
    EXPECT_NE(toStdString(goldenMslA), toStdString(goldenMslB));
    reuseMsl.reserve(std::max(goldenMslA.size(), goldenMslB.size()) + 8192u);
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    std::vector<uint32_t> goldenSpvA, goldenSpvB, reuseSpv;
    ASSERT_TRUE(rehydrateSpirv(pkgA, 0u, opts, goldenSpvA));
    ASSERT_TRUE(rehydrateSpirv(pkgB, 0u, opts, goldenSpvB));
    EXPECT_NE(goldenSpvA, goldenSpvB);
    {
        std::string diag;
        EXPECT_TRUE(validateSpirv13(goldenSpvA, diag)) << diag;
        EXPECT_TRUE(validateSpirv13(goldenSpvB, diag)) << diag;
    }
    reuseSpv.reserve(std::max(goldenSpvA.size(), goldenSpvB.size()) + 4096u);
#endif

    // 3. Armed warm pass: A -> B -> A across parse() and all enabled emitters (ZERO GTest macros!)
#if defined(FILAIR_ENABLE_GLSL)
    const char* const glslPtrBefore = reuseGlsl.data();
#endif
#if defined(FILAIR_ENABLE_MSL)
    const char* const mslPtrBefore = reuseMsl.data();
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    const uint32_t* const spvPtrBefore = reuseSpv.data();
#endif

    bool okAll = true;
    uint64_t warmAllocs = 0u;
    {
        ScopedAllocTracker tracker;
        UirPackageView warmPkg;
        const BuiltPackage* seq[3] = { &bpA, &bpB, &bpA };
        for (int i = 0; i < 3; ++i) {
            okAll = okAll && seq[i]->parseInto(warmPkg);
#if defined(FILAIR_ENABLE_GLSL)
            okAll = okAll && filair::rehydrateGlsl(warmPkg, 0u, opts, reuseGlsl);
#endif
#if defined(FILAIR_ENABLE_MSL)
            okAll = okAll && filair::rehydrateMsl(warmPkg, 0u, opts, reuseMsl);
#endif
#if defined(FILAIR_ENABLE_SPIRV)
            okAll = okAll && rehydrateSpirv(warmPkg, 0u, opts, reuseSpv);
#endif
        }
        warmAllocs = tracker.stop();
    }

    EXPECT_TRUE(okAll);
    EXPECT_EQ(warmAllocs, 0u);
#if defined(FILAIR_ENABLE_GLSL)
    EXPECT_EQ(toStdString(reuseGlsl), toStdString(goldenGlslA));
    EXPECT_EQ(reuseGlsl.data(), glslPtrBefore);
#endif
#if defined(FILAIR_ENABLE_MSL)
    EXPECT_EQ(toStdString(reuseMsl), toStdString(goldenMslA));
    EXPECT_EQ(reuseMsl.data(), mslPtrBefore);
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    EXPECT_EQ(reuseSpv, goldenSpvA);
    EXPECT_EQ(reuseSpv.data(), spvPtrBefore);
#endif

    // 4. Post-4 MiB-bailout zero-warm-allocation recovery pass
    {
#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_MSL)
        TextBuffer tmpStr;
#endif
#if defined(FILAIR_ENABLE_GLSL)
        EXPECT_FALSE(filair::rehydrateGlsl(pkgBig, 0u, opts, tmpStr));
#endif
#if defined(FILAIR_ENABLE_MSL)
        EXPECT_FALSE(filair::rehydrateMsl(pkgBig, 0u, opts, tmpStr));
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        std::vector<uint32_t> tmpSpv;
        EXPECT_FALSE(rehydrateSpirv(pkgBig, 0u, opts, tmpSpv));
#endif
    }

    bool okPost = true;
    uint64_t postBailAllocs = 0u;
    {
        ScopedAllocTracker tracker;
        UirPackageView warmPkg;
        okPost = okPost && bpB.parseInto(warmPkg);
#if defined(FILAIR_ENABLE_GLSL)
        okPost = okPost && filair::rehydrateGlsl(warmPkg, 0u, opts, reuseGlsl);
#endif
#if defined(FILAIR_ENABLE_MSL)
        okPost = okPost && filair::rehydrateMsl(warmPkg, 0u, opts, reuseMsl);
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        okPost = okPost && rehydrateSpirv(warmPkg, 0u, opts, reuseSpv);
#endif
        postBailAllocs = tracker.stop();
    }

    EXPECT_TRUE(okPost);
    EXPECT_EQ(postBailAllocs, 0u);
#if defined(FILAIR_ENABLE_GLSL)
    EXPECT_EQ(toStdString(reuseGlsl), toStdString(goldenGlslB));
#endif
#if defined(FILAIR_ENABLE_MSL)
    EXPECT_EQ(toStdString(reuseMsl), toStdString(goldenMslB));
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    EXPECT_EQ(reuseSpv, goldenSpvB);
#endif
}

// ============================================================================
// Group E — Tier 5 Adversarial Coverage & Hardening Tests (GAP-01..12, CG-1..8)
// ============================================================================

#if !defined(FILAIR_RUNTIME_ONLY)
TEST(FilairTest, adv_EncoderHelpersExhaustive) {
    // 1. All 30 spvToUirUnaryOp entries + invalid rejection
    for (int i = 0; i < UOP_COUNT; ++i) {
        EXPECT_EQ(spvToUirUnaryOp(kUnaryOpTable[i].spvOp), i) << "uOp=" << i;
    }
    EXPECT_EQ(spvToUirUnaryOp(uint32_t(spv::Op::OpNop)), -1);
    EXPECT_EQ(spvToUirUnaryOp(0xFFFFu), -1);

    // 2. All 72 glsl450ToUirExtOp entries + invalid rejection
    for (int i = 0; i < EOP_COUNT; ++i) {
        EXPECT_EQ(glsl450ToUirExtOp(kExtOpTable[i].glsl450Op), i) << "eOp=" << i;
    }
    EXPECT_EQ(glsl450ToUirExtOp(0u), -1);
    EXPECT_EQ(glsl450ToUirExtOp(255u), -1);

    // 3. All 54 built-in TypeIds + reserved slots 54..63 & unknown type rejection
    for (int i = 0; i < 54; ++i) {
        EXPECT_EQ(findBuiltinTypeId(kBuiltinTypes[i]), i) << "builtinType=" << i;
    }
    for (int i = 54; i < int(kBuiltinTypeCount); ++i) {
        // Reserved slots 54..63 are zeroed (match TYPE_VOID only if kind==0) — verify a custom
        // Float16 TypeRecord never matches any built-in slot.
        EXPECT_EQ(kBuiltinTypes[i].kind, 0u);
    }
    TypeRecord customF16{};
    customF16.kind = uint8_t(TypeKind::Float);
    customF16.widthOrDim = 16u;
    EXPECT_EQ(findBuiltinTypeId(customF16), -1);

    // 4. Shared struct slots come from the encoder-supplied dictionary only (filair has no
    //    built-in engine names). Slot kSharedTypeSlotPerVertex is reserved for gl_PerVertex.
    static constexpr const char* kStructNames[kSharedTypeCount] = {
        "ShouldNeverMatch", "BlockA", nullptr, "BlockC",
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, "BlockLast",
    };
    SharedIdDictionary dict{};
    dict.structNames = kStructNames;
    dict.structCount = kSharedTypeCount;
    EXPECT_EQ(findSharedTypeSlot(dict, "BlockA", false), 1);
    EXPECT_EQ(findSharedTypeSlot(dict, "BlockC", false), 3);
    EXPECT_EQ(findSharedTypeSlot(dict, "BlockLast", false), int(kSharedTypeCount - 1u));
    EXPECT_EQ(findSharedTypeSlot(dict, "ShouldNeverMatch", false), -1); // reserved slot
    EXPECT_EQ(findSharedTypeSlot(dict, "gl_PerVertex", true), int(kSharedTypeSlotPerVertex));
    EXPECT_EQ(findSharedTypeSlot(dict, nullptr, true), int(kSharedTypeSlotPerVertex));
    EXPECT_EQ(findSharedTypeSlot(dict, nullptr, false), -1);
    EXPECT_EQ(findSharedTypeSlot(dict, "", false), -1);
    EXPECT_EQ(findSharedTypeSlot(dict, "CustomUserStruct", false), -1);
    // No engine name is known without a dictionary.
    EXPECT_EQ(findSharedTypeSlot(SharedIdDictionary{}, "FrameUniforms", false), -1);
    // structCount larger than kSharedTypeCount is clamped.
    {
        SharedIdDictionary big = dict;
        big.structCount = 1000u;
        EXPECT_EQ(findSharedTypeSlot(big, "BlockLast", false), int(kSharedTypeCount - 1u));
    }

    // 5. All 28 built-in ConstIds + nullptr children crash regression + -0.0f != +0.0f + Null fold
    EXPECT_EQ(findBuiltinConstId({ uint8_t(ConstKind::Bool), 0u, TYPE_BOOL, 0u, 0u },
            0u, nullptr, 0u), int(CONST_FALSE));
    EXPECT_EQ(findBuiltinConstId({ uint8_t(ConstKind::Bool), 0u, TYPE_BOOL, 0u, 1u },
            0u, nullptr, 0u), int(CONST_TRUE));
    for (int i = CONST_I0; i <= CONST_FM0P5; ++i) {
        EXPECT_EQ(findBuiltinConstId(kBuiltinConsts[i], kBuiltinConstLit32[i], nullptr, 0u), i)
                << "scalarConst=" << i;
    }
    // -0.0f MUST NOT match +0.0f (CONST_F0)
    EXPECT_EQ(findBuiltinConstId({ uint8_t(ConstKind::Scalar32), 0u, TYPE_FLOAT, 0u, 0u },
            0x80000000u, nullptr, 0u), -1);
    const BuiltinConstId kNullConsts[5] = {
        CONST_VEC2_0, CONST_VEC3_0, CONST_VEC4_0, CONST_IVEC2_0, CONST_UVEC3_0
    };
    for (BuiltinConstId nc : kNullConsts) {
        EXPECT_EQ(findBuiltinConstId(kBuiltinConsts[nc], 0u, nullptr, 0u), int(nc))
                << "nullConst=" << int(nc);
    }
    EXPECT_EQ(findBuiltinConstId({ uint8_t(ConstKind::Null), 0u, TYPE_MAT4X4, 0u, 0u },
            0u, nullptr, 0u), -1);
    // All-zero composites collapse to Null built-ins
    const uint16_t f0x4[4] = { CONST_F0, CONST_F0, CONST_F0, CONST_F0 };
    const uint16_t i0x2[2] = { CONST_I0, CONST_I0 };
    const uint16_t u0x3[3] = { CONST_U0, CONST_U0, CONST_U0 };
    EXPECT_EQ(findBuiltinConstId({ uint8_t(ConstKind::Composite), 2u, TYPE_VEC2, 0u, 0u },
            0u, f0x4, 2u), int(CONST_VEC2_0));
    EXPECT_EQ(findBuiltinConstId({ uint8_t(ConstKind::Composite), 3u, TYPE_VEC3, 0u, 0u },
            0u, f0x4, 3u), int(CONST_VEC3_0));
    EXPECT_EQ(findBuiltinConstId({ uint8_t(ConstKind::Composite), 4u, TYPE_VEC4, 0u, 0u },
            0u, f0x4, 4u), int(CONST_VEC4_0));
    EXPECT_EQ(findBuiltinConstId({ uint8_t(ConstKind::Composite), 2u, TYPE_IVEC2, 0u, 0u },
            0u, i0x2, 2u), int(CONST_IVEC2_0));
    EXPECT_EQ(findBuiltinConstId({ uint8_t(ConstKind::Composite), 3u, TYPE_UVEC3, 0u, 0u },
            0u, u0x3, 3u), int(CONST_UVEC3_0));
    for (int i = CONST_VEC2_1; i <= CONST_VEC4_0001; ++i) {
        const ConstRecord& bc = kBuiltinConsts[i];
        EXPECT_EQ(findBuiltinConstId(bc, 0u, kBuiltinConstChildren + bc.payloadIdx, bc.arity), i)
                << "compConst=" << i;
    }
    // BUG-P1-06 regression: nullptr children with non-zero childCnt MUST NOT crash/UB!
    EXPECT_EQ(findBuiltinConstId({ uint8_t(ConstKind::Composite), 2u, TYPE_VEC2, 0u, 0u },
            0u, nullptr, 2u), -1);

    // 6. Shared GlobalIds: language built-ins follow the SharedGlobalSlot convention; resources
    //    come only from the dictionary and match by (storage class, set, binding, depth).
    GlobalRecord pvGr{};
    pvGr.storageClass = uint8_t(spv::StorageClass::Output);
    EXPECT_EQ(findSharedGlobalSlot(dict, pvGr, true, false), int(SGLOB_POSITION));

    static constexpr struct { spv::BuiltIn bi; SharedGlobalSlot slot; } kBiSlots[] = {
        { spv::BuiltIn::Position,             SGLOB_POSITION },
        { spv::BuiltIn::VertexId,             SGLOB_VERTEX_INDEX },
        { spv::BuiltIn::VertexIndex,          SGLOB_VERTEX_INDEX },
        { spv::BuiltIn::InstanceId,           SGLOB_INSTANCE_INDEX },
        { spv::BuiltIn::InstanceIndex,        SGLOB_INSTANCE_INDEX },
        { spv::BuiltIn::FragCoord,            SGLOB_FRAG_COORD },
        { spv::BuiltIn::FrontFacing,          SGLOB_FRONT_FACING },
        { spv::BuiltIn::ViewIndex,            SGLOB_VIEW_INDEX },
        { spv::BuiltIn::ClipDistance,         SGLOB_CLIP_DISTANCE },
        { spv::BuiltIn::FragDepth,            SGLOB_FRAG_DEPTH },
        { spv::BuiltIn::PointSize,            SGLOB_POINT_SIZE },
        { spv::BuiltIn::WorkgroupId,          SGLOB_WORKGROUP_ID },
        { spv::BuiltIn::NumWorkgroups,        SGLOB_NUM_WORKGROUPS },
        { spv::BuiltIn::LocalInvocationId,    SGLOB_LOCAL_INVOC_ID },
        { spv::BuiltIn::GlobalInvocationId,   SGLOB_GLOBAL_INVOC_ID },
        { spv::BuiltIn::LocalInvocationIndex, SGLOB_LOCAL_INVOC_INDEX },
    };
    for (const auto& e : kBiSlots) {
        GlobalRecord gr{};
        gr.flags = GF_HAS_BUILTIN;
        gr.setBuiltIn(uint16_t(e.bi));
        EXPECT_EQ(findSharedGlobalSlot(dict, gr, false, false), int(e.slot));
        EXPECT_LT(int(e.slot), int(SGLOB_FIRST_RESOURCE));
    }
    {
        GlobalRecord badBi{};
        badBi.flags = GF_HAS_BUILTIN;
        badBi.setBuiltIn(uint16_t(spv::BuiltIn::SampleId));
        EXPECT_EQ(findSharedGlobalSlot(dict, badBi, false, false), -1);
    }

    using Res = SharedIdDictionary::Resource;
    constexpr uint8_t kAny = SharedIdDictionary::kAny;
    const uint8_t kUbo = uint8_t(spv::StorageClass::Uniform);
    const uint8_t kTex = uint8_t(spv::StorageClass::UniformConstant);
    const Res kResources[] = {
        { uint8_t(spv::StorageClass::PushConstant), kAny, kAny,
                SharedIdDictionary::DEPTH_ANY, TGLOB_PUSH_CONSTANTS },
        { kUbo, 0u, 0u, SharedIdDictionary::DEPTH_ANY, TGLOB_FRAME_UNIFORMS },
        { kUbo, 1u, 1u, SharedIdDictionary::DEPTH_ANY, 20u },
        { kUbo, 3u, 7u, SharedIdDictionary::DEPTH_ANY, 63u },              // highest shared slot
        { kTex, 0u, 5u, SharedIdDictionary::DEPTH_ONLY, 30u },             // e.g. PCF shadow map
        { kTex, 0u, 5u, SharedIdDictionary::NON_DEPTH_ONLY, 31u },         // e.g. VSM shadow map
        { kTex, 0u, 6u, SharedIdDictionary::DEPTH_ANY, 32u },
        { kUbo, 2u, 0u, SharedIdDictionary::DEPTH_ANY, uint8_t(kSharedGlobalCount) }, // invalid
    };
    dict.resources = kResources;
    dict.resourceCount = uint32_t(sizeof(kResources) / sizeof(kResources[0]));
    auto setBnd = [](uint8_t sc, uint8_t set, uint8_t bnd, const char* nameForDoc) {
        (void)nameForDoc; // names never participate in matching
        GlobalRecord gr{};
        gr.storageClass = sc;
        gr.flags = GF_HAS_SET_BND;
        gr.setOrBuiltIn = set;
        gr.bindingOrLoc = bnd;
        return gr;
    };
    {
        GlobalRecord pc{};
        pc.storageClass = uint8_t(spv::StorageClass::PushConstant);
        EXPECT_EQ(findSharedGlobalSlot(dict, pc, false, false), int(TGLOB_PUSH_CONSTANTS));
    }
    EXPECT_EQ(findSharedGlobalSlot(dict, setBnd(kUbo, 0u, 0u, "frameUniforms"), false, false),
            int(TGLOB_FRAME_UNIFORMS));
    // Rename-proof: the slot follows (set, binding), whatever the block is called.
    EXPECT_EQ(findSharedGlobalSlot(dict, setBnd(kUbo, 0u, 0u, "renamedFrame"), false, false),
            int(TGLOB_FRAME_UNIFORMS));
    EXPECT_EQ(findSharedGlobalSlot(dict, setBnd(kUbo, 1u, 1u, "bones"), false, false), 20);
    EXPECT_EQ(findSharedGlobalSlot(dict, setBnd(kUbo, 3u, 7u, "newBlock"), false, false), 63);
    EXPECT_EQ(findSharedGlobalSlot(dict, setBnd(kUbo, 1u, 2u, "unknown"), false, false), -1);
    EXPECT_EQ(findSharedGlobalSlot(dict, setBnd(kUbo, 2u, 0u, "badSlot"), false, false), -1);
    // Storage class must match: a sampler at a UBO's (set, binding) is not that UBO.
    EXPECT_EQ(findSharedGlobalSlot(dict, setBnd(kTex, 0u, 0u, "tex"), false, false), -1);
    // Depth filter splits one (set, binding) into two slots.
    EXPECT_EQ(findSharedGlobalSlot(dict, setBnd(kTex, 0u, 5u, "shadowMap"), false, true), 30);
    EXPECT_EQ(findSharedGlobalSlot(dict, setBnd(kTex, 0u, 5u, "shadowMap"), false, false), 31);
    EXPECT_EQ(findSharedGlobalSlot(dict, setBnd(kTex, 0u, 6u, "any"), false, true), 32);
    EXPECT_EQ(findSharedGlobalSlot(dict, setBnd(kTex, 0u, 6u, "any"), false, false), 32);
    // Resources with a concrete set/binding never match globals without GF_HAS_SET_BND.
    GlobalRecord ucGr{};
    ucGr.storageClass = kTex;
    ucGr.bindingOrLoc = 6u;
    EXPECT_EQ(findSharedGlobalSlot(dict, ucGr, false, false), -1);
    // No resources without a dictionary.
    EXPECT_EQ(findSharedGlobalSlot(SharedIdDictionary{}, setBnd(kUbo, 0u, 0u, "f"), false, false),
            -1);
    // Resource slots may not collide with the language built-in slots.
    {
        const Res kBad[] = { { kUbo, 0u, 9u, SharedIdDictionary::DEPTH_ANY, SGLOB_POSITION } };
        SharedIdDictionary bad{};
        bad.resources = kBad;
        bad.resourceCount = 1u;
        EXPECT_EQ(findSharedGlobalSlot(bad, setBnd(kUbo, 0u, 9u, "x"), false, false), -1);
    }
}
#endif // !defined(FILAIR_RUNTIME_ONLY)

TEST(FilairTest, adv_TwoVectorSwizzleAndBounds) {
    // 1. Valid 2-vec swizzles: maskLen==1 from v1, from v2, undef (0xFFFFFFFFu -> OpUndef),
    //    and maskLen==4 cross-vector shuffle.
    {
        UirTestBuilder b;
        const uint16_t inA = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u, GF_NONE, "inA");
        const uint16_t inB = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 1u, GF_NONE, "inB");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE,
                "outC");

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprBinary(BOP_FADD);
        // 4-lane cross-vector shuffle {0, 2, 1, 3} -> (inA.x, inB.x, inA.y, inB.y)
        b.exprSwizzle2Vec({ 0u, 2u, 1u, 3u });
        b.exprLoadGlobal(inA);
        b.exprLoadGlobal(inB);
        // Construct vec4 from 1-lane v1, 1-lane v2, 1-lane undef, and 1.0
        b.exprConstruct(TYPE_VEC4, 4u);
        b.exprSwizzle2Vec({ 1u });          b.exprLoadGlobal(inA); b.exprLoadGlobal(inB);
        b.exprSwizzle2Vec({ 2u });          b.exprLoadGlobal(inA); b.exprLoadGlobal(inB);
        b.exprSwizzle2Vec({ 0xFFFFFFFFu }); b.exprLoadGlobal(inA); b.exprLoadGlobal(inB);
        b.exprConst(CONST_F1);
        b.endBlock();

        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ inA, inB, outC }), 3u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
            EXPECT_NE(glsl.find("vec4(inA.x, inB.x, inA.y, inB.y)"), std::string::npos);
            EXPECT_NE(glsl.find("inB.x"), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_NE(msl.find("float4(in.inA.x, in.inB.x, in.inA.y, in.inB.y)"),
                    std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            const SpirvInspection info = inspectSpirv(spv);
            EXPECT_TRUE(info.hasOpcode(spv::Op::OpUndef));
            EXPECT_TRUE(info.hasOpcode(spv::Op::OpVectorShuffle));
            EXPECT_TRUE(info.hasOpcode(spv::Op::OpCompositeExtract));
        }
#endif
    }

    // 2. Negative swizzle rejections: scalar operand (len 1 & len 2), OOB sameVec, OOB 2-vec,
    //    mismatched v2 element type.
    auto checkBadSwizzle = [](auto emitSwz) {
        UirTestBuilder b;
        const uint16_t inF = b.addIoGlobal(spv::StorageClass::Input, TYPE_FLOAT, 0u);
        const uint16_t inV2 = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 1u);
        const uint16_t inI2 = b.addIoGlobal(spv::StorageClass::Input, TYPE_IVEC2, 2u, GF_FLAT);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet();
        emitSwz(b, inF, inV2, inI2);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ inF, inV2, inI2, outC }), 4u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
#if defined(FILAIR_ENABLE_GLSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_MSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        { std::vector<uint32_t> v = { 1u }; EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, v)); EXPECT_TRUE(v.empty()); }
#endif
    };

    checkBadSwizzle([](UirTestBuilder& b, uint16_t inF, uint16_t, uint16_t) {
        b.exprSwizzleSame({ 0u }); b.exprLoadGlobal(inF);
    });
    checkBadSwizzle([](UirTestBuilder& b, uint16_t inF, uint16_t, uint16_t) {
        b.exprSwizzleSame({ 0u, 0u }); b.exprLoadGlobal(inF);
    });
    checkBadSwizzle([](UirTestBuilder& b, uint16_t, uint16_t inV2, uint16_t) {
        b.exprSwizzleSame({ 3u }); b.exprLoadGlobal(inV2);
    });
    checkBadSwizzle([](UirTestBuilder& b, uint16_t, uint16_t inV2, uint16_t) {
        b.exprSwizzle2Vec({ 0u, 99u }); b.exprLoadGlobal(inV2); b.exprLoadGlobal(inV2);
    });
    checkBadSwizzle([](UirTestBuilder& b, uint16_t, uint16_t inV2, uint16_t inI2) {
        b.exprSwizzle2Vec({ 0u, 2u }); b.exprLoadGlobal(inV2); b.exprLoadGlobal(inI2);
    });
}

TEST(FilairTest, adv_NativeSpecConstOpCastsAndSignedness) {
    // Part A: NATIVE SpecConstOp casts & signedness (BUG-P1-05 / MB-8 / GAP-03)
    {
        UirTestBuilder b;
        const uint16_t outI = b.addIoGlobal(spv::StorageClass::Output, TYPE_INT, 0u, GF_NONE,
                "outI");
        const uint16_t scI = b.addSpecScalar(TYPE_INT, 1u, uint32_t(-1));
        const uint16_t scU = b.addSpecScalar(TYPE_UINT, 2u, 3u);
        const uint16_t scB = b.addSpecBool(3u, true);
        const uint16_t scF = b.addSpecFloat(4u, 2.5f);

        const uint16_t opUConv = b.addSpecOp(TYPE_UINT, spv::Op::OpUConvert, { scI });
        const uint16_t opSConv = b.addSpecOp(TYPE_INT, spv::Op::OpSConvert, { scU });
        const uint16_t opFConv = b.addSpecOp(TYPE_FLOAT, spv::Op::OpFConvert, { scF });
        const uint16_t opAddMix = b.addSpecOp(TYPE_INT, spv::Op::OpIAdd, { scI, scU });
        const uint16_t opUDiv = b.addSpecOp(TYPE_UINT, spv::Op::OpUDiv, { scI, CONST_I2 });
        const uint16_t opUGt = b.addSpecOp(TYPE_BOOL, spv::Op::OpUGreaterThan, { scI, CONST_I2 });
        const uint16_t opShrL = b.addSpecOp(TYPE_INT, spv::Op::OpShiftRightLogical,
                { scI, CONST_I1 });
        const uint16_t opSLt = b.addSpecOp(TYPE_BOOL, spv::Op::OpSLessThan, { scU, CONST_U0 });
        const uint16_t opSMod = b.addSpecOp(TYPE_INT, spv::Op::OpSMod, { scU, CONST_U2 });
        const uint16_t opIEq = b.addSpecOp(TYPE_BOOL, spv::Op::OpIEqual, { scI, scU });
        const uint16_t opSNeg = b.addSpecOp(TYPE_INT, spv::Op::OpSNegate, { scU });
        const uint16_t opLNot = b.addSpecOp(TYPE_BOOL, spv::Op::OpLogicalNot, { scB });
        const uint16_t opBNot = b.addSpecOp(TYPE_INT, spv::Op::OpNot, { scU });
        const uint16_t opSel = b.addSpecOp(TYPE_INT, spv::Op::OpSelect, { opUGt, opAddMix, opSMod });

        const uint32_t rootB = b.beginBlock();
        b.stmtLet(); b.exprConst(opUConv);
        b.stmtLet(); b.exprConst(opSConv);
        b.stmtLet(); b.exprConst(opFConv);
        b.stmtLet(); b.exprConst(opUDiv);
        b.stmtLet(); b.exprConst(opShrL);
        b.stmtLet(); b.exprConst(opSLt);
        b.stmtLet(); b.exprConst(opIEq);
        b.stmtLet(); b.exprConst(opSNeg);
        b.stmtLet(); b.exprConst(opLNot);
        b.stmtLet(); b.exprConst(opBNot);
        b.stmtStoreGlobal(outI);
        b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
        b.exprConst(opSel);
        b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
        b.exprLocalLet(8u); // opSConv
        b.exprLocalLet(5u); // opShrL
        b.endBlock();

        b.addEntry(1u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outI }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_MSL) || defined(FILAIR_ENABLE_SPIRV)
        RehydrateOptions natOpts{};
        natOpts.specMode = SpecConstMode::NATIVE;
#endif
#if defined(FILAIR_ENABLE_GLSL)
        for (bool desk : { false, true }) {
            RehydrateOptions gOpts = natOpts;
            gOpts.forceDesktopGlsl = desk;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, gOpts, glsl));
            EXPECT_NE(glsl.find("uint(_sc_"), std::string::npos);
            EXPECT_NE(glsl.find("int(_sc_"), std::string::npos);
            EXPECT_NE(glsl.find("float(_sc_"), std::string::npos);
            EXPECT_NE(glsl.find(">> uint("), std::string::npos);
            EXPECT_NE(glsl.find("% int("), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, natOpts, msl));
            EXPECT_NE(msl.find("uint(_sc_"), std::string::npos);
            EXPECT_NE(msl.find("int(_sc_"), std::string::npos);
            EXPECT_NE(msl.find(">> uint("), std::string::npos);
            EXPECT_NE(msl.find("% int("), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            // SPIR-V 1.3 requires Kernel/ext for OpUConvert/SConvert/FConvert in SpecConstantOp;
            // verify all SPIR-V 1.3-valid NATIVE SpecConstantOps cleanly pass spirv-val 1.3!
            UirTestBuilder sb;
            const uint16_t sOut = sb.addIoGlobal(spv::StorageClass::Output, TYPE_INT, 0u);
            const uint16_t sI = sb.addSpecScalar(TYPE_INT, 1u, uint32_t(-1));
            const uint16_t sU = sb.addSpecScalar(TYPE_UINT, 2u, 3u);
            const uint16_t sB = sb.addSpecBool(3u, true);
            const uint16_t sAdd = sb.addSpecOp(TYPE_INT, spv::Op::OpIAdd, { sI, CONST_I2 });
            const uint16_t sUDiv = sb.addSpecOp(TYPE_UINT, spv::Op::OpUDiv, { sU, CONST_U2 });
            const uint16_t sUGt = sb.addSpecOp(TYPE_BOOL, spv::Op::OpUGreaterThan, { sI, CONST_I2 });
            const uint16_t sShr = sb.addSpecOp(TYPE_INT, spv::Op::OpShiftRightLogical,
                    { sI, CONST_I1 });
            const uint16_t sSLt = sb.addSpecOp(TYPE_BOOL, spv::Op::OpSLessThan, { sU, CONST_U0 });
            const uint16_t sSMod = sb.addSpecOp(TYPE_UINT, spv::Op::OpSMod, { sU, CONST_U2 });
            const uint16_t sIEq = sb.addSpecOp(TYPE_BOOL, spv::Op::OpIEqual, { sI, CONST_I2 });
            const uint16_t sSNeg = sb.addSpecOp(TYPE_INT, spv::Op::OpSNegate, { sI });
            const uint16_t sLNot = sb.addSpecOp(TYPE_BOOL, spv::Op::OpLogicalNot, { sB });
            const uint16_t sBNot = sb.addSpecOp(TYPE_UINT, spv::Op::OpNot, { sU });
            const uint16_t sSel = sb.addSpecOp(TYPE_INT, spv::Op::OpSelect, { sUGt, sAdd, sSNeg });
            const uint32_t sRoot = sb.beginBlock();
            sb.stmtLet(); sb.exprConst(sUDiv);
            sb.stmtLet(); sb.exprConst(sSMod);
            sb.stmtLet(); sb.exprConst(sSLt);
            sb.stmtLet(); sb.exprConst(sIEq);
            sb.stmtLet(); sb.exprConst(sLNot);
            sb.stmtLet(); sb.exprConst(sBNot);
            sb.stmtStoreGlobal(sOut);
            sb.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
            sb.exprConst(sSel); sb.exprConst(sShr);
            sb.endBlock();
            sb.addEntry(1u, 1u, 0u, sb.addFunc(sRoot), sb.addIfaceSlice({ sOut }), 1u);
            const BuiltPackage sbp = sb.finalize();
            UirPackageView spkg;
            ASSERT_TRUE(sbp.parseInto(spkg));
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(spkg, 0u, natOpts, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        }
#endif
    }

    // Part B: NATIVE ConstKind::Composite for Struct-only & Array-of-Struct (MB-4 / CG-3)
    //         PLUS TF_SPEC_CONST_SIZED NATIVE zero-init (MB-17).
    {
        UirTestBuilder b;
        const uint16_t f0 = b.addField(TYPE_FLOAT);
        b.addField(TYPE_FLOAT);
        const uint16_t pairTy = b.addStructType(TF_NONE, f0, 2u, b.addString("OnlySpecStruct"));
        const uint16_t arrPairTy = b.addArrayTypeInline(pairTy, CONST_U2, 0u);
        const uint16_t scF = b.addSpecFloat(12u, 1.5f);
        const uint16_t cStruct = b.addComposite(pairTy, { scF, CONST_F2 });
        const uint16_t cArr = b.addComposite(arrPairTy, { cStruct, cStruct });

        const uint16_t scLen = b.addSpecScalar(TYPE_UINT, 7u, 4u);
        const uint16_t specArrTy = b.addArrayTypeInline(TYPE_FLOAT, scLen, 0u, TF_SPEC_CONST_SIZED);
        const uint16_t cSpecNull = b.addConstNull(specArrTy);

        const uint16_t lvSpecArr = b.addLocalVar(specArrTy);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE,
                "outC");

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreLocal(lvSpecArr);
        b.exprConst(cSpecNull);
        b.stmtStoreGlobal(outC);
        b.exprConstruct(TYPE_VEC4, 4u);
        b.exprExtract({ 0u, 0u }); b.exprConst(cArr);
        b.exprExtract({ 1u, 1u }); b.exprConst(cArr);
        b.exprLoadChainLocal(lvSpecArr, 1u); b.exprConst(CONST_I0);
        b.exprConst(CONST_F1);
        b.endBlock();

        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_MSL) || defined(FILAIR_ENABLE_SPIRV)
        RehydrateOptions natOpts{};
        natOpts.specMode = SpecConstMode::NATIVE;
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, natOpts, msl));
            const size_t unsafePos = msl.find("struct spvUnsafeArray");
            const size_t structPos = msl.find("struct OnlySpecStruct");
            const size_t scStructPos = msl.find("constant OnlySpecStruct _sc_");
            const size_t scArrPos = msl.find("constant spvUnsafeArray<OnlySpecStruct, 2> _sc_");
            ASSERT_NE(unsafePos, std::string::npos);
            ASSERT_NE(structPos, std::string::npos);
            ASSERT_NE(scStructPos, std::string::npos);
            ASSERT_NE(scArrPos, std::string::npos);
            EXPECT_LT(unsafePos, scArrPos);
            EXPECT_LT(structPos, scStructPos);
            EXPECT_LT(structPos, scArrPos);
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, natOpts, glsl));
            const size_t structPos = glsl.find("struct OnlySpecStruct");
            const size_t scStructPos = glsl.find("const OnlySpecStruct _sc_");
            ASSERT_NE(structPos, std::string::npos);
            ASSERT_NE(scStructPos, std::string::npos);
            EXPECT_LT(structPos, scStructPos);
            // TF_SPEC_CONST_SIZED zero-init emits concrete length matching declaration
            EXPECT_NE(glsl.find("float _l0[4];"), std::string::npos);
            EXPECT_NE(glsl.find("float[4](0.0, 0.0, 0.0, 0.0)"), std::string::npos);
            // With specOverride 7 -> 2u, both declaration and zero-init update to [2]
            const SpecConstOverride ov = { 7u, uint32_t(2u) };
            RehydrateOptions ovOpts = natOpts;
            ovOpts.specOverrides = &ov;
            ovOpts.specOverrideCount = 1u;
            std::string glslOv;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, ovOpts, glslOv));
            EXPECT_NE(glslOv.find("float _l0[2];"), std::string::npos);
            EXPECT_NE(glslOv.find("float[2](0.0, 0.0)"), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, natOpts, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        }
#endif
    }
}

TEST(FilairTest, adv_ImageQueryAndTexOpWhitelist) {
    // 1. Valid ExprImageQuery for all 5 opcodes: SizeLod, Size (MS), Lod, Levels, Samples
    {
        UirTestBuilder b;
        const uint16_t t2dNm = b.addString("qTex2D");
        const uint16_t tmsNm = b.addString("qTexMS");
        const uint16_t imgMs = b.addImageType(spv::Dim::Dim2D, TF_IMAGE_MS, 0u);
        const uint16_t simgMs = b.addSampledImageType(imgMs);
        const uint16_t t2dG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_2D, 2u, 0u, "qTex2D");
        const uint16_t tmsG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                simgMs, 2u, 1u, "qTexMS");
        const uint16_t inUv = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u, GF_NONE,
                "inUv");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE,
                "outC");

        const uint32_t rootB = b.beginBlock();
        b.stmtLet(); // dist 4: SizeLod -> ivec2
        b.exprImageQuery(TYPE_IVEC2, spv::Op::OpImageQuerySizeLod, t2dG, TYPE_IMG_2D, 1u);
        b.exprConst(CONST_I0);
        b.stmtLet(); // dist 3: Size (MS) -> ivec2
        b.exprImageQuery(TYPE_IVEC2, spv::Op::OpImageQuerySize, tmsG, imgMs, 0u);
        b.stmtLet(); // dist 2: Lod -> vec2
        b.exprImageQuery(TYPE_VEC2, spv::Op::OpImageQueryLod, t2dG, TYPE_IMG_2D, 1u);
        b.exprLoadGlobal(inUv);
        b.stmtLet(); // dist 1: Levels -> int
        b.exprImageQuery(TYPE_INT, spv::Op::OpImageQueryLevels, t2dG, TYPE_IMG_2D, 0u);
        b.stmtLet(); // dist 0: Samples -> int
        b.exprImageQuery(TYPE_INT, spv::Op::OpImageQuerySamples, tmsG, imgMs, 0u);

        b.stmtStoreGlobal(outC);
        b.exprConstruct(TYPE_VEC4, 4u);
        b.exprUnary(UOP_CONV_S_TO_F, PrecisionClass::High32, TYPE_FLOAT);
        b.exprExtract({ 0u }); b.exprLocalLet(4u);
        b.exprUnary(UOP_CONV_S_TO_F, PrecisionClass::High32, TYPE_FLOAT);
        b.exprExtract({ 1u }); b.exprLocalLet(3u);
        b.exprExtract({ 0u }); b.exprLocalLet(2u);
        b.exprUnary(UOP_CONV_S_TO_F, PrecisionClass::High32, TYPE_FLOAT);
        b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
        b.exprLocalLet(1u); b.exprLocalLet(0u);
        b.endBlock();

        const uint8_t prof = b.addMslProfile({
            { 2u, 0u, 0x03u, 2u, t2dNm, 0u },
            { 2u, 1u, 0x03u, 6u, tmsNm, 0u },
        });
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ t2dG, tmsG, inUv, outC }), 4u,
                FEAT_USES_IMAGE_QUERY, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_GLSL)
        {
            RehydrateOptions gOpts{};
            gOpts.es310 = true;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, gOpts, glsl));
            EXPECT_NE(glsl.find("textureSize("), std::string::npos);
            EXPECT_NE(glsl.find("textureQueryLod("), std::string::npos);
            EXPECT_NE(glsl.find("textureQueryLevels("), std::string::npos);
            EXPECT_NE(glsl.find("textureSamples("), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_NE(msl.find("get_width("), std::string::npos);
            EXPECT_NE(msl.find("get_num_mip_levels("), std::string::npos);
            EXPECT_NE(msl.find("get_num_samples("), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            const SpirvInspection info = inspectSpirv(spv);
            EXPECT_TRUE(info.hasCapability(spv::Capability::ImageQuery));
            EXPECT_TRUE(info.hasOpcode(spv::Op::OpImageQuerySizeLod));
            EXPECT_TRUE(info.hasOpcode(spv::Op::OpImageQuerySize));
            EXPECT_TRUE(info.hasOpcode(spv::Op::OpImageQueryLod));
            EXPECT_TRUE(info.hasOpcode(spv::Op::OpImageQueryLevels));
            EXPECT_TRUE(info.hasOpcode(spv::Op::OpImageQuerySamples));
        }
#endif
    }

    // 2. Negative SPIR-V whitelist & operand rejections (BUG-P1-02)
#if defined(FILAIR_ENABLE_SPIRV)
    auto expectSpirvReject = [](auto emitBad) {
        UirTestBuilder b;
        const uint16_t texG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_2D, 2u, 0u, "t");
        const uint16_t nonImgG = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet();
        emitBad(b, texG, nonImgG);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ texG, nonImgG, outC }), 3u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::vector<uint32_t> spv = { 1u };
        EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, spv));
        EXPECT_TRUE(spv.empty());
    };
    // Forged OpFunctionEnd & 0xBEEF in ExprTexOp
    expectSpirvReject([](UirTestBuilder& b, uint16_t texG, uint16_t) {
        b.exprTexOp(TYPE_VEC4, spv::Op::OpFunctionEnd, 0u, texG, TYPE_IMG_2D, 0u);
        b.exprConst(CONST_VEC2_0);
    });
    expectSpirvReject([](UirTestBuilder& b, uint16_t texG, uint16_t) {
        b.exprTexOp(TYPE_VEC4, spv::Op(0xBEEFu), 0u, texG, TYPE_IMG_2D, 0u);
        b.exprConst(CONST_VEC2_0);
    });
    // Forged OpFunctionEnd, OpImageQueryFormat (Kernel-only), 0xDEAD in ExprImageQuery
    expectSpirvReject([](UirTestBuilder& b, uint16_t texG, uint16_t) {
        b.exprImageQuery(TYPE_IVEC2, spv::Op::OpFunctionEnd, texG, TYPE_IMG_2D, 0u);
    });
    expectSpirvReject([](UirTestBuilder& b, uint16_t texG, uint16_t) {
        b.exprImageQuery(TYPE_INT, spv::Op::OpImageQueryFormat, texG, TYPE_IMG_2D, 0u);
    });
    expectSpirvReject([](UirTestBuilder& b, uint16_t texG, uint16_t) {
        b.exprImageQuery(TYPE_INT, spv::Op(0xDEADu), texG, TYPE_IMG_2D, 0u);
    });
    // Mismatched hasLod (Size with hasLod=1, SizeLod with hasLod=0)
    expectSpirvReject([](UirTestBuilder& b, uint16_t texG, uint16_t) {
        b.exprImageQuery(TYPE_IVEC2, spv::Op::OpImageQuerySize, texG, TYPE_IMG_2D, 1u);
        b.exprConst(CONST_I0);
    });
    expectSpirvReject([](UirTestBuilder& b, uint16_t texG, uint16_t) {
        b.exprImageQuery(TYPE_IVEC2, spv::Op::OpImageQuerySizeLod, texG, TYPE_IMG_2D, 0u);
    });
    // Non-image sampGlob, bad imgTy=TYPE_FLOAT, mask!=0 && extra==0
    expectSpirvReject([](UirTestBuilder& b, uint16_t, uint16_t nonImgG) {
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, nonImgG, TYPE_IMG_2D, 0u);
        b.exprConst(CONST_VEC2_0);
    });
    expectSpirvReject([](UirTestBuilder& b, uint16_t texG, uint16_t) {
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageFetch, 0u, texG, TYPE_FLOAT, 0u);
        b.exprConst(CONST_IVEC2_0);
    });
    expectSpirvReject([](UirTestBuilder& b, uint16_t texG, uint16_t) {
        b.exprImageQuery(TYPE_IVEC2, spv::Op::OpImageQuerySizeLod, texG, TYPE_FLOAT, 1u);
        b.exprConst(CONST_I0);
    });
    // Mismatched OpImage Result Type on SampledImage(2D): TYPE_IMG_3D != TYPE_IMG_2D
    expectSpirvReject([](UirTestBuilder& b, uint16_t texG, uint16_t) {
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageFetch, 0u, texG, TYPE_IMG_3D, 0u);
        b.exprConst(CONST_IVEC2_0);
    });
    expectSpirvReject([](UirTestBuilder& b, uint16_t texG, uint16_t) {
        b.exprImageQuery(TYPE_IVEC2, spv::Op::OpImageQuerySizeLod, texG, TYPE_IMG_3D, 1u);
        b.exprConst(CONST_I0);
    });
    expectSpirvReject([](UirTestBuilder& b, uint16_t texG, uint16_t) {
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleExplicitLod,
                uint32_t(spv::ImageOperandsMask::Lod), texG, TYPE_IMG_2D, 0u);
        b.exprConst(CONST_VEC2_0);
    });
#endif
}

#if defined(FILAIR_ENABLE_SPIRV)
TEST(FilairTest, adv_FlatU64MapRehashAndPostBombTrim) {
    // 1. 80 distinct (Function, Struct_i) pointer types -> exceeds 63 rehash threshold (128->256)
    UirTestBuilder b;
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");
    constexpr uint32_t kNumPtrTypes = 80u;
    std::vector<uint16_t> lvs;
    lvs.reserve(kNumPtrTypes);
    for (uint32_t i = 0u; i < kNumPtrTypes; ++i) {
        const uint16_t f0 = b.addField(TYPE_FLOAT);
        const uint16_t st = b.addStructType(TF_NONE, f0, 1u);
        lvs.push_back(b.addLocalVar(st));
    }
    const uint32_t rootB = b.beginBlock();
    for (uint32_t i = 0u; i < kNumPtrTypes; ++i) {
        b.stmtStoreChainLocal(lvs[i], 1u);
        b.exprConst(CONST_I0);
        b.exprConst(CONST_F1);
    }
    b.stmtStoreGlobal(outC);
    b.exprConstruct(TYPE_VEC4, 4u);
    b.exprLoadChainLocal(lvs[0], 1u); b.exprConst(CONST_I0);
    b.exprLoadChainLocal(lvs[kNumPtrTypes - 1u], 1u); b.exprConst(CONST_I0);
    b.exprConst(CONST_F0);
    b.exprConst(CONST_F1);
    b.endBlock();

    b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, uint16_t(kNumPtrTypes)),
            b.addIfaceSlice({ outC }), 1u);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

    std::vector<uint32_t> spv;
    ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
    std::string diag;
    EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;

    // Warm pass: 2 consecutive calls must perform 0 heap allocations after 128->256 rehash!
    std::vector<uint32_t> reuseSpv;
    reuseSpv.reserve(spv.size() + 1024u);
    bool ok = true;
    uint64_t warmAllocs = 0u;
    {
        ScopedAllocTracker tracker;
        ok = ok && rehydrateSpirv(pkg, 0u, {}, reuseSpv);
        ok = ok && rehydrateSpirv(pkg, 0u, {}, reuseSpv);
        warmAllocs = tracker.stop();
    }
    EXPECT_TRUE(ok);
    EXPECT_EQ(warmAllocs, 0u);
    EXPECT_EQ(reuseSpv, spv);

    // 2. Post-4 MiB-bomb SpvScratch trim + 0-alloc clean recovery (BUG-P1-09)
    const BuiltPackage bpBig = buildOversized4MiBPackage();
    UirPackageView pkgBig;
    ASSERT_TRUE(bpBig.parseInto(pkgBig));
    std::vector<uint32_t> bombSpv;
    EXPECT_FALSE(rehydrateSpirv(pkgBig, 0u, {}, bombSpv));
    EXPECT_TRUE(bombSpv.empty());

    // First call after trim may grow if needed for 80 locals, so test recovery on minimal VS
    const BuiltPackage bpMin = buildMinimalVsPackage();
    UirPackageView pkgMin;
    ASSERT_TRUE(bpMin.parseInto(pkgMin));
    std::vector<uint32_t> minSpv;
    minSpv.reserve(2048u);
    bool okMin = false;
    uint64_t postBombAllocs = 0u;
    {
        ScopedAllocTracker tracker;
        okMin = rehydrateSpirv(pkgMin, 0u, {}, minSpv);
        postBombAllocs = tracker.stop();
    }
    EXPECT_TRUE(okMin);
    EXPECT_EQ(postBombAllocs, 0u);
    EXPECT_TRUE(validateSpirv13(minSpv, diag)) << diag;
}
#endif // defined(FILAIR_ENABLE_SPIRV)

TEST(FilairTest, adv_VecDynExtractAndInsert) {
    UirTestBuilder b;
    const uint16_t inV = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC4, 0u, GF_NONE, "inV");
    const uint16_t inIdx = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 1u, GF_FLAT, "inIdx");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");

    const uint32_t rootB = b.beginBlock();
    b.stmtLet();
    b.exprVecDynExtract();
    b.exprLoadGlobal(inV);
    b.exprLoadGlobal(inIdx);
    b.stmtStoreGlobal(outC);
    b.exprVecDynInsert();
    b.exprLoadGlobal(inV);
    b.exprLocalLet(0u);
    b.exprLoadGlobal(inIdx);
    b.endBlock();

    b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ inV, inIdx, outC }), 3u);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        EXPECT_NE(glsl.find("inV[inIdx]"), std::string::npos);
        EXPECT_NE(glsl.find("vec4("), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("in.inV[in.inIdx]"), std::string::npos);
        EXPECT_NE(msl.find("float4("), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_TRUE(info.hasOpcode(spv::Op::OpVectorExtractDynamic));
        EXPECT_TRUE(info.hasOpcode(spv::Op::OpVectorInsertDynamic));
    }
#endif
}

#if defined(FILAIR_ENABLE_SPIRV)
TEST(FilairTest, adv_SpirvImageAndShaderCapabilities) {
    UirTestBuilder b;
    // Dim1D sampled + storage (Image1D implies Sampled1D -> assert Sampled1D deduplicated!)
    const uint16_t img1dS = b.addImageType(spv::Dim::Dim1D, TF_NONE, 0u);
    const uint16_t simg1d = b.addSampledImageType(img1dS);
    const uint16_t img1dSt = b.addImageType(spv::Dim::Dim1D, TF_IMAGE_STORAGE, 0u,
            uint16_t(spv::ImageFormat::Rg32f)); // Extended storage format!
    const uint16_t imgCubeArr = b.addImageType(spv::Dim::Cube, TF_IMAGE_ARRAYED, 0u);
    const uint16_t simgCubeArr = b.addSampledImageType(imgCubeArr);
    const uint16_t imgBuf = b.addImageType(spv::Dim::Buffer, TF_NONE, 0u);
    const uint16_t simgBuf = b.addSampledImageType(imgBuf);
    const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);

    // Float16 & Int16 types
    TypeRecord f16{}; f16.kind = uint8_t(TypeKind::Float); f16.widthOrDim = 16u;
    const uint16_t f16Ty = b.addType(f16);
    TypeRecord i16{}; i16.kind = uint8_t(TypeKind::Int); i16.widthOrDim = 16u;
    const uint16_t i16Ty = b.addType(i16);
    const uint16_t lvF16 = b.addLocalVar(f16Ty, PrecisionClass::Explicit16);
    const uint16_t lvI16 = b.addLocalVar(i16Ty, PrecisionClass::Explicit16);

    const uint16_t g1dS = b.addSetBndGlobal(spv::StorageClass::UniformConstant, simg1d, 2u, 0u, "t1");
    const uint16_t g1dSt = b.addSetBndGlobal(spv::StorageClass::UniformConstant, img1dSt, 2u, 1u, "t2");
    const uint16_t gCA = b.addSetBndGlobal(spv::StorageClass::UniformConstant, simgCubeArr, 2u, 2u, "t3");
    const uint16_t gBuf = b.addSetBndGlobal(spv::StorageClass::UniformConstant, simgBuf, 2u, 3u, "t4");
    GlobalRecord subGr{};
    subGr.storageClass = uint8_t(spv::StorageClass::UniformConstant);
    subGr.setOrBuiltIn = uint8_t(2u | (0u << 4u));
    subGr.bindingOrLoc = 4u;
    subGr.valueTypeId = imgSub;
    subGr.ptrTypeId = b.addPtrType(spv::StorageClass::UniformConstant, imgSub);
    subGr.abiNameStrId = b.addString("tSub");
    subGr.flags = GF_HAS_SET_BND | GF_HAS_INPUT_ATT;
    const uint16_t gSub = b.addGlobal(subGr);
    const uint16_t g2d = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D, 2u, 5u, "t5");

    GlobalRecord sidGr{};
    sidGr.storageClass = uint8_t(spv::StorageClass::Input);
    sidGr.setBuiltIn(uint16_t(spv::BuiltIn::SampleId));
    sidGr.valueTypeId = TYPE_INT;
    sidGr.ptrTypeId = b.addPtrType(spv::StorageClass::Input, TYPE_INT);
    sidGr.flags = GF_HAS_BUILTIN | GF_FLAT;
    const uint16_t gSid = b.addGlobal(sidGr);

    const uint16_t inUv = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u);
    const uint16_t inOff = b.addIoGlobal(spv::StorageClass::Input, TYPE_IVEC2, 1u, GF_FLAT);
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);

    const uint32_t rootB = b.beginBlock();
    b.stmtLet(); b.exprLoadLocal(lvF16, PrecisionClass::Explicit16);
    b.stmtLet(); b.exprLoadLocal(lvI16, PrecisionClass::Explicit16);
    b.stmtLet(); b.exprLoadGlobal(gSid);
    b.stmtLet(); b.exprUnary(UOP_DPDX_FINE); b.exprLoadGlobal(inUv);
    // 1D sampled + MinLod
    b.stmtLet();
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod,
            uint32_t(spv::ImageOperandsMask::MinLod), g1dS, img1dS, 1u);
    b.exprConst(CONST_F0);
    b.exprConst(CONST_F1);
    // 1D storage read
    b.stmtLet();
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, g1dSt, img1dSt, 0u);
    b.exprConst(CONST_I0);
    // CubeArray sample
    b.stmtLet();
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, gCA, imgCubeArr, 0u);
    b.exprConst(CONST_VEC4_1);
    // Buffer fetch
    b.stmtLet();
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageFetch, 0u, gBuf, imgBuf, 0u);
    b.exprConst(CONST_I0);
    // SubpassData read
    b.stmtLet();
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, gSub, imgSub, 0u);
    b.exprConst(CONST_IVEC2_0);
    // Gather with dynamic Offset -> ImageGatherExtended
    b.stmtStoreGlobal(outC);
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageGather,
            uint32_t(spv::ImageOperandsMask::Offset), g2d, TYPE_IMG_2D, 1u);
    b.exprLoadGlobal(inUv);
    b.exprConst(CONST_I0);
    b.exprLoadGlobal(inOff);
    b.endBlock();

    b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 2u),
            b.addIfaceSlice({ g1dS, g1dSt, gCA, gBuf, gSub, g2d, gSid, inUv, inOff, outC }), 10u);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

    std::vector<uint32_t> spv;
    ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
    std::string diag;
    EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
    const SpirvInspection info = inspectSpirv(spv);
    EXPECT_TRUE(info.hasCapability(spv::Capability::Image1D));
    EXPECT_FALSE(info.hasCapability(spv::Capability::Sampled1D)); // Implied by Image1D -> deduped!
    EXPECT_TRUE(info.hasCapability(spv::Capability::SampledCubeArray));
    EXPECT_TRUE(info.hasCapability(spv::Capability::SampledBuffer));
    EXPECT_TRUE(info.hasCapability(spv::Capability::InputAttachment));
    EXPECT_TRUE(info.hasCapability(spv::Capability::StorageImageExtendedFormats));
    EXPECT_TRUE(info.hasCapability(spv::Capability::SampleRateShading));
    EXPECT_TRUE(info.hasCapability(spv::Capability::DerivativeControl));
    EXPECT_TRUE(info.hasCapability(spv::Capability::MinLod));
    EXPECT_TRUE(info.hasCapability(spv::Capability::ImageGatherExtended));
    EXPECT_TRUE(info.hasCapability(spv::Capability::Float16));
    EXPECT_TRUE(info.hasCapability(spv::Capability::Int16));
}
#endif // defined(FILAIR_ENABLE_SPIRV)

TEST(FilairTest, adv_EvalSpecOpAll33OpcodesAndPartialFold) {
    UirTestBuilder b;
    const uint16_t cNeg1 = b.addConstScalar32(TYPE_INT, 0xFFFFFFFFu);
    const uint16_t cNeg7 = b.addConstScalar32(TYPE_INT, uint32_t(-7));
    const uint16_t cPos3 = b.addConstScalar32(TYPE_INT, 3u);
    const uint16_t cNeg3 = b.addConstScalar32(TYPE_INT, uint32_t(-3));
    const uint16_t c33   = b.addConstScalar32(TYPE_INT, 33u); // shift >= 32 -> masked by & 31 == 1
    const uint16_t cF2p5 = b.addConstFloat(2.5f);

    // All 33 supported OpSpecConstantOp opcodes
    const uint16_t rUConv = b.addSpecOp(TYPE_UINT, spv::Op::OpUConvert, { cPos3 });
    const uint16_t rSConv = b.addSpecOp(TYPE_INT,  spv::Op::OpSConvert, { cNeg1 });
    const uint16_t rFConv = b.addSpecOp(TYPE_FLOAT, spv::Op::OpFConvert, { cF2p5 });
    const uint16_t rSNeg  = b.addSpecOp(TYPE_INT,  spv::Op::OpSNegate, { cPos3 });
    const uint16_t rIAdd  = b.addSpecOp(TYPE_INT,  spv::Op::OpIAdd, { cPos3, CONST_I2 });
    const uint16_t rISub  = b.addSpecOp(TYPE_INT,  spv::Op::OpISub, { cPos3, CONST_I2 });
    const uint16_t rIMul  = b.addSpecOp(TYPE_INT,  spv::Op::OpIMul, { cPos3, CONST_I2 });
    const uint16_t rUDiv  = b.addSpecOp(TYPE_UINT, spv::Op::OpUDiv, { cNeg1, CONST_U2 });
    const uint16_t rSDiv  = b.addSpecOp(TYPE_INT,  spv::Op::OpSDiv, { cNeg7, cPos3 });
    const uint16_t rUMod  = b.addSpecOp(TYPE_UINT, spv::Op::OpUMod, { cNeg1, CONST_U2 });
    const uint16_t rSRem  = b.addSpecOp(TYPE_INT,  spv::Op::OpSRem, { cNeg7, cPos3 });
    // All 4 OpSMod quadrants: (+,+), (-,+), (+,-), (-,-)
    const uint16_t rSModPP = b.addSpecOp(TYPE_INT, spv::Op::OpSMod, { CONST_I2, cPos3 });
    const uint16_t rSModNP = b.addSpecOp(TYPE_INT, spv::Op::OpSMod, { cNeg7, cPos3 });
    const uint16_t rSModPN = b.addSpecOp(TYPE_INT, spv::Op::OpSMod, { CONST_I2, cNeg3 });
    const uint16_t rSModNN = b.addSpecOp(TYPE_INT, spv::Op::OpSMod, { cNeg7, cNeg3 });
    const uint16_t rLEq   = b.addSpecOp(TYPE_BOOL, spv::Op::OpLogicalEqual, { CONST_TRUE, CONST_TRUE });
    const uint16_t rLNe   = b.addSpecOp(TYPE_BOOL, spv::Op::OpLogicalNotEqual, { CONST_TRUE, CONST_FALSE });
    const uint16_t rLOr   = b.addSpecOp(TYPE_BOOL, spv::Op::OpLogicalOr, { CONST_FALSE, CONST_TRUE });
    const uint16_t rLAnd  = b.addSpecOp(TYPE_BOOL, spv::Op::OpLogicalAnd, { CONST_TRUE, CONST_FALSE });
    const uint16_t rLNot  = b.addSpecOp(TYPE_BOOL, spv::Op::OpLogicalNot, { CONST_FALSE });
    const uint16_t rSel   = b.addSpecOp(TYPE_INT,  spv::Op::OpSelect, { CONST_FALSE, cPos3, cNeg3 });
    const uint16_t rIEq   = b.addSpecOp(TYPE_BOOL, spv::Op::OpIEqual, { cPos3, cPos3 });
    const uint16_t rINe   = b.addSpecOp(TYPE_BOOL, spv::Op::OpINotEqual, { cPos3, CONST_I2 });
    const uint16_t rUGt   = b.addSpecOp(TYPE_BOOL, spv::Op::OpUGreaterThan, { cNeg1, CONST_U2 });
    const uint16_t rSGt   = b.addSpecOp(TYPE_BOOL, spv::Op::OpSGreaterThan, { cNeg1, CONST_I2 });
    const uint16_t rUGe   = b.addSpecOp(TYPE_BOOL, spv::Op::OpUGreaterThanEqual, { cNeg1, cNeg1 });
    const uint16_t rSGe   = b.addSpecOp(TYPE_BOOL, spv::Op::OpSGreaterThanEqual, { cNeg1, CONST_I0 });
    const uint16_t rULt   = b.addSpecOp(TYPE_BOOL, spv::Op::OpULessThan, { cNeg1, CONST_U0 });
    const uint16_t rSLt   = b.addSpecOp(TYPE_BOOL, spv::Op::OpSLessThan, { cNeg1, CONST_I0 });
    const uint16_t rULe   = b.addSpecOp(TYPE_BOOL, spv::Op::OpULessThanEqual, { CONST_U0, cNeg1 });
    const uint16_t rSLe   = b.addSpecOp(TYPE_BOOL, spv::Op::OpSLessThanEqual, { cNeg1, CONST_I0 });
    const uint16_t rShrL  = b.addSpecOp(TYPE_UINT, spv::Op::OpShiftRightLogical, { cNeg1, c33 });
    const uint16_t rShrA  = b.addSpecOp(TYPE_INT,  spv::Op::OpShiftRightArithmetic, { cNeg7, c33 });
    const uint16_t rShlL  = b.addSpecOp(TYPE_UINT, spv::Op::OpShiftLeftLogical, { CONST_U1, c33 });
    const uint16_t rBOr   = b.addSpecOp(TYPE_INT,  spv::Op::OpBitwiseOr, { CONST_I1, CONST_I2 });
    const uint16_t rBXor  = b.addSpecOp(TYPE_INT,  spv::Op::OpBitwiseXor, { cPos3, CONST_I1 });
    const uint16_t rBAnd  = b.addSpecOp(TYPE_INT,  spv::Op::OpBitwiseAnd, { cPos3, CONST_I2 });
    const uint16_t rBNot  = b.addSpecOp(TYPE_INT,  spv::Op::OpNot, { CONST_I0 });

    // NATIVE partial folding & override variant-type mismatch checks
    const uint16_t scBool = b.addSpecBool(100u, false);
    const uint16_t scInt  = b.addSpecScalar(TYPE_INT, 101u, 42u);
    const uint16_t scFlt  = b.addSpecFloat(102u, 3.0f);
    const uint16_t foldAnd = b.addSpecOp(TYPE_BOOL, spv::Op::OpLogicalAnd, { CONST_FALSE, scBool });
    const uint16_t foldSel = b.addSpecOp(TYPE_INT,  spv::Op::OpSelect, { CONST_FALSE, scInt, CONST_I2 });
    const uint16_t specEqT = b.addSpecOp(TYPE_BOOL, spv::Op::OpLogicalEqual, { scBool, CONST_TRUE });

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

    std::vector<uint32_t> words(pkg.constCount(), 0u);
    std::vector<uint8_t> isSpec(pkg.constCount(), 0u);
    RehydrateOptions natOpts{};
    natOpts.specMode = SpecConstMode::NATIVE;
    pkg.evaluateConstants(natOpts, false, words.data(), isSpec.data(), false);

    EXPECT_EQ(words[rUConv], 3u);
    EXPECT_EQ(words[rSConv], 0xFFFFFFFFu);
    EXPECT_EQ(words[rFConv], floatToBits(2.5f));
    EXPECT_EQ(int32_t(words[rSNeg]), -3);
    EXPECT_EQ(int32_t(words[rIAdd]), 5);
    EXPECT_EQ(int32_t(words[rISub]), 1);
    EXPECT_EQ(int32_t(words[rIMul]), 6);
    EXPECT_EQ(words[rUDiv], 0x7FFFFFFFu);
    EXPECT_EQ(int32_t(words[rSDiv]), -2);
    EXPECT_EQ(words[rUMod], 1u);
    EXPECT_EQ(int32_t(words[rSRem]), -1);
    EXPECT_EQ(int32_t(words[rSModPP]), 2);
    EXPECT_EQ(int32_t(words[rSModNP]), 2);
    EXPECT_EQ(int32_t(words[rSModPN]), -1);
    EXPECT_EQ(int32_t(words[rSModNN]), -1);
    EXPECT_EQ(words[rLEq], 1u);
    EXPECT_EQ(words[rLNe], 1u);
    EXPECT_EQ(words[rLOr], 1u);
    EXPECT_EQ(words[rLAnd], 0u);
    EXPECT_EQ(words[rLNot], 1u);
    EXPECT_EQ(int32_t(words[rSel]), -3);
    EXPECT_EQ(words[rIEq], 1u);
    EXPECT_EQ(words[rINe], 1u);
    EXPECT_EQ(words[rUGt], 1u);
    EXPECT_EQ(words[rSGt], 0u);
    EXPECT_EQ(words[rUGe], 1u);
    EXPECT_EQ(words[rSGe], 0u);
    EXPECT_EQ(words[rULt], 0u);
    EXPECT_EQ(words[rSLt], 1u);
    EXPECT_EQ(words[rULe], 1u);
    EXPECT_EQ(words[rSLe], 1u);
    EXPECT_EQ(words[rShrL], 0x7FFFFFFFu);
    EXPECT_EQ(int32_t(words[rShrA]), -4);
    EXPECT_EQ(words[rShlL], 2u);
    EXPECT_EQ(words[rBOr], 3u);
    EXPECT_EQ(words[rBXor], 2u);
    EXPECT_EQ(words[rBAnd], 2u);
    EXPECT_EQ(words[rBNot], 0xFFFFFFFFu);

    // Partial folding in NATIVE mode
    EXPECT_EQ(isSpec[foldAnd], 0u);
    EXPECT_EQ(words[foldAnd], 0u);
    EXPECT_EQ(isSpec[foldSel], 0u);
    EXPECT_EQ(words[foldSel], 2u);

    // applySpecOverrideWord variant-type mismatch rejections + int=2 normalization on SpecBool
    const SpecConstOverride ovs[3] = {
        { 100u, int32_t(2) }, // SpecBool normalized to 1u so eqTrue == 1u!
        { 101u, 2.0f },       // float on SpecInt MUST be ignored (keeps default 42)!
        { 102u, true },       // bool on SpecFloat MUST be ignored (keeps default 3.0f)!
    };
    RehydrateOptions ovOpts{};
    ovOpts.specMode = SpecConstMode::FOLD_AND_PRUNE;
    ovOpts.specOverrides = ovs;
    ovOpts.specOverrideCount = 3u;
    pkg.evaluateConstants(ovOpts, false, words.data(), isSpec.data(), false);
    EXPECT_EQ(words[scBool], 1u);
    EXPECT_EQ(words[specEqT], 1u);
    EXPECT_EQ(words[scInt], 42u);
    EXPECT_EQ(words[scFlt], floatToBits(3.0f));
}

TEST(FilairTest, adv_SelectConstPruningAndSkipExprAllOps) {
    // 1. ExprSelect with CONST_TRUE and CONST_FALSE whose dead arms contain nested expression ops
    {
        UirTestBuilder b;
        const uint16_t texNm = b.addString("deadTex");
        const uint16_t texG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_2D, 2u, 0u, "deadTex");
        const uint16_t inV = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC4, 0u, GF_NONE, "inV");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE,
                "outC");

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC);
        // Live arm (CONST_TRUE): inV; Dead arm: complex nested ops
        b.exprSelect(TYPE_VEC4);
        b.exprConst(CONST_TRUE);
        // Nested CONST_FALSE select: dead arm has ExprTexOp + ExprImageQuery + ExprSwizzle2Vec +
        // ExprVecDynInsert/Extract + ExprInsert + ExprWidthCast + ExprClipSpaceFixup;
        // live arm is inV
        b.exprSelect(TYPE_VEC4);
        b.exprConst(CONST_FALSE);
        b.exprClipSpaceFixup(0u, 0u);
        b.exprWidthCast(TYPE_VEC4);
        b.exprInsert(TYPE_VEC4, { 0u });
        b.exprVecDynExtract();
        b.exprVecDynInsert();
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, texG, TYPE_IMG_2D, 0u);
        b.exprSwizzle2Vec({ 0u, 2u });
        b.exprConst(CONST_VEC2_0);
        b.exprConst(CONST_VEC2_1);
        b.exprUnary(UOP_FNEGATE);
        b.exprExtInst(EOP_SIN);
        b.exprConst(CONST_F1);
        b.exprExtract({ 0u });
        b.exprImageQuery(TYPE_IVEC2, spv::Op::OpImageQuerySizeLod, texG, TYPE_IMG_2D, 1u);
        b.exprConst(CONST_I0);
        b.exprConst(CONST_I0);
        b.exprConstruct(TYPE_VEC4, 4u);
        b.exprConst(CONST_F0); b.exprConst(CONST_F0); b.exprConst(CONST_F0); b.exprConst(CONST_F1);
        b.exprLoadGlobal(inV);
        // Dead arm of outer CONST_TRUE select:
        b.exprBinary(BOP_FADD);
        b.exprConst(CONST_VEC4_0);
        b.exprConst(CONST_VEC4_1);
        b.endBlock();

        const uint8_t prof = b.addMslProfile({ { 2u, 0u, 0x03u, 2u, texNm, 0u } });
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ texG, inV, outC }), 3u,
                FEAT_NONE, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
            EXPECT_EQ(glsl.find("textureSize("), std::string::npos);
            EXPECT_NE(glsl.find("outC = inV;"), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_EQ(msl.find("get_width("), std::string::npos);
            EXPECT_NE(msl.find("out.outC = in.inV;"), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            const SpirvInspection info = inspectSpirv(spv);
            EXPECT_FALSE(info.hasOpcode(spv::Op::OpImageQuerySizeLod));
            EXPECT_FALSE(info.hasOpcode(spv::Op::OpImageSampleImplicitLod));
        }
#endif
    }

    // 2. Direct skipExprSubtree coverage for compute hooks IrOp 37..40 & truncated streams
    auto runSkip = [](const std::vector<uint8_t>& ops, const std::vector<uint8_t>& tags,
            const std::vector<uint8_t>& opnds) {
        const uint8_t* opP = ops.data();
        const uint8_t* tagP = tags.data();
        const uint8_t* opndP = opnds.data();
        skipExprSubtree(opP, ops.data() + ops.size(),
                tagP, tags.data() + tags.size(),
                opndP, opnds.data() + opnds.size());
        EXPECT_EQ(opP, ops.data() + ops.size());
        EXPECT_EQ(tagP, tags.data() + tags.size());
        EXPECT_EQ(opndP, opnds.data() + opnds.size());
    };
    // IrOp 37: ExprAtomicChainGlobal (1 chain idx + 1 val arg)
    {
        std::vector<uint8_t> ops = {
            uint8_t(IrOp::ExprAtomicChainGlobal),
            uint8_t(IrOp::ExprConst),
            uint8_t(IrOp::ExprConst),
        };
        std::vector<uint8_t> tags; writeUleb(tags, uint32_t(TYPE_UINT) << 2u);
        std::vector<uint8_t> opnds;
        writeUleb(opnds, uint32_t(spv::Op::OpAtomicIAdd));
        writeUleb(opnds, 1u); writeUleb(opnds, 0u); writeUleb(opnds, 32u);
        writeUleb(opnds, 1u); writeUleb(opnds, 1u);
        writeUleb(opnds, CONST_I0 << 1u);
        writeUleb(opnds, CONST_U1 << 1u);
        runSkip(ops, tags, opnds);
    }
    // IrOp 38: ExprAtomicImage (coord + sample + 1 val arg)
    {
        std::vector<uint8_t> ops = {
            uint8_t(IrOp::ExprAtomicImage),
            uint8_t(IrOp::ExprConst), uint8_t(IrOp::ExprConst), uint8_t(IrOp::ExprConst),
        };
        std::vector<uint8_t> tags; writeUleb(tags, uint32_t(TYPE_UINT) << 2u);
        std::vector<uint8_t> opnds;
        writeUleb(opnds, uint32_t(spv::Op::OpAtomicIAdd));
        writeUleb(opnds, 1u); writeUleb(opnds, 0u); writeUleb(opnds, 32u); writeUleb(opnds, 1u);
        writeUleb(opnds, CONST_IVEC2_0 << 1u);
        writeUleb(opnds, CONST_I0 << 1u);
        writeUleb(opnds, CONST_U1 << 1u);
        runSkip(ops, tags, opnds);
    }
    // IrOp 39: ExprArrayLength
    {
        std::vector<uint8_t> ops = { uint8_t(IrOp::ExprArrayLength) };
        std::vector<uint8_t> tags;
        std::vector<uint8_t> opnds;
        writeUleb(opnds, 32u); writeUleb(opnds, 0u);
        runSkip(ops, tags, opnds);
    }
    // IrOp 40: ExprSubgroupOp (1 arg)
    {
        std::vector<uint8_t> ops = { uint8_t(IrOp::ExprSubgroupOp), uint8_t(IrOp::ExprConst) };
        std::vector<uint8_t> tags; writeUleb(tags, uint32_t(TYPE_FLOAT) << 2u);
        std::vector<uint8_t> opnds;
        writeUleb(opnds, 341u); writeUleb(opnds, 3u); writeUleb(opnds, 0u); writeUleb(opnds, 1u);
        writeUleb(opnds, CONST_F1 << 1u);
        runSkip(ops, tags, opnds);
    }
    // Truncated stream safety: must not read past end
    {
        const uint8_t ops[1] = { uint8_t(IrOp::ExprTexOp) };
        const uint8_t* opP = ops;
        const uint8_t* tagP = nullptr;
        const uint8_t* opndP = nullptr;
        skipExprSubtree(opP, ops + 1, tagP, nullptr, opndP, nullptr);
        EXPECT_EQ(opP, ops + 1);
    }
}

TEST(FilairTest, adv_AdrenoMixedOperandsStrip) {
    UirTestBuilder b;
    const uint16_t texG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
            TYPE_SIMG_2D, 2u, 0u, "adrenoTex");
    const uint16_t uvG = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u, GF_NONE, "uv");
    const uint16_t outG = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outG");
    const uint16_t cBias = b.addConstFloat(1.5f);
    const uint16_t cMinLod = b.addConstFloat(0.25f);
    const uint16_t cOff = b.addComposite(TYPE_IVEC2, { CONST_I1, CONST_I0 });

    const uint32_t rootB = b.beginBlock();
    b.stmtStoreGlobal(outG);
    b.exprBinary(BOP_FADD);
    // (a) ImplicitLod with Bias | MinLod -> Adreno strips Bias, preserves MinLod + CAP_MIN_LOD!
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod,
            uint32_t(spv::ImageOperandsMask::Bias) | uint32_t(spv::ImageOperandsMask::MinLod),
            texG, TYPE_IMG_2D, 2u);
    b.exprLoadGlobal(uvG);
    b.exprConst(cBias);
    b.exprConst(cMinLod);
    // (b) ExplicitLod with Grad | ConstOffset -> Adreno preserves BOTH!
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleExplicitLod,
            uint32_t(spv::ImageOperandsMask::Grad) | uint32_t(spv::ImageOperandsMask::ConstOffset),
            texG, TYPE_IMG_2D, 3u);
    b.exprLoadGlobal(uvG);
    b.exprConst(CONST_VEC2_1);
    b.exprConst(CONST_VEC2_1);
    b.exprConst(cOff);
    b.endBlock();

    b.addEntry(1u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ texG, uvG, outG }), 3u);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_SPIRV)
    {
        RehydrateOptions stripOpts{};
        stripOpts.stripTextureBiasOffset = true;
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, stripOpts, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_TRUE(info.hasCapability(spv::Capability::MinLod));
        EXPECT_FALSE(info.hasImageOperandBit(spv::Op::OpImageSampleImplicitLod,
                spv::ImageOperandsMask::Bias));
        EXPECT_TRUE(info.hasImageOperandBit(spv::Op::OpImageSampleImplicitLod,
                spv::ImageOperandsMask::MinLod));
        EXPECT_TRUE(info.hasImageOperandBit(spv::Op::OpImageSampleExplicitLod,
                spv::ImageOperandsMask::Grad));
        EXPECT_TRUE(info.hasImageOperandBit(spv::Op::OpImageSampleExplicitLod,
                spv::ImageOperandsMask::ConstOffset));
    }
#endif
}

TEST(FilairTest, adv_ReaderHighTypeCountAndFindEntry) {
    // 1. > 2048 stored types: valid package passes parse()
    {
        UirTestBuilder b;
        const uint16_t f0 = b.addField(TYPE_FLOAT);
        for (int i = 0; i < 2055; ++i) {
            b.addStructType(TF_NONE, f0, 1u);
        }
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_TRUE(bp.parseInto(pkg));
        EXPECT_GE(pkg.typeCount(), 2055u + kMaterialTypeBase);
    }

    // 2. > 2048 stored types with Pointer/Array wrapper cycle -> rejected by parse()!
    {
        UirTestBuilder b;
        const uint16_t f0 = b.addField(TYPE_FLOAT);
        for (int i = 0; i < 2052; ++i) {
            b.addStructType(TF_NONE, f0, 1u);
        }
        const uint16_t a0 = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 0u);
        const uint16_t a1 = b.addArrayTypeInline(a0, CONST_U2, 0u);
        b.rawMatTypes()[a0 - kMaterialTypeBase].subTypeId = a1;
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
        EXPECT_FALSE(pkg.valid());
    }

    // 3. > 2048 stored types with Struct <-> Struct cycle -> all 3 emitters return false cleanly!
    {
        UirTestBuilder b;
        const uint16_t fDummy = b.addField(TYPE_FLOAT);
        for (int i = 0; i < 2050; ++i) {
            b.addStructType(TF_NONE, fDummy, 1u);
        }
        const uint16_t fA = b.addField(TYPE_FLOAT);
        const uint16_t fB = b.addField(TYPE_FLOAT);
        const uint16_t stA = b.addStructType(TF_NONE, fA, 1u);
        const uint16_t stB = b.addStructType(TF_NONE, fB, 1u);
        b.rawFields()[fA].fieldTypeId = stB;
        b.rawFields()[fB].fieldTypeId = stA;

        const uint16_t lv0 = b.addLocalVar(stA);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreLocal(lv0); b.exprLoadLocal(lv0);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
#if defined(FILAIR_ENABLE_GLSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_MSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        { std::vector<uint32_t> v = { 1u }; EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, v)); EXPECT_TRUE(v.empty()); }
#endif
    }

    // 4. findEntry() hit/miss/multi-entry/invalid-pkg + constLitCount()/constLiteral32()
    {
        UirPackageView invalidPkg;
        EXPECT_EQ(invalidPkg.findEntry(1u, 0u, 0u), -1);

        UirTestBuilder b;
        const uint16_t litA = b.addLit32(0x12345678u);
        const uint16_t litB = b.addLit32(0x9ABCDEF0u);
        const uint32_t blk = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t fn = b.addFunc(blk);
        b.addEntry(1u, 0u, 0u, fn, 0u, 0u);
        b.addEntry(1u, 1u, 3u, fn, 0u, 0u);
        b.addEntry(2u, 1u, 7u, fn, 0u, 0u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        EXPECT_EQ(pkg.constLitCount(), 2u);
        EXPECT_EQ(pkg.constLiteral32(litA), 0x12345678u);
        EXPECT_EQ(pkg.constLiteral32(litB), 0x9ABCDEF0u);
        EXPECT_EQ(pkg.findEntry(1u, 0u, 0u), 0);
        EXPECT_EQ(pkg.findEntry(1u, 3u, 1u), 1);
        EXPECT_EQ(pkg.findEntry(2u, 7u, 1u), 2);
        EXPECT_EQ(pkg.findEntry(1u, 2u, 0u), -1);
        EXPECT_EQ(pkg.findEntry(2u, 0u, 0u), -1);
    }
}

TEST(FilairTest, adv_UnaryOpsDiscardAndInferExplicit16) {
    // 1. Valid UOP_ANY, ALL, IS_NAN, IS_INF, TRANSPOSE(mat2x3->mat3x2), BIT_COUNT, BIT_REVERSE,
    //    BITCAST, QUANTIZE_F16, and StmtDiscard in FS.
    {
        UirTestBuilder b;
        const uint16_t inV = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u, GF_NONE, "inV");
        const uint16_t inI = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 1u, GF_FLAT, "inI");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE,
                "outC");
        const uint16_t lvM23 = b.addLocalVar(TYPE_MAT2X3);

        const uint32_t discB = b.beginBlock();
        b.stmtDiscard();
        b.endBlock();

        const uint32_t rootB = b.beginBlock();
        // if (any(isnan(inV)) || all(isinf(inV))) discard;
        b.stmtIfElse(discB + 1u, 0u);
        b.exprBinary(BOP_LOGICAL_OR);
        b.exprUnary(UOP_ANY);    b.exprUnary(UOP_IS_NAN); b.exprLoadGlobal(inV);
        b.exprUnary(UOP_ALL);    b.exprUnary(UOP_IS_INF); b.exprLoadGlobal(inV);
        // mat3x2 _t0 = transpose(lvM23)
        b.stmtLet(); b.exprUnary(UOP_TRANSPOSE); b.exprLoadLocal(lvM23);
        // bitCount + bitReverse + bitcast + quantizeF16
        b.stmtLet(); b.exprUnary(UOP_BIT_COUNT, PrecisionClass::High32, TYPE_INT); b.exprLoadGlobal(inI);
        b.stmtLet(); b.exprUnary(UOP_BIT_REVERSE, PrecisionClass::High32, TYPE_INT); b.exprLoadGlobal(inI);
        b.stmtLet(); b.exprUnary(UOP_BITCAST, PrecisionClass::High32, TYPE_FLOAT); b.exprLocalLet(0u);
        b.stmtStoreGlobal(outC);
        b.exprConstruct(TYPE_VEC4, 4u);
        b.exprUnary(UOP_QUANTIZE_F16); b.exprLocalLet(0u);
        b.exprUnary(UOP_CONV_S_TO_F, PrecisionClass::High32, TYPE_FLOAT); b.exprLocalLet(2u);
        b.exprExtract({ 0u, 0u }); b.exprLocalLet(3u);
        b.exprConst(CONST_F1);
        b.endBlock();

        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ inV, inI, outC }), 3u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_GLSL)
        {
            RehydrateOptions gOpts{};
            gOpts.es310 = true;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, gOpts, glsl));
            EXPECT_NE(glsl.find("any(isnan("), std::string::npos);
            EXPECT_NE(glsl.find("all(isinf("), std::string::npos);
            EXPECT_NE(glsl.find("transpose("), std::string::npos);
            EXPECT_NE(glsl.find("discard;"), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_NE(msl.find("any(isnan("), std::string::npos);
            EXPECT_NE(msl.find("all(isinf("), std::string::npos);
            EXPECT_NE(msl.find("transpose("), std::string::npos);
            EXPECT_NE(msl.find("discard_fragment();"), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            const SpirvInspection info = inspectSpirv(spv);
            EXPECT_TRUE(info.hasOpcode(spv::Op::OpKill));
            EXPECT_TRUE(info.hasOpcode(spv::Op::OpTranspose));
            EXPECT_TRUE(info.hasOpcode(spv::Op::OpQuantizeToF16));
        }
#endif
    }

    // 2. Reject StmtDiscard in VS and StmtReturnVal in void entry (BUG-P1-09)
    {
        UirTestBuilder b;
        const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
                spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(glPos); b.exprConst(CONST_VEC4_0001);
        b.stmtDiscard();
        b.endBlock();
        b.addEntry(2u, 0u, 0u, b.addFunc(rootB), b.addIfaceSlice({ glPos }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        (void)pkg;
#if defined(FILAIR_ENABLE_GLSL)
        std::string glsl = "dirty";
        EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, glsl));
        EXPECT_TRUE(glsl.empty());
#endif
#if defined(FILAIR_ENABLE_MSL)
        std::string msl = "dirty";
        EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_TRUE(msl.empty());
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        std::vector<uint32_t> spv = { 1u };
        EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, spv));
        EXPECT_TRUE(spv.empty());
#endif
    }
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtReturnVal(); b.exprConst(CONST_F1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        (void)pkg;
#if defined(FILAIR_ENABLE_GLSL)
        std::string glsl = "dirty";
        EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, glsl));
        EXPECT_TRUE(glsl.empty());
#endif
#if defined(FILAIR_ENABLE_MSL)
        std::string msl = "dirty";
        EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_TRUE(msl.empty());
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        std::vector<uint32_t> spv = { 1u };
        EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, spv));
        EXPECT_TRUE(spv.empty());
#endif
    }

    // 3. Direct inferExprTypeAndPrec: Explicit16 half4.wzyx preserves half4Ty, UOP_ANY,
    //    UOP_IS_NAN, and ExprArrayLength -> { TYPE_UINT, High32 }.
    {
        UirTestBuilder b;
        TypeRecord f16{}; f16.kind = uint8_t(TypeKind::Float); f16.widthOrDim = 16u;
        const uint16_t f16Ty = b.addType(f16);
        const uint16_t half4Ty = b.addVectorType(f16Ty, 4u);
        const uint16_t lvH4 = b.addLocalVar(half4Ty, PrecisionClass::Explicit16);

        const uint32_t blk0 = b.beginBlock();
        b.exprSwizzleSame({ 3u, 2u, 1u, 0u }, PrecisionClass::Explicit16);
        b.exprLoadLocal(lvH4, PrecisionClass::Explicit16);
        b.endBlock();

        const uint32_t blk1 = b.beginBlock();
        b.exprUnary(UOP_ANY);
        b.exprUnary(UOP_IS_NAN);
        b.exprConst(CONST_VEC4_1);
        b.endBlock();

        const uint32_t blk2 = b.beginBlock();
        b.emitOp(IrOp::ExprArrayLength);
        b.emitUleb(32u);
        b.emitUleb(0u);
        b.endBlock();

        const uint16_t fn = b.addFunc(blk0, 0u, 1u);
        b.addEntry(2u, 1u, 0u, fn, 0u, 0u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

        auto inferBlk = [&](uint32_t bid) {
            const auto bv = pkg.block(bid);
            bool failed = false;
            const ExprTypePrec tp = inferExprTypeAndPrec(pkg, pkg.func(fn), nullptr, 0u, nullptr,
                    bv.opPtr, bv.opPtr + bv.opCount, bv.tagPtr, bv.tagEnd,
                    bv.opndPtr, bv.opndEnd, &failed);
            EXPECT_FALSE(failed) << "bid=" << bid;
            return tp;
        };
        const ExprTypePrec tpSwz = inferBlk(blk0);
        EXPECT_EQ(tpSwz.typeId, half4Ty);
        EXPECT_EQ(tpSwz.prec, PrecisionClass::Explicit16);

        const ExprTypePrec tpAny = inferBlk(blk1);
        EXPECT_EQ(tpAny.typeId, TYPE_BOOL);

        const ExprTypePrec tpLen = inferBlk(blk2);
        EXPECT_EQ(tpLen.typeId, TYPE_UINT);
        EXPECT_EQ(tpLen.prec, PrecisionClass::High32);
    }
}

TEST(FilairTest, adv_DynamicHelperEmissionAndPruning) {
    // 1. With FEAT_NONE: MSL defines _filair_findLsb/SMsb/UMsb, _filair_inverse, _filair_smod;
    //    GLSL ES 3.00 defines _filair_bitCount and _filair_smod dynamically!
    {
        UirTestBuilder b;
        const uint16_t inI = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 0u, GF_FLAT, "inI");
        const uint16_t inU = b.addIoGlobal(spv::StorageClass::Input, TYPE_UINT, 1u, GF_FLAT, "inU");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE,
                "outC");
        const uint16_t lvM4 = b.addLocalVar(TYPE_MAT4X4);

        const uint32_t rootB = b.beginBlock();
        b.stmtLet(); // dist 4: findLsb (scalar int)
        b.exprExtInst(EOP_FIND_ILSB, PrecisionClass::High32, TYPE_INT);
        b.exprLoadGlobal(inI);
        b.stmtLet(); // dist 3: findSMsb (scalar int)
        b.exprExtInst(EOP_FIND_SMSB, PrecisionClass::High32, TYPE_INT);
        b.exprLoadGlobal(inI);
        b.stmtLet(); // dist 2: findUMsb (scalar uint -> int)
        b.exprExtInst(EOP_FIND_UMSB, PrecisionClass::High32, TYPE_INT);
        b.exprLoadGlobal(inU);
        b.stmtLet(); // dist 1: bitCount + smod
        b.exprBinary(BOP_SMOD, PrecisionClass::High32, TYPE_INT);
        b.exprUnary(UOP_BIT_COUNT, PrecisionClass::High32, TYPE_INT);
        b.exprLoadGlobal(inI);
        b.exprConst(CONST_I2);
        b.stmtLet(); // dist 0: inverse(mat4)
        b.exprExtInst(EOP_MAT_INVERSE);
        b.exprLoadLocal(lvM4);

        b.stmtStoreGlobal(outC);
        b.exprConstruct(TYPE_VEC4, 4u);
        b.exprUnary(UOP_CONV_S_TO_F, PrecisionClass::High32, TYPE_FLOAT); b.exprLocalLet(4u);
        b.exprUnary(UOP_CONV_S_TO_F, PrecisionClass::High32, TYPE_FLOAT); b.exprLocalLet(3u);
        b.exprUnary(UOP_CONV_S_TO_F, PrecisionClass::High32, TYPE_FLOAT);
        b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
        b.exprLocalLet(2u); b.exprLocalLet(1u);
        b.exprExtract({ 0u, 0u }); b.exprLocalLet(0u);
        b.endBlock();

        // Explicitly pass FEAT_NONE (0)!
        b.addEntry(1u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ inI, inU, outC }), 3u,
                FEAT_NONE);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_NE(msl.find("inline T _filair_findLsb("), std::string::npos);
            EXPECT_NE(msl.find("inline T _filair_findSMsb("), std::string::npos);
            EXPECT_NE(msl.find("inline T _filair_findUMsb("), std::string::npos);
            EXPECT_NE(msl.find("inline matrix<T, 4, 4> _filair_inverse("), std::string::npos);
            // Overflow-free inline BOP_SMOD expansion using select(int(0), ...)
            EXPECT_NE(msl.find("+ select(int(0),"), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            RehydrateOptions es300{};
            es300.es310 = false;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, es300, glsl));
            EXPECT_NE(glsl.find("highp int _filair_bitCount("), std::string::npos);
            EXPECT_NE(glsl.find("highp int _filair_smod("), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        }
#endif
    }

    // 2. Dead-helper non-emission when pruned under FOLD_AND_PRUNE EVEN WITH FEAT_* bits set!
    {
        UirTestBuilder b;
        const uint16_t inI = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 0u, GF_FLAT, "inI");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE,
                "outC");
        const uint16_t lvM4 = b.addLocalVar(TYPE_MAT4X4);
        const uint16_t scOff = b.addSpecBool(40u, false);

        const uint32_t deadB = b.beginBlock();
        b.stmtLet(); b.exprExtInst(EOP_MAT_INVERSE); b.exprLoadLocal(lvM4);
        b.stmtLet();
        b.exprBinary(BOP_SMOD, PrecisionClass::High32, TYPE_INT);
        b.exprUnary(UOP_BIT_COUNT, PrecisionClass::High32, TYPE_INT); b.exprLoadGlobal(inI);
        b.exprConst(CONST_I2);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_0);
        b.endBlock();

        const uint32_t liveB = b.beginBlock();
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();

        const uint32_t rootB = b.beginBlock();
        b.stmtIfElse(deadB + 1u, liveB + 1u);
        b.exprConst(scOff);
        b.endBlock();

        b.addEntry(1u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ inI, outC }), 2u,
                FEAT_USES_MAT_INV | FEAT_USES_BITCOUNT | FEAT_USES_SMOD);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_EQ(msl.find("_filair_inverse"), std::string::npos);
            EXPECT_EQ(msl.find("_filair_smod"), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
            EXPECT_EQ(glsl.find("_filair_bitCount"), std::string::npos);
            EXPECT_EQ(glsl.find("_filair_smod"), std::string::npos);
        }
#endif
    }
}

TEST(FilairTest, adv_StmtLoopContinueAndBreakSemantics) {
    // 1. 2-store pureStores=1, bodyHasCont=1 loop -> MUST use comma ',' (NOT ';') in MSL & GLSL
    {
        UirTestBuilder b;
        const uint16_t lv0 = b.addLocalVar(TYPE_INT);
        const uint16_t lv1 = b.addLocalVar(TYPE_INT);
        const uint16_t outI = b.addIoGlobal(spv::StorageClass::Output, TYPE_INT, 0u, GF_NONE,
                "outI");

        const uint32_t brkB = b.beginBlock(); b.stmtBreak(); b.endBlock();
        const uint32_t contB = b.beginBlock(); b.stmtContinue(); b.endBlock();
        const uint32_t stepB = b.beginBlock();
        b.stmtStoreLocal(lv0);
        b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
        b.exprLoadLocal(lv0); b.exprConst(CONST_I1);
        b.stmtStoreLocal(lv1);
        b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
        b.exprLoadLocal(lv1); b.exprConst(CONST_I2);
        b.endBlock();

        const uint32_t bodyB = b.beginBlock();
        b.stmtIfElse(brkB + 1u, 0u);
        b.exprBinary(BOP_SGE); b.exprLoadLocal(lv0); b.exprConst(CONST_I2);
        b.stmtIfElse(contB + 1u, 0u);
        b.exprBinary(BOP_IEQ); b.exprLoadLocal(lv0); b.exprConst(CONST_I1);
        b.endBlock();

        const uint32_t rootB = b.beginBlock();
        b.stmtLoop(bodyB, stepB + 1u, 0x03u); // pureStores=1, bodyHasCont=1
        b.stmtStoreGlobal(outI); b.exprLoadLocal(lv1);
        b.endBlock();

        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 2u), b.addIfaceSlice({ outI }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_NE(msl.find("for (;; _l0 = _l0 + 1, _l1 = _l1 + 2)"), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
            EXPECT_NE(glsl.find("for (;; _l0 = _l0 + 1, _l1 = _l1 + 2)"), std::string::npos);
        }
#endif
    }

    // 2. pureStores=0, bodyHasCont=1 with StmtBreak, StmtContinue, AND nested StmtSwitch StmtBreak
    {
        UirTestBuilder b;
        const uint16_t lvI = b.addLocalVar(TYPE_INT);
        const uint16_t lvAcc = b.addLocalVar(TYPE_INT);
        const uint16_t outI = b.addIoGlobal(spv::StorageClass::Output, TYPE_INT, 0u, GF_NONE,
                "outI");
        const uint16_t c3 = b.addConstScalar32(TYPE_INT, 3u);

        const uint32_t swCase0 = b.beginBlock();
        b.stmtStoreLocal(lvAcc);
        b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
        b.exprLoadLocal(lvAcc); b.exprConst(CONST_I2);
        b.stmtBreak(); // MUST emit plain 'break;' (does NOT clear _lp1!)
        b.endBlock();

        const uint32_t swDef = b.beginBlock();
        b.stmtStoreLocal(lvAcc);
        b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
        b.exprLoadLocal(lvAcc); b.exprConst(CONST_I1);
        b.endBlock();

        const uint32_t brkB = b.beginBlock(); b.stmtBreak(); b.endBlock();
        const uint32_t contB = b.beginBlock(); b.stmtContinue(); b.endBlock();

        const uint32_t stepB = b.beginBlock();
        b.stmtLet();
        b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
        b.exprLoadLocal(lvI); b.exprConst(CONST_I1);
        b.stmtStoreLocal(lvI); b.exprLocalLet(0u);
        b.endBlock();

        const uint32_t bodyB = b.beginBlock();
        b.stmtIfElse(brkB + 1u, 0u);
        b.exprBinary(BOP_SGE); b.exprLoadLocal(lvI); b.exprConst(c3);
        b.stmtIfElse(contB + 1u, 0u);
        b.exprBinary(BOP_IEQ); b.exprLoadLocal(lvI); b.exprConst(CONST_I1);
        b.stmtSwitch(swDef + 1u, { { 0, swCase0 + 1u } });
        b.exprLoadLocal(lvI);
        b.endBlock();

        const uint32_t rootB = b.beginBlock();
        b.stmtLoop(bodyB, stepB + 1u, 0x02u); // pureStores=0, bodyHasCont=1
        b.stmtStoreGlobal(outI); b.exprLoadLocal(lvAcc);
        b.endBlock();

        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 2u), b.addIfaceSlice({ outI }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_MSL)
        auto checkLoopText = [](const std::string& src) {
            const size_t lpDecl = src.find("for (bool _lp1 = true; _lp1;)");
            const size_t lpClear = src.find("_lp1 = false; break;");
            const size_t lpGuard = src.find("if (!_lp1) break;");
            const size_t swPos = src.find("switch (_l0)");
            ASSERT_NE(lpDecl, std::string::npos);
            ASSERT_NE(lpClear, std::string::npos);
            ASSERT_NE(lpGuard, std::string::npos);
            ASSERT_NE(swPos, std::string::npos);
            EXPECT_LT(lpDecl, lpClear);
            EXPECT_LT(lpClear, swPos);
            EXPECT_LT(swPos, lpGuard);
            // Inside switch body, _lp1 = false MUST NOT appear!
            const std::string swSlice = src.substr(swPos, lpGuard - swPos);
            EXPECT_EQ(swSlice.find("_lp1 = false"), std::string::npos);
            EXPECT_NE(swSlice.find("break;"), std::string::npos);
        };
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
            checkLoopText(glsl);
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            checkLoopText(msl);
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        }
#endif
    }
}

TEST(FilairTest, adv_TexOpsGatherFetchOffsetProjDref) {
    UirTestBuilder b;
    const uint16_t t2dNm = b.addString("tex2d");
    const uint16_t tArrNm = b.addString("texArr");
    const uint16_t tCubeNm = b.addString("texCube");
    const uint16_t tShdNm = b.addString("shadowTex");

    const uint16_t t2dG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
            TYPE_SIMG_2D, 2u, 0u, "tex2d");
    const uint16_t tArrG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
            TYPE_SIMG_2D_ARR, 2u, 1u, "texArr");
    const uint16_t tCubeG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
            TYPE_SIMG_CUBE, 2u, 2u, "texCube");
    const uint16_t tShdG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
            TYPE_SIMG_2D_SHADOW, 2u, 3u, "shadowTex");

    const uint16_t inUv = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u, GF_NONE, "inUv");
    const uint16_t inDir = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC3, 1u, GF_NONE, "inDir");
    const uint16_t inC2 = b.addIoGlobal(spv::StorageClass::Input, TYPE_IVEC2, 2u, GF_FLAT, "inC2");
    const uint16_t inC3 = b.addIoGlobal(spv::StorageClass::Input, TYPE_IVEC3, 3u, GF_FLAT, "inC3");
    const uint16_t inDref = b.addIoGlobal(spv::StorageClass::Input, TYPE_FLOAT, 4u, GF_NONE,
            "inDref");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");

    const uint16_t cU3 = b.addConstScalar32(TYPE_UINT, 3u);
    const uint16_t cOff12 = b.addComposite(TYPE_IVEC2, { CONST_I1, CONST_I2 });

    const uint32_t rootB = b.beginBlock();
    // Gather CONST_U0, CONST_U1, CONST_U2, cU3 + ConstOffset
    b.stmtLet(); // dist 6
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageGather, 0u, t2dG, TYPE_IMG_2D, 0u);
    b.exprLoadGlobal(inUv); b.exprConst(CONST_U0);
    b.stmtLet(); // dist 5
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageGather, 0u, t2dG, TYPE_IMG_2D, 0u);
    b.exprLoadGlobal(inUv); b.exprConst(CONST_U1);
    b.stmtLet(); // dist 4
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageGather, 0u, t2dG, TYPE_IMG_2D, 0u);
    b.exprLoadGlobal(inUv); b.exprConst(CONST_U2);
    b.stmtLet(); // dist 3: gather with ConstOffset(1,2) & cU3
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageGather,
            uint32_t(spv::ImageOperandsMask::ConstOffset), t2dG, TYPE_IMG_2D, 1u);
    b.exprLoadGlobal(inUv); b.exprConst(cU3); b.exprConst(cOff12);
    // Cube gather (MSL MUST omit int2(0)!)
    b.stmtLet(); // dist 2
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageGather, 0u, tCubeG, TYPE_IMG_CUBE, 0u);
    b.exprLoadGlobal(inDir); b.exprConst(CONST_U1);
    // OpImageFetch + ConstOffset on 2D and 2DArray
    b.stmtLet(); // dist 1
    b.exprBinary(BOP_FADD);
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageFetch,
            uint32_t(spv::ImageOperandsMask::Lod) | uint32_t(spv::ImageOperandsMask::ConstOffset),
            t2dG, TYPE_IMG_2D, 2u);
    b.exprLoadGlobal(inC2); b.exprConst(CONST_I0); b.exprConst(cOff12);
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageFetch,
            uint32_t(spv::ImageOperandsMask::Lod) | uint32_t(spv::ImageOperandsMask::ConstOffset),
            tArrG, TYPE_IMG_2D_ARR, 2u);
    b.exprLoadGlobal(inC3); b.exprConst(CONST_I0); b.exprConst(cOff12);
    // OpImageSampleProjDrefImplicitLod (MSL MUST divide dref by inDir.z!)
    b.stmtLet(); // dist 0
    b.exprTexOp(TYPE_FLOAT, spv::Op::OpImageSampleProjDrefImplicitLod, 0u,
            tShdG, TYPE_IMG_2D_SHADOW, 0u);
    b.exprLoadGlobal(inDir); b.exprLoadGlobal(inDref);

    b.stmtStoreGlobal(outC);
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD); b.exprLocalLet(6u); b.exprLocalLet(5u);
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD); b.exprLocalLet(4u); b.exprLocalLet(3u);
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD); b.exprLocalLet(2u); b.exprLocalLet(1u);
    b.exprConstruct(TYPE_VEC4, 4u);
    b.exprLocalLet(0u); b.exprConst(CONST_F0); b.exprConst(CONST_F0); b.exprConst(CONST_F1);
    b.endBlock();

    const uint8_t prof = b.addMslProfile({
        { 2u, 0u, 0x03u, 2u, t2dNm, 0u },
        { 2u, 1u, 0x03u, 3u, tArrNm, 0u },
        { 2u, 2u, 0x03u, 4u, tCubeNm, 0u },
        { 2u, 3u, 0x03u, 2u, tShdNm, 0u },
    });
    b.addEntry(2u, 1u, 0u, b.addFunc(rootB),
            b.addIfaceSlice({ t2dG, tArrG, tCubeG, tShdG, inUv, inDir, inC2, inC3, inDref, outC }),
            10u, FEAT_NONE, 0xFFFFu, prof);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("component::x"), std::string::npos);
        EXPECT_NE(msl.find("component::y"), std::string::npos);
        EXPECT_NE(msl.find("component::z"), std::string::npos);
        EXPECT_NE(msl.find("component::w"), std::string::npos);
        // Cube gather MUST NOT include int2(0)
        EXPECT_NE(msl.find("texCube.gather(spvDescriptorSet2.texCubeSmplr, in.inDir, component::y)"),
                std::string::npos);
        // OpImageFetch + ConstOffset on 2D and 2DArray
        EXPECT_NE(msl.find("uint2(in.inC2 + (int2(1, 2)))"), std::string::npos);
        EXPECT_NE(msl.find("uint2(in.inC3.xy + (int2(1, 2))), uint(in.inC3.z)"),
                std::string::npos);
        // OpImageSampleProjDref divides dref by in.inDir.z
        EXPECT_NE(msl.find("((in.inDref) / in.inDir.z)"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_GLSL)
    {
        // Desktop GLSL 410: signed int component (no 0u/1u/2u/3u), textureGatherOffset
        std::string desk;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, desk));
        EXPECT_EQ(desk.find("0u)"), std::string::npos);
        EXPECT_EQ(desk.find("2u)"), std::string::npos);
        EXPECT_NE(desk.find("textureGather(tex2d, inUv, 2)"), std::string::npos);
        EXPECT_NE(desk.find("textureGatherOffset(tex2d, inUv, ivec2(1, 2), 3)"),
                std::string::npos);
    }
    {
        // ES 3.00 gather with ConstOffset (use mobile entry without Cube gather)
        UirTestBuilder eb;
        const uint16_t tg = eb.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_2D, 2u, 0u, "t2");
        const uint16_t uv = eb.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u, GF_NONE, "uv");
        const uint16_t oc = eb.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "oc");
        const uint16_t off = eb.addComposite(TYPE_IVEC2, { CONST_I1, CONST_I2 });
        const uint32_t rb = eb.beginBlock();
        eb.stmtStoreGlobal(oc);
        eb.exprTexOp(TYPE_VEC4, spv::Op::OpImageGather,
                uint32_t(spv::ImageOperandsMask::ConstOffset), tg, TYPE_IMG_2D, 1u);
        eb.exprLoadGlobal(uv); eb.exprConst(CONST_U2); eb.exprConst(off);
        eb.endBlock();
        eb.addEntry(1u, 1u, 0u, eb.addFunc(rb), eb.addIfaceSlice({ tg, uv, oc }), 3u);
        const BuiltPackage ebp = eb.finalize();
        UirPackageView epkg;
        ASSERT_TRUE(ebp.parseInto(epkg));
        std::string es300;
        ASSERT_TRUE(rehydrateGlsl(epkg, 0u, {}, es300));
        EXPECT_NE(es300.find("_filair_gather2D(t2, uv, 2, ivec2(1, 2))"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
    }
#endif
}

TEST(FilairTest, adv_BuiltInsPointSizeClipSubpassInvariant) {
    // 1. VS storing BuiltIn::PointSize & BuiltIn::ClipDistance with FEAT_NONE (MB-13 / CG-5)
    {
        UirTestBuilder b;
        const uint16_t arrF2 = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 0u);
        const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
                spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);
        const uint16_t glPsz = b.addBuiltInGlobal(SGLOB_POINT_SIZE,
                spv::StorageClass::Output, TYPE_FLOAT, spv::BuiltIn::PointSize);
        const uint16_t glClip = b.addBuiltInGlobal(SGLOB_CLIP_DISTANCE,
                spv::StorageClass::Output, arrF2, spv::BuiltIn::ClipDistance);

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(glPos); b.exprConst(CONST_VEC4_0001);
        b.stmtStoreGlobal(glPsz); b.exprConst(CONST_F2);
        b.stmtStoreChainGlobal(glClip, 1u); b.exprConst(CONST_I0); b.exprConst(CONST_F1);
        b.endBlock();

        b.addEntry(1u, 0u, 0u, b.addFunc(rootB), b.addIfaceSlice({ glPos, glPsz, glClip }), 3u,
                FEAT_NONE);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_NE(msl.find("float gl_PointSize [[point_size]];"), std::string::npos);
            EXPECT_NE(msl.find("float gl_ClipDistance [[clip_distance]] [2];"), std::string::npos);
            EXPECT_NE(msl.find("out.gl_PointSize = 2.0f;"), std::string::npos);
            EXPECT_NE(msl.find("out.gl_ClipDistance[0] = 1.0f;"), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
            EXPECT_NE(glsl.find("#extension GL_EXT_clip_cull_distance : require"),
                    std::string::npos);
            EXPECT_NE(glsl.find("gl_ClipDistance[0] = 1.0;"), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            EXPECT_TRUE(inspectSpirv(spv).hasCapability(spv::Capability::ClipDistance));
        }
#endif
    }

    // 2. FS using TF_IMAGE_SUBPASS + OpImageRead with FEAT_NONE + ES FS GF_INVARIANT Input
    {
        UirTestBuilder b;
        const uint16_t subNm = b.addString("subpass0");
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        GlobalRecord subGr{};
        subGr.storageClass = uint8_t(spv::StorageClass::UniformConstant);
        subGr.setOrBuiltIn = 2u;
        subGr.bindingOrLoc = 0u;
        subGr.valueTypeId = imgSub;
        subGr.ptrTypeId = b.addPtrType(spv::StorageClass::UniformConstant, imgSub);
        subGr.abiNameStrId = subNm;
        subGr.flags = GF_HAS_SET_BND | GF_HAS_INPUT_ATT;
        const uint16_t subG = b.addGlobal(subGr);

        const uint16_t inV = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC4, 0u,
                GF_INVARIANT, "inV");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprBinary(BOP_FADD);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.exprLoadGlobal(inV);
        b.endBlock();

        const uint8_t prof = b.addMslProfile({ { 2u, 0u, 0x03u, 2u, subNm, 0u } });
        b.addEntry(1u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ subG, inV, outC }), 3u,
                FEAT_NONE, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_NE(msl.find("float4 subpass0 [[color(0)]]"), std::string::npos) << msl;
            EXPECT_NE(msl.find("out.outC = subpass0 + in.inV;"), std::string::npos) << msl;
            EXPECT_EQ(msl.find("gl_FragCoord"), std::string::npos) << msl;
            EXPECT_EQ(msl.find("spvDescriptorSet2"), std::string::npos) << msl;
            EXPECT_EQ(msl.find(".read("), std::string::npos) << msl;
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string esGlsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, esGlsl));
            EXPECT_EQ(esGlsl.find("invariant in "), std::string::npos);
            RehydrateOptions dskOpts{};
            dskOpts.forceDesktopGlsl = true;
            std::string dskGlsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, dskOpts, dskGlsl));
            EXPECT_NE(dskGlsl.find("invariant "), std::string::npos);
        }
#endif
    }
}

TEST(FilairTest, adv_MslDualPrecisionAndImix) {
    UirTestBuilder b;
    // UBO with padded mat3x3[2] array (stride 64 B > sizeof(float3x3)==48 B -> spvPaddedArrayElement!)
    const uint16_t arrMat3 = b.addArrayTypeInline(TYPE_MAT3X3, CONST_U2, 64u);
    const uint16_t uF0 = b.addField(arrMat3, 0u, 16u, FF_COL_MAJOR);
    const uint16_t uNm = b.addString("MatArrUbo");
    const uint16_t uTy = b.addStructType(TF_IS_BLOCK, uF0, 1u, uNm);
    const uint16_t uGNm = b.addString("matArrUbo");
    const uint16_t uG = b.addSetBndGlobal(spv::StorageClass::Uniform, uTy, 0u, 0u, "matArrUbo");

    const uint16_t inA = b.addIoGlobal(spv::StorageClass::Input, TYPE_IVEC2, 0u, GF_FLAT, "inA");
    const uint16_t inB = b.addIoGlobal(spv::StorageClass::Input, TYPE_IVEC2, 1u, GF_FLAT, "inB");
    const uint16_t inI = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 2u, GF_FLAT, "inI");
    const uint16_t inF = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 3u, GF_NONE, "inF");
    const uint16_t outI = b.addIoGlobal(spv::StorageClass::Output, TYPE_IVEC2, 0u, GF_NONE, "outI");
    const uint16_t outU = b.addIoGlobal(spv::StorageClass::Output, TYPE_UINT, 1u, GF_NONE, "outU");

    const uint16_t lvHiV4 = b.addLocalVar(TYPE_VEC4, PrecisionClass::High32);
    const uint16_t lvHalfM4 = b.addLocalVar(TYPE_MAT4X4, PrecisionClass::RelaxedHalf16);

    const uint32_t rootB = b.beginBlock();
    // 1. High32 local loaded as RelaxedHalf16 (MB-14)
    b.stmtLet(); b.exprLoadLocal(lvHiV4, PrecisionClass::RelaxedHalf16);
    // 2. High32 vec4 stored into RelaxedHalf16 mat4 column (MB-14)
    b.stmtStoreChainLocal(lvHalfM4, 1u);
    b.exprConst(CONST_I0);
    b.exprLoadLocal(lvHiV4, PrecisionClass::High32);
    // 3. Padded mat3x3[2] UBO array loaded as RelaxedHalf16 -> spvUnpackStd140Array<half3x3> (MB-14)
    b.stmtLet();
    b.exprLoadChainGlobal(uG, 1u, PrecisionClass::RelaxedHalf16);
    b.exprConst(CONST_I0);
    // 4. EOP_IMIX on vector ivec2 + scalar int (MB-9)
    b.stmtStoreGlobal(outI);
    b.exprExtInst(EOP_IMIX, PrecisionClass::High32, TYPE_IVEC2);
    b.exprLoadGlobal(inA);
    b.exprLoadGlobal(inB);
    b.exprBinary(BOP_FORD_LT); b.exprLoadGlobal(inF); b.exprConst(CONST_VEC2_1);
    // 5. Unsigned UOP_BIT_REVERSE(int) & EOP_FIND_ILSB(int) -> uint (MB-10)
    b.stmtStoreGlobal(outU);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_UINT);
    b.exprUnary(UOP_BIT_REVERSE, PrecisionClass::High32, TYPE_UINT); b.exprLoadGlobal(inI);
    b.exprExtInst(EOP_FIND_ILSB, PrecisionClass::High32, TYPE_UINT); b.exprLoadGlobal(inI);
    b.endBlock();

    const uint8_t prof = b.addMslProfile({ { 0u, 0u, 0x03u, 0u, uGNm, uNm } });
    b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 2u),
            b.addIfaceSlice({ uG, inA, inB, inI, inF, outI, outU }), 7u, FEAT_NONE, 0xFFFFu, prof);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("half4 _t0 = half4(_l0);"), std::string::npos);
        EXPECT_NE(msl.find("_l1[0] = half4(_l0);"), std::string::npos);
        EXPECT_NE(msl.find("spvUnpackStd140Array<half3x3>("), std::string::npos);
        EXPECT_NE(msl.find("struct _filair_elem_cast<matrix<DstS, C, R>>"), std::string::npos);
        EXPECT_NE(msl.find("select(in.inA, in.inB,"), std::string::npos);
        EXPECT_EQ(msl.find("mix(in.inA"), std::string::npos);
        EXPECT_NE(msl.find("reverse_bits(uint(in.inI))"), std::string::npos);
        EXPECT_NE(msl.find("_filair_findLsb(uint(in.inI))"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_GLSL)
    {
        RehydrateOptions gOpts{};
        gOpts.es310 = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, gOpts, glsl));
        EXPECT_EQ(glsl.find("mix(inA"), std::string::npos);
        EXPECT_NE(glsl.find("ivec2("), std::string::npos);
        EXPECT_NE(glsl.find("bitfieldReverse(uint(inI))"), std::string::npos);
        EXPECT_NE(glsl.find("uint(findLSB(inI))"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        // GLSLstd450IMix is unsupported in SPIR-V 1.3 validator; verify bitReverse + findLsb +
        // dual-precision loads/stores validate cleanly under SPIR-V 1.3.
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_TRUE(info.validHeader);
        EXPECT_FALSE(info.malformed);
        EXPECT_TRUE(info.validSectionOrder);
        EXPECT_TRUE(info.hasOpcode(spv::Op::OpBitReverse));
    }
#endif
}

TEST(FilairTest, adv_MalformedRejectionsAndDupIfaceDedup) {
    // --- Part A: UirReader::parse() rejections (BUG-P1-03, BUG-P1-07, Cat3#8) ---
    auto expectParseFail = [](auto buildFn, const char* label) {
        UirTestBuilder b;
        buildFn(b);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg)) << label;
        EXPECT_FALSE(pkg.valid()) << label;
    };

    // Vector dims 1, 5, vec2 elem, void elem
    expectParseFail([](UirTestBuilder& b) { b.addVectorType(TYPE_FLOAT, 1u); }, "vec_dim1");
    expectParseFail([](UirTestBuilder& b) { b.addVectorType(TYPE_FLOAT, 5u); }, "vec_dim5");
    expectParseFail([](UirTestBuilder& b) { b.addVectorType(TYPE_VEC2, 2u); }, "vec_of_vec2");
    expectParseFail([](UirTestBuilder& b) { b.addVectorType(TYPE_VOID, 2u); }, "vec_of_void");
    // Matrix dims 1x2, 5x2, scalar elem, ivec elem
    expectParseFail([](UirTestBuilder& b) { b.addMatrixType(TYPE_VEC2, 1u, 2u); }, "mat_1x2");
    expectParseFail([](UirTestBuilder& b) { b.addMatrixType(TYPE_VEC2, 5u, 2u); }, "mat_5x2");
    expectParseFail([](UirTestBuilder& b) { b.addMatrixType(TYPE_FLOAT, 2u, 2u); }, "mat_scalar");
    expectParseFail([](UirTestBuilder& b) { b.addMatrixType(TYPE_IVEC2, 2u, 2u); }, "mat_ivec");
    // Invalid scalar bitwidth Float(7)
    expectParseFail([](UirTestBuilder& b) {
        TypeRecord t{}; t.kind = uint8_t(TypeKind::Float); t.widthOrDim = 7u; b.addType(t);
    }, "float7");
    // TypeKind::Void in Struct, Array, LocalVarDecl (Cat3#8)
    expectParseFail([](UirTestBuilder& b) {
        const uint16_t f0 = b.addField(TYPE_VOID); b.addStructType(TF_NONE, f0, 1u);
    }, "struct_void_field");
    expectParseFail([](UirTestBuilder& b) {
        b.addArrayTypeInline(TYPE_VOID, CONST_U2, 0u);
    }, "array_of_void");
    expectParseFail([](UirTestBuilder& b) {
        const uint16_t lv = b.addLocalVar(TYPE_VOID);
        (void)lv;
        const uint32_t blk = b.beginBlock(); b.stmtReturn(); b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(blk, 0u, 1u), 0u, 0u);
    }, "void_local_var");
    // ConstKind / typeId mismatches
    expectParseFail([](UirTestBuilder& b) { b.addConstScalar32(TYPE_VEC4, 0u); }, "scalar32_vec4");
    expectParseFail([](UirTestBuilder& b) { b.addComposite(TYPE_FLOAT, { CONST_F1 }); }, "comp_scalar");
    expectParseFail([](UirTestBuilder& b) { b.addSpecScalar(TYPE_BOOL, 1u, 1u); }, "specscalar_bool");
    // Bad Image Dim & SampledImage of float
    expectParseFail([](UirTestBuilder& b) { b.addImageType(spv::Dim(99u), 0u, 0u); }, "img_dim99");
    expectParseFail([](UirTestBuilder& b) { b.addSampledImageType(TYPE_FLOAT); }, "simg_float");
    // Reserved built-in ConstId 28..31 referenced in ConstKind::Composite
    expectParseFail([](UirTestBuilder& b) {
        b.addComposite(TYPE_VEC2, { 28u, CONST_F0 });
    }, "reserved_const28_in_comp");
    // Mismatched gr.ptrTypeId & lvd.ptrTypeId
    expectParseFail([](UirTestBuilder& b) {
        GlobalRecord gr{};
        gr.storageClass = uint8_t(spv::StorageClass::Output);
        gr.valueTypeId = TYPE_FLOAT;
        gr.ptrTypeId = b.addPtrType(spv::StorageClass::Input, TYPE_FLOAT); // wrong StorageClass!
        gr.flags = GF_HAS_LOC;
        b.addGlobal(gr);
    }, "global_wrong_ptrTypeId");
    expectParseFail([](UirTestBuilder& b) {
        const uint16_t badPtr = b.addPtrType(spv::StorageClass::Output, TYPE_FLOAT);
        b.rawLocalVars().push_back({ TYPE_FLOAT, badPtr, 0u, LVF_LOCAL, { 0u, 0u } });
        const uint32_t blk = b.beginBlock(); b.stmtReturn(); b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(blk, 0u, 1u), 0u, 0u);
    }, "local_wrong_ptrTypeId");
    // entryCount > 0 && uniqueFuncCount == 0
    expectParseFail([](UirTestBuilder& b) {
        b.addEntry(1u, 0u, 0u, 0u, 0u, 0u);
    }, "entry1_func0");

    // --- Part B: Emitter rejections (CG-7, MB-15, BUG-P1-03/04/07/08/09) ---
    auto expectAllEmittersFail = [](const BuiltPackage& bp, const char* label) {
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << label;
#if defined(FILAIR_ENABLE_GLSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, s)) << label; EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_MSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, s)) << label; EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        { std::vector<uint32_t> v = { 1u }; EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, v)) << label; EXPECT_TRUE(v.empty()); }
#endif
    };

    // Non-struct ExprExtract OOB: vec2[3], vec2[9], mat3[5], float[2][99]
    auto makeExtractCase = [](uint16_t valTy, std::initializer_list<uint32_t> lits) {
        UirTestBuilder b;
        const uint16_t lv = b.addLocalVar(valTy);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet(); b.exprExtract(lits); b.exprLoadLocal(lv);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ outC }), 1u);
        return b.finalize();
    };
    expectAllEmittersFail(makeExtractCase(TYPE_VEC2, { 3u }), "extract_vec2_3");
    expectAllEmittersFail(makeExtractCase(TYPE_VEC2, { 9u }), "extract_vec2_9");
    expectAllEmittersFail(makeExtractCase(TYPE_MAT3X3, { 5u, 0u }), "extract_mat3_5");
    {
        UirTestBuilder b;
        const uint16_t arr2 = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 0u);
        const uint16_t lv = b.addLocalVar(arr2);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet(); b.exprExtract({ 99u }); b.exprLoadLocal(lv);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ outC }), 1u);
        expectAllEmittersFail(b.finalize(), "extract_arr2_99");
    }

    // Reserved built-in ConstId 28 in ExprConst
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet(); b.exprConst(28u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outC }), 1u);
        expectAllEmittersFail(b.finalize(), "reserved_const28_expr");
    }

    // Truncated SEC_OPERANDS & overlong 6-byte ULEB128 MUST fail across ALL emitters (BUG-P1-08)
    {
        UirTestBuilder b;
        const uint16_t lv = b.addLocalVar(TYPE_BOOL);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreLocal(lv); b.exprConst(CONST_FALSE);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.rawOperands().clear(); // Truncate operands completely!
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ outC }), 1u);
        expectAllEmittersFail(b.finalize(), "trunc_operands_leb");
    }
    {
        UirTestBuilder b;
        (void)b.addLocalVar(TYPE_BOOL);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.emitOp(IrOp::StmtStoreLocal);
        for (int i = 0; i < 5; ++i) {
            b.rawOperands().push_back(0x80u);
        }
        b.rawOperands().push_back(0x00u); // 6-byte overlong ULEB128!
        b.exprConst(CONST_FALSE);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ outC }), 1u);
        expectAllEmittersFail(b.finalize(), "overlong_6byte_uleb");
    }

    // ExprClipSpaceFixup OOB ccFieldIdx & non-vec4 pos
    {
        UirTestBuilder b;
        const uint16_t f0 = b.addField(TYPE_VEC4, 0u);
        const uint16_t fuTy = b.addSharedStruct(TSTRUCT_FRAME_UNIFORMS, TF_IS_BLOCK, f0, 1u,
                b.addString("FrameUniforms"));
        const uint16_t fuG = b.addSetBndGlobal(spv::StorageClass::Uniform, fuTy, 0u, 0u,
                "frameUniforms");
        const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
                spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(glPos);
        b.exprClipSpaceFixup(fuG + 1u, 999u); // OOB field index!
        b.exprConst(CONST_VEC4_0001);
        b.endBlock();
        b.addEntry(2u, 0u, 0u, b.addFunc(rootB), b.addIfaceSlice({ fuG, glPos }), 2u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
#if defined(FILAIR_ENABLE_GLSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
        // Note: MSL uses [0, 1] clip space natively so ExprClipSpaceFixup is a pass-through.
    }

    // Vector ExprSelect mismatched dims (bvec2 vs ivec4)
    {
        UirTestBuilder b;
        const uint16_t inB2 = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_IVEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprSelect(TYPE_IVEC4);
        b.exprBinary(BOP_FORD_LT); b.exprLoadGlobal(inB2); b.exprConst(CONST_VEC2_1);
        b.exprConstruct(TYPE_IVEC4, 4u);
        b.exprConst(CONST_I0); b.exprConst(CONST_I0); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
        b.exprConstruct(TYPE_IVEC4, 4u);
        b.exprConst(CONST_I1); b.exprConst(CONST_I1); b.exprConst(CONST_I1); b.exprConst(CONST_I1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ inB2, outC }), 2u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
#if defined(FILAIR_ENABLE_GLSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_MSL)
        { std::string s = "X"; EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, s)); EXPECT_TRUE(s.empty()); }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv(1u, 1u);
            EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, spv));
            EXPECT_TRUE(spv.empty());
        }
#endif
    }

    // skipExprSubtree with truncated operand stream must treat unread trailing ULEBs as 0
    {
        const uint8_t ops[12] = {
            uint8_t(IrOp::ExprLoadChainLocal),
            uint8_t(IrOp::ExprConst), uint8_t(IrOp::ExprConst), uint8_t(IrOp::ExprConst),
            uint8_t(IrOp::ExprConst), uint8_t(IrOp::ExprConst), uint8_t(IrOp::ExprConst),
            uint8_t(IrOp::ExprConst), uint8_t(IrOp::ExprConst), uint8_t(IrOp::ExprConst),
            uint8_t(IrOp::ExprConst), uint8_t(IrOp::ExprConst)
        };
        const uint8_t opnds[1] = { 0x20u }; // 1st operand only (32); 2nd operand missing -> 0
        const uint8_t* opP = ops;
        const uint8_t* tagP = nullptr;
        const uint8_t* opndP = opnds;
        skipExprSubtree(opP, ops + sizeof(ops), tagP, tagP, opndP, opnds + sizeof(opnds));
        EXPECT_EQ(opP, ops + 1u);
        EXPECT_EQ(opndP, opnds + 1u);
    }

    // SPIR-V specific rejections: bad OpTypeArray len (0, -1, float, bool), ExprInsert OOB/scalar,
    // OpAccessChain struct spec/float/bool, gl_PerVertex pruned field 2, ExprConstruct scalar,
    // ExprClipSpaceFixup non-vec4
#if defined(FILAIR_ENABLE_SPIRV)
    auto expectSpvFail = [](const BuiltPackage& bp, const char* label,
            SpecConstMode mode = SpecConstMode::FOLD_AND_PRUNE) {
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << label;
        RehydrateOptions o{};
        o.specMode = mode;
        std::vector<uint32_t> spv = { 1u };
        EXPECT_FALSE(rehydrateSpirv(pkg, 0u, o, spv)) << label;
        EXPECT_TRUE(spv.empty()) << label;
    };
    auto makeBadArrLen = [](uint16_t lenCid) {
        UirTestBuilder b;
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, lenCid, 0u);
        const uint16_t lv = b.addLocalVar(arrTy);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet(); b.exprLoadChainLocal(lv, 1u); b.exprConst(CONST_I0);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ outC }), 1u);
        return b.finalize();
    };
    expectSpvFail(makeBadArrLen(CONST_U0), "arr_len_0");
    expectSpvFail(makeBadArrLen(CONST_IM1), "arr_len_neg1");
    expectSpvFail(makeBadArrLen(CONST_F1), "arr_len_float");
    expectSpvFail(makeBadArrLen(CONST_TRUE), "arr_len_bool");

    // ExprInsert OOB struct/vec4 & scalar, ExprConstruct scalar, ExprClipSpaceFixup non-vec4
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet(); b.exprInsert(TYPE_VEC4, { 99u }); b.exprConst(CONST_F1); b.exprConst(CONST_VEC4_0);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outC }), 1u);
        expectSpvFail(b.finalize(), "insert_vec4_oob99");
    }
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet(); b.exprConstruct(TYPE_FLOAT, 1u); b.exprConst(CONST_F1);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outC }), 1u);
        expectSpvFail(b.finalize(), "construct_scalar_float");
    }
    {
        UirTestBuilder b;
        const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
                spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet(); b.exprClipSpaceFixup(0u, 0u); b.exprConst(CONST_F1);
        b.stmtStoreGlobal(glPos); b.exprConst(CONST_VEC4_0001);
        b.endBlock();
        b.addEntry(2u, 0u, 0u, b.addFunc(rootB), b.addIfaceSlice({ glPos }), 1u);
        expectSpvFail(b.finalize(), "adjustClipSpace_non_vec4");
    }
    // OpAccessChain struct index with NATIVE spec const / float / bool
    {
        UirTestBuilder b;
        const uint16_t f0 = b.addField(TYPE_FLOAT);
        const uint16_t stTy = b.addStructType(TF_NONE, f0, 1u);
        const uint16_t lv = b.addLocalVar(stTy);
        const uint16_t scIdx = b.addSpecScalar(TYPE_INT, 55u, 0u);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet(); b.exprLoadChainLocal(lv, 1u); b.exprConst(scIdx);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ outC }), 1u);
        expectSpvFail(b.finalize(), "struct_chain_spec_native", SpecConstMode::NATIVE);
    }
    {
        UirTestBuilder b;
        const uint16_t f0 = b.addField(TYPE_FLOAT);
        const uint16_t stTy = b.addStructType(TF_NONE, f0, 1u);
        const uint16_t lv = b.addLocalVar(stTy);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtLet(); b.exprLoadChainLocal(lv, 1u); b.exprConst(CONST_F0);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ outC }), 1u);
        expectSpvFail(b.finalize(), "struct_chain_float");
    }
    // gl_PerVertex pruned field 2 OOB when FEAT_USES_CLIP_DISTANCE == 0
    {
        UirTestBuilder b;
        const uint16_t arrF2 = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 0u);
        const uint16_t f0 = b.addField(TYPE_VEC4, 0xFFFFu, 0u, FF_BUILTIN_POS);
        b.addField(TYPE_FLOAT, 0xFFFFu, 0u, FF_BUILTIN_PTSZ);
        b.addField(arrF2, 0xFFFFu, 0u, FF_BUILTIN_CLIP);
        const uint16_t pvTy = b.addSharedStruct(kSharedTypeSlotPerVertex, TF_IS_BLOCK, f0, 3u,
                b.addString("gl_PerVertex"));
        GlobalRecord pvGr{};
        pvGr.storageClass = uint8_t(spv::StorageClass::Output);
        pvGr.valueTypeId = pvTy;
        pvGr.ptrTypeId = b.addPtrType(spv::StorageClass::Output, pvTy);
        const uint16_t pvG = b.addSharedGlobal(SGLOB_POSITION, pvGr);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreChainGlobal(pvG, 2u);
        b.exprConst(CONST_I2); b.exprConst(CONST_I0);
        b.exprConst(CONST_F1);
        b.endBlock();
        b.addEntry(2u, 0u, 0u, b.addFunc(rootB), b.addIfaceSlice({ pvG }), 1u, FEAT_NONE);
        expectSpvFail(b.finalize(), "perVertex_pruned_field2");
    }

    // Duplicate canonical non-aggregate types in SEC_TYPES MUST deduplicate cleanly in SPIR-V!
    {
        UirTestBuilder b;
        TypeRecord dupF{}; dupF.kind = uint8_t(TypeKind::Float); dupF.widthOrDim = 32u;
        const uint16_t f32Alias = b.addType(dupF);
        const uint16_t v4Alias = b.addVectorType(f32Alias, 4u);
        const uint16_t m4Alias = b.addMatrixType(v4Alias, 4u, 4u);
        const uint16_t lv0 = b.addLocalVar(f32Alias);
        const uint16_t lv1 = b.addLocalVar(m4Alias);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, v4Alias, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreLocal(lv0); b.exprConst(CONST_F1);
        b.stmtStoreGlobal(outC);
        b.exprBinary(BOP_MAT_TIMES_V); b.exprLoadLocal(lv1); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 2u), b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
    }
#endif

    // --- Part C: Duplicate ifaceGlobals deduplication across SPIR-V Vulkan 1.1, GLSL, and MSL ---
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE,
                "outC");
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        // List outC TWICE in ifaceGlobals!
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outC, outC }), 2u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirvVk11(spv, diag)) << diag;
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
            const size_t firstDecl = glsl.find("out vec4 outC;");
            ASSERT_NE(firstDecl, std::string::npos);
            EXPECT_EQ(glsl.find("out vec4 outC;", firstDecl + 1u), std::string::npos);
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            const size_t firstDecl = msl.find("float4 outC [[color(0)]];");
            ASSERT_NE(firstDecl, std::string::npos);
            EXPECT_EQ(msl.find("float4 outC [[color(0)]];", firstDecl + 1u), std::string::npos);
        }
#endif
    }
}

TEST(FilairTest, adv_ExtendedOpcodesAndRowMajorCoverage) {
    UirTestBuilder b;
    // >1-hop UBO matrix array (mat4[2][2]) + SSBO direct mat4 + RuntimeArray mat4 (all row_major)
    const uint16_t matArr1 = b.addArrayTypeInline(TYPE_MAT4X4, CONST_U2, 64u);
    const uint16_t matArr2 = b.addArrayTypeInline(matArr1, CONST_U2, 128u);
    const uint16_t uF0 = b.addField(matArr2, 0u, 16u, FF_NONE); // row_major (no FF_COL_MAJOR)!
    const uint16_t uNm = b.addString("RowUbo");
    const uint16_t uTy = b.addStructType(TF_IS_BLOCK, uF0, 1u, uNm);
    const uint16_t uG = b.addSetBndGlobal(spv::StorageClass::Uniform, uTy, 0u, 0u, "rowUbo");

    const uint16_t matRarr = b.addRuntimeArrayType(TYPE_MAT4X4, 64u);
    const uint16_t sF0 = b.addField(TYPE_MAT4X4, 0u, 16u, FF_NONE);
    b.addField(matRarr, 64u, 16u, FF_NONE);
    const uint16_t sNm = b.addString("RowSsbo");
    const uint16_t sTy = b.addStructType(TF_IS_BLOCK | TF_STD430, sF0, 2u, sNm);
    const uint16_t sG = b.addSetBndGlobal(spv::StorageClass::StorageBuffer, sTy, 0u, 1u, "rowSsbo");

    const uint16_t inV4 = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC4, 0u, GF_NONE, "inV4");
    const uint16_t inI = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 1u, GF_FLAT, "inI");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");

    const uint32_t rootB = b.beginBlock();
    // BOP_FMOD, BOP_FREM, BOP_OUTER_PROD, BOP_SHR_LOG, BOP_SHR_ARITH
    b.stmtLet(); // dist 6: fmod + frem
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FMOD); b.exprLoadGlobal(inV4); b.exprConst(CONST_VEC4_1);
    b.exprBinary(BOP_FREM); b.exprLoadGlobal(inV4); b.exprConst(CONST_VEC4_1);
    b.stmtLet(); // dist 5: outerProduct(vec4, vec4) -> mat4
    b.exprBinary(BOP_OUTER_PROD, PrecisionClass::High32, TYPE_MAT4X4);
    b.exprLoadGlobal(inV4); b.exprLoadGlobal(inV4);
    b.stmtLet(); // dist 4: shr_log + shr_arith
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_INT);
    b.exprBinary(BOP_SHR_LOGICAL, PrecisionClass::High32, TYPE_INT);
    b.exprLoadGlobal(inI); b.exprConst(CONST_I1);
    b.exprBinary(BOP_SHR_ARITH, PrecisionClass::High32, TYPE_INT);
    b.exprLoadGlobal(inI); b.exprConst(CONST_I1);
    // EOP_PACK_UNORM4X8, EOP_UNPACK_U4X8, EOP_PACK_SNORM4X8, EOP_UNPACK_S4X8
    b.stmtLet(); // dist 3
    b.exprBinary(BOP_FADD);
    b.exprExtInst(EOP_UNPACK_U4X8); b.exprExtInst(EOP_PACK_UNORM4X8); b.exprLoadGlobal(inV4);
    b.exprExtInst(EOP_UNPACK_S4X8); b.exprExtInst(EOP_PACK_SNORM4X8); b.exprLoadGlobal(inV4);
    // EOP_RADIANS, EOP_DEGREES, EOP_LDEXP
    b.stmtLet(); // dist 2
    b.exprExtInst(EOP_LDEXP);
    b.exprExtInst(EOP_DEGREES); b.exprExtInst(EOP_RADIANS); b.exprLoadGlobal(inV4);
    b.exprConstruct(TYPE_IVEC4, 4u);
    b.exprLocalLet(1u); b.exprConst(CONST_I0); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
    // Load UBO 2-hop mat4[2][2] & SSBO direct + RuntimeArray mat4
    b.stmtLet(); // dist 1
    b.exprBinary(BOP_MAT_TIMES_V);
    b.exprLoadChainGlobal(uG, 3u); b.exprConst(CONST_I0); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
    b.exprLocalLet(0u);
    b.stmtLet(); // dist 0
    b.exprBinary(BOP_MAT_TIMES_V);
    b.exprLoadChainGlobal(sG, 2u); b.exprConst(CONST_I1); b.exprConst(CONST_I0);
    b.exprBinary(BOP_MAT_TIMES_V);
    b.exprLoadChainGlobal(sG, 1u); b.exprConst(CONST_I0);
    b.exprLocalLet(0u);

    b.stmtStoreGlobal(outC);
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD); b.exprLocalLet(6u); b.exprLocalLet(3u);
    b.exprBinary(BOP_FADD); b.exprLocalLet(1u); b.exprLocalLet(0u);
    b.endBlock();

    const uint8_t prof = b.addMslProfile({
        { 0u, 0u, 0x03u, 0u, b.addString("rowUbo"), uNm },
        { 0u, 1u, 0x03u, 1u, b.addString("rowSsbo"), sNm },
    });
    b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ uG, sG, inV4, inI, outC }), 5u,
            FEAT_NONE, 0xFFFFu, prof);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_GLSL)
    {
        RehydrateOptions gOpts{};
        gOpts.es310 = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, gOpts, glsl));
        // All 3 row_major fields (UBO 2-hop mat4[2][2], SSBO mat4, SSBO mat4[]) MUST carry layout(row_major)
        EXPECT_NE(glsl.find("layout(row_major) mat4 _f0[2][2];"), std::string::npos);
        EXPECT_NE(glsl.find("layout(row_major) mat4 _f0;"), std::string::npos);
        EXPECT_NE(glsl.find("layout(row_major) mat4 _f1[];"), std::string::npos);
        EXPECT_NE(glsl.find("outerProduct("), std::string::npos);
        EXPECT_NE(glsl.find("packUnorm4x8("), std::string::npos);
        EXPECT_NE(glsl.find("unpackSnorm4x8("), std::string::npos);
        EXPECT_NE(glsl.find("radians("), std::string::npos);
        EXPECT_NE(glsl.find("degrees("), std::string::npos);
        EXPECT_NE(glsl.find("ldexp("), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("fmod("), std::string::npos);
        EXPECT_NE(msl.find("pack_float_to_unorm4x8("), std::string::npos);
        EXPECT_NE(msl.find("ldexp("), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_TRUE(info.hasOpcode(spv::Op::OpFMod));
        EXPECT_TRUE(info.hasOpcode(spv::Op::OpFRem));
        EXPECT_TRUE(info.hasOpcode(spv::Op::OpOuterProduct));
        EXPECT_TRUE(info.hasOpcode(spv::Op::OpShiftRightLogical));
        EXPECT_TRUE(info.hasOpcode(spv::Op::OpShiftRightArithmetic));
    }
#endif
}

TEST(FilairTest, adv_MslScalarShort16SmodNarrowing) {
    // Regression test for C++14/Metal scalar short integral promotion in inline BOP_SMOD:
    // short + short and -short promote to int, so select(short(0), B, ...) requires explicit
    // short(...) narrowing on both A and B when resIs16 && dim == 1.
    UirTestBuilder b;
    const uint16_t inA = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 0u,
            GF_FLAT | GF_RELAXED, "inA", PrecisionClass::RelaxedHalf16);
    const uint16_t inB = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 1u,
            GF_FLAT | GF_RELAXED, "inB", PrecisionClass::RelaxedHalf16);
    const uint16_t outI = b.addIoGlobal(spv::StorageClass::Output, TYPE_INT, 0u,
            GF_RELAXED, "outI", PrecisionClass::RelaxedHalf16);

    const uint32_t rootB = b.beginBlock();
    b.stmtLet(); // dist 2: BOP_SMOD(inA, BOP_IADD(inA, inB))
    b.exprBinary(BOP_SMOD, PrecisionClass::RelaxedHalf16, TYPE_INT);
    b.exprLoadGlobal(inA, PrecisionClass::RelaxedHalf16);
    b.exprBinary(BOP_IADD, PrecisionClass::RelaxedHalf16, TYPE_INT);
    b.exprLoadGlobal(inA, PrecisionClass::RelaxedHalf16);
    b.exprLoadGlobal(inB, PrecisionClass::RelaxedHalf16);

    b.stmtLet(); // dist 1: BOP_SMOD(inA, UOP_SNEGATE(inB))
    b.exprBinary(BOP_SMOD, PrecisionClass::RelaxedHalf16, TYPE_INT);
    b.exprLoadGlobal(inA, PrecisionClass::RelaxedHalf16);
    b.exprUnary(UOP_SNEGATE, PrecisionClass::RelaxedHalf16, TYPE_INT);
    b.exprLoadGlobal(inB, PrecisionClass::RelaxedHalf16);

    b.stmtLet(); // dist 0: BOP_SMOD(BOP_IADD(inA, inB), inB) (compound dividend A)
    b.exprBinary(BOP_SMOD, PrecisionClass::RelaxedHalf16, TYPE_INT);
    b.exprBinary(BOP_IADD, PrecisionClass::RelaxedHalf16, TYPE_INT);
    b.exprLoadGlobal(inA, PrecisionClass::RelaxedHalf16);
    b.exprLoadGlobal(inB, PrecisionClass::RelaxedHalf16);
    b.exprLoadGlobal(inB, PrecisionClass::RelaxedHalf16);

    b.stmtStoreGlobal(outI);
    b.exprBinary(BOP_IADD, PrecisionClass::RelaxedHalf16, TYPE_INT);
    b.exprBinary(BOP_IADD, PrecisionClass::RelaxedHalf16, TYPE_INT);
    b.exprLocalLet(2u);
    b.exprLocalLet(1u);
    b.exprLocalLet(0u);
    b.endBlock();

    b.addEntry(1u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ inA, inB, outI }), 3u,
            FEAT_USES_SMOD);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("select(short(0), short(in.inA + in.inB),"), std::string::npos);
        EXPECT_NE(msl.find("(short(in.inA)) % short(in.inA + in.inB)"), std::string::npos);
        EXPECT_NE(msl.find("select(short(0), short(-in.inB),"), std::string::npos);
        EXPECT_NE(msl.find("(short(in.inA)) % short(-in.inB)"), std::string::npos);
        EXPECT_NE(msl.find("(short(in.inA + in.inB)) % short(in.inB)"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        EXPECT_NE(glsl.find("_filair_smod("), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        EXPECT_TRUE(inspectSpirv(spv).hasOpcode(spv::Op::OpSMod));
    }
#endif
}

TEST(FilairTest, adv_NativeSpecArrayExtract) {
    // Regression test for BUG-R2-P1-01: inferExprTypeAndPrec must forward InferBudget::isSpecConst
    // to stepCompositeLitIndex so valid SpecConstMode::NATIVE ExprExtract(lit >= defaultVal)
    // succeeds in MSL (both via StmtLet and via direct StmtStoreGlobal) while preserving bounds
    // checks in FOLD_AND_PRUNE and in GLSL (concrete array decls).
    for (int form = 0; form < 2; ++form) {
        UirTestBuilder b;
        const uint16_t scLen = b.addSpecScalar(TYPE_UINT, 7u, 1u);
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, scLen, 0u, TF_SPEC_CONST_SIZED);
        const uint16_t lvArr = b.addLocalVar(arrTy);
        const uint16_t outF = b.addIoGlobal(spv::StorageClass::Output, TYPE_FLOAT, 0u, GF_NONE,
                "outF");

        const uint32_t thenB = b.beginBlock();
        if (form == 0) {
            b.stmtLet();
            b.exprExtract({ 2u });
            b.exprLoadLocal(lvArr);
            b.stmtStoreGlobal(outF);
            b.exprLocalLet(0u);
        } else {
            b.stmtStoreGlobal(outF);
            b.exprExtract({ 2u });
            b.exprLoadLocal(lvArr);
        }
        b.endBlock();

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outF);
        b.exprConst(CONST_F0);
        b.stmtIfElse(thenB + 1u, 0u);
        b.exprBinary(BOP_UGT);
        b.exprConst(scLen);
        b.exprConst(CONST_U2);
        b.endBlock();

        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ outF }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        (void)pkg;

        RehydrateOptions nativeOpts{};
        nativeOpts.specMode = SpecConstMode::NATIVE;
        (void)nativeOpts;

#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, nativeOpts, spv)) << "form=" << form;
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, nativeOpts, msl)) << "form=" << form;
            EXPECT_NE(msl.find("_l0[2]"), std::string::npos) << msl;
            EXPECT_NE(msl.find("SPIRV_CROSS_CONSTANT_ID_7"), std::string::npos) << msl;
            // FOLD_AND_PRUNE (concrete length 1) must still reject OOB lit 2.
            std::string foldMsl = "X";
            EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, foldMsl)) << "form=" << form;
            EXPECT_TRUE(foldMsl.empty());
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            // GLSL emits concrete array decls float _l0[evalWords[scLen]], so lit 2 >= 1 rejects.
            std::string glsl = "X";
            EXPECT_FALSE(rehydrateGlsl(pkg, 0u, nativeOpts, glsl)) << "form=" << form;
            EXPECT_TRUE(glsl.empty());
        }
#endif
    }
}

TEST(FilairTest, adv_CanonicalAliasVectorSwizzle) {
    // Regression test for BUG-R2-P1-02: ExprSwizzle on stored canonical 32-bit vector aliases
    // (f32Alias -> v4Alias) must canonicalize elemTy before isVectorScalarType / makeVectorType.
    UirTestBuilder b;
    TypeRecord dupF{};
    dupF.kind = uint8_t(TypeKind::Float);
    dupF.widthOrDim = 32u;
    const uint16_t f32Alias = b.addType(dupF);
    const uint16_t v4Alias = b.addVectorType(f32Alias, 4u);
    const uint16_t inV = b.addIoGlobal(spv::StorageClass::Input, v4Alias, 0u, GF_NONE, "inV");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, v4Alias, 0u, GF_NONE, "outC");

    const uint32_t rootB = b.beginBlock();
    b.stmtLet(); // dist 2: 4-component swizzle on v4Alias
    b.exprSwizzleSame({ 3u, 2u, 1u, 0u });
    b.exprLoadGlobal(inV);
    b.stmtLet(); // dist 1: 2-component swizzle on v4Alias
    b.exprSwizzleSame({ 1u, 0u });
    b.exprLocalLet(0u);
    b.stmtLet(); // dist 0: 1-component swizzle (scalar extract -> f32Alias)
    b.exprSwizzleSame({ 3u });
    b.exprLoadGlobal(inV);
    b.stmtStoreGlobal(outC);
    b.exprConstruct(v4Alias, 3u);
    b.exprLocalLet(1u);
    b.exprLocalLet(0u);
    b.exprConst(CONST_F1);
    b.endBlock();

    b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ inV, outC }), 2u);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    (void)pkg;

#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        EXPECT_TRUE(inspectSpirv(spv).hasOpcode(spv::Op::OpVectorShuffle));
    }
#endif
#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        EXPECT_NE(glsl.find(".wzyx"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find(".wzyx"), std::string::npos);
    }
#endif
}

TEST(FilairTest, adv_SpirvValidationClusterRejectsInvalidIr) {
    // Regression test for BUG-R2-P1-03: non-scalar SpecOp rejected by parse(), plus SPIR-V 1.3
    // validation guards for ExprSelect, *ExplicitLod mask==0, invalid global StorageClass,
    // non-bool StmtIfElse, non-int StmtSwitch, zero-arity vector ExprConstruct, and PushConstant
    // pruned OpMemberName bounds.

    // 1. Non-scalar ConstKind::SpecOp (TYPE_VEC4 and Struct) must be rejected at parse()
    {
        UirTestBuilder b;
        b.addSpecOp(TYPE_VEC4, spv::Op::OpIAdd, { CONST_I1, CONST_I2 });
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
    {
        UirTestBuilder b;
        const uint16_t f0 = b.addField(TYPE_FLOAT, 0u);
        const uint16_t stTy = b.addStructType(0u, f0, 1u, b.addString("S"));
        b.addSpecOp(stTy, spv::Op::OpIAdd, { CONST_I1, CONST_I2 });
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }

#if defined(FILAIR_ENABLE_SPIRV)
    auto expectSpvFail = [](const BuiltPackage& bp, const char* label) {
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << label;
        std::vector<uint32_t> spv(1u, 1u);
        EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, spv)) << label;
        EXPECT_TRUE(spv.empty()) << label;
    };

    // 2. ExprSelect: bvec2 cond on scalar int result, and ivec4 (non-bool) cond on ivec4 result
    {
        UirTestBuilder b;
        const uint16_t inV2 = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u);
        const uint16_t outI = b.addIoGlobal(spv::StorageClass::Output, TYPE_INT, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outI);
        b.exprSelect(TYPE_INT);
        b.exprBinary(BOP_FORD_LT); b.exprLoadGlobal(inV2); b.exprConst(CONST_VEC2_1);
        b.exprConst(CONST_I0); b.exprConst(CONST_I1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ inV2, outI }), 2u);
        expectSpvFail(b.finalize(), "select_bvec2_scalarInt");
    }
    {
        UirTestBuilder b;
        const uint16_t inI4 = b.addIoGlobal(spv::StorageClass::Input, TYPE_IVEC4, 0u, GF_FLAT);
        const uint16_t outI4 = b.addIoGlobal(spv::StorageClass::Output, TYPE_IVEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outI4);
        b.exprSelect(TYPE_IVEC4);
        b.exprLoadGlobal(inI4);
        b.exprLoadGlobal(inI4);
        b.exprLoadGlobal(inI4);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ inI4, outI4 }), 2u);
        expectSpvFail(b.finalize(), "select_ivec4_nonBoolCond");
    }

    // 3. ExprTexOp OpImageSampleExplicitLod with mask == 0 (no Lod/Grad)
    {
        UirTestBuilder b;
        const uint16_t texG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_2D, 1u, 0u, "t2d");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleExplicitLod, 0u, texG, TYPE_IMG_2D, 0u);
        b.exprConst(CONST_VEC2_0);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ texG, outC }), 2u);
        expectSpvFail(b.finalize(), "explicitLod_mask0");
    }

    // 4. Invalid global storageClass: 99 and Function(7)
    for (uint8_t badSc : { uint8_t(99u), uint8_t(spv::StorageClass::Function) }) {
        UirTestBuilder b;
        GlobalRecord badGr{};
        badGr.storageClass = badSc;
        badGr.valueTypeId = TYPE_VEC4;
        badGr.ptrTypeId = b.addPtrType(spv::StorageClass(badSc), TYPE_VEC4);
        const uint16_t badG = b.addGlobal(badGr);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ badG, outC }), 2u);
        expectSpvFail(b.finalize(), badSc == 99u ? "global_sc99" : "global_scFunction");
    }

    // 5. StmtIfElse with non-Bool (Float) condition
    {
        UirTestBuilder b;
        const uint16_t inF = b.addIoGlobal(spv::StorageClass::Input, TYPE_FLOAT, 0u);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t thenB = b.beginBlock();
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint32_t rootB = b.beginBlock();
        b.stmtIfElse(thenB + 1u, 0u);
        b.exprLoadGlobal(inF);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ inF, outC }), 2u);
        expectSpvFail(b.finalize(), "ifelse_floatCond");
    }

    // 6. StmtSwitch with non-Int (Float) selector
    {
        UirTestBuilder b;
        const uint16_t inF = b.addIoGlobal(spv::StorageClass::Input, TYPE_FLOAT, 0u);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t defB = b.beginBlock();
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint32_t rootB = b.beginBlock();
        b.stmtSwitch(defB + 1u, {});
        b.exprLoadGlobal(inF);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ inF, outC }), 2u);
        expectSpvFail(b.finalize(), "switch_floatSel");
    }

    // 7. ExprConstruct arity == 0 on TYPE_VEC4 must fail (empty Struct arity == 0 still succeeds)
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprConstruct(TYPE_VEC4, 0u);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outC }), 1u);
        expectSpvFail(b.finalize(), "construct_vec4_arity0");
    }

    // 8. PushConstant on a pruned gl_PerVertex struct must bound OpMemberName to emitted fields
    {
        UirTestBuilder b;
        const uint16_t arrF2 = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 0u);
        const uint16_t f0 = b.addField(TYPE_VEC4, 0u, b.addString("pos"), FF_BUILTIN_POS);
        b.addField(arrF2, 16u, b.addString("clip"), FF_BUILTIN_CLIP);
        const uint16_t badPcTy = b.addStructType(TF_IS_BLOCK, f0, 2u, b.addString("BadPc"));
        GlobalRecord pcGr{};
        pcGr.storageClass = uint8_t(spv::StorageClass::PushConstant);
        pcGr.valueTypeId = badPcTy;
        pcGr.ptrTypeId = b.addPtrType(spv::StorageClass::PushConstant, badPcTy);
        pcGr.abiNameStrId = b.addString("pc");
        const uint16_t pcG = b.addGlobal(pcGr);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ pcG, outC }), 2u, FEAT_NONE);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection insp = inspectSpirv(spv);
        EXPECT_TRUE(insp.hasMemberName("pos"));
        EXPECT_FALSE(insp.hasMemberName("clip"));
    }
#endif
}

TEST(FilairTest, adv_SpirvLetStackBombPostFailureTrim) {
    // Regression test for BUG-R2-P1-04: 17 nested blocks x 31,000 StmtLet(ExprConst) grows
    // SpvScratch::letStack past 65,536 words (~4 MiB) before hitting kMaxStmtVisits; post-failure
    // resetEmptyVecs(true) must trim letStack back to minCap (512) while keeping warm 0-allocs.
#if defined(FILAIR_ENABLE_SPIRV)
    auto buildCleanLetShader = [](uint32_t numLets) {
        UirTestBuilder b;
        const uint16_t outF = b.addIoGlobal(spv::StorageClass::Output, TYPE_FLOAT, 0u);
        const uint32_t rootB = b.beginBlock();
        for (uint32_t i = 0u; i < numLets; ++i) {
            b.stmtLet();
            b.exprConst(CONST_F1);
        }
        b.stmtStoreGlobal(outF);
        b.exprConst(CONST_F1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outF }), 1u);
        return b.finalize();
    };

    const BuiltPackage bpMin = buildCleanLetShader(1u);
    const BuiltPackage bpMed = buildCleanLetShader(600u); // 1,200 uint32_t > 512 minCap
    UirPackageView pkgMin;
    UirPackageView pkgMed;
    ASSERT_TRUE(bpMin.parseInto(pkgMin));
    ASSERT_TRUE(bpMed.parseInto(pkgMed));

    // Build 17 nested StmtIfElse(CONST_TRUE) blocks, each pushing 31,000 StmtLet(CONST_F1)
    UirTestBuilder bombB;
    const uint16_t outF = bombB.addIoGlobal(spv::StorageClass::Output, TYPE_FLOAT, 0u);
    uint32_t nextB = 0u;
    for (uint32_t lvl = 0u; lvl < 17u; ++lvl) {
        const uint32_t curB = bombB.beginBlock();
        for (uint32_t k = 0u; k < 31000u; ++k) {
            bombB.stmtLet();
            bombB.exprConst(CONST_F1);
        }
        if (lvl > 0u) {
            bombB.stmtIfElse(nextB + 1u, 0u);
            bombB.exprConst(CONST_TRUE);
        }
        nextB = bombB.endBlock();
        ASSERT_EQ(curB, nextB);
    }
    bombB.addEntry(2u, 1u, 0u, bombB.addFunc(nextB), bombB.addIfaceSlice({ outF }), 1u);
    const BuiltPackage bpBomb = bombB.finalize();
    UirPackageView pkgBomb;
    ASSERT_TRUE(bpBomb.parseInto(pkgBomb));

    std::vector<uint32_t> spv;
    spv.reserve(4096u);
    ASSERT_TRUE(rehydrateSpirv(pkgMin, 0u, {}, spv));

    std::vector<uint32_t> bombSpv;
    EXPECT_FALSE(rehydrateSpirv(pkgBomb, 0u, {}, bombSpv));
    EXPECT_TRUE(bombSpv.empty());

    // Non-vacuous proof that letStack was trimmed below 1,200 words (not left at ~1M words):
    // a 600-let shader (1,200 uint32_t > 512 minCap) must allocate to grow letStack once,
    // and then a second call must achieve 0 warm allocations.
    uint64_t postTrimGrowAllocs = 0u;
    {
        ScopedAllocTracker tracker;
        ASSERT_TRUE(rehydrateSpirv(pkgMed, 0u, {}, spv));
        postTrimGrowAllocs = tracker.stop();
    }
    EXPECT_GE(postTrimGrowAllocs, 1u);

    uint64_t warmAllocsMed = 0u;
    {
        ScopedAllocTracker tracker;
        ASSERT_TRUE(rehydrateSpirv(pkgMed, 0u, {}, spv));
        warmAllocsMed = tracker.stop();
    }
    EXPECT_EQ(warmAllocsMed, 0u);

    uint64_t warmAllocsMin = 0u;
    {
        ScopedAllocTracker tracker;
        ASSERT_TRUE(rehydrateSpirv(pkgMin, 0u, {}, spv));
        warmAllocsMin = tracker.stop();
    }
    EXPECT_EQ(warmAllocsMin, 0u);
#endif
}

TEST(FilairTest, adv_MslNativeSpecOpArrayLenInStructs) {
    // Regression test for R2-MB-1 / R2-CG-1: MSL SpecConstMode::NATIVE 1-hop and 2-hop SpecOp
    // array lengths inside UBO and local structs (both with and without body reference to the
    // base spec const) must declare #ifndef SPIRV_CROSS_CONSTANT_ID_* and all transitive _sc_*
    // constants before struct declarations (never undeclared and never [[function_constant]]).
    for (int mode = 0; mode < 3; ++mode) {
        // mode 0 = A1a (1-hop UBO + local struct, base unused in body)
        // mode 1 = A1b (1-hop UBO, base also used in body)
        // mode 2 = A1c (2-hop chained SpecOp in UBO, base unused in body)
        UirTestBuilder b;
        const uint16_t sc0 = b.addSpecScalar(TYPE_UINT, 7u, 2u);
        const uint16_t sc1 = b.addSpecOp(TYPE_UINT, spv::Op::OpIAdd, { sc0, CONST_U1 });
        const uint16_t arrLenCid = (mode == 2)
                ? b.addSpecOp(TYPE_UINT, spv::Op::OpIAdd, { sc1, CONST_U1 }) : sc1;

        const uint16_t uboArrTy = b.addArrayTypeInline(TYPE_FLOAT, arrLenCid, 16u,
                TF_SPEC_CONST_SIZED);
        const uint16_t uboF0 = b.addField(uboArrTy, 0u);
        const uint16_t uboNm = b.addString("SpecArrUbo");
        const uint16_t uboTy = b.addStructType(TF_IS_BLOCK, uboF0, 1u, uboNm);
        const uint16_t uboG = b.addSetBndGlobal(spv::StorageClass::Uniform, uboTy, 0u, 0u, "u");

        uint16_t lvLocal = 0u;
        uint16_t localCount = 0u;
        if (mode == 0) {
            const uint16_t locArrTy = b.addArrayTypeInline(TYPE_FLOAT, arrLenCid, 0u,
                    TF_SPEC_CONST_SIZED);
            const uint16_t locF0 = b.addField(locArrTy, 0xFFFFu);
            const uint16_t locStTy = b.addStructType(0u, locF0, 1u, b.addString("LocalSpecArrS"));
            lvLocal = b.addLocalVar(locStTy);
            localCount = 1u;
        }
        const uint16_t outF = b.addIoGlobal(spv::StorageClass::Output, TYPE_FLOAT, 0u, GF_NONE,
                "outF");

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outF);
        if (mode == 0) {
            b.exprBinary(BOP_FADD);
            b.exprLoadChainGlobal(uboG, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
            b.exprLoadChainLocal(lvLocal, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
        } else if (mode == 1) {
            b.exprBinary(BOP_FADD);
            b.exprLoadChainGlobal(uboG, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
            b.exprUnary(UOP_CONV_U_TO_F, PrecisionClass::High32, TYPE_FLOAT);
            b.exprConst(sc0);
        } else {
            b.exprLoadChainGlobal(uboG, 2u); b.exprConst(CONST_I0); b.exprConst(CONST_I0);
        }
        b.endBlock();

        const uint8_t prof = b.addMslProfile({
            { 0u, 0u, 0x03u, 0u, b.addString("u"), uboNm },
        });
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, localCount),
                b.addIfaceSlice({ uboG, outF }), 2u, FEAT_NONE, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << "mode=" << mode;
        (void)pkg;

        RehydrateOptions nativeOpts{};
        nativeOpts.specMode = SpecConstMode::NATIVE;
        (void)nativeOpts;

#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, nativeOpts, msl)) << "mode=" << mode;
            const size_t macroPos = msl.find("#ifndef SPIRV_CROSS_CONSTANT_ID_7");
            const size_t sc0Pos = msl.find("constant uint _sc_32 = SPIRV_CROSS_CONSTANT_ID_7;");
            const size_t sc1Pos = msl.find("constant uint _sc_33 =");
            const size_t structPos = msl.find("struct alignas(16) SpecArrUbo");
            EXPECT_NE(macroPos, std::string::npos) << msl;
            EXPECT_NE(sc0Pos, std::string::npos) << msl;
            EXPECT_NE(sc1Pos, std::string::npos) << msl;
            EXPECT_NE(structPos, std::string::npos) << msl;
            EXPECT_EQ(msl.find("function_constant(7)"), std::string::npos) << msl;
            EXPECT_LT(macroPos, sc0Pos) << msl;
            EXPECT_LT(sc0Pos, sc1Pos) << msl;
            if (mode == 2) {
                const size_t sc2Pos = msl.find("constant uint _sc_34 =");
                EXPECT_NE(sc2Pos, std::string::npos) << msl;
                EXPECT_LT(sc1Pos, sc2Pos) << msl;
                EXPECT_LT(sc2Pos, structPos) << msl;
            } else {
                EXPECT_LT(sc1Pos, structPos) << msl;
            }
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, nativeOpts, spv)) << "mode=" << mode;
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, nativeOpts, glsl)) << "mode=" << mode;
        }
#endif
    }
}

TEST(FilairTest, adv_MslVectorShiftSignAndWidthCasts) {
    // Regression test for R2-MB-2 / R2-CG-2: MSL vector bitwise shifts (BOP_SHL, BOP_SHR_LOGICAL,
    // BOP_SHR_ARITH) must cast RHS via emitExprIntSign to match LHS signedness and width across
    // 32-bit/16-bit cross-sign and same-type sign-cast shifts.
    UirTestBuilder b;
    const uint16_t inU = b.addIoGlobal(spv::StorageClass::Input, TYPE_UVEC4, 0u, GF_FLAT, "inU");
    const uint16_t inI = b.addIoGlobal(spv::StorageClass::Input, TYPE_IVEC4, 1u, GF_FLAT, "inI");
    const uint16_t inUs = b.addIoGlobal(spv::StorageClass::Input, TYPE_UVEC4, 2u,
            GF_FLAT | GF_RELAXED, "inUs", PrecisionClass::RelaxedHalf16);
    const uint16_t inS = b.addIoGlobal(spv::StorageClass::Input, TYPE_IVEC4, 3u,
            GF_FLAT | GF_RELAXED, "inS", PrecisionClass::RelaxedHalf16);
    const uint16_t outU = b.addIoGlobal(spv::StorageClass::Output, TYPE_UVEC4, 0u, GF_NONE, "outU");
    const uint16_t outI = b.addIoGlobal(spv::StorageClass::Output, TYPE_IVEC4, 1u, GF_NONE, "outI");
    const uint16_t outUs = b.addIoGlobal(spv::StorageClass::Output, TYPE_UVEC4, 2u,
            GF_RELAXED, "outUs", PrecisionClass::RelaxedHalf16);
    const uint16_t outS = b.addIoGlobal(spv::StorageClass::Output, TYPE_IVEC4, 3u,
            GF_RELAXED, "outS", PrecisionClass::RelaxedHalf16);

    const uint32_t rootB = b.beginBlock();
    // 32-bit unsigned result shifts:
    //   shl(inU, inI) + shrl(inU, inI) + shrl(inI, inI)
    b.stmtStoreGlobal(outU);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_UVEC4);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_UVEC4);
    b.exprBinary(BOP_SHL, PrecisionClass::High32, TYPE_UVEC4);
    b.exprLoadGlobal(inU); b.exprLoadGlobal(inI);
    b.exprBinary(BOP_SHR_LOGICAL, PrecisionClass::High32, TYPE_UVEC4);
    b.exprLoadGlobal(inU); b.exprLoadGlobal(inI);
    b.exprBinary(BOP_SHR_LOGICAL, PrecisionClass::High32, TYPE_UVEC4);
    b.exprLoadGlobal(inI); b.exprLoadGlobal(inI);

    // 32-bit signed result shifts:
    //   shl(inI, inU) + shra(inI, inU) + shra(inU, inU)
    b.stmtStoreGlobal(outI);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_IVEC4);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_IVEC4);
    b.exprBinary(BOP_SHL, PrecisionClass::High32, TYPE_IVEC4);
    b.exprLoadGlobal(inI); b.exprLoadGlobal(inU);
    b.exprBinary(BOP_SHR_ARITH, PrecisionClass::High32, TYPE_IVEC4);
    b.exprLoadGlobal(inI); b.exprLoadGlobal(inU);
    b.exprBinary(BOP_SHR_ARITH, PrecisionClass::High32, TYPE_IVEC4);
    b.exprLoadGlobal(inU); b.exprLoadGlobal(inU);

    // 16-bit unsigned result shifts: shl(inUs, inS) + shrl(inUs, inS)
    b.stmtStoreGlobal(outUs);
    b.exprBinary(BOP_IADD, PrecisionClass::RelaxedHalf16, TYPE_UVEC4);
    b.exprBinary(BOP_SHL, PrecisionClass::RelaxedHalf16, TYPE_UVEC4);
    b.exprLoadGlobal(inUs, PrecisionClass::RelaxedHalf16);
    b.exprLoadGlobal(inS, PrecisionClass::RelaxedHalf16);
    b.exprBinary(BOP_SHR_LOGICAL, PrecisionClass::RelaxedHalf16, TYPE_UVEC4);
    b.exprLoadGlobal(inUs, PrecisionClass::RelaxedHalf16);
    b.exprLoadGlobal(inS, PrecisionClass::RelaxedHalf16);

    // 16-bit signed result shifts: shl(inS, inUs) + shra(inS, inUs)
    b.stmtStoreGlobal(outS);
    b.exprBinary(BOP_IADD, PrecisionClass::RelaxedHalf16, TYPE_IVEC4);
    b.exprBinary(BOP_SHL, PrecisionClass::RelaxedHalf16, TYPE_IVEC4);
    b.exprLoadGlobal(inS, PrecisionClass::RelaxedHalf16);
    b.exprLoadGlobal(inUs, PrecisionClass::RelaxedHalf16);
    b.exprBinary(BOP_SHR_ARITH, PrecisionClass::RelaxedHalf16, TYPE_IVEC4);
    b.exprLoadGlobal(inS, PrecisionClass::RelaxedHalf16);
    b.exprLoadGlobal(inUs, PrecisionClass::RelaxedHalf16);
    b.endBlock();

    b.addEntry(2u, 1u, 0u, b.addFunc(rootB),
            b.addIfaceSlice({ inU, inI, inUs, inS, outU, outI, outUs, outS }), 8u);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    (void)pkg;

#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("in.inU << uint4(in.inI)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("in.inU >> uint4(in.inI)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("uint4(in.inI) >> uint4(in.inI)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("in.inI << int4(in.inU)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("in.inI >> int4(in.inU)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("int4(in.inU) >> int4(in.inU)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("in.inUs << ushort4(in.inS)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("in.inUs >> ushort4(in.inS)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("in.inS << short4(in.inUs)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("in.inS >> short4(in.inUs)"), std::string::npos) << msl;
    }
#endif
#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        EXPECT_NE(glsl.find(">>"), std::string::npos);
        EXPECT_NE(glsl.find("<<"), std::string::npos);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
    }
#endif
}

TEST(FilairTest, adv_GlslSelfTrackedViewIndexAndQueryLevels) {
    // Regression test for R2-MB-3 / R2-CG-3: GLSL must self-track BuiltIn::ViewIndex (emitting
    // GL_OVR_multiview2 across all 4 profiles + num_views on vertex) and OpImageQueryLevels
    // (emitting GL_ARB_texture_query_levels on Desktop 410) even when entry.featureFlags==FEAT_NONE.

    // Part A: BuiltIn::ViewIndex with FEAT_NONE (Vertex + Fragment across ES300/ES310/Desk410/430)
    for (uint8_t stage : { uint8_t(0u), uint8_t(1u) }) {
        UirTestBuilder b;
        const uint16_t viewIdx = b.addBuiltInGlobal(SGLOB_VIEW_INDEX,
                spv::StorageClass::Input, TYPE_INT, spv::BuiltIn::ViewIndex);
        const uint16_t outG = (stage == 0u)
                ? b.addBuiltInGlobal(SGLOB_POSITION, spv::StorageClass::Output,
                        TYPE_VEC4, spv::BuiltIn::Position)
                : b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outG);
        b.exprConstruct(TYPE_VEC4, 4u);
        b.exprUnary(UOP_CONV_S_TO_F, PrecisionClass::High32, TYPE_FLOAT);
        b.exprLoadGlobal(viewIdx);
        b.exprConst(CONST_F0); b.exprConst(CONST_F0); b.exprConst(CONST_F1);
        b.endBlock();
        b.addEntry(1u, stage, 0u, b.addFunc(rootB), b.addIfaceSlice({ viewIdx, outG }), 2u,
                FEAT_NONE);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        (void)pkg;

#if defined(FILAIR_ENABLE_GLSL)
        struct GlslProfileCfg {
            bool forceDesktop;
            bool es310;
            const char* verLine;
        };
        const GlslProfileCfg configs[4] = {
            { false, false, "#version 300 es\n" },
            { false, true,  "#version 310 es\n" },
            { true,  false, "#version 410\n" },
            { true,  true,  "#version 430\n" },
        };
        for (const auto& cfg : configs) {
            RehydrateOptions opts{};
            opts.forceDesktopGlsl = cfg.forceDesktop;
            opts.es310 = cfg.es310;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_NE(glsl.find(cfg.verLine), std::string::npos) << glsl;
            EXPECT_NE(glsl.find("#extension GL_OVR_multiview2 : require"), std::string::npos)
                    << glsl;
            EXPECT_NE(glsl.find("gl_ViewID_OVR"), std::string::npos) << glsl;
            if (stage == 0u) {
                EXPECT_NE(glsl.find("layout(num_views = 2) in;"), std::string::npos) << glsl;
            } else {
                EXPECT_EQ(glsl.find("layout(num_views = 2) in;"), std::string::npos) << glsl;
            }
        }
        if (stage == 0u) {
            // The view count is a rehydration option, not baked into filair.
            RehydrateOptions opts{};
            opts.multiviewViewCount = 4u;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_NE(glsl.find("layout(num_views = 4) in;"), std::string::npos) << glsl;
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            EXPECT_TRUE(inspectSpirv(spv).hasCapability(spv::Capability::MultiView));
        }
#endif
    }

    // Part B: Desktop 410 OpImageQueryLevels with FEAT_NONE
    {
        UirTestBuilder b;
        const uint16_t texG = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_2D, 1u, 0u, "q2d");
        const uint16_t outU = b.addIoGlobal(spv::StorageClass::Output, TYPE_UINT, 0u, GF_NONE,
                "outU");
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outU);
        b.exprImageQuery(TYPE_UINT, spv::Op::OpImageQueryLevels, texG, TYPE_IMG_2D, 0u);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ texG, outU }), 2u, FEAT_NONE);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        (void)pkg;

#if defined(FILAIR_ENABLE_GLSL)
        {
            RehydrateOptions d410{};
            d410.forceDesktopGlsl = true;
            d410.es310 = false;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, d410, glsl));
            EXPECT_NE(glsl.find("#version 410\n"), std::string::npos) << glsl;
            EXPECT_NE(glsl.find("#extension GL_ARB_texture_query_levels : enable"),
                    std::string::npos) << glsl;
            EXPECT_NE(glsl.find("textureQueryLevels(q2d)"), std::string::npos) << glsl;
        }
        {
            RehydrateOptions d430{};
            d430.forceDesktopGlsl = true;
            d430.es310 = true;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, d430, glsl));
            EXPECT_NE(glsl.find("#version 430\n"), std::string::npos) << glsl;
            EXPECT_EQ(glsl.find("GL_ARB_texture_query_levels"), std::string::npos) << glsl;
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            EXPECT_TRUE(inspectSpirv(spv).hasCapability(spv::Capability::ImageQuery));
        }
#endif
    }
}

TEST(FilairTest, adv_SpirvPtrTypeCachePostFailureTrim) {
    // Regression test for BUG-R3-P1-01: a 65k-pointer package (H1_6MiB) that grows
    // SpvScratch::ptrTypeCache past 65,536 words (4 MiB slots + 2 MiB tmpSlots) before failing
    // must free ptrTypeCache on bailout (retainedBytes <= 512 KiB) while preserving 0 warm
    // heap allocations across steady-state & post-rehash() (Q5_flatMap300) shaders.
#if defined(FILAIR_ENABLE_SPIRV)
    // 1. Minimal warm-up shader
    const BuiltPackage bpMin = []() {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ outC }), 1u);
        return b.finalize();
    }();
    UirPackageView pkgMin;
    ASSERT_TRUE(bpMin.parseInto(pkgMin));

    // 2. H1_6MiB bomb: 260 empty structs, 65,100 distinct stored Pointer types, plus 510
    //    OpAccessChain keys (255 LocalVar + 255 Private) crossing 65,536 -> rehash(262144),
    //    followed by StmtBreak outside any loop -> clean failure & bailout trim.
    const BuiltPackage bpBomb = []() {
        UirTestBuilder b;
        std::vector<uint16_t> emptyStructs;
        emptyStructs.reserve(260u);
        for (uint32_t i = 0u; i < 260u; ++i) {
            emptyStructs.push_back(b.addStructType(0u, 0u, 0u));
        }
        const uint16_t firstField = b.addField(emptyStructs[0]);
        for (uint32_t i = 1u; i < 255u; ++i) {
            b.addField(emptyStructs[i]);
        }
        const uint16_t bigStruct = b.addStructType(0u, firstField, 255u);

        uint32_t ptrsAdded = 0u;
        for (uint32_t si = 0u; si < 260u && ptrsAdded < 65100u; ++si) {
            for (uint32_t sc = 0u; sc < 255u && ptrsAdded < 65100u; ++sc) {
                if (sc == uint32_t(spv::StorageClass::Private) ||
                        sc == uint32_t(spv::StorageClass::Function)) {
                    continue;
                }
                b.addPtrType(spv::StorageClass(sc), emptyStructs[si]);
                ++ptrsAdded;
            }
        }

        const uint16_t lvBig = b.addLocalVar(bigStruct);
        GlobalRecord privGr{};
        privGr.storageClass = uint8_t(spv::StorageClass::Private);
        privGr.valueTypeId = bigStruct;
        privGr.ptrTypeId = b.addPtrType(spv::StorageClass::Private, bigStruct);
        const uint16_t privG = b.addGlobal(privGr);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);

        std::vector<uint16_t> idxConsts(255u);
        for (uint32_t k = 0u; k < 255u; ++k) {
            idxConsts[k] = b.addConstScalar32(TYPE_INT, k);
        }

        const uint32_t rootB = b.beginBlock();
        for (uint32_t k = 0u; k < 255u; ++k) {
            b.stmtLet();
            b.exprLoadChainLocal(lvBig, 1u);
            b.exprConst(idxConsts[k]);
        }
        for (uint32_t k = 0u; k < 255u; ++k) {
            b.stmtLet();
            b.exprLoadChainGlobal(privG, 1u);
            b.exprConst(idxConsts[k]);
        }
        b.stmtBreak(); // Illegal outside loop -> deterministic bailout after 65,610 ptr keys
        b.endBlock();

        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u),
                b.addIfaceSlice({ privG, outC }), 2u);
        return b.finalize();
    }();
    UirPackageView pkgBomb;
    ASSERT_TRUE(bpBomb.parseInto(pkgBomb));

    // 3. Q5_flatMap300: valid SPIR-V 1.3 shader with 300 unused stored Pointer types + 1 local
    //    struct OpAccessChain triggering FlatU64Map::rehash() (128 -> 256 -> 512 -> 1024 slots).
    const BuiltPackage bpRehash300 = []() {
        UirTestBuilder b;
        const uint16_t f0 = b.addField(TYPE_FLOAT);
        const uint16_t stTy = b.addStructType(0u, f0, 1u);
        std::vector<uint16_t> dummyStructs;
        dummyStructs.reserve(300u);
        for (uint32_t i = 0u; i < 300u; ++i) {
            const uint16_t ds = b.addStructType(0u, 0u, 0u);
            dummyStructs.push_back(ds);
            b.addPtrType(spv::StorageClass::Uniform, ds);
        }
        const uint16_t lvSt = b.addLocalVar(stTy);
        const uint16_t outF = b.addIoGlobal(spv::StorageClass::Output, TYPE_FLOAT, 0u);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreChainLocal(lvSt, 1u);
        b.exprConst(CONST_I0);
        b.exprConst(CONST_F1);
        b.stmtStoreGlobal(outF);
        b.exprLoadChainLocal(lvSt, 1u);
        b.exprConst(CONST_I0);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ outF }), 1u);
        return b.finalize();
    }();
    UirPackageView pkgRehash300;
    ASSERT_TRUE(bpRehash300.parseInto(pkgRehash300));

    std::vector<uint32_t> spv;
    spv.reserve(4096u);
    ASSERT_TRUE(rehydrateSpirv(pkgMin, 0u, {}, spv));

    std::vector<uint32_t> bombSpv;
    uint64_t bombAllocs = 0u;
    uint64_t bombPeakBytes = 0u;
    uint64_t bombRetainedBytes = 0u;
    {
        ScopedByteTracker tracker;
        EXPECT_FALSE(rehydrateSpirv(pkgBomb, 0u, {}, bombSpv));
        tracker.stop(bombAllocs, bombPeakBytes, bombRetainedBytes);
    }
    EXPECT_TRUE(bombSpv.empty());
    // Non-vacuous proof: ptrTypeCache genuinely hit the 262,144-slot (4 MiB) rehash...
    EXPECT_GE(bombPeakBytes, 4u * 1024u * 1024u);
    // ...and post-failure trim released both slots (4 MiB) and tmpSlots (2 MiB) cleanly!
    EXPECT_LE(bombRetainedBytes, 512u * 1024u);

    // Non-vacuous proof that ptrTypeCache.slots was trimmed: Q5_flatMap300 must re-allocate &
    // rehash() on the first call, release stack-local tmpSlots immediately, and hit 0 warm
    // allocations on the second call.
    uint64_t regrowAllocs = 0u;
    uint64_t regrowPeakBytes = 0u;
    uint64_t regrowRetainedBytes = 0u;
    {
        ScopedByteTracker tracker;
        ASSERT_TRUE(rehydrateSpirv(pkgRehash300, 0u, {}, spv));
        tracker.stop(regrowAllocs, regrowPeakBytes, regrowRetainedBytes);
    }
    EXPECT_GE(regrowAllocs, 1u);
    EXPECT_LE(regrowRetainedBytes, 64u * 1024u);
    {
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
    }

    uint64_t warmAllocsRehash = 0u;
    {
        ScopedAllocTracker tracker;
        ASSERT_TRUE(rehydrateSpirv(pkgRehash300, 0u, {}, spv));
        warmAllocsRehash = tracker.stop();
    }
    EXPECT_EQ(warmAllocsRehash, 0u);

    uint64_t warmAllocsMin = 0u;
    {
        ScopedAllocTracker tracker;
        ASSERT_TRUE(rehydrateSpirv(pkgMin, 0u, {}, spv));
        warmAllocsMin = tracker.stop();
    }
    EXPECT_EQ(warmAllocsMin, 0u);
#endif
}

TEST(FilairTest, adv_SpirvSelfTrackedFragDepth) {
    // Regression test for BUG-R3-P1-02: a valid fragment shader writing BuiltIn::FragDepth with
    // entry.featureFlags == FEAT_NONE must self-track CAP_FRAG_DEPTH and emit
    // OpExecutionMode %main DepthReplacing so Vulkan 1.1 validation (VUID-FragDepth-04216) passes.
    UirTestBuilder b;
    const uint16_t fragDepthG = b.addBuiltInGlobal(SGLOB_FRAG_DEPTH,
            spv::StorageClass::Output, TYPE_FLOAT, spv::BuiltIn::FragDepth);
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");
    const uint32_t rootB = b.beginBlock();
    b.stmtStoreGlobal(fragDepthG);
    b.exprConst(CONST_F0P5);
    b.stmtStoreGlobal(outC);
    b.exprConst(CONST_VEC4_1);
    b.endBlock();
    b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ fragDepthG, outC }), 2u, FEAT_NONE);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    (void)pkg;

#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        EXPECT_TRUE(validateSpirvVk11(spv, diag)) << diag;
        const SpirvInspection insp = inspectSpirv(spv);
        EXPECT_TRUE(insp.hasExecutionMode(spv::ExecutionMode::OriginUpperLeft));
        EXPECT_TRUE(insp.hasExecutionMode(spv::ExecutionMode::DepthReplacing));
    }
#endif
#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        EXPECT_NE(glsl.find("gl_FragDepth = 0.5;"), std::string::npos) << glsl;
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("[[depth(any)]]"), std::string::npos) << msl;
    }
#endif
}

TEST(FilairTest, adv_GlslViewIndexIntUsage) {
    // Regression test for R3-P2-MB-1 / R3-P2-CG-1: GLSL BuiltIn::ViewIndex must emit
    // int(gl_ViewID_OVR) (matching universal_shader_ir_design.md & UirToMsl) so binding it to an
    // int StmtLet / StmtStoreLocal and indexing a UBO array compiles cleanly across all 4 profiles.
    for (uint8_t stage : { uint8_t(0u), uint8_t(1u) }) {
        UirTestBuilder b;
        const uint16_t viewFlags = (stage == 1u) ? GF_FLAT : GF_NONE;
        const uint16_t viewIdx = b.addBuiltInGlobal(SGLOB_VIEW_INDEX,
                spv::StorageClass::Input, TYPE_INT, spv::BuiltIn::ViewIndex, viewFlags);
        const uint16_t matArrTy = b.addArrayTypeInline(TYPE_MAT4X4, CONST_U2, 64u);
        const uint16_t uboF0 = b.addField(matArrTy, 0u, 16u, FF_COL_MAJOR);
        const uint16_t uboNm = b.addString("FrameUniforms");
        const uint16_t uboTy = b.addStructType(TF_IS_BLOCK, uboF0, 1u, uboNm);
        const uint16_t uboG = b.addSetBndGlobal(spv::StorageClass::Uniform, uboTy, 0u, 0u,
                "frameUniforms");
        const uint16_t outG = (stage == 0u)
                ? b.addBuiltInGlobal(SGLOB_POSITION, spv::StorageClass::Output,
                        TYPE_VEC4, spv::BuiltIn::Position)
                : b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");
        const uint16_t lvInt = b.addLocalVar(TYPE_INT);

        const uint32_t rootB = b.beginBlock();
        b.stmtLet();
        b.exprLoadGlobal(viewIdx);
        b.stmtStoreLocal(lvInt);
        b.exprLocalLet(0u);
        b.stmtStoreGlobal(outG);
        b.exprBinary(BOP_MAT_TIMES_V);
        b.exprLoadChainGlobal(uboG, 2u);
        b.exprConst(CONST_I0);
        b.exprLoadLocal(lvInt);
        b.exprConst(CONST_VEC4_1);
        b.endBlock();

        const uint8_t prof = b.addMslProfile({
            { 0u, 0u, 0x03u, 0u, b.addString("frameUniforms"), uboNm },
        });
        b.addEntry(1u, stage, 0u, b.addFunc(rootB, 0u, 1u),
                b.addIfaceSlice({ viewIdx, uboG, outG }), 3u, FEAT_NONE, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << "stage=" << int(stage);
        (void)pkg;

#if defined(FILAIR_ENABLE_GLSL)
        struct GlslProfileCfg {
            bool forceDesktop;
            bool es310;
            const char* verLine;
        };
        const GlslProfileCfg configs[4] = {
            { false, false, "#version 300 es\n" },
            { false, true,  "#version 310 es\n" },
            { true,  false, "#version 410\n" },
            { true,  true,  "#version 430\n" },
        };
        for (const auto& cfg : configs) {
            RehydrateOptions opts{};
            opts.forceDesktopGlsl = cfg.forceDesktop;
            opts.es310 = cfg.es310;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_NE(glsl.find(cfg.verLine), std::string::npos) << glsl;
            EXPECT_NE(glsl.find("#extension GL_OVR_multiview2 : require"), std::string::npos)
                    << glsl;
            EXPECT_NE(glsl.find("int(gl_ViewID_OVR)"), std::string::npos) << glsl;
            EXPECT_EQ(glsl.find("= gl_ViewID_OVR;"), std::string::npos) << glsl;
            if (stage == 0u) {
                EXPECT_NE(glsl.find("layout(num_views = 2) in;"), std::string::npos) << glsl;
            } else {
                EXPECT_EQ(glsl.find("layout(num_views = 2) in;"), std::string::npos) << glsl;
            }
        }
        if (stage == 0u) {
            // The view count is a rehydration option, not baked into filair.
            RehydrateOptions opts{};
            opts.multiviewViewCount = 4u;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_NE(glsl.find("layout(num_views = 4) in;"), std::string::npos) << glsl;
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            EXPECT_TRUE(validateSpirvVk11(spv, diag)) << diag;
            EXPECT_TRUE(inspectSpirv(spv).hasCapability(spv::Capability::MultiView));
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_NE(msl.find("int(gl_ViewIndex)"), std::string::npos) << msl;
        }
#endif
    }
}

TEST(FilairTest, adv_MslNativeMatCx2SpecArray) {
    // Regression test for R3-P2-MB-2 / R3-P2-CG-2: MSL SpecConstMode::NATIVE std140 UBO arrays of
    // mat2x2/mat3x2/mat4x2 with SpecScalar and SpecOp lengths must emit _sc_<cid> in the struct
    // field declaration matching spvUnpackStd140MatArray, while non-spec literal arrays (including
    // literal length > pkg.constCount()) emit concrete literal lengths with 0 OOB reads.
    struct MatCase {
        uint16_t matTy;
        uint32_t cols;
        const char* mslMatName;
    };
    const MatCase cases[3] = {
        { TYPE_MAT2X2, 2u, "float2x2" },
        { TYPE_MAT3X2, 3u, "float3x2" },
        { TYPE_MAT4X2, 4u, "float4x2" },
    };

    // Part A: SpecScalar & SpecOp matCx2 UBO arrays in NATIVE and FOLD_AND_PRUNE modes
    for (const MatCase& mc : cases) {
        for (bool useSpecOp : { false, true }) {
            UirTestBuilder b;
            const uint16_t sc0 = b.addSpecScalar(TYPE_UINT, 7u, 2u);
            const uint16_t lenCid = useSpecOp
                    ? b.addSpecOp(TYPE_UINT, spv::Op::OpIAdd, { sc0, CONST_U1 }) : sc0;
            const uint16_t arrTy = b.addArrayTypeInline(mc.matTy, lenCid, mc.cols * 16u,
                    TF_SPEC_CONST_SIZED);
            const uint16_t f0 = b.addField(arrTy, 0u, 16u, FF_COL_MAJOR);
            const uint16_t uboNm = b.addString("MatArrUbo");
            const uint16_t uboTy = b.addStructType(TF_IS_BLOCK, f0, 1u, uboNm);
            const uint16_t uboG = b.addSetBndGlobal(spv::StorageClass::Uniform, uboTy, 0u, 0u, "u");
            const uint16_t outV = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC2, 0u, GF_NONE,
                    "outV");

            const uint32_t rootB = b.beginBlock();
            b.stmtLet();
            b.exprLoadChainGlobal(uboG, 1u);
            b.exprConst(CONST_I0);
            b.stmtStoreGlobal(outV);
            b.exprExtract({ 0u, 0u });
            b.exprLocalLet(0u);
            b.endBlock();

            const uint8_t prof = b.addMslProfile({
                { 0u, 0u, 0x03u, 0u, b.addString("u"), uboNm },
            });
            b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ uboG, outV }), 2u,
                    FEAT_NONE, 0xFFFFu, prof);
            const BuiltPackage bp = b.finalize();
            UirPackageView pkg;
            ASSERT_TRUE(bp.parseInto(pkg));
            (void)pkg;

            RehydrateOptions nativeOpts{};
            nativeOpts.specMode = SpecConstMode::NATIVE;
            (void)nativeOpts;

#if defined(FILAIR_ENABLE_MSL)
            {
                std::string msl;
                ASSERT_TRUE(rehydrateMsl(pkg, 0u, nativeOpts, msl));
                const std::string scName = "_sc_" + std::to_string(lenCid);
                const std::string wantField =
                        "spvUnsafeArray<spvUnsafeArray<spvPaddedStd140<float2>, " +
                        std::to_string(mc.cols) + ">, " + scName + "> _f0;";
                const std::string wantLet =
                        std::string("spvUnsafeArray<") + mc.mslMatName + ", " + scName + "> _t0 = "
                        "spvUnpackStd140MatArray<" + mc.mslMatName + ", float>";
                EXPECT_NE(msl.find("#ifndef SPIRV_CROSS_CONSTANT_ID_7"), std::string::npos) << msl;
                EXPECT_NE(msl.find("constant uint _sc_32 = SPIRV_CROSS_CONSTANT_ID_7;"),
                        std::string::npos) << msl;
                EXPECT_NE(msl.find(wantField), std::string::npos) << msl;
                EXPECT_NE(msl.find(wantLet), std::string::npos) << msl;
                EXPECT_EQ(msl.find("function_constant(7)"), std::string::npos) << msl;
            }
            {
                const SpecConstOverride ovs[1] = { { 7u, uint32_t(5u) } };
                RehydrateOptions foldOpts{};
                foldOpts.specMode = SpecConstMode::FOLD_AND_PRUNE;
                foldOpts.specOverrides = ovs;
                foldOpts.specOverrideCount = 1u;
                std::string msl;
                ASSERT_TRUE(rehydrateMsl(pkg, 0u, foldOpts, msl));
                const uint32_t wantN = useSpecOp ? 6u : 5u;
                const std::string wantField =
                        "spvUnsafeArray<spvUnsafeArray<spvPaddedStd140<float2>, " +
                        std::to_string(mc.cols) + ">, " + std::to_string(wantN) + "> _f0;";
                EXPECT_NE(msl.find(wantField), std::string::npos) << msl;
            }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
            {
                std::vector<uint32_t> spv;
                ASSERT_TRUE(rehydrateSpirv(pkg, 0u, nativeOpts, spv));
                std::string diag;
                EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            }
#endif
#if defined(FILAIR_ENABLE_GLSL)
            {
                std::string glsl;
                ASSERT_TRUE(rehydrateGlsl(pkg, 0u, nativeOpts, glsl));
                const uint32_t defN = useSpecOp ? 3u : 2u;
                EXPECT_NE(glsl.find("_f0[" + std::to_string(defN) + "];"), std::string::npos)
                        << glsl;
            }
#endif
        }
    }

    // Part B: Non-spec literal mat2x2[4] and mat2x2[40] (literal 40 > pkg.constCount() == 33)
    for (uint32_t litLen : { 4u, 40u }) {
        UirTestBuilder b;
        const uint16_t lenCid = b.addConstScalar32(TYPE_UINT, litLen);
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_MAT2X2, lenCid, 32u);
        const uint16_t f0 = b.addField(arrTy, 0u, 16u, FF_COL_MAJOR);
        const uint16_t uboNm = b.addString("LitMatArrUbo");
        const uint16_t uboTy = b.addStructType(TF_IS_BLOCK, f0, 1u, uboNm);
        const uint16_t uboG = b.addSetBndGlobal(spv::StorageClass::Uniform, uboTy, 0u, 0u, "u");
        const uint16_t outV = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC2, 0u, GF_NONE,
                "outV");

        const uint32_t rootB = b.beginBlock();
        b.stmtLet();
        b.exprLoadChainGlobal(uboG, 1u);
        b.exprConst(CONST_I0);
        b.stmtStoreGlobal(outV);
        b.exprExtract({ 0u, 0u });
        b.exprLocalLet(0u);
        b.endBlock();

        const uint8_t prof = b.addMslProfile({
            { 0u, 0u, 0x03u, 0u, b.addString("u"), uboNm },
        });
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ uboG, outV }), 2u,
                FEAT_NONE, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        if (litLen == 40u) {
            ASSERT_GT(litLen, pkg.constCount());
        }
        (void)pkg;

#if defined(FILAIR_ENABLE_MSL)
        for (SpecConstMode mode : { SpecConstMode::NATIVE, SpecConstMode::FOLD_AND_PRUNE }) {
            RehydrateOptions opts{};
            opts.specMode = mode;
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, opts, msl));
            const std::string wantField =
                    "spvUnsafeArray<spvUnsafeArray<spvPaddedStd140<float2>, 2>, " +
                    std::to_string(litLen) + "> _f0;";
            EXPECT_NE(msl.find(wantField), std::string::npos) << msl;
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        }
#endif
    }
}

TEST(FilairTest, adv_GlslTwoVecCanonicalAliasSwizzle) {
    // Regression test for R3-P2-MB-3 / R3-P2-CG-2: GLSL 2-vector ExprSwizzle (sameVec=false)
    // over stored canonical scalar aliases (f32Alias/i32Alias/u32Alias/bAlias -> v4Alias) must
    // canonicalize elemTy via TypeKind and emit valid GLSL across all 4 profiles + SPIR-V + MSL.
    struct AliasCase {
        TypeKind kind;
        uint8_t width;
        uint16_t vec4Ty;
        uint16_t vec2Ty;
        uint16_t scalarTy;
        const char* wantVec4Ctor;
        const char* wantVec2Ctor;
        const char* wantScalarCtor;
    };
    const AliasCase cases[4] = {
        { TypeKind::Float, 32u, TYPE_VEC4,  TYPE_VEC2,  TYPE_FLOAT, "vec4(",  "vec2(",  "float(" },
        { TypeKind::Int,   32u, TYPE_IVEC4, TYPE_IVEC2, TYPE_INT,   "ivec4(", "ivec2(", "int("   },
        { TypeKind::UInt,  32u, TYPE_UVEC4, TYPE_UVEC2, TYPE_UINT,  "uvec4(", "uvec2(", "uint("  },
        { TypeKind::Bool,   0u, TYPE_BVEC4, TYPE_BVEC2, TYPE_BOOL,  "bvec4(", "bvec2(", "bool("  },
    };

    for (const AliasCase& ac : cases) {
        UirTestBuilder b;
        TypeRecord sTr{};
        sTr.kind = uint8_t(ac.kind);
        sTr.widthOrDim = ac.width;
        const uint16_t sAlias = b.addType(sTr);
        const uint16_t v4Alias = b.addVectorType(sAlias, 4u);

        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE,
                "outC");
        std::vector<uint16_t> ifaces;
        uint16_t inA = 0u;
        uint16_t inB = 0u;
        uint16_t lvA = 0u;
        uint16_t lvB = 0u;
        uint16_t lvCnt = 0u;
        if (ac.kind == TypeKind::Bool) {
            lvA = b.addLocalVar(v4Alias);
            lvB = b.addLocalVar(v4Alias);
            lvCnt = 2u;
            ifaces = { outC };
        } else {
            const uint16_t inFlags = (ac.kind == TypeKind::Float) ? GF_NONE : GF_FLAT;
            inA = b.addIoGlobal(spv::StorageClass::Input, v4Alias, 0u, inFlags, "inA");
            inB = b.addIoGlobal(spv::StorageClass::Input, v4Alias, 1u, inFlags, "inB");
            ifaces = { inA, inB, outC };
        }

        const uint32_t rootB = b.beginBlock();
        auto emitSrcA = [&]() {
            if (ac.kind == TypeKind::Bool) {
                b.exprLoadLocal(lvA);
            } else {
                b.exprLoadGlobal(inA);
            }
        };
        auto emitSrcB = [&]() {
            if (ac.kind == TypeKind::Bool) {
                b.exprLoadLocal(lvB);
            } else {
                b.exprLoadGlobal(inB);
            }
        };

        if (ac.kind == TypeKind::Bool) {
            b.stmtStoreLocal(lvA);
            b.exprConstruct(v4Alias, 4u);
            b.exprConst(CONST_TRUE); b.exprConst(CONST_FALSE);
            b.exprConst(CONST_TRUE); b.exprConst(CONST_FALSE);
            b.stmtStoreLocal(lvB);
            b.exprConstruct(v4Alias, 4u);
            b.exprConst(CONST_FALSE); b.exprConst(CONST_TRUE);
            b.exprConst(CONST_FALSE); b.exprConst(CONST_TRUE);
        }

        // Let 0: 4-component 2-vec swizzle over v4Alias
        b.stmtLet();
        b.exprSwizzle2Vec({ 0u, 5u, 2u, 7u });
        emitSrcA();
        emitSrcB();
        // Let 1: 2-component 2-vec swizzle over v4Alias (lane 1 from srcA, lane 2 from srcB)
        b.stmtLet();
        b.exprSwizzle2Vec({ 1u, 6u });
        emitSrcA();
        emitSrcB();
        // Let 2: 1-component 2-vec swizzle over v4Alias
        b.stmtLet();
        b.exprSwizzle2Vec({ 5u });
        emitSrcA();
        emitSrcB();

        b.stmtStoreGlobal(outC);
        if (ac.kind == TypeKind::Float) {
            b.exprBinary(BOP_FADD);
            b.exprLocalLet(2u);
            b.exprConstruct(TYPE_VEC4, 3u);
            b.exprLocalLet(1u);
            b.exprLocalLet(0u);
            b.exprConst(CONST_F1);
        } else if (ac.kind == TypeKind::Int) {
            b.exprUnary(UOP_CONV_S_TO_F, PrecisionClass::High32, TYPE_VEC4);
            b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_IVEC4);
            b.exprLocalLet(2u);
            b.exprConstruct(TYPE_IVEC4, 3u);
            b.exprLocalLet(1u);
            b.exprLocalLet(0u);
            b.exprConst(CONST_I1);
        } else if (ac.kind == TypeKind::UInt) {
            b.exprUnary(UOP_CONV_U_TO_F, PrecisionClass::High32, TYPE_VEC4);
            b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_UVEC4);
            b.exprLocalLet(2u);
            b.exprConstruct(TYPE_UVEC4, 3u);
            b.exprLocalLet(1u);
            b.exprLocalLet(0u);
            b.exprConst(CONST_U1);
        } else {
            b.exprSelect(TYPE_VEC4);
            b.exprLocalLet(2u);
            b.exprConstruct(TYPE_VEC4, 4u);
            b.exprSelect(TYPE_FLOAT); b.exprExtract({ 0u }); b.exprLocalLet(1u);
            b.exprConst(CONST_F1); b.exprConst(CONST_F0);
            b.exprSelect(TYPE_FLOAT); b.exprLocalLet(0u);
            b.exprConst(CONST_F1); b.exprConst(CONST_F0);
            b.exprConst(CONST_F0);
            b.exprConst(CONST_F1);
            b.exprConst(CONST_VEC4_0);
        }
        b.endBlock();

        b.addEntry(1u, 1u, 0u, b.addFunc(rootB, 0u, lvCnt),
                b.addIfaceSlice(ifaces), uint16_t(ifaces.size()), FEAT_NONE);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << "kind=" << int(ac.kind);
        (void)pkg;
        (void)ac.vec4Ty;
        (void)ac.vec2Ty;
        (void)ac.scalarTy;

#if defined(FILAIR_ENABLE_GLSL)
        const std::pair<bool, bool> profiles[4] = {
            { false, false }, { false, true }, { true, false }, { true, true }
        };
        for (const auto& pr : profiles) {
            RehydrateOptions opts{};
            opts.forceDesktopGlsl = pr.first;
            opts.es310 = pr.second;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl)) << "kind=" << int(ac.kind);
            EXPECT_NE(glsl.find(ac.wantVec4Ctor), std::string::npos) << glsl;
            EXPECT_NE(glsl.find(ac.wantVec2Ctor), std::string::npos) << glsl;
            EXPECT_NE(glsl.find(ac.wantScalarCtor), std::string::npos) << glsl;
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv)) << "kind=" << int(ac.kind);
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            EXPECT_TRUE(validateSpirvVk11(spv, diag)) << diag;
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl)) << "kind=" << int(ac.kind);
        }
#endif
    }
}

TEST(FilairTest, adv_GlslPushConstExprExtract) {
    // Regression test for R3-P2-MB-4 / R3-P2-CG-2: GLSL ExprExtract(ExprLoadGlobal(PushConstant))
    // must use appendDotFieldName's unified push-constant naming (.myPcField / ._pc1, never ._f0).
    UirTestBuilder b;
    const uint16_t f0 = b.addField(TYPE_FLOAT, 0u, b.addString("myPcField"));
    b.addField(TYPE_FLOAT, 4u, 0u); // unnamed push-constant field -> _pc1
    const uint16_t pcTy = b.addStructType(TF_IS_BLOCK, f0, 2u, b.addString("PushConstants"));
    GlobalRecord pcGr{};
    pcGr.storageClass = uint8_t(spv::StorageClass::PushConstant);
    pcGr.valueTypeId = pcTy;
    pcGr.ptrTypeId = b.addPtrType(spv::StorageClass::PushConstant, pcTy);
    pcGr.abiNameStrId = b.addString("pushConstants");
    const uint16_t pcG = b.addGlobal(pcGr);
    const uint16_t outF = b.addIoGlobal(spv::StorageClass::Output, TYPE_FLOAT, 0u, GF_NONE, "outF");

    const uint32_t rootB = b.beginBlock();
    b.stmtStoreGlobal(outF);
    b.exprBinary(BOP_FADD);
    b.exprExtract({ 0u });
    b.exprLoadGlobal(pcG);
    b.exprExtract({ 1u });
    b.exprLoadGlobal(pcG);
    b.endBlock();

    b.addEntry(1u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ pcG, outF }), 2u, FEAT_NONE);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    (void)pkg;

#if defined(FILAIR_ENABLE_GLSL)
    const std::pair<bool, bool> profiles[4] = {
        { false, false }, { false, true }, { true, false }, { true, true }
    };
    for (const auto& pr : profiles) {
        RehydrateOptions opts{};
        opts.forceDesktopGlsl = pr.first;
        opts.es310 = pr.second;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("pushConstants.myPcField"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("pushConstants._pc1"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("pushConstants._f0"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("pushConstants._f1"), std::string::npos) << glsl;
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        EXPECT_TRUE(validateSpirvVk11(spv, diag)) << diag;
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("myPcField"), std::string::npos) << msl;
        EXPECT_NE(msl.find("_pc1"), std::string::npos) << msl;
    }
#endif
}

TEST(FilairTest, adv_MslShadowOverWideCoordsAndProjDivisor) {
    // Regression test for R4-P2-MB-1 / R4-P2-CG-1:
    // 1. Real glslang-emitted OpImageSampleDref* passes vec3 for TYPE_SIMG_2D_SHADOW and vec4 for
    //    TYPE_SIMG_CUBE_SHW; MSL must truncate non-arrayed coords to .xy / .xyz.
    // 2. OpImageSampleProj[Dref]* on Dim2D with vec4 puts projection divisor q at .z per SPIR-V
    //    1.3 spec; MSL must divide by .z (not .w).
    const std::pair<bool, bool> glProfiles[4] = {
        { false, false }, { false, true }, { true, false }, { true, true }
    };
    (void)glProfiles;

    // Case 1: TYPE_SIMG_2D_SHADOW with vec3 coord across ImplicitLod, ExplicitLod, and Lod+Offset
    {
        UirTestBuilder b;
        const uint16_t s2dsNm = b.addString("s2ds");
        const uint16_t s2ds = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_2D_SHADOW, 0u, 0u, "s2ds");
        const uint16_t inP = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC3, 0u, GF_NONE, "inP");
        const uint16_t outF = b.addIoGlobal(spv::StorageClass::Output, TYPE_FLOAT, 0u, GF_NONE,
                "outF");
        const uint16_t offConst = b.addComposite(TYPE_IVEC2, { CONST_I1, CONST_I0 });

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outF);
        b.exprBinary(BOP_FADD);
        b.exprBinary(BOP_FADD);
        b.exprTexOp(TYPE_FLOAT, spv::Op::OpImageSampleDrefImplicitLod, 0u, s2ds,
                TYPE_IMG_2D_SHADOW, 0u);
        b.exprLoadGlobal(inP);
        b.exprExtract({ 2u });
        b.exprLoadGlobal(inP);
        b.exprTexOp(TYPE_FLOAT, spv::Op::OpImageSampleDrefExplicitLod,
                uint32_t(spv::ImageOperandsMask::Lod), s2ds, TYPE_IMG_2D_SHADOW, 1u);
        b.exprLoadGlobal(inP);
        b.exprExtract({ 2u });
        b.exprLoadGlobal(inP);
        b.exprConst(CONST_F0);
        b.exprTexOp(TYPE_FLOAT, spv::Op::OpImageSampleDrefExplicitLod,
                uint32_t(spv::ImageOperandsMask::Lod) |
                uint32_t(spv::ImageOperandsMask::ConstOffset),
                s2ds, TYPE_IMG_2D_SHADOW, 2u);
        b.exprLoadGlobal(inP);
        b.exprExtract({ 2u });
        b.exprLoadGlobal(inP);
        b.exprConst(CONST_F0);
        b.exprConst(offConst);
        b.endBlock();

        const uint8_t prof = b.addMslProfile({
            { 0u, 0u, 0x02u, 2u, s2dsNm, 0u },
        });
        b.addEntry(1u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ s2ds, inP, outF }), 3u,
                FEAT_USES_DEPTH_CAST, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        (void)pkg;

#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_NE(msl.find("sample_compare(spvDescriptorSet0.s2dsSmplr, in.inP.xy, in.inP.z)"),
                    std::string::npos) << msl;
            EXPECT_NE(msl.find("sample_compare(spvDescriptorSet0.s2dsSmplr, in.inP.xy, in.inP.z, "
                    "level(0.0f))"), std::string::npos) << msl;
            EXPECT_NE(msl.find("sample_compare(spvDescriptorSet0.s2dsSmplr, in.inP.xy, in.inP.z, "
                    "level(0.0f), int2(1, 0))"), std::string::npos) << msl;
            EXPECT_EQ(msl.find("s2dsSmplr, in.inP, "), std::string::npos) << msl;
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        for (const auto& pr : glProfiles) {
            RehydrateOptions opts{};
            opts.forceDesktopGlsl = pr.first;
            opts.es310 = pr.second;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_NE(glsl.find("texture(s2ds, vec3((inP).xy, "), std::string::npos) << glsl;
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            EXPECT_TRUE(validateSpirvVk11(spv, diag)) << diag;
        }
#endif
    }

    // Case 2: TYPE_SIMG_CUBE_SHW with vec4 coord -> MSL must truncate to .xyz
    {
        UirTestBuilder b;
        const uint16_t scubesNm = b.addString("scubes");
        const uint16_t scubes = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_CUBE_SHW, 0u, 0u, "scubes");
        const uint16_t inQ = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC4, 0u, GF_NONE, "inQ");
        const uint16_t outF = b.addIoGlobal(spv::StorageClass::Output, TYPE_FLOAT, 0u, GF_NONE,
                "outF");

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outF);
        b.exprTexOp(TYPE_FLOAT, spv::Op::OpImageSampleDrefImplicitLod, 0u, scubes,
                TYPE_IMG_CUBE_SHADOW, 0u);
        b.exprLoadGlobal(inQ);
        b.exprExtract({ 3u });
        b.exprLoadGlobal(inQ);
        b.endBlock();

        const uint8_t prof = b.addMslProfile({
            { 0u, 0u, 0x02u, 4u, scubesNm, 0u },
        });
        b.addEntry(1u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ scubes, inQ, outF }), 3u,
                FEAT_USES_DEPTH_CAST, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        (void)pkg;

#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_NE(msl.find("sample_compare(spvDescriptorSet0.scubesSmplr, in.inQ.xyz, "
                    "in.inQ.w)"), std::string::npos) << msl;
            EXPECT_EQ(msl.find("scubesSmplr, in.inQ, "), std::string::npos) << msl;
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        for (const auto& pr : glProfiles) {
            RehydrateOptions opts{};
            opts.forceDesktopGlsl = pr.first;
            opts.es310 = pr.second;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_NE(glsl.find("texture(scubes, vec4((inQ).xyz, "), std::string::npos) << glsl;
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            EXPECT_TRUE(validateSpirvVk11(spv, diag)) << diag;
        }
#endif
    }

    // Case 3: OpImageSampleProjImplicitLod & OpImageSampleProjDrefImplicitLod on Dim2D with vec4
    // must divide both coordinates and dref by .z (never .w).
    {
        UirTestBuilder b;
        const uint16_t s2dNm = b.addString("s2d");
        const uint16_t s2dsNm = b.addString("s2ds");
        const uint16_t s2d = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_2D, 0u, 0u, "s2d");
        const uint16_t s2ds = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_2D_SHADOW, 0u, 1u, "s2ds");
        const uint16_t inQ = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC4, 0u, GF_NONE, "inQ");
        const uint16_t outF = b.addIoGlobal(spv::StorageClass::Output, TYPE_FLOAT, 0u, GF_NONE,
                "outF");

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outF);
        b.exprBinary(BOP_FADD);
        b.exprExtract({ 0u });
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleProjImplicitLod, 0u, s2d, TYPE_IMG_2D, 0u);
        b.exprLoadGlobal(inQ);
        b.exprTexOp(TYPE_FLOAT, spv::Op::OpImageSampleProjDrefImplicitLod, 0u, s2ds,
                TYPE_IMG_2D_SHADOW, 0u);
        b.exprLoadGlobal(inQ);
        b.exprExtract({ 3u });
        b.exprLoadGlobal(inQ);
        b.endBlock();

        const uint8_t prof = b.addMslProfile({
            { 0u, 0u, 0x02u, 2u, s2dNm, 0u },
            { 0u, 1u, 0x02u, 2u, s2dsNm, 0u },
        });
        b.addEntry(1u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ s2d, s2ds, inQ, outF }), 4u,
                FEAT_USES_DEPTH_CAST, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        (void)pkg;

#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_NE(msl.find("(in.inQ.xy / in.inQ.z)"), std::string::npos) << msl;
            EXPECT_NE(msl.find("((in.inQ.w) / in.inQ.z)"), std::string::npos) << msl;
            EXPECT_EQ(msl.find("/ in.inQ.w)"), std::string::npos) << msl;
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        for (const auto& pr : glProfiles) {
            RehydrateOptions opts{};
            opts.forceDesktopGlsl = pr.first;
            opts.es310 = pr.second;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_NE(glsl.find("textureProj(s2d, "), std::string::npos) << glsl;
            EXPECT_NE(glsl.find("textureProj(s2ds, vec4((inQ).xy, "), std::string::npos) << glsl;
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            EXPECT_TRUE(validateSpirvVk11(spv, diag)) << diag;
        }
#endif
    }
}

TEST(FilairTest, adv_PushConstValueTypedDecls) {
    // Regression test for R4-P2-MB-2 / R4-P2-CG-2: PushConstant structs (named "Constants",
    // "PushConstants", or unnamed) used in value-typed StmtLet, ExprInsert, LocalVarDecl, and
    // ExprConstruct must emit _PushConst in GLSL (all 4 profiles) and PushConstants in MSL
    // (never Constants / _S80).
    const char* pcNames[3] = { "Constants", "PushConstants", nullptr };
    for (const char* pcName : pcNames) {
        UirTestBuilder b;
        const uint16_t f0 = b.addField(TYPE_FLOAT, 0u, b.addString("morphOffset"));
        b.addField(TYPE_FLOAT, 4u, 0u); // unnamed push-constant field -> _pc1
        const uint16_t nameStrId = pcName ? b.addString(pcName) : 0u;
        const uint16_t pcTy = b.addStructType(TF_IS_BLOCK, f0, 2u, nameStrId);

        GlobalRecord pcGr{};
        pcGr.storageClass = uint8_t(spv::StorageClass::PushConstant);
        pcGr.valueTypeId = pcTy;
        pcGr.ptrTypeId = b.addPtrType(spv::StorageClass::PushConstant, pcTy);
        pcGr.abiNameStrId = b.addString("pushConstants");
        const uint16_t pcG = b.addGlobal(pcGr);
        const uint16_t outF = b.addIoGlobal(spv::StorageClass::Output, TYPE_FLOAT, 0u, GF_NONE,
                "outF");
        const uint16_t lvPc = b.addLocalVar(pcTy);

        const uint32_t rootB = b.beginBlock();
        // Let 0 (_t0): StmtLet(ExprLoadGlobal(PushConstant))
        b.stmtLet();
        b.exprLoadGlobal(pcG);
        // LocalVarDecl store via ExprConstruct(pcTy)
        b.stmtStoreLocal(lvPc);
        b.exprConstruct(pcTy, 2u);
        b.exprExtract({ 0u });
        b.exprLocalLet(0u);
        b.exprConst(CONST_F1);
        // Let 1 (_t1): ExprInsert(pcTy, {1}) overwriting field 1 of lvPc with _t0._pc1
        b.stmtLet();
        b.exprInsert(pcTy, { 1u });
        b.exprExtract({ 1u });
        b.exprLocalLet(0u);
        b.exprLoadLocal(lvPc);
        // Store _t1.morphOffset + _t1._pc1 + _t0.morphOffset
        b.stmtStoreGlobal(outF);
        b.exprBinary(BOP_FADD);
        b.exprBinary(BOP_FADD);
        b.exprExtract({ 0u });
        b.exprLocalLet(0u);
        b.exprExtract({ 1u });
        b.exprLocalLet(0u);
        b.exprExtract({ 0u });
        b.exprLocalLet(1u);
        b.endBlock();

        b.addEntry(1u, 1u, 0u, b.addFunc(rootB, 0u, 1u), b.addIfaceSlice({ pcG, outF }), 2u,
                FEAT_NONE);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << "pcName=" << (pcName ? pcName : "<unnamed>");
        (void)pkg;

#if defined(FILAIR_ENABLE_GLSL)
        const std::pair<bool, bool> profiles[4] = {
            { false, false }, { false, true }, { true, false }, { true, true }
        };
        for (const auto& pr : profiles) {
            RehydrateOptions opts{};
            opts.forceDesktopGlsl = pr.first;
            opts.es310 = pr.second;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl))
                    << "pcName=" << (pcName ? pcName : "<unnamed>");
            EXPECT_NE(glsl.find("struct _PushConst {\n"), std::string::npos) << glsl;
            EXPECT_NE(glsl.find("_PushConst _l0;"), std::string::npos) << glsl;
            EXPECT_NE(glsl.find("_PushConst _t0 = pushConstants;"), std::string::npos) << glsl;
            EXPECT_NE(glsl.find("_l0 = _PushConst("), std::string::npos) << glsl;
            EXPECT_NE(glsl.find("_PushConst _t1 = _PushConst("), std::string::npos) << glsl;
            EXPECT_EQ(glsl.find("Constants _"), std::string::npos) << glsl;
            EXPECT_EQ(glsl.find("Constants("), std::string::npos) << glsl;
            EXPECT_EQ(glsl.find("PushConstants"), std::string::npos) << glsl;
            EXPECT_EQ(glsl.find("_S80"), std::string::npos) << glsl;
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl))
                    << "pcName=" << (pcName ? pcName : "<unnamed>");
            EXPECT_NE(msl.find("struct PushConstants {\n"), std::string::npos) << msl;
            EXPECT_NE(msl.find("PushConstants _l0 = {};"), std::string::npos) << msl;
            EXPECT_NE(msl.find("PushConstants _t0 = pushConstants;"), std::string::npos) << msl;
            EXPECT_NE(msl.find("_l0 = PushConstants{ "), std::string::npos) << msl;
            EXPECT_NE(msl.find("PushConstants _t1 = PushConstants{ "), std::string::npos) << msl;
            EXPECT_EQ(msl.find(" Constants"), std::string::npos) << msl;
            EXPECT_EQ(msl.find("= Constants{"), std::string::npos) << msl;
            EXPECT_EQ(msl.find("_S80"), std::string::npos) << msl;
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv))
                    << "pcName=" << (pcName ? pcName : "<unnamed>");
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            EXPECT_TRUE(validateSpirvVk11(spv, diag)) << diag;
        }
#endif
    }
}

// ============================================================================
// Engine decoupling: generic shared IDs, per-entry spec-constant slices, intrinsic specIds
// ============================================================================

// A VS whose only engine-like resource is a UBO in the highest shared type/global slots.
BuiltPackage buildHighSharedSlotPackage(uint8_t uboSet, bool withMaterialGlobal = true) {
    UirTestBuilder b;
    const uint16_t f0 = b.addField(TYPE_VEC4, 0u, b.addString("anyField"));
    const uint16_t tyNm = b.addString("AnyBlock");
    const uint16_t blkTy = b.addSharedStruct(TSTRUCT_LAST, TF_IS_BLOCK, f0, 1u, tyNm);
    const uint16_t gNm = b.addString("anyBlock");
    GlobalRecord gr{};
    gr.storageClass = uint8_t(spv::StorageClass::Uniform);
    gr.setOrBuiltIn = uboSet;
    gr.bindingOrLoc = 7u;
    gr.valueTypeId = blkTy;
    gr.ptrTypeId = b.addPtrType(spv::StorageClass::Uniform, blkTy);
    gr.abiNameStrId = gNm;
    gr.flags = GF_HAS_SET_BND;
    const uint16_t blkG = b.addSharedGlobal(TGLOB_LAST, gr);
    const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
            spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);
    std::vector<uint16_t> iface = { blkG, glPos };
    b.beginBlock();
    b.stmtStoreGlobal(glPos);
    b.exprLoadChainGlobal(blkG, 1u);
    b.exprConst(CONST_I0);
    if (withMaterialGlobal) {
        const uint16_t outV = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE,
                "outV");
        iface.push_back(outV);
        b.stmtStoreGlobal(outV);
        b.exprConst(CONST_VEC4_0001);
    }
    const uint32_t blk = b.endBlock();
    const uint16_t fn = b.addFunc(blk);
    const uint32_t ifs = b.addIfaceSlice(iface);
    const uint8_t prof = b.addMslProfile({ { uboSet, 7u, 0x03u, 0u, gNm, tyNm } });
    b.addEntry(1u, 0u, 0u, fn, ifs, uint16_t(iface.size()), FEAT_NONE, 0xFFFFu, prof);
    return b.finalize();
}

TEST(FilairTest, SharedSlotsUseFullMaskWidth) {
    // Shared TypeId 95 and GlobalId 63 (top bits of the u32 / u64 masks) coexist with low shared
    // slots and material IDs; readers and emitters attach no meaning to slot numbers.
    const BuiltPackage bp = buildHighSharedSlotPackage(0u);
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    const uint16_t blkTy = uint16_t(kSharedTypeBase + TSTRUCT_LAST);
    EXPECT_EQ(blkTy, kMaterialTypeBase - 1u);
    EXPECT_TRUE(pkg.isTypePresent(blkTy));
    EXPECT_FALSE(pkg.isTypePresent(uint16_t(kSharedTypeBase + 1u)));
    EXPECT_EQ(TypeKind(pkg.type(blkTy).kind), TypeKind::Struct);
    EXPECT_TRUE(pkg.isGlobalPresent(TGLOB_LAST));
    EXPECT_TRUE(pkg.isGlobalPresent(SGLOB_POSITION));
    EXPECT_FALSE(pkg.isGlobalPresent(SGLOB_FRAG_COORD));
    EXPECT_FALSE(pkg.isGlobalPresent(TGLOB_LAST - 1u));
    EXPECT_EQ(pkg.global(TGLOB_LAST).bindingOrLoc, 7u);
    EXPECT_EQ(pkg.global(TGLOB_LAST).valueTypeId, blkTy);
    ASSERT_TRUE(pkg.isGlobalPresent(kMaterialGlobalBase));
    EXPECT_EQ(spv::StorageClass(pkg.global(kMaterialGlobalBase).storageClass),
            spv::StorageClass::Output);
    EXPECT_FALSE(pkg.isGlobalPresent(kMaterialGlobalBase + 1u));

    RehydrateOptions opts{};
    opts.es310 = true;
    (void)opts;
#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("AnyBlock"), std::string::npos) << glsl;
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, opts, msl));
        EXPECT_NE(msl.find("[[buffer(21)]]"), std::string::npos) << msl;
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    std::vector<uint32_t> spirv;
    ASSERT_TRUE(rehydrateSpirv(pkg, 0u, opts, spirv));
    std::string diag;
    EXPECT_TRUE(validateSpirvVk11(spirv, diag)) << diag;
#endif
}

TEST(FilairTest, SharedMaskCountMismatchRejected) {
    // Setting an extra mask bit without storing its record must be rejected for both pools.
    {
        BuiltPackage bp = buildHighSharedSlotPackage(0u);
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        UirHeader hdr{};
        std::memcpy(&hdr, bp.mainBuf.data(), sizeof(hdr));
        uint8_t* types = bp.mainBuf.mutableData() + hdr.sections[SEC_TYPES].byteOffset;
        uint32_t mask = 0u;
        std::memcpy(&mask, types, 4u);
        mask |= 1u << 5u;
        std::memcpy(types, &mask, 4u);
        EXPECT_FALSE(bp.parseInto(pkg));
        EXPECT_FALSE(pkg.valid());
    }
    {
        BuiltPackage bp = buildHighSharedSlotPackage(0u);
        UirPackageView pkg;
        UirHeader hdr{};
        std::memcpy(&hdr, bp.mainBuf.data(), sizeof(hdr));
        uint8_t* globs = bp.mainBuf.mutableData() + hdr.sections[SEC_GLOBALS].byteOffset;
        uint64_t mask = 0u;
        std::memcpy(&mask, globs, 8u);
        mask |= uint64_t(1u) << 40u;
        std::memcpy(globs, &mask, 8u);
        EXPECT_FALSE(bp.parseInto(pkg));
    }
    {
        // SEC_TYPES must be 4-byte aligned now that its header is two u32 words.
        BuiltPackage bp = buildHighSharedSlotPackage(0u);
        UirPackageView pkg;
        UirHeader hdr{};
        std::memcpy(&hdr, bp.mainBuf.data(), sizeof(hdr));
        hdr.sections[SEC_TYPES].byteOffset += 2u;
        std::memcpy(bp.mainBuf.mutableData(), &hdr, sizeof(hdr));
        EXPECT_FALSE(bp.parseInto(pkg));
    }
}

TEST(FilairTest, MslDescriptorSetLimit) {
    // Set 3 maps to the last argument-buffer slot; anything above fails loudly instead of being
    // silently dropped. GLSL/SPIR-V have no such limit.
    RehydrateOptions opts{};
    opts.es310 = true;
    (void)opts;
    {
        const BuiltPackage bp = buildHighSharedSlotPackage(3u);
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        (void)pkg;
#if defined(FILAIR_ENABLE_MSL)
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, opts, msl));
        EXPECT_NE(msl.find("spvDescriptorSet3 [[buffer(24)]]"), std::string::npos) << msl;
#endif
    }
    {
        const BuiltPackage bp = buildHighSharedSlotPackage(4u);
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        (void)pkg;
#if defined(FILAIR_ENABLE_MSL)
        std::string msl;
        EXPECT_FALSE(rehydrateMsl(pkg, 0u, opts, msl));
#endif
#if defined(FILAIR_ENABLE_GLSL)
        std::string glsl;
        EXPECT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
#endif
    }
}

TEST(FilairTest, EntrySpecConstSliceValidation) {
    enum class Slice { Valid, Empty, OutOfBounds, NonSpecKind, BuiltinConst, PastConstCount };
    auto build = [](Slice mode, uint16_t* outSpecB, uint16_t* outSpecS) {
        UirTestBuilder b;
        const uint16_t specB = b.addSpecBool(3u, true);
        const uint16_t specS = b.addSpecScalar(TYPE_INT, 1000u, 7u);
        const uint16_t plain = b.addConstScalar32(TYPE_INT, 42u);
        const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
                spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);
        b.beginBlock();
        b.stmtStoreGlobal(glPos);
        b.exprConst(CONST_VEC4_0001);
        const uint32_t blk = b.endBlock();
        const uint16_t fn = b.addFunc(blk);
        const uint32_t ifs = b.addIfaceSlice({ glPos });
        const uint32_t e = b.addEntry(1u, 0u, 0u, fn, ifs, 1u);
        switch (mode) {
            case Slice::Valid:          b.setEntrySpecConsts(e, { specB, specS }); break;
            case Slice::Empty:          break;
            case Slice::OutOfBounds:    b.setEntrySpecConsts(e, { specB });
                                        b.rawEntry(e).specConstCount = 50u; break;
            case Slice::NonSpecKind:    b.setEntrySpecConsts(e, { specB, plain }); break;
            case Slice::BuiltinConst:   b.setEntrySpecConsts(e, { CONST_TRUE }); break;
            case Slice::PastConstCount: b.setEntrySpecConsts(e, { uint16_t(plain + 1u) }); break;
        }
        if (outSpecB) *outSpecB = specB;
        if (outSpecS) *outSpecS = specS;
        return b.finalize();
    };
    {
        uint16_t specB = 0u;
        uint16_t specS = 0u;
        const BuiltPackage bp = build(Slice::Valid, &specB, &specS);
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        const EntryRecord& e = pkg.entry(0u);
        ASSERT_EQ(e.specConstCount, 2u);
        EXPECT_EQ(pkg.entrySpecConstId(e, 0u), specB);
        EXPECT_EQ(pkg.entrySpecConstId(e, 1u), specS);
        // specIds are unrestricted (no 0..63 window): 1000 is listed like any other.
        EXPECT_EQ(pkg.constant(pkg.entrySpecConstId(e, 1u)).specIdOrOp, 1000u);
    }
    {
        const BuiltPackage bp = build(Slice::Empty, nullptr, nullptr);
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        EXPECT_EQ(pkg.entry(0u).specConstCount, 0u);
    }
    // parse() does not inspect the list; the accessor validates every element on read.
    {
        uint16_t specB = 0u;
        const BuiltPackage bp = build(Slice::OutOfBounds, &specB, nullptr);
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        const EntryRecord& e = pkg.entry(0u);
        EXPECT_EQ(pkg.entrySpecConstId(e, 0u), specB);
        EXPECT_EQ(pkg.entrySpecConstId(e, 49u), kInvalidConstId); // past the child pool
        EXPECT_EQ(pkg.entrySpecConstId(e, 0xFFFFFFFFu), kInvalidConstId);
    }
    {
        uint16_t specB = 0u;
        const BuiltPackage bp = build(Slice::NonSpecKind, &specB, nullptr);
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        EXPECT_EQ(pkg.entrySpecConstId(pkg.entry(0u), 0u), specB);
        EXPECT_EQ(pkg.entrySpecConstId(pkg.entry(0u), 1u), kInvalidConstId); // Scalar32
    }
    for (Slice bad : { Slice::BuiltinConst, Slice::PastConstCount }) {
        const BuiltPackage bp = build(bad, nullptr, nullptr);
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << "mode=" << int(bad);
        EXPECT_EQ(pkg.entrySpecConstId(pkg.entry(0u), 0u), kInvalidConstId) << "mode=" << int(bad);
    }
    {
        // A slice start beyond the pool is safe too.
        const BuiltPackage bp = build(Slice::Empty, nullptr, nullptr);
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        EntryRecord e = pkg.entry(0u);
        e.specConstStart = 0xFFFFFFFFu;
        e.specConstCount = 3u;
        EXPECT_EQ(pkg.entrySpecConstId(e, 2u), kInvalidConstId);
    }
}

TEST(FilairTest, EntrySpecConstSliceOverlapAndKinds) {
    // Slices may overlap freely; parse() never walks them, so its cost does not depend on them.
    auto build = [](uint32_t entryCount, bool specOpElement) {
        UirTestBuilder b;
        const uint16_t specB = b.addSpecBool(3u, true);
        const uint16_t specOp = b.addSpecOp(TYPE_BOOL, spv::Op::OpLogicalNot, { specB });
        const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
                spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);
        b.beginBlock();
        b.stmtStoreGlobal(glPos);
        b.exprConst(CONST_VEC4_0001);
        const uint32_t blk = b.endBlock();
        const uint16_t fn = b.addFunc(blk);
        const uint32_t ifs = b.addIfaceSlice({ glPos });
        for (uint32_t v = 0; v < entryCount; ++v) {
            const uint32_t e = b.addEntry(1u, 0u, uint8_t(v), fn, ifs, 1u);
            if (v == 0u) {
                if (specOpElement) {
                    b.setEntrySpecConsts(e, { specB, specOp });
                } else {
                    b.setEntrySpecConsts(e, std::vector<uint16_t>(65535u, specB));
                }
            } else {
                b.rawEntry(e).specConstStart = b.rawEntry(0u).specConstStart;
                b.rawEntry(e).specConstCount = b.rawEntry(0u).specConstCount;
            }
        }
        return b.finalize();
    };
    UirPackageView pkg;
    {
        const BuiltPackage bp = build(64u, false); // 64 entries share one 65,535-element slice
        ASSERT_TRUE(bp.parseInto(pkg));
        EXPECT_EQ(pkg.entry(63u).specConstCount, 65535u);
        EXPECT_NE(pkg.entrySpecConstId(pkg.entry(63u), 65534u), kInvalidConstId);
    }
    {
        const BuiltPackage bp = build(1u, true);  // SpecOp is not a spec-constant leaf
        ASSERT_TRUE(bp.parseInto(pkg));
        EXPECT_NE(pkg.entrySpecConstId(pkg.entry(0u), 0u), kInvalidConstId);
        EXPECT_EQ(pkg.entrySpecConstId(pkg.entry(0u), 1u), kInvalidConstId);
    }
}

TEST(FilairTest, SharedMaterialTypeGraphCrossReferences) {
    // Shared and material types may reference each other in both directions; cycles through a
    // shared slot are still rejected.
    {
        UirTestBuilder b;
        const uint16_t elemF = b.addField(TYPE_VEC4, 0u);
        const uint16_t elemTy = b.addSharedStruct(3u, TF_NONE, elemF, 1u, b.addString("Elem"));
        const uint16_t arrTy = b.addArrayTypeInline(elemTy, CONST_U2, 16u);      // material
        const uint16_t blkF = b.addField(arrTy, 0u);
        const uint16_t blkTy = b.addSharedStruct(TSTRUCT_LAST, TF_IS_BLOCK, blkF, 1u,
                b.addString("Blk"));                                               // shared
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        EXPECT_EQ(pkg.type(arrTy).subTypeId, elemTy);
        EXPECT_EQ(pkg.field(pkg.type(blkTy).subTypeId).fieldTypeId, arrTy);
    }
    {
        // shared struct -> material array -> same shared struct
        UirTestBuilder b;
        const uint16_t sharedTy = uint16_t(kSharedTypeBase + 5u);
        const uint16_t arrTy = b.addArrayTypeInline(sharedTy, CONST_U2, 16u);
        const uint16_t f = b.addField(arrTy, 0u);
        EXPECT_EQ(b.addSharedStruct(5u, TF_NONE, f, 1u), sharedTy);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg));
    }
}

TEST(FilairTest, ClipSpaceFixupFieldType) {
    // Filament's clipControl is a vec2: any float vector is accepted, other field types fail.
    auto build = [](uint16_t fieldTy) {
        UirTestBuilder b;
        const uint16_t f0 = b.addField(TYPE_MAT4X4, 0u);
        b.addField(fieldTy, 64u);
        const uint16_t tyNm = b.addString("Ubo");
        const uint16_t uboTy = b.addSharedStruct(TSTRUCT_FRAME_UNIFORMS, TF_IS_BLOCK, f0, 2u, tyNm);
        GlobalRecord gr{};
        gr.storageClass = uint8_t(spv::StorageClass::Uniform);
        gr.valueTypeId = uboTy;
        gr.ptrTypeId = b.addPtrType(spv::StorageClass::Uniform, uboTy);
        gr.abiNameStrId = b.addString("ubo");
        gr.flags = GF_HAS_SET_BND;
        const uint16_t uboG = b.addSharedGlobal(TGLOB_FRAME_UNIFORMS, gr);
        const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION,
                spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);
        b.beginBlock();
        b.stmtStoreGlobal(glPos);
        b.exprClipSpaceFixup(uboG + 1u, 1u);
        b.exprConst(CONST_VEC4_0001);
        const uint32_t blk = b.endBlock();
        const uint16_t fn = b.addFunc(blk);
        b.addEntry(1u, 0u, 0u, fn, b.addIfaceSlice({ uboG, glPos }), 2u);
        return b.finalize();
    };
#if defined(FILAIR_ENABLE_GLSL)
    RehydrateOptions opts{};
    for (uint16_t ty : { uint16_t(TYPE_VEC2), uint16_t(TYPE_VEC4) }) {
        const BuiltPackage bp = build(ty);
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl)) << ty;
        EXPECT_NE(glsl.find(".x + "), std::string::npos) << glsl;
    }
    for (uint16_t ty : { uint16_t(TYPE_MAT4X4), uint16_t(TYPE_FLOAT), uint16_t(TYPE_IVEC2) }) {
        const BuiltPackage bp = build(ty);
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string glsl;
        EXPECT_FALSE(rehydrateGlsl(pkg, 0u, opts, glsl)) << ty;
    }
#else
    (void)build;
#endif
}

TEST(FilairTest, IntrinsicSpecIdRange) {
    static_assert(kIntrinsicSpecIdFirst <= SPEC_ID_EMULATE_TEXTURE_GATHER &&
            SPEC_ID_EMULATE_TEXTURE_GATHER <= kIntrinsicSpecIdLast, "intrinsic range");
    static_assert(kIntrinsicSpecIdFirst <= SPEC_ID_FLIP_RT_Y &&
            SPEC_ID_FLIP_RT_Y <= kIntrinsicSpecIdLast, "intrinsic range");
    static_assert(kIntrinsicSpecIdLast < 0x7FFu, "glslang 11-bit layoutSpecConstantId");
    static_assert(kIntrinsicSpecIdLast - kIntrinsicSpecIdFirst + 1u == 15u, "15 reserved ids");
    // Layout invariants of the shared pools.
    static_assert(kSharedTypeBase == kBuiltinTypeCount, "shared types follow built-ins");
    static_assert(kMaterialTypeBase == kSharedTypeBase + kSharedTypeCount, "type pools");
    static_assert(kMaterialGlobalBase == kSharedGlobalCount, "global pools");
    static_assert(kSharedTypeCount <= 32u && kSharedGlobalCount <= 64u, "mask widths");
    static_assert(SGLOB_LOCAL_INVOC_INDEX < SGLOB_FIRST_RESOURCE, "built-ins below resources");
    static_assert(sizeof(EntryRecord) == 32u, "EntryRecord size");
    SUCCEED();
}

TEST(FilairTest, TextBufferEdgeCases) {
    TextBuffer buf;
    ASSERT_NE(buf.data(), nullptr);
    EXPECT_EQ(buf.c_str()[0], '\0');
    EXPECT_EQ(buf.size(), 0u);
    EXPECT_EQ(buf.capacity(), 0u);
    EXPECT_TRUE(buf.empty());

    // No-op operations on unallocated buffer must stay empty and safe.
    buf.pop_back();
    buf.clear();
    buf.reset();
    buf.append(nullptr, 0u);
    buf.assign(nullptr, 0u);
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.capacity(), 0u);

    // Basic append, push_back, pop_back, NUL termination, and geometric growth.
    buf.push_back('a');
    buf += 'b';
    buf += "cd";
    EXPECT_EQ(toStdString(buf), "abcd");
    EXPECT_STREQ(buf.c_str(), "abcd");
    EXPECT_EQ(buf[0], 'a');
    EXPECT_EQ(buf.back(), 'd');
    EXPECT_GE(buf.capacity(), 32u);
    buf.pop_back();
    EXPECT_STREQ(buf.c_str(), "abc");

    // In-place self-append (fits within existing capacity).
    buf += buf;
    EXPECT_STREQ(buf.c_str(), "abcabc");
    buf.append(buf.data() + 1u, 3u);
    EXPECT_STREQ(buf.c_str(), "abcabcbca");

    // Self-append across reallocation.
    const size_t initialCap = buf.capacity();
    while (buf.size() <= initialCap) {
        buf += buf;
    }
    EXPECT_GT(buf.capacity(), initialCap);
    EXPECT_EQ(buf.size(), 36u);
    EXPECT_STREQ(buf.c_str(), "abcabcbcaabcabcbcaabcabcbcaabcabcbca");

    // Aliasing self-assign (pointer+len and C-string).
    buf.assign(buf.data() + 2u, 6u);
    EXPECT_STREQ(buf.c_str(), "cabcbc");
    buf.assign(buf.c_str() + 1u);
    EXPECT_STREQ(buf.c_str(), "abcbc");

    // reserve() preserves contents and never shrinks; clear() keeps capacity; reset() frees it.
    const size_t capBefore = buf.capacity();
    buf.reserve(4u);
    EXPECT_EQ(buf.capacity(), capBefore);
    buf.reserve(capBefore + 100u);
    EXPECT_GE(buf.capacity(), capBefore + 100u);
    EXPECT_STREQ(buf.c_str(), "abcbc");
    const size_t reservedCap = buf.capacity();
    buf.clear();
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.capacity(), reservedCap);
    EXPECT_EQ(buf.c_str()[0], '\0');
    buf.reset();
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.capacity(), 0u);
    EXPECT_EQ(buf.c_str()[0], '\0');

    // Move construction, move assignment (including self-move), and swap.
    buf.assign("hello");
    TextBuffer moved(std::move(buf));
    EXPECT_STREQ(moved.c_str(), "hello");
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(buf.capacity(), 0u);

    TextBuffer dst;
    dst.assign("world!");
    dst = std::move(moved);
    EXPECT_STREQ(dst.c_str(), "hello");
    EXPECT_TRUE(moved.empty());
    EXPECT_EQ(moved.capacity(), 0u);

    TextBuffer& alias = dst;
    dst = std::move(alias);
    EXPECT_STREQ(dst.c_str(), "hello");

    moved.assign("swap");
    dst.swap(moved);
    EXPECT_STREQ(dst.c_str(), "swap");
    EXPECT_STREQ(moved.c_str(), "hello");
}

TEST(FilairTest, adv_PrivateGlobalsGlslMslSpirv) {
#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_MSL)
    auto countSubstr = [](const std::string& s, const char* needle) -> size_t {
        size_t count = 0u;
        size_t pos = 0u;
        const size_t nlen = std::strlen(needle);
        while ((pos = s.find(needle, pos)) != std::string::npos) {
            ++count;
            pos += nlen;
        }
        return count;
    };
#endif

    // Positive: scalar, vector, non-block struct, array, and duplicate ifaceGlobals entry.
    {
        UirTestBuilder b;
        const uint16_t stF0 = b.addField(TYPE_FLOAT);
        const uint16_t stTy = b.addStructType(TF_NONE, stF0, 1u, b.addString("PrivStruct"));
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 4u);

        auto addPriv = [&](uint16_t valTy) {
            GlobalRecord gr{};
            gr.storageClass = uint8_t(spv::StorageClass::Private);
            gr.valueTypeId = valTy;
            gr.ptrTypeId = b.addPtrType(spv::StorageClass::Private, valTy);
            return b.addGlobal(gr);
        };
        const uint16_t gScalar = addPriv(TYPE_FLOAT);
        const uint16_t gVec = addPriv(TYPE_VEC4);
        const uint16_t gStruct = addPriv(stTy);
        const uint16_t gArr = addPriv(arrTy);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(gScalar);
        b.exprConst(CONST_F1);
        b.stmtStoreChainGlobal(gStruct, 1u);
        b.exprConst(CONST_I0);
        b.exprLoadGlobal(gScalar);
        b.stmtStoreChainGlobal(gArr, 1u);
        b.exprConst(CONST_I0);
        b.exprLoadChainGlobal(gStruct, 1u);
        b.exprConst(CONST_I0);
        b.stmtStoreGlobal(gVec);
        b.exprConstruct(TYPE_VEC4, 4u);
        b.exprLoadChainGlobal(gArr, 1u);
        b.exprConst(CONST_I0);
        b.exprConst(CONST_F0);
        b.exprConst(CONST_F0);
        b.exprConst(CONST_F1);
        b.stmtStoreGlobal(outC);
        b.exprLoadGlobal(gVec);
        b.endBlock();

        // Intentionally duplicate gScalar in ifaceGlobals to verify deduplication.
        const uint32_t iface = b.addIfaceSlice({ gScalar, gScalar, gVec, gStruct, gArr, outC });
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), iface, 6u, FEAT_USES_UNSAFE_ARRAY);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        (void)pkg;

#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_MSL)
        const std::string gScalarNm = "_g" + std::to_string(gScalar);
        const std::string gVecNm = "_g" + std::to_string(gVec);
        const std::string gStructNm = "_g" + std::to_string(gStruct);
        const std::string gArrNm = "_g" + std::to_string(gArr);
#endif

#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
            const size_t mainPos = glsl.find("void main()");
            ASSERT_NE(mainPos, std::string::npos) << glsl;
            const std::string header = glsl.substr(0u, mainPos);
            EXPECT_EQ(countSubstr(header, (gScalarNm + ";").c_str()), 1u) << glsl;
            EXPECT_EQ(countSubstr(header, (gVecNm + ";").c_str()), 1u) << glsl;
            EXPECT_EQ(countSubstr(header, (gStructNm + ";").c_str()), 1u) << glsl;
            EXPECT_EQ(countSubstr(header, (gArrNm + "[2];").c_str()), 1u) << glsl;
            EXPECT_NE(header.find("struct PrivStruct"), std::string::npos) << glsl;
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            const size_t mainPos = msl.find("main0(");
            ASSERT_NE(mainPos, std::string::npos) << msl;
            const size_t bodyOpen = msl.find('{', mainPos);
            ASSERT_NE(bodyOpen, std::string::npos) << msl;
            const std::string preMain = msl.substr(0u, mainPos);
            const std::string mainBody = msl.substr(bodyOpen);
            EXPECT_NE(preMain.find("struct PrivStruct"), std::string::npos) << msl;
            EXPECT_NE(preMain.find("struct spvUnsafeArray"), std::string::npos) << msl;
            EXPECT_EQ(preMain.find(gScalarNm), std::string::npos) << msl;
            EXPECT_EQ(countSubstr(mainBody, ("float " + gScalarNm + " = {};").c_str()), 1u) << msl;
            EXPECT_EQ(countSubstr(mainBody, ("float4 " + gVecNm + " = {};").c_str()), 1u) << msl;
            EXPECT_EQ(countSubstr(mainBody,
                    ("PrivStruct " + gStructNm + " = {};").c_str()), 1u) << msl;
            EXPECT_EQ(countSubstr(mainBody,
                    ("spvUnsafeArray<float, 2> " + gArrNm + " = {};").c_str()), 1u) << msl;
        }
#endif
    }

    // Negative: Private global with TypeKind::Void must fail cleanly in GLSL and MSL.
    {
        UirTestBuilder b;
        GlobalRecord badGr{};
        badGr.storageClass = uint8_t(spv::StorageClass::Private);
        badGr.valueTypeId = TYPE_VOID;
        badGr.ptrTypeId = b.addPtrType(spv::StorageClass::Private, TYPE_VOID);
        const uint16_t badG = b.addGlobal(badGr);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ badG, outC }), 2u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        (void)pkg;
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl;
            EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, glsl));
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl;
            EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl));
        }
#endif
    }
}

TEST(FilairTest, MslDuplicateNamedBlockVariantsAcrossEntries) {
#if defined(FILAIR_ENABLE_MSL)
    auto countSubstr = [](const std::string& s, const char* needle) -> size_t {
        size_t count = 0u;
        size_t pos = 0u;
        const size_t nlen = std::strlen(needle);
        while ((pos = s.find(needle, pos)) != std::string::npos) {
            ++count;
            pos += nlen;
        }
        return count;
    };

    UirTestBuilder b;
    const uint16_t fuNm = b.addString("FrameUniforms");
    const uint16_t fuVarNm = b.addString("frameUniforms");
    const uint16_t nestedNm = b.addString("NestedUbo");
    const uint16_t nestedVarNm = b.addString("nestedUbo");
    const uint16_t nestedSubNm = b.addString("NestedUbo_S0");
    const uint16_t ssboNm = b.addString("MySsbo");
    const uint16_t ssboVarNm = b.addString("mySsbo");
    const uint16_t texVarNm = b.addString("tex0");

    // Mobile variants (FF_RELAXED_PREC, 1 field on FrameUniforms).
    const uint16_t fuMobF0 = b.addField(TYPE_FLOAT, 0u, 0u, FF_RELAXED_PREC);
    const uint16_t fuMobTy = b.addSharedStruct(TSTRUCT_FRAME_UNIFORMS, TF_IS_BLOCK,
            fuMobF0, 1u, fuNm);
    const uint16_t subMobF0 = b.addField(TYPE_VEC4, 0u, 0u, FF_RELAXED_PREC);
    const uint16_t subMobTy = b.addStructType(TF_NONE, subMobF0, 1u, nestedSubNm);
    const uint16_t nestedMobF0 = b.addField(subMobTy, 0u, 0u, FF_NONE);
    const uint16_t nestedMobTy = b.addStructType(TF_IS_BLOCK, nestedMobF0, 1u, nestedNm);
    const uint16_t ssboMobF0 = b.addField(TYPE_VEC4, 0u, 0u, FF_RELAXED_PREC);
    const uint16_t ssboMobTy = b.addStructType(TF_IS_BLOCK | TF_STD430, ssboMobF0, 1u, ssboNm);

    // Desktop variants (highp, distinct 2nd field _f1 at offset 16 on FrameUniforms).
    const uint16_t fuDeskF0 = b.addField(TYPE_FLOAT, 0u, 0u, FF_NONE);
    b.addField(TYPE_VEC4, 16u, 0u, FF_NONE);
    const uint16_t fuDeskTy = b.addStructType(TF_IS_BLOCK, fuDeskF0, 2u, fuNm);
    const uint16_t subDeskF0 = b.addField(TYPE_VEC4, 0u, 0u, FF_NONE);
    const uint16_t subDeskTy = b.addStructType(TF_NONE, subDeskF0, 1u, nestedSubNm);
    const uint16_t nestedDeskF0 = b.addField(subDeskTy, 0u, 0u, FF_NONE);
    const uint16_t nestedDeskTy = b.addStructType(TF_IS_BLOCK, nestedDeskF0, 1u, nestedNm);
    const uint16_t ssboDeskF0 = b.addField(TYPE_VEC4, 0u, 0u, FF_NONE);
    const uint16_t ssboDeskTy = b.addStructType(TF_IS_BLOCK | TF_STD430, ssboDeskF0, 1u, ssboNm);

    const uint16_t gFuMob = b.addSetBndGlobal(spv::StorageClass::Uniform, fuMobTy,
            0u, 0u, "frameUniforms");
    const uint16_t gNestedMob = b.addSetBndGlobal(spv::StorageClass::Uniform, nestedMobTy,
            0u, 1u, "nestedUbo");
    const uint16_t gSsboMob = b.addSetBndGlobal(spv::StorageClass::StorageBuffer, ssboMobTy,
            0u, 2u, "mySsbo");

    const uint16_t gFuDesk = b.addSetBndGlobal(spv::StorageClass::Uniform, fuDeskTy,
            0u, 0u, "frameUniforms");
    const uint16_t gNestedDesk = b.addSetBndGlobal(spv::StorageClass::Uniform, nestedDeskTy,
            0u, 1u, "nestedUbo");
    const uint16_t gSsboDesk = b.addSetBndGlobal(spv::StorageClass::StorageBuffer, ssboDeskTy,
            0u, 2u, "mySsbo");

    const uint16_t gTex = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
            0u, 3u, "tex0");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");

    // Entry 0 (mobile): loads fuMob._f0, nestedMob._f0._f0, ssboMob._f0.
    const uint32_t b0 = b.beginBlock();
    b.stmtStoreGlobal(outC);
    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(gNestedMob, 2u);
    b.exprConst(CONST_I0);
    b.exprConst(CONST_I0);
    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(gSsboMob, 1u);
    b.exprConst(CONST_I0);
    b.exprConstruct(TYPE_VEC4, 4u);
    b.exprLoadChainGlobal(gFuMob, 1u);
    b.exprConst(CONST_I0);
    b.exprConst(CONST_F0);
    b.exprConst(CONST_F0);
    b.exprConst(CONST_F1);
    b.endBlock();

    // Entry 1 (desktop): loads fuDesk._f1, nestedDesk._f0._f0, ssboDesk._f0.
    const uint32_t b1 = b.beginBlock();
    b.stmtStoreGlobal(outC);
    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(gNestedDesk, 2u);
    b.exprConst(CONST_I0);
    b.exprConst(CONST_I0);
    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(gSsboDesk, 1u);
    b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(gFuDesk, 1u);
    b.exprConst(CONST_I1);
    b.endBlock();

    // Entry 2 (sideband-only): references only set-0 texture, pulling blocks from sideband.
    const uint32_t b2 = b.beginBlock();
    b.stmtStoreGlobal(outC);
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, gTex, TYPE_IMG_2D, 0u);
    b.exprConst(CONST_VEC2_0);
    b.endBlock();

    const uint8_t prof = b.addMslProfile({
        { 0u, 0u, 0x03u, 0u, fuVarNm, fuNm },
        { 0u, 1u, 0x03u, 0u, nestedVarNm, nestedNm },
        { 0u, 2u, 0x03u, 1u, ssboVarNm, ssboNm },
        { 0u, 3u, 0x03u, 2u, texVarNm, 0u },
    });
    b.addEntry(1u, 1u, 0u, b.addFunc(b0),
            b.addIfaceSlice({ gFuMob, gNestedMob, gSsboMob, outC }), 4u, FEAT_NONE, 0xFFFFu, prof);
    b.addEntry(2u, 1u, 0u, b.addFunc(b1),
            b.addIfaceSlice({ gFuDesk, gNestedDesk, gSsboDesk, outC }), 4u, FEAT_NONE, 0xFFFFu,
            prof);
    b.addEntry(2u, 1u, 1u, b.addFunc(b2),
            b.addIfaceSlice({ gTex, outC }), 2u, FEAT_NONE, 0xFFFFu, prof);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

    for (uint32_t e = 0u; e < 3u; ++e) {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, e, {}, msl)) << "entry=" << e;
        EXPECT_EQ(countSubstr(msl, "struct alignas(16) FrameUniforms {"), 1u) << msl;
        EXPECT_EQ(countSubstr(msl, "struct alignas(16) NestedUbo {"), 1u) << msl;
        EXPECT_EQ(countSubstr(msl, "struct alignas(16) NestedUbo_S0 {"), 1u) << msl;
        EXPECT_EQ(countSubstr(msl, "struct MySsbo {"), 1u) << msl;
        EXPECT_EQ(countSubstr(msl, "struct alignas(16) MySsbo {"), 0u) << msl;
        const size_t fuPos = msl.find("struct alignas(16) FrameUniforms {");
        ASSERT_NE(fuPos, std::string::npos);
        const size_t fuEnd = msl.find("};", fuPos);
        ASSERT_NE(fuEnd, std::string::npos);
        const std::string fuDef = msl.substr(fuPos, fuEnd - fuPos);
        if (e == 1u) {
            EXPECT_NE(fuDef.find("_f1;"), std::string::npos) << fuDef;
        } else {
            EXPECT_EQ(fuDef.find("_f1;"), std::string::npos) << fuDef;
        }
    }
#endif
}

TEST(FilairTest, adv_MslSubpassFramebufferFetch) {
#if defined(FILAIR_ENABLE_MSL)
    // 1. Non-zero inputAttachmentIndex, int4/uint4 formats, RelaxedHalf16, and ascending order.
    {
        UirTestBuilder b;
        const uint16_t imgF = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t imgI = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 1u);
        const uint16_t imgU = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 2u);
        auto addSub = [&](uint16_t imgTy, uint8_t attIdx, const char* name) {
            GlobalRecord gr{};
            gr.storageClass = uint8_t(spv::StorageClass::UniformConstant);
            gr.setOrBuiltIn = uint8_t(2u | (attIdx << 4u));
            gr.bindingOrLoc = 0u;
            gr.valueTypeId = imgTy;
            gr.ptrTypeId = b.addPtrType(spv::StorageClass::UniformConstant, imgTy);
            gr.abiNameStrId = b.addString(name);
            gr.flags = GF_HAS_SET_BND | GF_HAS_INPUT_ATT;
            return b.addGlobal(gr);
        };
        const uint16_t subU2 = addSub(imgU, 2u, "subU2");
        const uint16_t subI1 = addSub(imgI, 1u, "subI1");
        const uint16_t subF0 = addSub(imgF, 0u, "subF0");
        const uint16_t outF = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outF");
        const uint16_t outI = b.addIoGlobal(spv::StorageClass::Output, TYPE_IVEC4, 1u,
                GF_NONE, "outI");
        const uint16_t outU = b.addIoGlobal(spv::StorageClass::Output, TYPE_UVEC4, 2u,
                GF_NONE, "outU");

        const uint32_t rootB = b.beginBlock();
        // Reference attachment 2, then 1, then 0 to verify ascending [[color(N)]] order.
        b.stmtStoreGlobal(outU);
        b.exprTexOp(TYPE_UVEC4, spv::Op::OpImageRead, 0u, subU2, imgU, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.stmtStoreGlobal(outI);
        b.exprTexOp(TYPE_IVEC4, spv::Op::OpImageRead, 0u, subI1, imgI, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.stmtStoreGlobal(outF);
        b.exprWidthCast(TYPE_VEC4, PrecisionClass::High32);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subF0, imgF, 0u,
                PrecisionClass::RelaxedHalf16);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();

        b.addEntry(1u, 1u, 0u, b.addFunc(rootB),
                b.addIfaceSlice({ subU2, subI1, subF0, outF, outI, outU }), 6u, FEAT_USES_SUBPASS);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        const size_t p0 = msl.find("float4 subF0 [[color(0)]]");
        const size_t p1 = msl.find("int4 subI1 [[color(1)]]");
        const size_t p2 = msl.find("uint4 subU2 [[color(2)]]");
        ASSERT_NE(p0, std::string::npos) << msl;
        ASSERT_NE(p1, std::string::npos) << msl;
        ASSERT_NE(p2, std::string::npos) << msl;
        EXPECT_LT(p0, p1);
        EXPECT_LT(p1, p2);
        EXPECT_NE(msl.find("half4(subF0)"), std::string::npos) << msl;
        EXPECT_EQ(msl.find("gl_FragCoord"), std::string::npos) << msl;
        EXPECT_EQ(msl.find("spvDescriptorSet2"), std::string::npos) << msl;
    }

    // 2. Coexistence of MaterialParams UBO at (set=2, binding=0) + subpassInput at (set=2, bnd=0).
    {
        UirTestBuilder b;
        const uint16_t uboNm = b.addString("MaterialParams");
        const uint16_t uboVarNm = b.addString("materialParams");
        const uint16_t uF0 = b.addField(TYPE_FLOAT, 0u, 0u, FF_NONE);
        const uint16_t uTy = b.addStructType(TF_IS_BLOCK, uF0, 1u, uboNm);
        const uint16_t uG = b.addSetBndGlobal(spv::StorageClass::Uniform, uTy,
                2u, 0u, "materialParams");
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        GlobalRecord subGr{};
        subGr.storageClass = uint8_t(spv::StorageClass::UniformConstant);
        subGr.setOrBuiltIn = 2u;
        subGr.bindingOrLoc = 0u;
        subGr.valueTypeId = imgSub;
        subGr.ptrTypeId = b.addPtrType(spv::StorageClass::UniformConstant, imgSub);
        subGr.abiNameStrId = b.addString("materialParams_colorBuffer");
        subGr.flags = GF_HAS_SET_BND | GF_HAS_INPUT_ATT;
        const uint16_t subG = b.addGlobal(subGr);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprBinary(BOP_VEC_TIMES_S);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.exprLoadChainGlobal(uG, 1u);
        b.exprConst(CONST_I0);
        b.endBlock();

        const uint8_t prof = b.addMslProfile({
            { 2u, 0u, 0x03u, 0u, uboVarNm, uboNm },
        });
        b.addEntry(1u, 1u, 0u, b.addFunc(rootB),
                b.addIfaceSlice({ uG, subG, outC }), 3u, FEAT_USES_SUBPASS, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("constant MaterialParams* materialParams [[id(0)]];"),
                std::string::npos) << msl;
        EXPECT_NE(msl.find("float4 materialParams_colorBuffer [[color(0)]]"),
                std::string::npos) << msl;
        EXPECT_EQ(msl.find("spvDescriptorSet2.materialParams_colorBuffer"),
                std::string::npos) << msl;
    }

    // 3. Dead-pruned subpassLoad under FOLD_AND_PRUNE omits [[color(0)]].
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        GlobalRecord subGr{};
        subGr.storageClass = uint8_t(spv::StorageClass::UniformConstant);
        subGr.setOrBuiltIn = 2u;
        subGr.valueTypeId = imgSub;
        subGr.ptrTypeId = b.addPtrType(spv::StorageClass::UniformConstant, imgSub);
        subGr.abiNameStrId = b.addString("deadSub");
        subGr.flags = GF_HAS_SET_BND | GF_HAS_INPUT_ATT;
        const uint16_t subG = b.addGlobal(subGr);
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint16_t scFalse = b.addSpecBool(10u, false);

        const uint32_t thenB = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();

        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprConst(CONST_VEC4_1);
        b.stmtIfElse(thenB + 1u, 0u);
        b.exprConst(scFalse);
        b.endBlock();

        const uint32_t eIdx = b.addEntry(1u, 1u, 0u, b.addFunc(rootB),
                b.addIfaceSlice({ subG, outC }), 2u, FEAT_USES_SUBPASS);
        b.setEntrySpecConsts(eIdx, { scFalse });
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string msl;
        RehydrateOptions opts{};
        opts.specMode = SpecConstMode::FOLD_AND_PRUNE;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, opts, msl));
        EXPECT_EQ(msl.find("deadSub"), std::string::npos) << msl;
    }

    // 4. Fail-loud: duplicate color(0) slot across two distinct subpass globals.
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        auto addSub0 = [&](const char* nm) {
            GlobalRecord gr{};
            gr.storageClass = uint8_t(spv::StorageClass::UniformConstant);
            gr.setOrBuiltIn = 2u;
            gr.valueTypeId = imgSub;
            gr.ptrTypeId = b.addPtrType(spv::StorageClass::UniformConstant, imgSub);
            gr.abiNameStrId = b.addString(nm);
            gr.flags = GF_HAS_SET_BND | GF_HAS_INPUT_ATT;
            return b.addGlobal(gr);
        };
        const uint16_t sA = addSub0("subA");
        const uint16_t sB = addSub0("subB");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprBinary(BOP_FADD);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sA, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sB, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ sA, sB, outC }), 3u,
                FEAT_USES_SUBPASS);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string msl;
        EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl));
    }

    // 5. Fail-loud: SubpassData in vertex stage (stage == 0) and storage-image OpImageRead.
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        GlobalRecord subGr{};
        subGr.storageClass = uint8_t(spv::StorageClass::UniformConstant);
        subGr.setOrBuiltIn = 2u;
        subGr.valueTypeId = imgSub;
        subGr.ptrTypeId = b.addPtrType(spv::StorageClass::UniformConstant, imgSub);
        subGr.abiNameStrId = b.addString("vsSub");
        subGr.flags = GF_HAS_SET_BND | GF_HAS_INPUT_ATT;
        const uint16_t subG = b.addGlobal(subGr);
        const uint16_t posG = b.addBuiltInGlobal(SGLOB_POSITION, spv::StorageClass::Output,
                TYPE_VEC4, spv::BuiltIn::Position);
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(posG);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 0u, 0u, b.addFunc(rootB), b.addIfaceSlice({ subG, posG }), 2u,
                FEAT_USES_SUBPASS);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string msl;
        EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl));
    }
    {
        UirTestBuilder b;
        const uint16_t imgStor = b.addImageType(spv::Dim::Dim2D, TF_IMAGE_STORAGE, 0u,
                uint16_t(spv::ImageFormat::Rgba32f));
        const uint16_t storG = b.addSetBndGlobal(spv::StorageClass::UniformConstant, imgStor,
                2u, 0u, "storImg");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t rootB = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, storG, imgStor, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(rootB), b.addIfaceSlice({ storG, outC }), 2u,
                FEAT_USES_STORAGE_IMAGE);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string msl;
        EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl));
    }
#endif
}

TEST(FilairTest, MslOperatorParenthesizationWarnings) {
    UirTestBuilder b;
    const uint16_t inU = b.addIoGlobal(spv::StorageClass::Input, TYPE_UINT, 0u, GF_FLAT, "inU");
    const uint16_t inF0 = b.addIoGlobal(spv::StorageClass::Input, TYPE_FLOAT, 1u, GF_NONE, "inF0");
    const uint16_t inF1 = b.addIoGlobal(spv::StorageClass::Input, TYPE_FLOAT, 2u, GF_NONE, "inF1");
    const uint16_t outU0 = b.addIoGlobal(spv::StorageClass::Output, TYPE_UINT, 0u,
            GF_NONE, "outU0");
    const uint16_t outU1 = b.addIoGlobal(spv::StorageClass::Output, TYPE_UINT, 1u,
            GF_NONE, "outU1");
    const uint16_t outU2 = b.addIoGlobal(spv::StorageClass::Output, TYPE_UINT, 2u,
            GF_NONE, "outU2");
    const uint16_t outU3 = b.addIoGlobal(spv::StorageClass::Output, TYPE_UINT, 3u,
            GF_NONE, "outU3");
    const uint16_t cAllOnes = b.addConstScalar32(TYPE_UINT, 4294967295u);
    const uint16_t c32 = b.addConstScalar32(TYPE_UINT, 32u);
    const uint16_t lvB0 = b.addLocalVar(TYPE_BOOL);
    const uint16_t lvB1 = b.addLocalVar(TYPE_BOOL);
    const uint16_t lvB2 = b.addLocalVar(TYPE_BOOL);
    const uint16_t lvR0 = b.addLocalVar(TYPE_BOOL);
    const uint16_t lvR1 = b.addLocalVar(TYPE_BOOL);

    const uint32_t rootB = b.beginBlock();
    // 1. Shift + additive (exact gtao.mat pattern & LHS+RHS) plus non-warning mul+shift.
    b.stmtStoreGlobal(outU0);
    b.exprBinary(BOP_SHR_LOGICAL, PrecisionClass::High32, TYPE_UINT);
    b.exprConst(cAllOnes);
    b.exprBinary(BOP_ISUB, PrecisionClass::High32, TYPE_UINT);
    b.exprConst(c32);
    b.exprLoadGlobal(inU);

    b.stmtStoreGlobal(outU1);
    b.exprBinary(BOP_SHL, PrecisionClass::High32, TYPE_UINT);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_UINT);
    b.exprLoadGlobal(inU);
    b.exprConst(CONST_U1);
    b.exprBinary(BOP_ISUB, PrecisionClass::High32, TYPE_UINT);
    b.exprLoadGlobal(inU);
    b.exprConst(CONST_U1);

    b.stmtStoreGlobal(outU2);
    b.exprBinary(BOP_SHR_LOGICAL, PrecisionClass::High32, TYPE_UINT);
    b.exprBinary(BOP_IMUL, PrecisionClass::High32, TYPE_UINT);
    b.exprLoadGlobal(inU);
    b.exprConst(CONST_U2);
    b.exprConst(CONST_U1);

    // 2. Bitwise combinations: ((inU & 1u) | (inU ^ 2u)) + (inU | (inU & 3u)) + ((inU&1)^(inU&2))
    b.stmtStoreGlobal(outU3);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_UINT);
    b.exprBinary(BOP_IADD, PrecisionClass::High32, TYPE_UINT);
    b.exprBinary(BOP_BIT_OR, PrecisionClass::High32, TYPE_UINT);
    b.exprBinary(BOP_BIT_AND, PrecisionClass::High32, TYPE_UINT);
    b.exprLoadGlobal(inU);
    b.exprConst(CONST_U1);
    b.exprBinary(BOP_BIT_XOR, PrecisionClass::High32, TYPE_UINT);
    b.exprLoadGlobal(inU);
    b.exprConst(CONST_U2);
    b.exprBinary(BOP_BIT_OR, PrecisionClass::High32, TYPE_UINT);
    b.exprLoadGlobal(inU);
    b.exprBinary(BOP_BIT_AND, PrecisionClass::High32, TYPE_UINT);
    b.exprLoadGlobal(inU);
    b.exprConst(CONST_U3);
    b.exprBinary(BOP_BIT_XOR, PrecisionClass::High32, TYPE_UINT);
    b.exprBinary(BOP_BIT_AND, PrecisionClass::High32, TYPE_UINT);
    b.exprLoadGlobal(inU);
    b.exprConst(CONST_U1);
    b.exprBinary(BOP_BIT_AND, PrecisionClass::High32, TYPE_UINT);
    b.exprLoadGlobal(inU);
    b.exprConst(CONST_U2);

    // 3. Logical combinations: (_l0 && _l1) || (_l1 && _l2) and BOP_FUNORD_EQ(inF0, inF1) || _l0
    b.stmtStoreLocal(lvB0);
    b.exprBinary(BOP_IEQ);
    b.exprLoadGlobal(inU);
    b.exprConst(CONST_U0);
    b.stmtStoreLocal(lvB1);
    b.exprBinary(BOP_IEQ);
    b.exprLoadGlobal(inU);
    b.exprConst(CONST_U1);
    b.stmtStoreLocal(lvB2);
    b.exprBinary(BOP_IEQ);
    b.exprLoadGlobal(inU);
    b.exprConst(CONST_U2);

    b.stmtStoreLocal(lvR0);
    b.exprBinary(BOP_LOGICAL_OR);
    b.exprBinary(BOP_LOGICAL_AND);
    b.exprLoadLocal(lvB0);
    b.exprLoadLocal(lvB1);
    b.exprBinary(BOP_LOGICAL_AND);
    b.exprLoadLocal(lvB1);
    b.exprLoadLocal(lvB2);

    b.stmtStoreLocal(lvR1);
    b.exprBinary(BOP_LOGICAL_OR);
    b.exprBinary(BOP_FUNORD_EQ);
    b.exprLoadGlobal(inF0);
    b.exprLoadGlobal(inF1);
    b.exprLoadLocal(lvB0);
    b.endBlock();

    b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 5u),
            b.addIfaceSlice({ inU, inF0, inF1, outU0, outU1, outU2, outU3 }), 7u);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    (void)pkg;

#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("4294967295u >> (32u - in.inU)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("(in.inU + 1u) << (in.inU - 1u)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("in.inU * 2u >> 1u"), std::string::npos) << msl;
        EXPECT_NE(msl.find("(in.inU & 1u) | (in.inU ^ 2u)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("in.inU | (in.inU & 3u)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("(in.inU & 1u) ^ (in.inU & 2u)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("(_l0 && _l1) || (_l1 && _l2)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("(!(in.inF0 < in.inF1) && !(in.inF0 > in.inF1)) || _l0"),
                std::string::npos) << msl;
    }
#endif
}

// ============================================================================
// Multi-Function IR (HDR_HAS_FUNC_EXT) Tests
// ============================================================================

void expectAllBackendsReject(const UirPackageView& pkg, uint32_t entryIdx = 0u,
        const RehydrateOptions& opts = {}) {
    (void)pkg;
    (void)entryIdx;
    (void)opts;
#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl = "dirty";
        EXPECT_FALSE(rehydrateGlsl(pkg, entryIdx, opts, glsl));
        EXPECT_TRUE(glsl.empty());
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl = "dirty";
        EXPECT_FALSE(rehydrateMsl(pkg, entryIdx, opts, msl));
        EXPECT_TRUE(msl.empty());
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv = { 0xDEADBEEFu };
        EXPECT_FALSE(rehydrateSpirv(pkg, entryIdx, opts, spv));
        EXPECT_TRUE(spv.empty());
    }
#endif
}

// Group 1: Call chains (depth >= 3), diamond DAG, out-of-order funcId (callee > caller),
// shared deduplicated block, FUNC_NOINLINE, () -> void OpTypeFunction reuse, OpTypePointer dedup,
// and StmtCall discarding a non-void return value.
TEST(FilairTest, MultiFunc_CallGraphDagSharedBlockAndNoInline) {
    UirTestBuilder b;
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "o");
    const uint32_t bShared = b.beginBlock();
    b.stmtReturn();
    b.endBlock();

    // Forward-declared funcIds:
    //   0: entry (calls 1, 2, 3, 4; discards 1 via StmtCall and consumes 1 via ExprCall)
    //   1: midA (callee > caller -> calls 5 and 6) [diamond top]
    //   2: voidHelperA (uses shared bShared; reuses voidFnTypeId)
    //   3: voidHelperB (uses shared bShared; reuses voidFnTypeId)
    //   4: midB (calls 5) [diamond right]
    //   5: deepMid (calls 6) [depth 3: 0 -> 1 -> 5 -> 6]
    //   6: leaf (FUNC_NOINLINE, takes Function ptr to float, returns float)
    const uint32_t entryLvStart = b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL);
    const uint32_t midALvStart = b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL);
    const uint32_t midBLvStart = b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL);
    const uint32_t deepLvStart = b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL);
    const uint32_t leafLvStart = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_INOUT);

    const uint32_t bEntry = b.beginBlock();
    b.stmtStoreLocal(0u);
    b.exprConst(CONST_F1);
    b.stmtCall(2u, {}, 0u);
    b.stmtCall(3u, {}, 0u);
    // StmtCall discarding a non-void callee's return value:
    b.stmtCall(1u, {}, 0u);
    b.stmtLet();
    b.exprCall(1u, {}, 0u);
    b.stmtLet();
    b.exprCall(4u, {}, 0u);
    b.stmtStoreGlobal(outC);
    b.exprConstruct(TYPE_VEC4, 4u);
    b.exprLocalLet(1u);
    b.exprLocalLet(0u);
    b.exprLoadLocal(0u);
    b.exprConst(CONST_F1);
    b.endBlock();

    const uint32_t bMidA = b.beginBlock();
    b.stmtStoreLocal(0u);
    b.exprConst(CONST_F2);
    b.stmtReturnVal();
    b.exprBinary(BOP_FADD);
    b.exprCall(5u, {}, 0u);
    b.exprCall(6u, { 0u }, 0u);
    b.endBlock();

    const uint32_t bMidB = b.beginBlock();
    b.stmtStoreLocal(0u);
    b.exprConst(CONST_F0P5);
    b.stmtReturnVal();
    b.exprBinary(BOP_FADD);
    b.exprCall(5u, {}, 0u);
    b.exprLoadLocal(0u);
    b.endBlock();

    const uint32_t bDeep = b.beginBlock();
    b.stmtStoreLocal(0u);
    b.exprConst(CONST_F4);
    b.stmtReturnVal();
    b.exprCall(6u, { 0u }, 0u);
    b.endBlock();

    const uint32_t bLeaf = b.beginBlock();
    b.stmtStoreLocal(0u);
    b.exprBinary(BOP_FADD);
    b.exprLoadLocal(0u);
    b.exprConst(CONST_F1);
    b.stmtReturnVal();
    b.exprLoadLocal(0u);
    b.endBlock();

    b.enableFuncExt();
    const uint16_t f0 = b.addFunc(bEntry, uint16_t(entryLvStart), 1u);
    const uint16_t f1 = b.addHelperFunc(bMidA, TYPE_FLOAT, 0u, midALvStart, 1u);
    const uint16_t f2 = b.addHelperFunc(bShared, TYPE_VOID, 0u, 0u, 0u);
    const uint16_t f3 = b.addHelperFunc(bShared, TYPE_VOID, 0u, 0u, 0u);
    const uint16_t f4 = b.addHelperFunc(bMidB, TYPE_FLOAT, 0u, midBLvStart, 1u);
    const uint16_t f5 = b.addHelperFunc(bDeep, TYPE_FLOAT, 0u, deepLvStart, 1u);
    const uint16_t f6 = b.addHelperFunc(bLeaf, TYPE_FLOAT, 1u, leafLvStart, 1u, FUNC_NOINLINE);
    ASSERT_EQ(f0, 0u);
    ASSERT_EQ(f1, 1u);
    ASSERT_EQ(f2, 2u);
    ASSERT_EQ(f3, 3u);
    ASSERT_EQ(f4, 4u);
    ASSERT_EQ(f5, 5u);
    ASSERT_EQ(f6, 6u);

    b.addEntry(2u, 1u, 0u, f0, b.addIfaceSlice({ outC }), 1u);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    EXPECT_TRUE(pkg.hasFuncExt());
    (void)pkg;

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        const size_t posLeaf = glsl.find("float _fn6(inout float _l0)");
        const size_t posDeep = glsl.find("float _fn5()");
        const size_t posMidA = glsl.find("float _fn1()");
        const size_t posMain = glsl.find("void main()");
        ASSERT_NE(posLeaf, std::string::npos) << glsl;
        ASSERT_NE(posDeep, std::string::npos) << glsl;
        ASSERT_NE(posMidA, std::string::npos) << glsl;
        ASSERT_NE(posMain, std::string::npos) << glsl;
        EXPECT_LT(posLeaf, posDeep);
        EXPECT_LT(posDeep, posMidA);
        EXPECT_LT(posMidA, posMain);
        EXPECT_NE(glsl.find("_fn1();\n"), std::string::npos) << glsl;
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_EQ(msl.find("noinline"), std::string::npos) << msl;
        const size_t posLeaf = msl.find("static float _fn6(thread float& _l0)");
        const size_t posDeep = msl.find("static float _fn5()");
        const size_t posMidA = msl.find("static float _fn1()");
        const size_t posMain = msl.find("fragment main0_out main0(");
        ASSERT_NE(posLeaf, std::string::npos) << msl;
        ASSERT_NE(posDeep, std::string::npos) << msl;
        ASSERT_NE(posMidA, std::string::npos) << msl;
        ASSERT_NE(posMain, std::string::npos) << msl;
        EXPECT_LT(posLeaf, posDeep);
        EXPECT_LT(posDeep, posMidA);
        EXPECT_LT(posMidA, posMain);
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        EXPECT_TRUE(validateSpirvVk11(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_EQ(info.countOpcode(spv::Op::OpFunction), 7u);
        // 3 distinct signatures: ()->void (shared by f0,f2,f3), ()->float (f1,f4,f5),
        // (ptr:Function float)->float (f6).
        EXPECT_EQ(info.countOpcode(spv::Op::OpTypeFunction), 3u);
        // 2 distinct pointer types: Output vec4 and canonicalized Function float (5 distinct
        // Pointer TypeRecords were allocated by addLocalVarEx!).
        EXPECT_EQ(info.countOpcode(spv::Op::OpTypePointer), 2u);
        const size_t dontInlineCnt = size_t(std::count(info.functionControls.begin(),
                info.functionControls.end(), uint32_t(spv::FunctionControlMask::DontInline)));
        EXPECT_EQ(dontInlineCnt, 1u);
    }
#endif
}

// Group 2: LVF_PARAM_VAL / IN / OUT / INOUT across scalars, vectors, matrices, nested structs,
// arrays, interleaved params, nested ExprCall inside VAL arg, and 3-level Function-ptr forwarding.
TEST(FilairTest, MultiFunc_ValueAndFunctionPtrParamsAndForwarding) {
    UirTestBuilder b;
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "o");
    const uint16_t innerF0 = b.addField(TYPE_VEC2, 0u);
    const uint16_t innerSt = b.addStructType(TF_NONE, innerF0, 1u);
    const uint16_t outerF0 = b.addField(innerSt, 0u);
    b.addField(TYPE_MAT2X2, 8u);
    const uint16_t outerSt = b.addStructType(TF_NONE, outerF0, 2u);
    const uint16_t arrVec4 = b.addArrayTypeInline(TYPE_VEC4, CONST_U2, 16u);
    const uint16_t arrSt = b.addArrayTypeInline(innerSt, CONST_U2, 8u);
    const uint16_t cArrVec4 = b.addConstNull(arrVec4);
    const uint16_t cArrSt = b.addConstNull(arrSt);
    const uint16_t cOuter = b.addConstNull(outerSt);

    // Helper 0 (fId=0): simple scalar VAL -> float (used nested inside VAL arg!)
    const uint32_t fAddLv = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_VAL);
    const uint32_t bAdd = b.beginBlock();
    b.stmtReturnVal();
    b.exprBinary(BOP_FADD);
    b.exprLoadLocal(0u);
    b.exprConst(CONST_F1);
    b.endBlock();
    const uint16_t fAdd = b.addHelperFunc(bAdd, TYPE_FLOAT, 1u, fAddLv, 1u);

    // Helper 1 (fId=1): leaf taking (IN float, INOUT float, OUT vec4) -> void
    const uint32_t fLeafLv = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_IN);
    b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_INOUT);
    b.addLocalVarEx(TYPE_VEC4, LVF_PARAM_OUT);
    const uint32_t bLeaf = b.beginBlock();
    b.stmtStoreLocal(1u);
    b.exprBinary(BOP_FADD);
    b.exprLoadLocal(0u);
    b.exprLoadLocal(1u);
    b.stmtStoreLocal(2u);
    b.exprConstruct(TYPE_VEC4, 4u);
    b.exprLoadLocal(1u);
    b.exprLoadLocal(0u);
    b.exprConst(CONST_F0);
    b.exprConst(CONST_F1);
    b.endBlock();
    const uint16_t fLeaf = b.addHelperFunc(bLeaf, TYPE_VOID, 3u, fLeafLv, 3u);

    // Helper 2 (fId=2): mid forwarding IN->IN, INOUT->INOUT, INOUT->IN, OUT->OUT
    const uint32_t fMidLv = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_IN);
    b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_INOUT);
    b.addLocalVarEx(TYPE_VEC4, LVF_PARAM_OUT);
    const uint32_t bMid = b.beginBlock();
    b.stmtCall(fLeaf, { 0u, 1u, 2u }, 0u);
    b.stmtCall(fLeaf, { 1u, 1u, 2u }, 0u); // forward INOUT as IN
    b.endBlock();
    const uint16_t fMid = b.addHelperFunc(bMid, TYPE_VOID, 3u, fMidLv, 3u);

    // Helper 3 (fId=3): interleaved (VAL float, INOUT vec4[2], VAL outerSt, IN innerSt[2]) -> vec4
    const uint32_t fMixLv = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_VAL);
    b.addLocalVarEx(arrVec4, LVF_PARAM_INOUT);
    b.addLocalVarEx(outerSt, LVF_PARAM_VAL);
    b.addLocalVarEx(arrSt, LVF_PARAM_IN);
    const uint32_t bMix = b.beginBlock();
    b.stmtStoreChainLocal(1u, 1u);
    b.exprConst(CONST_I0);
    b.exprConstruct(TYPE_VEC4, 4u);
    b.exprLoadLocal(0u);
    b.exprExtract({ 0u, 0u, 0u });
    b.exprLoadLocal(2u);
    b.exprLoadChainLocal(3u, 3u);
    b.exprConst(CONST_I0);
    b.exprConst(CONST_I0);
    b.exprConst(CONST_I0);
    b.exprConst(CONST_F1);
    b.stmtReturnVal();
    b.exprLoadChainLocal(1u, 1u);
    b.exprConst(CONST_I0);
    b.endBlock();
    const uint16_t fMix = b.addHelperFunc(bMix, TYPE_VEC4, 4u, fMixLv, 4u);

    const uint32_t eLv = b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL);
    b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL);
    b.addLocalVarEx(TYPE_VEC4, LVF_LOCAL);
    b.addLocalVarEx(arrVec4, LVF_LOCAL);
    b.addLocalVarEx(arrSt, LVF_LOCAL);
    const uint32_t bEntry = b.beginBlock();
    b.stmtStoreLocal(0u); b.exprConst(CONST_F1);
    b.stmtStoreLocal(1u); b.exprConst(CONST_F2);
    b.stmtStoreLocal(3u); b.exprConst(cArrVec4);
    b.stmtStoreLocal(4u); b.exprConst(cArrSt);
    b.stmtCall(fMid, { 0u, 1u, 2u }, 0u);
    b.stmtStoreGlobal(outC);
    b.exprBinary(BOP_FADD);
    b.exprLoadLocal(2u);
    // Nested ExprCall(fAdd) inside first VAL arg exercises callPtrArgs reallocation safety:
    b.exprCall(fMix, { 3u, 4u }, 2u);
    b.exprCall(fAdd, {}, 1u);
    b.exprLoadLocal(0u);
    b.exprConst(cOuter);
    b.endBlock();

    const uint16_t fEntry = b.addFunc(bEntry, uint16_t(eLv), 5u);
    b.addEntry(2u, 1u, 0u, fEntry, b.addIfaceSlice({ outC }), 1u, FEAT_USES_UNSAFE_ARRAY);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    (void)pkg;

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        // No `const` on LVF_PARAM_VAL (Adreno #5294); single array dim (no [2][2]).
        EXPECT_NE(glsl.find("float _fn0(float _l0)"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("void _fn1(in float _l0, inout float _l1, out vec4 _l2)"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find("inout vec4 _l1[2]"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("[2][2]"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("const float _l0"), std::string::npos) << glsl;
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("static float _fn0(float _l0)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("thread const float& _l0, thread float& _l1, thread float4& _l2"),
                std::string::npos) << msl;
        EXPECT_NE(msl.find("thread spvUnsafeArray<float4, 2>& _l1"), std::string::npos) << msl;
        EXPECT_NE(msl.find("thread const spvUnsafeArray<"), std::string::npos) << msl;
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        // topoOrder is [fLeaf(3), fMid(3), fMix(4), fAdd(1)] = 11 params; indices 6, 8, and 10
        // are LVF_PARAM_VAL SSA params and must NEVER be passed to OpLoad!
        ASSERT_EQ(info.paramIds.size(), 11u);
        for (const size_t pi : { size_t(6u), size_t(8u), size_t(10u) }) {
            EXPECT_EQ(std::find(info.loadPtrIds.begin(), info.loadPtrIds.end(), info.paramIds[pi]),
                    info.loadPtrIds.end()) << "val param index " << pi;
        }
    }
#endif
}

// Group 3: First-class UniformConstant sampler params (LVF_PARAM_UC & LVF_PARAM_UC_EXT):
// 2D, 2DArray, 2DArrayShadow (MSL non-depth + spvDepthCast), Cube, 3D, external 2D (ESSL vs
// desktop + ES300 gather rejection via sref.isExternal), depth-3 forwarding, ExprImageQuery,
// precision mismatch both directions, single FUNC_NOINLINE helper called with 2 distinct globals,
// bare Image OpImageFetch, and bare Sampler forwarding in SPIR-V.
TEST(FilairTest, MultiFunc_UniformConstantSamplerParams) {
    UirTestBuilder b;
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "o");
    const uint16_t uv = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC4, 0u, GF_NONE, "uv");
    const uint16_t g2dA = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
            2u, 0u, "t2dA", GF_NONE, PrecisionClass::High32);
    const uint16_t g2dB = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
            2u, 1u, "t2dB", GF_RELAXED, PrecisionClass::RelaxedKeep32OnMsl);
    const uint16_t gArr = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D_ARR,
            2u, 2u, "tArr");
    const uint16_t gShw = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
            TYPE_SIMG_2D_ARR_SHW, 2u, 3u, "tShw");
    const uint16_t gCube = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_CUBE,
            2u, 4u, "tCube");
    const uint16_t g3d = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_3D,
            2u, 5u, "t3d");
    const uint16_t gExt = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
            2u, 6u, "tExt", GF_EXTERNAL_2D);
    const uint16_t gBareImg = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_IMG_2D,
            2u, 7u, "tImg");

    const uint16_t s2dANm = b.rawMatGlobals()[g2dA - kMaterialGlobalBase].abiNameStrId;
    const uint16_t s2dBNm = b.rawMatGlobals()[g2dB - kMaterialGlobalBase].abiNameStrId;
    const uint16_t sArrNm = b.rawMatGlobals()[gArr - kMaterialGlobalBase].abiNameStrId;
    const uint16_t sShwNm = b.rawMatGlobals()[gShw - kMaterialGlobalBase].abiNameStrId;
    const uint16_t sCubeNm = b.rawMatGlobals()[gCube - kMaterialGlobalBase].abiNameStrId;
    const uint16_t s3dNm = b.rawMatGlobals()[g3d - kMaterialGlobalBase].abiNameStrId;
    const uint16_t sExtNm = b.rawMatGlobals()[gExt - kMaterialGlobalBase].abiNameStrId;
    const uint16_t sImgNm = b.rawMatGlobals()[gBareImg - kMaterialGlobalBase].abiNameStrId;

    // fLeaf2d (FUNC_NOINLINE, mediump param called with BOTH highp g2dA and mediump g2dB)
    const uint32_t lvLeaf2d = b.addLocalVarEx(TYPE_SIMG_2D, LVF_PARAM_UC,
            PrecisionClass::RelaxedKeep32OnMsl);
    b.addLocalVarEx(TYPE_VEC2, LVF_PARAM_VAL);
    const uint32_t bLeaf2d = b.beginBlock();
    b.stmtLet();
    b.exprImageQuery(TYPE_IVEC2, spv::Op::OpImageQuerySizeLod, kSamplerParamFlag | 0u,
            TYPE_IMG_2D, 1u);
    b.exprConst(CONST_I0);
    b.stmtReturnVal();
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, kSamplerParamFlag | 0u,
            TYPE_IMG_2D, 0u);
    b.exprLoadLocal(1u);
    b.endBlock();
    const uint16_t fLeaf2d = b.addHelperFunc(bLeaf2d, TYPE_VEC4, 2u, lvLeaf2d, 2u, FUNC_NOINLINE);

    // fFwd1 (highp param receiving mediump g2dB -> tests both precision mismatch directions)
    const uint32_t lvFwd1 = b.addLocalVarEx(TYPE_SIMG_2D, LVF_PARAM_UC, PrecisionClass::High32);
    b.addLocalVarEx(TYPE_VEC2, LVF_PARAM_VAL);
    const uint32_t bFwd1 = b.beginBlock();
    b.stmtReturnVal();
    b.exprCall(fLeaf2d, { UirTestBuilder::ucParamArg(0u) }, 1u);
    b.exprLoadLocal(1u);
    b.endBlock();
    const uint16_t fFwd1 = b.addHelperFunc(bFwd1, TYPE_VEC4, 2u, lvFwd1, 2u);

    // fFwd2 (depth-3 transitive UC forwarding: entry -> fFwd2 -> fFwd1 -> fLeaf2d)
    const uint32_t lvFwd2 = b.addLocalVarEx(TYPE_SIMG_2D, LVF_PARAM_UC, PrecisionClass::High32);
    b.addLocalVarEx(TYPE_VEC2, LVF_PARAM_VAL);
    const uint32_t bFwd2 = b.beginBlock();
    b.stmtReturnVal();
    b.exprCall(fFwd1, { UirTestBuilder::ucParamArg(0u) }, 1u);
    b.exprLoadLocal(1u);
    b.endBlock();
    const uint16_t fFwd2 = b.addHelperFunc(bFwd2, TYPE_VEC4, 2u, lvFwd2, 2u);

    // fMulti: (2DArray, 2DArrayShadow, Cube, 3D, ext2D, bareImg, vec4 uv) -> vec4
    const uint32_t lvMulti = b.addLocalVarEx(TYPE_SIMG_2D_ARR, LVF_PARAM_UC);
    b.addLocalVarEx(TYPE_SIMG_2D_ARR_SHW, LVF_PARAM_UC);
    b.addLocalVarEx(TYPE_SIMG_CUBE, LVF_PARAM_UC);
    b.addLocalVarEx(TYPE_SIMG_3D, LVF_PARAM_UC);
    b.addLocalVarEx(TYPE_SIMG_2D, LVF_PARAM_UC_EXT, PrecisionClass::RelaxedKeep32OnMsl);
    b.addLocalVarEx(TYPE_IMG_2D, LVF_PARAM_UC);
    b.addLocalVarEx(TYPE_VEC4, LVF_PARAM_VAL);
    const uint32_t bMulti = b.beginBlock();
    b.stmtLet(); // 0: arr
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, kSamplerParamFlag | 0u,
            TYPE_IMG_2D_ARR, 0u);
    b.exprSwizzleSame({ 0u, 1u, 2u });
    b.exprLoadLocal(6u);
    b.stmtLet(); // 1: shadow (dref)
    b.exprTexOp(TYPE_FLOAT, spv::Op::OpImageSampleDrefImplicitLod, 0u, kSamplerParamFlag | 1u,
            TYPE_IMG_2D_ARR_SHW, 0u);
    b.exprSwizzleSame({ 0u, 1u, 2u });
    b.exprLoadLocal(6u);
    b.exprConst(CONST_F0P5);
    b.stmtLet(); // 2: cube
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, kSamplerParamFlag | 2u,
            TYPE_IMG_CUBE, 0u);
    b.exprSwizzleSame({ 0u, 1u, 2u });
    b.exprLoadLocal(6u);
    b.stmtLet(); // 3: 3d
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, kSamplerParamFlag | 3u,
            TYPE_IMG_3D, 0u);
    b.exprSwizzleSame({ 0u, 1u, 2u });
    b.exprLoadLocal(6u);
    b.stmtLet(); // 4: ext
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, kSamplerParamFlag | 4u,
            TYPE_IMG_2D, 0u);
    b.exprSwizzleSame({ 0u, 1u });
    b.exprLoadLocal(6u);
    b.stmtLet(); // 5: bare Image OpImageFetch
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageFetch, uint32_t(spv::ImageOperandsMask::Lod),
            kSamplerParamFlag | 5u, TYPE_IMG_2D, 1u);
    b.exprConst(CONST_IVEC2_0);
    b.exprConst(CONST_I0);
    b.stmtReturnVal();
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD);
    b.exprLocalLet(5u);
    b.exprLocalLet(3u);
    b.exprBinary(BOP_FADD);
    b.exprLocalLet(2u);
    b.exprBinary(BOP_FADD);
    b.exprLocalLet(1u);
    b.exprBinary(BOP_FADD);
    b.exprLocalLet(0u);
    b.exprConstruct(TYPE_VEC4, 4u);
    b.exprLocalLet(4u);
    b.exprConst(CONST_F0);
    b.exprConst(CONST_F0);
    b.exprConst(CONST_F1);
    b.endBlock();
    const uint16_t fMulti = b.addHelperFunc(bMulti, TYPE_VEC4, 7u, lvMulti, 7u);

    const uint32_t bEntry = b.beginBlock();
    b.stmtStoreGlobal(outC);
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD);
    b.exprCall(fLeaf2d, { UirTestBuilder::ucGlobalArg(g2dA) }, 1u);
    b.exprSwizzleSame({ 0u, 1u });
    b.exprLoadGlobal(uv);
    b.exprCall(fFwd2, { UirTestBuilder::ucGlobalArg(g2dB) }, 1u);
    b.exprSwizzleSame({ 0u, 1u });
    b.exprLoadGlobal(uv);
    b.exprCall(fMulti, {
        UirTestBuilder::ucGlobalArg(gArr),
        UirTestBuilder::ucGlobalArg(gShw),
        UirTestBuilder::ucGlobalArg(gCube),
        UirTestBuilder::ucGlobalArg(g3d),
        UirTestBuilder::ucGlobalArg(gExt),
        UirTestBuilder::ucGlobalArg(gBareImg),
    }, 1u);
    b.exprLoadGlobal(uv);
    b.endBlock();

    const uint8_t prof = b.addMslProfile({
        { 2u, 0u, 0x03u, 2u, s2dANm, 0u },
        { 2u, 1u, 0x03u, 2u, s2dBNm, 0u },
        { 2u, 2u, 0x03u, 3u, sArrNm, 0u },
        { 2u, 3u, 0x03u, 3u, sShwNm, 0u },
        { 2u, 4u, 0x03u, 4u, sCubeNm, 0u },
        { 2u, 5u, 0x03u, 5u, s3dNm, 0u },
        { 2u, 6u, 0x03u, 6u, sExtNm, 0u },
        { 2u, 7u, 0x03u, 2u, sImgNm, 0u },
    });
    const uint16_t fEntry = b.addFunc(bEntry);
    b.addEntry(1u, 1u, 0u, fEntry,
            b.addIfaceSlice({ outC, uv, g2dA, g2dB, gArr, gShw, gCube, g3d, gExt, gBareImg }),
            10u, FEAT_USES_IMAGE_QUERY | FEAT_USES_DEPTH_CAST, 0xFFFFu, prof);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    (void)pkg;

#if defined(FILAIR_ENABLE_GLSL)
    {
        RehydrateOptions esOpts{};
        esOpts.es310 = false;
        std::string glslEs;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, esOpts, glslEs));
        EXPECT_NE(glslEs.find("#extension GL_OES_EGL_image_external_essl3 : require"),
                std::string::npos) << glslEs;
        EXPECT_NE(glslEs.find("mediump samplerExternalOES _l4"), std::string::npos) << glslEs;
        // Single copy of fLeaf2d despite 2 distinct regular sampler2D globals:
        const size_t firstDef = glslEs.find("vec4 _fn0(");
        ASSERT_NE(firstDef, std::string::npos) << glslEs;
        EXPECT_EQ(glslEs.find("vec4 _fn0(", firstDef + 1u), std::string::npos) << glslEs;

        RehydrateOptions dtOpts{};
        dtOpts.forceDesktopGlsl = true;
        std::string glslDt;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, dtOpts, glslDt));
        EXPECT_EQ(glslDt.find("samplerExternalOES"), std::string::npos) << glslDt;
        EXPECT_NE(glslDt.find("sampler2D _l4"), std::string::npos) << glslDt;
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        // Shadow param is non-depth texture2d_array<float> + sampler, cast via spvDepthCast(_l1):
        EXPECT_NE(msl.find("texture2d_array<float> _l1, sampler _l1Smplr"),
                std::string::npos) << msl;
        EXPECT_NE(msl.find("spvDepthCast(_l1)"), std::string::npos) << msl;
        // Bare Image param has NO companion Smplr parameter:
        EXPECT_NE(msl.find("texture2d<float> _l5, float4 _l6"), std::string::npos) << msl;
        EXPECT_EQ(msl.find("_l5Smplr"), std::string::npos) << msl;
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_EQ(info.countOpcode(spv::Op::OpFunction), 5u);
    }
#endif

    // Sub-case A: ES 3.00 OpImageGather on LVF_PARAM_UC_EXT rejects via sref.isExternal (no OOB!).
#if defined(FILAIR_ENABLE_GLSL)
    {
        UirTestBuilder eb;
        const uint16_t eOut = eb.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint16_t eExt = eb.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
                2u, 0u, "extS", GF_EXTERNAL_2D);
        const uint32_t eLv = eb.addLocalVarEx(TYPE_SIMG_2D, LVF_PARAM_UC_EXT);
        const uint32_t ebFn = eb.beginBlock();
        eb.stmtReturnVal();
        eb.exprTexOp(TYPE_VEC4, spv::Op::OpImageGather, 0u, kSamplerParamFlag | 0u,
                TYPE_IMG_2D, 0u);
        eb.exprConst(CONST_VEC2_0);
        eb.exprConst(CONST_I0);
        eb.endBlock();
        const uint16_t ef = eb.addHelperFunc(ebFn, TYPE_VEC4, 1u, eLv, 1u);
        const uint32_t ebRoot = eb.beginBlock();
        eb.stmtStoreGlobal(eOut);
        eb.exprCall(ef, { UirTestBuilder::ucGlobalArg(eExt) }, 0u);
        eb.endBlock();
        eb.addEntry(1u, 1u, 0u, eb.addFunc(ebRoot), eb.addIfaceSlice({ eOut, eExt }), 2u);
        const BuiltPackage ebp = eb.finalize();
        UirPackageView epkg;
        ASSERT_TRUE(ebp.parseInto(epkg));
        RehydrateOptions es300{};
        es300.es310 = false;
        std::string glsl = "dirty";
        EXPECT_FALSE(rehydrateGlsl(epkg, 0u, es300, glsl));
        EXPECT_TRUE(glsl.empty());
    }
#endif

    // Sub-case B: bare TypeKind::Sampler LVF_PARAM_UC forwarded in SPIR-V (no RelaxedPrecision!).
#if defined(FILAIR_ENABLE_SPIRV)
    {
        UirTestBuilder sb;
        const uint16_t sOut = sb.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint16_t sGlob = sb.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SAMPLER,
                2u, 0u, "bareS");
        const uint32_t lvA = sb.addLocalVarEx(TYPE_SAMPLER, LVF_PARAM_UC,
                PrecisionClass::RelaxedKeep32OnMsl);
        const uint32_t bA = sb.beginBlock();
        sb.stmtReturn();
        sb.endBlock();
        const uint16_t fA = sb.addHelperFunc(bA, TYPE_VOID, 1u, lvA, 1u);
        const uint32_t lvB = sb.addLocalVarEx(TYPE_SAMPLER, LVF_PARAM_UC,
                PrecisionClass::RelaxedKeep32OnMsl);
        const uint32_t bB = sb.beginBlock();
        sb.stmtCall(fA, { UirTestBuilder::ucParamArg(0u) }, 0u);
        sb.endBlock();
        const uint16_t fB = sb.addHelperFunc(bB, TYPE_VOID, 1u, lvB, 1u);
        const uint32_t bR = sb.beginBlock();
        sb.stmtCall(fB, { UirTestBuilder::ucGlobalArg(sGlob) }, 0u);
        sb.stmtStoreGlobal(sOut); sb.exprConst(CONST_VEC4_1);
        sb.endBlock();
        sb.addEntry(2u, 1u, 0u, sb.addFunc(bR), sb.addIfaceSlice({ sOut, sGlob }), 2u);
        const BuiltPackage sbp = sb.finalize();
        UirPackageView spkg;
        ASSERT_TRUE(sbp.parseInto(spkg));
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(spkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        ASSERT_EQ(info.paramIds.size(), 2u);
        EXPECT_FALSE(info.isRelaxedId(info.paramIds[0]));
        EXPECT_FALSE(info.isRelaxedId(info.paramIds[1]));
    }
#endif
}

// Group 4: Scalar/vector/struct/array returns (no double [2][2] in GLSL), early returns in
// if/loop/switch, OpUnreachable-tail non-void helper, StmtReturn in void helper w/ hasMainOut,
// and StmtDiscard in fragment callee (accepted) vs vertex & compute callee (rejected).
TEST(FilairTest, MultiFunc_ReturnsEarlyReturnsUnreachableAndDiscard) {
    UirTestBuilder b;
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "o");
    const uint16_t inI = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 0u, GF_FLAT, "sel");
    const uint16_t stF0 = b.addField(TYPE_FLOAT, 0u);
    const uint16_t stTy = b.addStructType(TF_NONE, stF0, 1u);
    const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 4u);

    // fVoid: void helper with explicit StmtReturn while entry hasMainOut == true
    const uint32_t bVoid = b.beginBlock();
    b.stmtReturn();
    b.endBlock();
    const uint16_t fVoid = b.addHelperFunc(bVoid, TYPE_VOID, 0u, 0u, 0u);

    // fArr: array return type float[2]
    const uint32_t bArr = b.beginBlock();
    b.stmtReturnVal();
    b.exprConstruct(arrTy, 2u);
    b.exprConst(CONST_F1);
    b.exprConst(CONST_F2);
    b.endBlock();
    const uint16_t fArr = b.addHelperFunc(bArr, arrTy, 0u, 0u, 0u);

    // fStruct: struct return with OpUnreachable tail (if/else both returning)
    const uint32_t lvSt = b.addLocalVarEx(TYPE_BOOL, LVF_PARAM_VAL);
    const uint32_t bStT = b.beginBlock();
    b.stmtReturnVal(); b.exprConstruct(stTy, 1u); b.exprConst(CONST_F1);
    b.endBlock();
    const uint32_t bStF = b.beginBlock();
    b.stmtReturnVal(); b.exprConstruct(stTy, 1u); b.exprConst(CONST_F2);
    b.endBlock();
    const uint32_t bSt = b.beginBlock();
    b.stmtIfElse(bStT + 1u, bStF + 1u);
    b.exprLoadLocal(0u);
    b.endBlock();
    const uint16_t fStruct = b.addHelperFunc(bSt, stTy, 1u, lvSt, 1u);

    // fLoopSw: early returns inside StmtLoop and StmtSwitch
    const uint32_t lvLs = b.addLocalVarEx(TYPE_INT, LVF_PARAM_VAL);
    const uint32_t bLoopBody = b.beginBlock();
    b.stmtReturnVal(); b.exprConst(CONST_F4);
    b.endBlock();
    const uint32_t bSwCase = b.beginBlock();
    b.stmtReturnVal(); b.exprConst(CONST_F0P5);
    b.endBlock();
    const uint32_t bSwDef = b.beginBlock();
    b.stmtLoop(bLoopBody, 0u, 0u);
    b.endBlock();
    const uint32_t bLs = b.beginBlock();
    b.stmtSwitch(bSwDef + 1u, { { 1, bSwCase + 1u } });
    b.exprLoadLocal(0u);
    b.endBlock();
    const uint16_t fLoopSw = b.addHelperFunc(bLs, TYPE_FLOAT, 1u, lvLs, 1u);

    // fDiscVoid & fDiscVal: StmtDiscard in fragment callee (void & non-void)
    const uint32_t bDiscV = b.beginBlock();
    b.stmtDiscard();
    b.endBlock();
    const uint16_t fDiscVoid = b.addHelperFunc(bDiscV, TYPE_VOID, 0u, 0u, 0u);
    const uint16_t fDiscVal = b.addHelperFunc(bDiscV, TYPE_VEC4, 0u, 0u, 0u);

    const uint32_t bThenDisc = b.beginBlock();
    b.stmtCall(fDiscVoid, {}, 0u);
    b.stmtStoreGlobal(outC);
    b.exprCall(fDiscVal, {}, 0u);
    b.endBlock();
    const uint32_t bEntry = b.beginBlock();
    b.stmtCall(fVoid, {}, 0u);
    b.stmtIfElse(bThenDisc + 1u, 0u);
    b.exprBinary(BOP_IEQ);
    b.exprLoadGlobal(inI);
    b.exprConst(CONST_IM1);
    b.stmtStoreGlobal(outC);
    b.exprConstruct(TYPE_VEC4, 4u);
    b.exprExtract({ 0u }); b.exprCall(fArr, {}, 0u);
    b.exprExtract({ 0u }); b.exprCall(fStruct, {}, 1u); b.exprConst(CONST_TRUE);
    b.exprCall(fLoopSw, {}, 1u); b.exprLoadGlobal(inI);
    b.exprConst(CONST_F1);
    b.endBlock();

    b.addEntry(2u, 1u, 0u, b.addFunc(bEntry), b.addIfaceSlice({ outC, inI }), 2u,
            FEAT_USES_UNSAFE_ARRAY);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    (void)pkg;

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        EXPECT_NE(glsl.find("float[2] _fn1()"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("[2][2]"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("discard;"), std::string::npos) << glsl;
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        // void helper emits `return;` (NOT `return out;`) even though hasMainOut == true!
        EXPECT_NE(msl.find("static void _fn0() {\n    return;\n}"), std::string::npos) << msl;
        // OpUnreachable-tail and discard-tail non-void helpers emit `return {};`!
        EXPECT_NE(msl.find("    return {};\n}"), std::string::npos) << msl;
        EXPECT_NE(msl.find("discard_fragment();"), std::string::npos) << msl;
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_GE(info.countOpcode(spv::Op::OpUnreachable), 1u);
        EXPECT_GE(info.countOpcode(spv::Op::OpKill), 2u);
    }
#endif

    // StmtDiscard in vertex callee rejected across GLSL, MSL, and SPIR-V.
    {
        UirTestBuilder vb;
        const uint16_t glPos = vb.addBuiltInGlobal(SGLOB_POSITION,
                spv::StorageClass::Output, TYPE_VEC4, spv::BuiltIn::Position);
        const uint32_t bKill = vb.beginBlock();
        vb.stmtDiscard();
        vb.endBlock();
        const uint16_t fKill = vb.addHelperFunc(bKill, TYPE_VOID, 0u, 0u, 0u);
        const uint32_t bRoot = vb.beginBlock();
        vb.stmtCall(fKill, {}, 0u);
        vb.stmtStoreGlobal(glPos); vb.exprConst(CONST_VEC4_0001);
        vb.endBlock();
        vb.addEntry(2u, 0u, 0u, vb.addFunc(bRoot), vb.addIfaceSlice({ glPos }), 1u);
        const BuiltPackage vbp = vb.finalize();
        UirPackageView vpkg;
        ASSERT_TRUE(vbp.parseInto(vpkg));
        expectAllBackendsReject(vpkg);
    }

    // StmtDiscard in compute callee rejected in SPIR-V.
#if defined(FILAIR_ENABLE_SPIRV)
    {
        UirTestBuilder cb;
        const uint32_t bKill = cb.beginBlock();
        cb.stmtDiscard();
        cb.endBlock();
        const uint16_t fKill = cb.addHelperFunc(bKill, TYPE_VOID, 0u, 0u, 0u);
        const uint32_t bRoot = cb.beginBlock();
        cb.stmtCall(fKill, {}, 0u);
        cb.endBlock();
        const uint16_t cMeta = cb.addComputeMeta(1u, 1u, 1u, 0u);
        cb.addEntry(2u, 2u, 0u, cb.addFunc(bRoot), 0u, 0u, FEAT_NONE, cMeta);
        const BuiltPackage cbp = cb.finalize();
        UirPackageView cpkg;
        ASSERT_TRUE(cbp.parseInto(cpkg));
        std::vector<uint32_t> spv = { 1u };
        EXPECT_FALSE(rehydrateSpirv(cpkg, 0u, {}, spv));
        EXPECT_TRUE(spv.empty());
    }
#endif
}

// Group 5: Precision qualifiers (High32, RelaxedKeep32OnMsl, RelaxedHalf16, Explicit16),
// native 16-bit f16, non-decoratable bool/struct/array, and mediump LVF_PARAM_UC sampler.
TEST(FilairTest, MultiFunc_PrecisionQualifiersAndRelaxedDecorations) {
    UirTestBuilder b;
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "o");
    const uint16_t gTex = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
            2u, 0u, "t0", GF_RELAXED, PrecisionClass::RelaxedKeep32OnMsl);
    const uint16_t t0Nm = b.rawMatGlobals()[gTex - kMaterialGlobalBase].abiNameStrId;
    const uint16_t f16Ty = b.addType({ uint8_t(TypeKind::Float), 16u, 0u, 0u, 0u, 0u });
    const uint16_t cF16 = b.addConstNull(f16Ty);
    const uint16_t stF0 = b.addField(TYPE_FLOAT, 0u);
    const uint16_t stTy = b.addStructType(TF_NONE, stF0, 1u);
    const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 4u);

    // fRel (fn0): returns RelaxedKeep32OnMsl float; params:
    //   p0: VAL RelaxedHalf16 float (decorated RelaxedPrecision; MSL half)
    //   p1: VAL RelaxedKeep32OnMsl bool (NOT decorated!)
    //   p2: VAL RelaxedKeep32OnMsl struct (NOT decorated!)
    //   p3: VAL RelaxedKeep32OnMsl array (NOT decorated!)
    //   p4: UC  RelaxedKeep32OnMsl sampler2D (decorated RelaxedPrecision + OpLoad decorated!)
    const uint32_t lv0 = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_VAL, PrecisionClass::RelaxedHalf16);
    b.addLocalVarEx(TYPE_BOOL, LVF_PARAM_VAL, PrecisionClass::RelaxedKeep32OnMsl);
    b.addLocalVarEx(stTy, LVF_PARAM_VAL, PrecisionClass::RelaxedKeep32OnMsl);
    b.addLocalVarEx(arrTy, LVF_PARAM_VAL, PrecisionClass::RelaxedKeep32OnMsl);
    b.addLocalVarEx(TYPE_SIMG_2D, LVF_PARAM_UC, PrecisionClass::RelaxedKeep32OnMsl);
    const uint32_t bFn0 = b.beginBlock();
    b.stmtLet();
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, kSamplerParamFlag | 4u,
            TYPE_IMG_2D, 0u, PrecisionClass::RelaxedKeep32OnMsl);
    b.exprConst(CONST_VEC2_0);
    b.stmtReturnVal();
    b.exprSelect(TYPE_FLOAT, PrecisionClass::RelaxedKeep32OnMsl);
    b.exprLoadLocal(1u);
    b.exprBinary(BOP_FADD, PrecisionClass::RelaxedKeep32OnMsl);
    b.exprLoadLocal(0u, PrecisionClass::RelaxedKeep32OnMsl);
    b.exprExtract({ 0u }, PrecisionClass::RelaxedKeep32OnMsl);
    b.exprLocalLet(0u);
    b.exprExtract({ 0u });
    b.exprLoadLocal(2u);
    b.endBlock();
    const uint16_t fRel = b.addHelperFunc(bFn0, TYPE_FLOAT, 5u, lv0, 5u, FUNC_NONE,
            PrecisionClass::RelaxedKeep32OnMsl);

    // fF16 (fn1): native 16-bit f16 Explicit16 param & return (NOT decorated RelaxedPrecision!)
    const uint32_t lv1 = b.addLocalVarEx(f16Ty, LVF_PARAM_VAL, PrecisionClass::Explicit16);
    const uint32_t bFn1 = b.beginBlock();
    b.stmtReturnVal();
    b.exprLoadLocal(0u, PrecisionClass::Explicit16);
    b.endBlock();
    const uint16_t fF16 = b.addHelperFunc(bFn1, f16Ty, 1u, lv1, 1u, FUNC_NONE,
            PrecisionClass::Explicit16);

    // fHalfRet (fn2): returns RelaxedHalf16 float from High32 CONST_F1 (MSL emitRhsExpr cast!)
    const uint32_t bFn2 = b.beginBlock();
    b.stmtReturnVal();
    b.exprConst(CONST_F1);
    b.endBlock();
    const uint16_t fHalfRet = b.addHelperFunc(bFn2, TYPE_FLOAT, 0u, 0u, 0u, FUNC_NONE,
            PrecisionClass::RelaxedHalf16);

    const uint32_t bEntry = b.beginBlock();
    b.stmtCall(fF16, {}, 1u);
    b.exprConst(cF16, true);
    b.stmtLet();
    b.exprCall(fRel, { UirTestBuilder::ucGlobalArg(gTex) }, 4u);
    b.exprConst(CONST_F1); // High32 -> RelaxedHalf16 param (MSL emitRhsExpr cast, no stray `;`!)
    b.exprConst(CONST_TRUE);
    b.exprConst(b.addConstNull(stTy));
    b.exprConst(b.addConstNull(arrTy));
    b.stmtLet();
    b.exprCall(fHalfRet, {}, 0u);
    b.stmtStoreGlobal(outC);
    b.exprConstruct(TYPE_VEC4, 4u);
    b.exprLocalLet(1u);
    b.exprLocalLet(0u);
    b.exprConst(CONST_F0);
    b.exprConst(CONST_F1);
    b.endBlock();

    const uint8_t prof = b.addMslProfile({ { 2u, 0u, 0x03u, 2u, t0Nm, 0u } });
    b.addEntry(1u, 1u, 0u, b.addFunc(bEntry), b.addIfaceSlice({ outC, gTex }), 2u,
            FEAT_USES_UNSAFE_ARRAY, 0xFFFFu, prof);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    (void)pkg;

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        EXPECT_NE(glsl.find("mediump float _fn0(mediump float _l0, bool _l1,"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find("mediump sampler2D _l4"), std::string::npos) << glsl;
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("static float _fn0(half _l0,"), std::string::npos) << msl;
        EXPECT_NE(msl.find("static half _fn1(half _l0)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("static half _fn2() {\n    return half(1.0f);\n}"),
                std::string::npos) << msl;
        // emitRhsExpr cast in call arg must NOT inject a stray semicolon!
        EXPECT_NE(msl.find("_fn0(half(1.0f), true,"), std::string::npos) << msl;
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        EXPECT_TRUE(info.hasCapability(spv::Capability::Float16));
        // topoOrder: fF16, fRel, fHalfRet, entry
        ASSERT_EQ(info.functionIds.size(), 4u);
        EXPECT_FALSE(info.isRelaxedId(info.functionIds[0])); // fF16 (native 16-bit)
        EXPECT_TRUE(info.isRelaxedId(info.functionIds[1]));  // fRel (32-bit RelaxedKeep32OnMsl)
        EXPECT_TRUE(info.isRelaxedId(info.functionIds[2]));  // fHalfRet (32-bit RelaxedHalf16)
        // Params: [fF16.p0, fRel.p0(f32), fRel.p1(bool), fRel.p2(st), fRel.p3(arr), fRel.p4(uc)]
        ASSERT_EQ(info.paramIds.size(), 6u);
        EXPECT_FALSE(info.isRelaxedId(info.paramIds[0])); // native f16
        EXPECT_TRUE(info.isRelaxedId(info.paramIds[1]));  // 32-bit float
        EXPECT_FALSE(info.isRelaxedId(info.paramIds[2])); // bool
        EXPECT_FALSE(info.isRelaxedId(info.paramIds[3])); // struct
        EXPECT_FALSE(info.isRelaxedId(info.paramIds[4])); // array
        EXPECT_TRUE(info.isRelaxedId(info.paramIds[5]));  // mediump UC sampler2D
        // OpLoad of UC sampler param must be decorated RelaxedPrecision:
        ASSERT_EQ(info.loadIds.size(), 1u);
        EXPECT_TRUE(info.isRelaxedId(info.loadIds[0]));
        // OpFunctionCall results: [fF16, fRel, fHalfRet]
        ASSERT_EQ(info.callIds.size(), 3u);
        EXPECT_FALSE(info.isRelaxedId(info.callIds[0]));
        EXPECT_TRUE(info.isRelaxedId(info.callIds[1]));
        EXPECT_TRUE(info.isRelaxedId(info.callIds[2]));
    }
#endif
}

// Group 6: Resource threading past GlobalId 63 (GlobalId >= 64) across all 8 canonical MSL
// categories: Input, Output, PushConstant, set0 UBO, set1 dynamic-offset UBO, set2 sampler,
// BuiltIns (FragCoord, FrontFacing, ViewIndex, SampleMask in & out), subpass inputs (live +
// spec-const pruned!), and Private globals (incl. RelaxedHalf16), with unsorted/duplicate
// FuncExtMeta entries. Also checks SPIR-V OpEntryPoint interface stays strictly Input/Output.
TEST(FilairTest, MultiFunc_ResourceThreadingPastGlobal63) {
    UirTestBuilder b;
    const uint16_t inV = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC4, 0u, GF_NONE, "vIn");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "cOut");
    ASSERT_GE(inV, 64u);
    ASSERT_GE(outC, 64u);

    // Private globals (High32 & RelaxedHalf16) at GlobalId >= 64
    GlobalRecord pHiRec{};
    pHiRec.storageClass = uint8_t(spv::StorageClass::Private);
    pHiRec.precClass = uint8_t(PrecisionClass::High32);
    pHiRec.valueTypeId = TYPE_FLOAT;
    pHiRec.ptrTypeId = b.addPtrType(spv::StorageClass::Private, TYPE_FLOAT);
    const uint16_t gPrivHi = b.addGlobal(pHiRec);

    GlobalRecord pHalfRec{};
    pHalfRec.storageClass = uint8_t(spv::StorageClass::Private);
    pHalfRec.precClass = uint8_t(PrecisionClass::RelaxedHalf16);
    pHalfRec.valueTypeId = TYPE_FLOAT;
    pHalfRec.ptrTypeId = b.addPtrType(spv::StorageClass::Private, TYPE_FLOAT);
    const uint16_t gPrivHalf = b.addGlobal(pHalfRec);

    // PushConstant struct at GlobalId >= 64
    const uint16_t pcFieldNm = b.addString("gain");
    const uint16_t pcF0 = b.addField(TYPE_FLOAT, 0u, pcFieldNm);
    const uint16_t pcTy = b.addStructType(TF_IS_BLOCK, pcF0, 1u);
    GlobalRecord pcRec{};
    pcRec.storageClass = uint8_t(spv::StorageClass::PushConstant);
    pcRec.valueTypeId = pcTy;
    pcRec.ptrTypeId = b.addPtrType(spv::StorageClass::PushConstant, pcTy);
    const uint16_t gPc = b.addGlobal(pcRec);

    // Static UBO (set 0 bnd 0) at GlobalId >= 64
    const uint16_t ubo0TyNm = b.addString("StaticUbo");
    const uint16_t ubo0F0 = b.addField(TYPE_VEC4, 0u);
    const uint16_t ubo0Ty = b.addStructType(TF_IS_BLOCK, ubo0F0, 1u, ubo0TyNm);
    const uint16_t gUbo0 = b.addSetBndGlobal(spv::StorageClass::Uniform, ubo0Ty, 0u, 0u, "u0");
    const uint16_t u0Nm = b.rawMatGlobals()[gUbo0 - kMaterialGlobalBase].abiNameStrId;

    // Dynamic-offset UBO (set 1 bnd 0, kindAndFlags = 0x80u, slot 0 -> stageMask 0x03 | (1<<2))
    const uint16_t ubo1TyNm = b.addString("DynUbo");
    const uint16_t ubo1F0 = b.addField(TYPE_VEC4, 0u);
    const uint16_t ubo1Ty = b.addStructType(TF_IS_BLOCK, ubo1F0, 1u, ubo1TyNm);
    const uint16_t gDyn = b.addSetBndGlobal(spv::StorageClass::Uniform, ubo1Ty, 1u, 0u, "uDyn");
    const uint16_t uDynNm = b.rawMatGlobals()[gDyn - kMaterialGlobalBase].abiNameStrId;

    // Sampler (set 2 bnd 0) at GlobalId >= 64
    const uint16_t gSamp = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
            2u, 0u, "s2");
    const uint16_t s2Nm = b.rawMatGlobals()[gSamp - kMaterialGlobalBase].abiNameStrId;

    // Subpass inputs: attach 0 (live) and attach 1 (spec-const pruned inside helper!)
    GlobalRecord sub0Rec{};
    sub0Rec.storageClass = uint8_t(spv::StorageClass::UniformConstant);
    sub0Rec.setOrBuiltIn = 0u; // set 0, attachIdx 0
    sub0Rec.bindingOrLoc = 0u;
    sub0Rec.valueTypeId = TYPE_IMG_SUBPASS;
    sub0Rec.ptrTypeId = b.addPtrType(spv::StorageClass::UniformConstant, TYPE_IMG_SUBPASS);
    sub0Rec.abiNameStrId = b.addString("sub0");
    sub0Rec.flags = uint16_t(GF_HAS_SET_BND | GF_HAS_INPUT_ATT);
    const uint16_t gSub0 = b.addGlobal(sub0Rec);

    GlobalRecord sub1Rec{};
    sub1Rec.storageClass = uint8_t(spv::StorageClass::UniformConstant);
    sub1Rec.setOrBuiltIn = uint8_t(1u << 4u); // set 0, attachIdx 1
    sub1Rec.bindingOrLoc = 1u;
    sub1Rec.valueTypeId = TYPE_IMG_SUBPASS;
    sub1Rec.ptrTypeId = b.addPtrType(spv::StorageClass::UniformConstant, TYPE_IMG_SUBPASS);
    sub1Rec.abiNameStrId = b.addString("sub1");
    sub1Rec.flags = uint16_t(GF_HAS_SET_BND | GF_HAS_INPUT_ATT);
    const uint16_t gSub1 = b.addGlobal(sub1Rec);

    // BuiltIns at GlobalId >= 64 (FragCoord, FrontFacing, ViewIndex, SampleMask in & out)
    auto addMatBuiltIn = [&](spv::StorageClass sc, uint16_t ty, spv::BuiltIn bi) -> uint16_t {
        GlobalRecord gr{};
        gr.storageClass = uint8_t(sc);
        gr.setBuiltIn(uint16_t(bi));
        gr.valueTypeId = ty;
        gr.ptrTypeId = b.addPtrType(sc, ty);
        gr.flags = GF_HAS_BUILTIN;
        return b.addGlobal(gr);
    };
    const uint16_t gFragCoord = addMatBuiltIn(spv::StorageClass::Input, TYPE_VEC4,
            spv::BuiltIn::FragCoord);
    const uint16_t gFront = addMatBuiltIn(spv::StorageClass::Input, TYPE_BOOL,
            spv::BuiltIn::FrontFacing);
    const uint16_t gView = addMatBuiltIn(spv::StorageClass::Input, TYPE_INT,
            spv::BuiltIn::ViewIndex);
    const uint16_t smArrTy = b.addArrayTypeInline(TYPE_INT, CONST_U1, 4u);
    const uint16_t gSmIn = addMatBuiltIn(spv::StorageClass::Input, smArrTy,
            spv::BuiltIn::SampleMask);
    const uint16_t gSmOut = addMatBuiltIn(spv::StorageClass::Output, smArrTy,
            spv::BuiltIn::SampleMask);

    // Pruned branch referencing gSub1
    const uint32_t bPruned = b.beginBlock();
    b.stmtLet();
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, gSub1, TYPE_IMG_SUBPASS, 0u);
    b.exprConst(CONST_IVEC2_0);
    b.endBlock();

    const uint32_t bHelper = b.beginBlock();
    b.stmtIfElse(bPruned + 1u, 0u);
    b.exprConst(CONST_FALSE);
    // SampleMask in & out (exercises SampleMask bypasses in UirToMsl)
    b.stmtStoreChainGlobal(gSmOut, 1u);
    b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(gSmIn, 1u);
    b.exprConst(CONST_I0);
    // Private writes
    b.stmtStoreGlobal(gPrivHi);
    b.exprLoadChainGlobal(gPc, 1u); b.exprConst(CONST_I0);
    b.stmtStoreGlobal(gPrivHalf);
    b.exprConst(CONST_F0P5, true);
    // Combine Input, UBO0, DynUBO, Sampler, Subpass0, FragCoord, FrontFacing, ViewIndex -> Output
    b.stmtLet(); // 0: sub0
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, gSub0, TYPE_IMG_SUBPASS, 0u);
    b.exprConst(CONST_IVEC2_0);
    b.stmtLet(); // 1: samp
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, gSamp, TYPE_IMG_2D, 0u);
    b.exprSwizzleSame({ 0u, 1u }); b.exprLoadGlobal(gFragCoord);
    b.stmtLet(); // 2: u0 + uDyn
    b.exprBinary(BOP_FADD);
    b.exprLoadChainGlobal(gUbo0, 1u); b.exprConst(CONST_I0);
    b.exprLoadChainGlobal(gDyn, 1u); b.exprConst(CONST_I0);
    b.stmtLet(); // 3: view as float
    b.exprUnary(UOP_CONV_S_TO_F, PrecisionClass::High32, TYPE_FLOAT);
    b.exprLoadGlobal(gView);
    b.stmtStoreGlobal(outC);
    b.exprSelect(TYPE_VEC4);
    b.exprLoadGlobal(gFront);
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD);
    b.exprLoadGlobal(inV);
    b.exprLocalLet(3u);
    b.exprBinary(BOP_FADD);
    b.exprLocalLet(2u);
    b.exprLocalLet(1u);
    b.exprConstruct(TYPE_VEC4, 4u);
    b.exprLoadGlobal(gPrivHi);
    b.exprLoadGlobal(gPrivHalf, PrecisionClass::High32);
    b.exprLocalLet(0u);
    b.exprConst(CONST_F1);
    b.endBlock();

    // Intentionally unsorted + duplicate entries in FuncExtMeta to test MSL sort & dedup!
    const std::vector<uint16_t> helperGlobals = {
        gPrivHalf, gPrivHi, gPrivHalf, gSub1, gSub0, gSmOut, gSmIn, gView, gFront, gFragCoord,
        gSamp, gDyn, gDyn, gUbo0, gPc, outC, inV, gUbo0,
    };
    const uint32_t hIfaceStart = b.addIfaceSlice(helperGlobals);
    const uint16_t fHelper = b.addHelperFunc(bHelper, TYPE_VOID, 0u, 0u, 0u, FUNC_NONE,
            PrecisionClass::High32, hIfaceStart, uint16_t(helperGlobals.size()));

    const uint32_t bEntry = b.beginBlock();
    b.stmtCall(fHelper, {}, 0u);
    b.endBlock();

    const std::vector<uint16_t> entryGlobals = {
        inV, outC, gPrivHi, gPrivHalf, gPc, gUbo0, gDyn, gSamp, gSub0, gSub1,
        gFragCoord, gFront, gView, gSmIn, gSmOut,
    };
    const uint8_t prof = b.addMslProfile({
        { 0u, 0u, 0x03u, 0u, u0Nm, ubo0TyNm },
        { 1u, 0u, uint8_t(0x03u | (1u << 2u)), 0x80u, uDynNm, ubo1TyNm },
        { 2u, 0u, 0x03u, 2u, s2Nm, 0u },
    });
    b.addEntry(2u, 1u, 0u, b.addFunc(bEntry), b.addIfaceSlice(entryGlobals),
            uint16_t(entryGlobals.size()), FEAT_USES_SUBPASS | FEAT_USES_MULTIVIEW,
            0xFFFFu, prof);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    (void)pkg;

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        EXPECT_NE(glsl.find("void _fn0()"), std::string::npos) << glsl;
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        const std::string wantSig =
                "static void _fn0("
                "thread const main0_in& in, "
                "thread main0_out& out, "
                "constant PushConstants& pushConstants, "
                "constant spvDescriptorSetBuffer0& spvDescriptorSet0, "
                "constant spvDescriptorSetBuffer2& spvDescriptorSet2, "
                "constant DynUbo& uDyn, "
                "float4 gl_FragCoord, "
                "bool gl_FrontFacing, "
                "uint gl_ViewIndex, "
                "uint gl_SampleMaskIn, "
                "float4 sub0, "
                "float4 sub1, "
                "thread float& _g" + std::to_string(gPrivHi) + ", "
                "thread half& _g" + std::to_string(gPrivHalf) + ")";
        EXPECT_NE(msl.find(wantSig), std::string::npos) << msl;
        // Pruned subpass attachment 1 MUST still be declared on main0:
        EXPECT_NE(msl.find("float4 sub1 [[color(1)]]"), std::string::npos) << msl;
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
        const SpirvInspection info = inspectSpirv(spv);
        // OpEntryPoint interface MUST contain ONLY Input/Output globals (7 total:
        // inV, outC, gFragCoord, gFront, gView, gSmIn, gSmOut; NO Private/UBO/PC/UC!).
        EXPECT_EQ(info.entryPointIfaceIds.size(), 7u);
    }
#endif
}

// Group 7: Spec-const dead-branch pruning across calls (both StmtIfElse and ExprSelect) with
// SPEC_ID_EMULATE_TEXTURE_GATHER (2045).
TEST(FilairTest, MultiFunc_SpecConstDeadBranchPruning) {
    UirTestBuilder b;
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "o");
    const uint16_t gTex = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
            2u, 0u, "s0");
    const uint16_t s0Nm = b.rawMatGlobals()[gTex - kMaterialGlobalBase].abiNameStrId;
    const uint16_t cEmul = b.addSpecBool(SPEC_ID_EMULATE_TEXTURE_GATHER, false);

    // fEmul (fn0): regular sample
    const uint32_t lv0 = b.addLocalVarEx(TYPE_SIMG_2D, LVF_PARAM_UC);
    const uint32_t bEmul = b.beginBlock();
    b.stmtReturnVal();
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, kSamplerParamFlag | 0u,
            TYPE_IMG_2D, 0u);
    b.exprConst(CONST_VEC2_0);
    b.endBlock();
    const uint16_t fEmul = b.addHelperFunc(bEmul, TYPE_VEC4, 1u, lv0, 1u);

    // fGather (fn1): OpImageGather
    const uint32_t lv1 = b.addLocalVarEx(TYPE_SIMG_2D, LVF_PARAM_UC);
    const uint32_t bGather = b.beginBlock();
    b.stmtReturnVal();
    b.exprTexOp(TYPE_VEC4, spv::Op::OpImageGather, 0u, kSamplerParamFlag | 0u, TYPE_IMG_2D, 0u);
    b.exprConst(CONST_VEC2_0);
    b.exprConst(CONST_I0);
    b.endBlock();
    const uint16_t fGather = b.addHelperFunc(bGather, TYPE_VEC4, 1u, lv1, 1u);

    // Entry 0 (mobile FS, StmtIfElse)
    const uint32_t bThen = b.beginBlock();
    b.stmtStoreGlobal(outC);
    b.exprCall(fEmul, { UirTestBuilder::ucGlobalArg(gTex) }, 0u);
    b.endBlock();
    const uint32_t bElse = b.beginBlock();
    b.stmtStoreGlobal(outC);
    b.exprCall(fGather, { UirTestBuilder::ucGlobalArg(gTex) }, 0u);
    b.endBlock();
    const uint32_t bRoot0 = b.beginBlock();
    b.stmtIfElse(bThen + 1u, bElse + 1u);
    b.exprConst(cEmul);
    b.endBlock();

    // Entry 1 (mobile FS variant 1, ExprSelect)
    const uint32_t bRoot1 = b.beginBlock();
    b.stmtStoreGlobal(outC);
    b.exprSelect(TYPE_VEC4);
    b.exprConst(cEmul);
    b.exprCall(fEmul, { UirTestBuilder::ucGlobalArg(gTex) }, 0u);
    b.exprCall(fGather, { UirTestBuilder::ucGlobalArg(gTex) }, 0u);
    b.endBlock();

    const uint8_t prof = b.addMslProfile({ { 2u, 0u, 0x03u, 2u, s0Nm, 0u } });
    const uint32_t iface = b.addIfaceSlice({ outC, gTex });
    b.addEntry(1u, 1u, 0u, b.addFunc(bRoot0), iface, 2u, FEAT_NONE, 0xFFFFu, prof);
    b.addEntry(1u, 1u, 1u, b.addFunc(bRoot1), iface, 2u, FEAT_NONE, 0xFFFFu, prof);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    (void)pkg;

    for (uint32_t e = 0u; e < 2u; ++e) {
#if defined(FILAIR_ENABLE_GLSL)
        {
            RehydrateOptions es300{};
            es300.es310 = false;
            std::string g300;
            ASSERT_TRUE(rehydrateGlsl(pkg, e, es300, g300));
            EXPECT_NE(g300.find("_fn0("), std::string::npos) << g300;
            EXPECT_EQ(g300.find("_fn1("), std::string::npos) << g300;

            RehydrateOptions pvr{};
            pvr.es310 = true;
            pvr.workaroundPowerVr = true;
            std::string gPvr;
            ASSERT_TRUE(rehydrateGlsl(pkg, e, pvr, gPvr));
            EXPECT_EQ(gPvr.find("_fn1("), std::string::npos) << gPvr;
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            RehydrateOptions pvr{};
            pvr.workaroundPowerVr = true;
            std::string mPvr;
            ASSERT_TRUE(rehydrateMsl(pkg, e, pvr, mPvr));
            EXPECT_NE(mPvr.find("_fn0("), std::string::npos) << mPvr;
            EXPECT_EQ(mPvr.find("_fn1("), std::string::npos) << mPvr;
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            for (const SpecConstMode sm :
                    { SpecConstMode::FOLD_AND_PRUNE, SpecConstMode::NATIVE }) {
                RehydrateOptions pvr{};
                pvr.specMode = sm;
                pvr.workaroundPowerVr = true;
                std::vector<uint32_t> spv;
                ASSERT_TRUE(rehydrateSpirv(pkg, e, pvr, spv));
                std::string diag;
                EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
                const SpirvInspection info = inspectSpirv(spv);
                EXPECT_EQ(info.countOpcode(spv::Op::OpFunction), 2u);
                EXPECT_FALSE(info.hasOpcode(spv::Op::OpImageGather));
            }
            RehydrateOptions normal{};
            normal.workaroundPowerVr = false;
            std::vector<uint32_t> spv;
            ASSERT_TRUE(rehydrateSpirv(pkg, e, normal, spv));
            std::string diag;
            EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
            const SpirvInspection info = inspectSpirv(spv);
            EXPECT_EQ(info.countOpcode(spv::Op::OpFunction), 2u);
            EXPECT_TRUE(info.hasOpcode(spv::Op::OpImageGather));
        }
#endif
    }
}

// Group 8: localVarStartHi != 0 high-offset FuncExtMeta decoding (>= 65,536 locals).
// Reuses a single Pointer TypeRecord for all 65,536 padding entries (avoids typeCount overflow).
TEST(FilairTest, MultiFunc_LocalVarStartHiNonZero) {
    UirTestBuilder b;
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "o");
    const uint16_t fPtr = b.addPtrType(spv::StorageClass::Function, TYPE_FLOAT);
    b.rawLocalVars().insert(b.rawLocalVars().end(), 65536u,
            LocalVarDecl{ TYPE_FLOAT, fPtr, 0u, LVF_LOCAL, { 0u, 0u } });
    // Helper param (LVF_PARAM_VAL) at 65536 and local (LVF_LOCAL) at 65537:
    const uint32_t hLvStart = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_VAL);
    b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL);
    ASSERT_EQ(hLvStart, 65536u);

    const uint32_t bHelper = b.beginBlock();
    b.stmtStoreLocal(1u);
    b.exprBinary(BOP_FADD);
    b.exprLoadLocal(0u);
    b.exprConst(CONST_F2);
    b.stmtReturnVal();
    b.exprLoadLocal(1u);
    b.endBlock();
    const uint16_t fHelper = b.addHelperFunc(bHelper, TYPE_FLOAT, 1u, hLvStart, 2u);

    const uint32_t bEntry = b.beginBlock();
    b.stmtStoreGlobal(outC);
    b.exprConstruct(TYPE_VEC4, 4u);
    b.exprCall(fHelper, {}, 1u);
    b.exprConst(CONST_F1);
    b.exprConst(CONST_F0);
    b.exprConst(CONST_F0);
    b.exprConst(CONST_F1);
    b.endBlock();
    b.addEntry(2u, 1u, 0u, b.addFunc(bEntry), b.addIfaceSlice({ outC }), 1u);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    EXPECT_EQ(pkg.funcLocalVarStart(fHelper), 65536u);
    EXPECT_EQ(pkg.funcExt(fHelper)->localVarStartHi, 1u);

    // Direct inferExprTypeAndPrec with explicit 32-bit fnLocalVarStart == 65536u:
    const uint8_t ops[] = { uint8_t(IrOp::ExprLoadLocal) };
    const uint8_t opnds[] = { uint8_t(1u << 2u) };
    bool failed = false;
    const ExprTypePrec tp = inferExprTypeAndPrec(pkg, pkg.func(fHelper), nullptr, 0u, nullptr,
            ops, ops + 1u, nullptr, nullptr, opnds, opnds + 1u, &failed, nullptr, 65536u);
    EXPECT_FALSE(failed);
    EXPECT_EQ(tp.typeId, TYPE_FLOAT);

#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
        EXPECT_NE(glsl.find("float _fn0(float _l0)"), std::string::npos) << glsl;
    }
#endif
#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_NE(msl.find("static float _fn0(float _l0)"), std::string::npos) << msl;
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
    }
#endif
}

// Group 9: Zero warm ::operator new heap allocations on multi-function rehydrateGlsl(),
// rehydrateMsl() (direct filair:: TextBuffer API!), and rehydrateSpirv().
TEST(FilairTest, MultiFunc_ZeroWarmHeapAllocations) {
    uint64_t controlAllocs = 0u;
    {
        ScopedAllocTracker tracker;
        void* raw = ::operator new(64u);
        gAllocSink ^= reinterpret_cast<uintptr_t>(raw);
        ::operator delete(raw);
        controlAllocs = tracker.stop();
    }
    ASSERT_GE(controlAllocs, 1u);

    auto buildMulti = [](float kVal) -> BuiltPackage {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t gTex = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
                2u, 0u, "t0");
        const uint16_t t0Nm = b.rawMatGlobals()[gTex - kMaterialGlobalBase].abiNameStrId;
        GlobalRecord pr{};
        pr.storageClass = uint8_t(spv::StorageClass::Private);
        pr.valueTypeId = TYPE_FLOAT;
        pr.ptrTypeId = b.addPtrType(spv::StorageClass::Private, TYPE_FLOAT);
        const uint16_t gPriv = b.addGlobal(pr);
        const uint16_t cK = b.addConstFloat(kVal);

        // fLeaf (UC sampler2D, INOUT float, VAL float) -> vec4
        const uint32_t lv0 = b.addLocalVarEx(TYPE_SIMG_2D, LVF_PARAM_UC);
        b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_INOUT);
        b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_VAL);
        const uint32_t bLeaf = b.beginBlock();
        b.stmtStoreLocal(1u);
        b.exprBinary(BOP_FADD); b.exprLoadLocal(2u); b.exprLoadGlobal(gPriv);
        b.stmtReturnVal();
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, kSamplerParamFlag | 0u,
                TYPE_IMG_2D, 0u);
        b.exprConst(CONST_VEC2_0);
        b.endBlock();
        const uint32_t hIface = b.addIfaceSlice({ gPriv });
        const uint16_t fLeaf = b.addHelperFunc(bLeaf, TYPE_VEC4, 3u, lv0, 3u, FUNC_NOINLINE,
                PrecisionClass::High32, hIface, 1u);

        // fMid (VAL float) -> void
        const uint32_t lv1 = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_VAL);
        const uint32_t bMid = b.beginBlock();
        b.stmtStoreGlobal(gPriv); b.exprLoadLocal(0u);
        b.endBlock();
        const uint16_t fMid = b.addHelperFunc(bMid, TYPE_VOID, 1u, lv1, 1u, FUNC_NONE,
                PrecisionClass::High32, hIface, 1u);

        const uint32_t eLv = b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL);
        const uint32_t bEntry = b.beginBlock();
        b.stmtCall(fMid, {}, 1u); b.exprConst(cK);
        b.stmtStoreGlobal(outC);
        b.exprCall(fLeaf, { UirTestBuilder::ucGlobalArg(gTex), 0u }, 1u);
        b.exprConst(cK);
        b.endBlock();
        const uint8_t prof = b.addMslProfile({ { 2u, 0u, 0x03u, 2u, t0Nm, 0u } });
        b.addEntry(2u, 1u, 0u, b.addFunc(bEntry, uint16_t(eLv), 1u),
                b.addIfaceSlice({ outC, gTex, gPriv }), 3u, FEAT_NONE, 0xFFFFu, prof);
        return b.finalize();
    };

    const BuiltPackage bpA = buildMulti(1.25f);
    const BuiltPackage bpB = buildMulti(2.75f);
    UirPackageView pkgA, pkgB;
    ASSERT_TRUE(bpA.parseInto(pkgA));
    ASSERT_TRUE(bpB.parseInto(pkgB));

#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_MSL) || defined(FILAIR_ENABLE_SPIRV)
    const RehydrateOptions opts{};
#endif
#if defined(FILAIR_ENABLE_GLSL)
    TextBuffer goldenGlslA, goldenGlslB, reuseGlsl;
    ASSERT_TRUE(filair::rehydrateGlsl(pkgA, 0u, opts, goldenGlslA));
    ASSERT_TRUE(filair::rehydrateGlsl(pkgB, 0u, opts, goldenGlslB));
    EXPECT_NE(toStdString(goldenGlslA), toStdString(goldenGlslB));
    reuseGlsl.reserve(std::max(goldenGlslA.size(), goldenGlslB.size()) + 4096u);
    const char* const glslPtr = reuseGlsl.data();
#endif
#if defined(FILAIR_ENABLE_MSL)
    TextBuffer goldenMslA, goldenMslB, reuseMsl;
    ASSERT_TRUE(filair::rehydrateMsl(pkgA, 0u, opts, goldenMslA));
    ASSERT_TRUE(filair::rehydrateMsl(pkgB, 0u, opts, goldenMslB));
    EXPECT_NE(toStdString(goldenMslA), toStdString(goldenMslB));
    reuseMsl.reserve(std::max(goldenMslA.size(), goldenMslB.size()) + 4096u);
    const char* const mslPtr = reuseMsl.data();
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    std::vector<uint32_t> goldenSpvA, goldenSpvB, reuseSpv;
    ASSERT_TRUE(rehydrateSpirv(pkgA, 0u, opts, goldenSpvA));
    ASSERT_TRUE(rehydrateSpirv(pkgB, 0u, opts, goldenSpvB));
    EXPECT_NE(goldenSpvA, goldenSpvB);
    reuseSpv.reserve(std::max(goldenSpvA.size(), goldenSpvB.size()) + 1024u);
    const uint32_t* const spvPtr = reuseSpv.data();
#endif

    bool okAll = true;
    uint64_t warmAllocs = 0u;
    {
        ScopedAllocTracker tracker;
        UirPackageView wp;
        const BuiltPackage* seq[3] = { &bpA, &bpB, &bpA };
        for (int i = 0; i < 3; ++i) {
            okAll = okAll && seq[i]->parseInto(wp);
#if defined(FILAIR_ENABLE_GLSL)
            okAll = okAll && filair::rehydrateGlsl(wp, 0u, opts, reuseGlsl);
#endif
#if defined(FILAIR_ENABLE_MSL)
            okAll = okAll && filair::rehydrateMsl(wp, 0u, opts, reuseMsl);
#endif
#if defined(FILAIR_ENABLE_SPIRV)
            okAll = okAll && rehydrateSpirv(wp, 0u, opts, reuseSpv);
#endif
        }
        warmAllocs = tracker.stop();
    }

    EXPECT_TRUE(okAll);
    EXPECT_EQ(warmAllocs, 0u);
#if defined(FILAIR_ENABLE_GLSL)
    EXPECT_EQ(reuseGlsl.data(), glslPtr);
    EXPECT_EQ(toStdString(reuseGlsl), toStdString(goldenGlslA));
#endif
#if defined(FILAIR_ENABLE_MSL)
    EXPECT_EQ(reuseMsl.data(), mslPtr);
    EXPECT_EQ(toStdString(reuseMsl), toStdString(goldenMslA));
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    EXPECT_EQ(reuseSpv.data(), spvPtr);
    EXPECT_EQ(reuseSpv, goldenSpvA);
#endif
}

// Regression: MSL and GLSL 4 MiB output cap must NOT double-count helpersBuf.size().
// A ~2.1 MiB helper + small body MUST succeed, while ~2.1 MiB helper + ~2.1 MiB body MUST fail.
TEST(FilairTest, MultiFunc_HelpersSizeCapNoDoubleCount) {
    auto buildSized = [](uint32_t helperLocalCount, uint32_t entryLocalCount) -> BuiltPackage {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t stF0 = b.addField(TYPE_FLOAT, 0u);
        const std::string longNm(120u, 'S');
        const uint16_t stTy = b.addStructType(TF_NONE, stF0, 1u, b.addString(longNm.c_str()));
        const uint16_t stPtr = b.addPtrType(spv::StorageClass::Function, stTy);
        // Each local decl is ~138 bytes in MSL ("    SSSS... _l12345 = {};\n").
        const uint32_t hLvStart = uint32_t(b.rawLocalVars().size());
        b.rawLocalVars().insert(b.rawLocalVars().end(), helperLocalCount,
                LocalVarDecl{ stTy, stPtr, 0u, LVF_LOCAL, { 0u, 0u } });
        const uint32_t bH = b.beginBlock();
        b.stmtReturn();
        b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 0u, hLvStart,
                uint16_t(helperLocalCount));

        const uint32_t eLvStart = uint32_t(b.rawLocalVars().size());
        b.rawLocalVars().insert(b.rawLocalVars().end(), entryLocalCount,
                LocalVarDecl{ stTy, stPtr, 0u, LVF_LOCAL, { 0u, 0u } });
        const uint32_t bE = b.beginBlock();
        b.stmtCall(fH, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint16_t fE = b.addFunc(bE, uint16_t(eLvStart & 0xFFFFu), uint16_t(entryLocalCount));
        b.setFuncExtMeta(fE, 0u, 0u, uint16_t(eLvStart >> 16u));
        b.addEntry(2u, 1u, 0u, fE, b.addIfaceSlice({ outC }), 1u);
        return b.finalize();
    };

    // 16500 * ~138 B ~= 2.28 MiB (> 2 MiB, so double-counting would exceed 4 MiB!).
    const BuiltPackage bpOk = buildSized(16500u, 1u);
    UirPackageView pkgOk;
    ASSERT_TRUE(bpOk.parseInto(pkgOk));
    (void)pkgOk;
#if defined(FILAIR_ENABLE_MSL)
    {
        TextBuffer msl;
        ASSERT_TRUE(filair::rehydrateMsl(pkgOk, 0u, {}, msl));
        EXPECT_GT(msl.size(), 2u * 1024u * 1024u);
        EXPECT_LE(msl.size(), MAX_REHYDRATED_SHADER_SIZE);
    }
#endif
#if defined(FILAIR_ENABLE_GLSL)
    {
        // Note: GLSL ignores struct name strings and uses "_S96 _l12345;\n" (~14 B), so this is
        // well under 4 MiB and must also succeed cleanly.
        TextBuffer glsl;
        ASSERT_TRUE(filair::rehydrateGlsl(pkgOk, 0u, {}, glsl));
        EXPECT_LE(glsl.size(), MAX_REHYDRATED_SHADER_SIZE);
    }
#endif

    // Combined > 4 MiB in MSL: 16500 + 16500 locals ~= 4.55 MiB -> MUST fail with cleared output.
    const BuiltPackage bpBig = buildSized(16500u, 16500u);
    UirPackageView pkgBig;
    ASSERT_TRUE(bpBig.parseInto(pkgBig));
    (void)pkgBig;
#if defined(FILAIR_ENABLE_MSL)
    {
        TextBuffer msl;
        msl.assign("dirty", 5u);
        EXPECT_FALSE(filair::rehydrateMsl(pkgBig, 0u, {}, msl));
        EXPECT_TRUE(msl.empty());
    }
#endif
}

// Group 10a: Parse-time negative tests + FUNC_EXTERNAL_IMPORT split contract (parse accepts,
// all emitters reject both as entry.rootFuncId and when called).
TEST(FilairTest, MultiFunc_NegativeParseAndImport) {
    auto makeMinimal = [](bool withExt) -> UirTestBuilder {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t bR = b.beginBlock();
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        if (withExt) {
            b.enableFuncExt();
        }
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC }), 1u);
        return b;
    };
    auto expectParseFail = [](const UirTestBuilder& b, const char* label) {
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_FALSE(bp.parseInto(pkg)) << label;
    };

    // Unknown header flags bit
    { auto b = makeMinimal(false); b.setHeaderFlags(0x0002u); expectParseFail(b, "hdr.flags"); }
    // Reserved funcFlags bit (0x20)
    {
        auto b = makeMinimal(true);
        b.rawFuncs()[0].funcFlags |= 0x20u;
        expectParseFail(b, "funcFlags 0x20");
    }
    // Invalid LocalVarFlags == 7
    {
        auto b = makeMinimal(true);
        b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL);
        b.rawLocalVars().back().flags = 7u;
        expectParseFail(b, "LocalVarFlags 7");
    }
    // !hasFuncExt() strict checks: paramCount, FUNC_NOINLINE, FUNC_EXTERNAL_IMPORT, retPrec, flags
    {
        auto b = makeMinimal(false);
        b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_VAL);
        b.rawFuncs()[0].funcFlags = FUNC_NONE;
        b.rawFuncs()[0].paramCount = 1u;
        b.rawFuncs()[0].localVarCount = 1u;
        expectParseFail(b, "!ext paramCount");
    }
    {
        auto b = makeMinimal(false);
        b.rawFuncs()[0].funcFlags = FUNC_NOINLINE;
        expectParseFail(b, "!ext FUNC_NOINLINE");
    }
    {
        auto b = makeMinimal(false);
        b.rawFuncs()[0].funcFlags = FUNC_EXTERNAL_IMPORT;
        expectParseFail(b, "!ext FUNC_EXTERNAL_IMPORT");
    }
    {
        auto b = makeMinimal(false);
        b.rawFuncs()[0].funcFlags = FUNC_NONE;
        b.rawFuncs()[0].setRetPrec(PrecisionClass::RelaxedHalf16);
        expectParseFail(b, "!ext retPrec");
    }
    {
        auto b = makeMinimal(false);
        b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_IN);
        expectParseFail(b, "!ext lvd.flags");
    }
    // SubpassData UC param (both with TF_IMAGE_SUBPASS and with flags == 0)
    {
        auto b = makeMinimal(true);
        b.addLocalVarEx(TYPE_IMG_SUBPASS, LVF_PARAM_UC);
        expectParseFail(b, "UC TF_IMAGE_SUBPASS");
    }
    {
        auto b = makeMinimal(true);
        const uint16_t rawSub = b.addImageType(spv::Dim::SubpassData, TF_NONE);
        b.addLocalVarEx(rawSub, LVF_PARAM_UC);
        expectParseFail(b, "UC Dim::SubpassData flags=0");
    }
    // TF_IMAGE_STORAGE UC param
    {
        auto b = makeMinimal(true);
        const uint16_t stImg = b.addImageType(spv::Dim::Dim2D, TF_IMAGE_STORAGE);
        b.addLocalVarEx(stImg, LVF_PARAM_UC);
        expectParseFail(b, "UC TF_IMAGE_STORAGE");
    }
    // LVF_PARAM_UC_EXT restrictions: bare Sampler, non-2D, depth, arrayed, int format
    {
        auto b = makeMinimal(true);
        b.addLocalVarEx(TYPE_SAMPLER, LVF_PARAM_UC_EXT);
        expectParseFail(b, "UC_EXT bare Sampler");
    }
    {
        auto b = makeMinimal(true);
        b.addLocalVarEx(TYPE_SIMG_3D, LVF_PARAM_UC_EXT);
        expectParseFail(b, "UC_EXT 3D");
    }
    {
        auto b = makeMinimal(true);
        b.addLocalVarEx(TYPE_SIMG_2D_SHADOW, LVF_PARAM_UC_EXT);
        expectParseFail(b, "UC_EXT depth");
    }
    {
        auto b = makeMinimal(true);
        b.addLocalVarEx(TYPE_SIMG_2D_ARR, LVF_PARAM_UC_EXT);
        expectParseFail(b, "UC_EXT arrayed");
    }
    {
        auto b = makeMinimal(true);
        b.addLocalVarEx(TYPE_SIMG_2D_I32, LVF_PARAM_UC_EXT);
        expectParseFail(b, "UC_EXT int");
    }
    // FUNC_EXTERNAL_IMPORT with localVarCount != paramCount
    {
        auto b = makeMinimal(true);
        const uint32_t lv = b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL);
        b.addHelperFunc(0xDEAD0001u, TYPE_VOID, 0u, lv, 1u, FUNC_EXTERNAL_IMPORT);
        expectParseFail(b, "import localVarCount != paramCount");
    }
    // FUNC_ENTRY invariants: non-void, paramCount != 0, FUNC_NOINLINE, retPrec != High32
    {
        auto b = makeMinimal(true);
        b.rawFuncs()[0].retTypeId = TYPE_FLOAT;
        expectParseFail(b, "entry non-void");
    }
    {
        auto b = makeMinimal(true);
        b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_VAL);
        b.rawFuncs()[0].paramCount = 1u;
        b.rawFuncs()[0].localVarCount = 1u;
        expectParseFail(b, "entry paramCount=1");
    }
    {
        auto b = makeMinimal(true);
        b.rawFuncs()[0].funcFlags |= FUNC_NOINLINE;
        expectParseFail(b, "entry FUNC_NOINLINE");
    }
    {
        auto b = makeMinimal(true);
        b.rawFuncs()[0].setRetPrec(PrecisionClass::RelaxedKeep32OnMsl);
        expectParseFail(b, "entry retPrec");
    }
    // Duplicate stored Void retTypeId & non-returnable retTypeIds (Pointer/SampledImage/RuntimeArr)
    {
        auto b = makeMinimal(true);
        const uint16_t dupVoid = b.addType({ uint8_t(TypeKind::Void), 0u, 0u, 0u, 0u, 0u });
        b.addHelperFunc(0u, dupVoid, 0u, 0u, 0u);
        expectParseFail(b, "dupVoid retTypeId");
    }
    {
        auto b = makeMinimal(true);
        const uint16_t ptrTy = b.addPtrType(spv::StorageClass::Function, TYPE_FLOAT);
        b.addHelperFunc(0u, ptrTy, 0u, 0u, 0u);
        expectParseFail(b, "Pointer retTypeId");
    }
    {
        auto b = makeMinimal(true);
        b.addHelperFunc(0u, TYPE_SIMG_2D, 0u, 0u, 0u);
        expectParseFail(b, "SampledImage retTypeId");
    }
    {
        auto b = makeMinimal(true);
        const uint16_t rArr = b.addRuntimeArrayType(TYPE_FLOAT, 4u);
        b.addHelperFunc(0u, rArr, 0u, 0u, 0u);
        expectParseFail(b, "RuntimeArray retTypeId");
    }
    // Param slot < paramCount with LVF_LOCAL; LVF_PARAM_VAL with ptrTypeId != 0
    {
        auto b = makeMinimal(true);
        const uint32_t lv = b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL);
        b.addHelperFunc(0u, TYPE_VOID, 1u, lv, 1u);
        expectParseFail(b, "param slot LVF_LOCAL");
    }
    {
        auto b = makeMinimal(true);
        const uint32_t lv = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_VAL);
        b.rawLocalVars()[lv].ptrTypeId = b.addPtrType(spv::StorageClass::Function, TYPE_FLOAT);
        expectParseFail(b, "LVF_PARAM_VAL ptrTypeId != 0");
    }
    // Patched uniqueFuncCount == 0x10000u (> 65535)
    {
        const BuiltPackage bp = makeMinimal(true).finalize();
        std::vector<uint8_t> bytes(bp.mainBuf.data(), bp.mainBuf.data() + bp.mainBuf.size());
        UirHeader hdr{};
        std::memcpy(&hdr, bytes.data(), sizeof(hdr));
        hdr.uniqueFuncCount = 0x10000u;
        std::memcpy(bytes.data(), &hdr, sizeof(hdr));
        const AlignedBuffer patched = makeAlignedBuffer(bytes, 8u);
        UirPackageView pkg;
        EXPECT_FALSE(pkg.parse(patched.data(), patched.size()));
    }

    // FUNC_EXTERNAL_IMPORT split contract:
    // 1) Accepted by parse() with opaque rootBlockId >= blockCount and localVarCount == paramCount,
    //    rejected by all 3 emitters when called by entry.
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t bRoot = b.beginBlock();
        b.stmtCall(1u, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.enableFuncExt();
        const uint16_t fE = b.addFunc(bRoot);
        b.addHelperFunc(0xDEAD0001u, TYPE_VOID, 0u, 0u, 0u, FUNC_EXTERNAL_IMPORT);
        b.addEntry(2u, 1u, 0u, fE, b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        expectAllBackendsReject(pkg);
    }
    // 2) Accepted by parse() as entry.rootFuncId (omitting FUNC_ENTRY), rejected by all emitters.
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint16_t fImp = b.addHelperFunc(0xDEAD0002u, TYPE_VOID, 0u, 0u, 0u,
                FUNC_EXTERNAL_IMPORT);
        b.addEntry(2u, 1u, 0u, fImp, b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        expectAllBackendsReject(pkg);
    }
}

// Group 10b: Emit-time call-graph & call-argument negative tests across all enabled backends.
TEST(FilairTest, MultiFunc_NegativeCallGraphAndArgs) {
    // 1. Direct recursion (f1 -> f1)
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t bRec = b.beginBlock();
        b.stmtCall(0u, {}, 0u);
        b.endBlock();
        const uint16_t fRec = b.addHelperFunc(bRec, TYPE_VOID, 0u, 0u, 0u);
        const uint32_t bRoot = b.beginBlock();
        b.stmtCall(fRec, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bRoot), b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        expectAllBackendsReject(pkg);
    }
    // 2. Mutual recursion (f0 -> f1 -> f0)
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t b0 = b.beginBlock(); b.stmtCall(1u, {}, 0u); b.endBlock();
        const uint32_t b1 = b.beginBlock(); b.stmtCall(0u, {}, 0u); b.endBlock();
        b.addHelperFunc(b0, TYPE_VOID, 0u, 0u, 0u);
        b.addHelperFunc(b1, TYPE_VOID, 0u, 0u, 0u);
        const uint32_t bRoot = b.beginBlock();
        b.stmtCall(0u, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bRoot), b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        expectAllBackendsReject(pkg);
    }
    // 3. Call to FUNC_ENTRY and call to omitted-FUNC_ENTRY entry.rootFuncId
    for (const bool stripEntryFlag : { false, true }) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t bRoot = b.beginBlock();
        b.stmtCall(0u, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.enableFuncExt();
        const uint16_t fE = b.addFunc(bRoot);
        if (stripEntryFlag) {
            b.rawFuncs()[fE].funcFlags = FUNC_NONE;
        }
        b.addEntry(2u, 1u, 0u, fE, b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        expectAllBackendsReject(pkg);
    }
    // 4. Call depth boundary: depth 64 PASSES, depth 65 FAILS, diamond DAG depth 65 FAILS
    auto buildDepth = [](uint32_t depth, bool diamondAtRoot) -> BuiltPackage {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        // f[0] = leaf (depth 0 from f[0]); f[i] calls f[i-1]; entry calls f[depth-1] (depth edges)
        const uint32_t bLeaf = b.beginBlock(); b.stmtReturn(); b.endBlock();
        b.addHelperFunc(bLeaf, TYPE_VOID, 0u, 0u, 0u);
        for (uint32_t i = 1u; i < depth; ++i) {
            const uint32_t bi = b.beginBlock();
            b.stmtCall(uint16_t(i - 1u), {}, 0u);
            b.endBlock();
            b.addHelperFunc(bi, TYPE_VOID, 0u, 0u, 0u);
        }
        const uint32_t bRoot = b.beginBlock();
        if (diamondAtRoot) {
            // Short path reaches f[0] first, then long path reaches depth edges via f[depth-1]
            b.stmtCall(0u, {}, 0u);
        }
        b.stmtCall(uint16_t(depth - 1u), {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bRoot), b.addIfaceSlice({ outC }), 1u);
        return b.finalize();
    };
    {
        const BuiltPackage bp64 = buildDepth(64u, false);
        UirPackageView pkg;
        ASSERT_TRUE(bp64.parseInto(pkg));
        (void)pkg;
#if defined(FILAIR_ENABLE_GLSL)
        std::string glsl;
        EXPECT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
#endif
#if defined(FILAIR_ENABLE_MSL)
        std::string msl;
        EXPECT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, {}, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
#endif
    }
    for (const bool diamond : { false, true }) {
        const BuiltPackage bp65 = buildDepth(65u, diamond);
        UirPackageView pkg;
        ASSERT_TRUE(bp65.parseInto(pkg));
        expectAllBackendsReject(pkg);
    }
    // 5. Arity mismatch (ptrCnt/valCnt), valArg type mismatch, Function-ptr valueTypeId mismatch,
    //    isHalfPrec mismatch on Function-ptr arg, and IN -> OUT/INOUT forwarding.
    {
        // Helper takes (VAL float, INOUT float) -> void
        auto buildArgErr = [](int kind) -> BuiltPackage {
            UirTestBuilder b;
            const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
            const uint32_t hLv = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_VAL);
            b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_INOUT);
            const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
            const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 2u, hLv, 2u);

            const uint32_t eLv = b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL, PrecisionClass::High32);
            b.addLocalVarEx(TYPE_INT, LVF_LOCAL); // local 1: wrong type
            b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL, PrecisionClass::RelaxedHalf16); // local 2: half
            const uint32_t bR = b.beginBlock();
            if (kind == 0) { // arity mismatch: missing valArg
                b.stmtCall(fH, { 0u }, 0u);
            } else if (kind == 1) { // valArg type mismatch (int instead of float)
                b.stmtCall(fH, { 0u }, 1u);
                b.exprConst(CONST_I0);
            } else if (kind == 2) { // Function-ptr valueTypeId mismatch
                b.stmtCall(fH, { 1u }, 1u);
                b.exprConst(CONST_F0);
            } else { // Function-ptr isHalfPrec mismatch (High32 vs RelaxedHalf16)
                b.stmtCall(fH, { 2u }, 1u);
                b.exprConst(CONST_F0);
            }
            b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
            b.endBlock();
            b.addEntry(2u, 1u, 0u, b.addFunc(bR, uint16_t(eLv), 3u),
                    b.addIfaceSlice({ outC }), 1u);
            return b.finalize();
        };
        for (int k = 0; k < 4; ++k) {
            const BuiltPackage bp = buildArgErr(k);
            UirPackageView pkg;
            ASSERT_TRUE(bp.parseInto(pkg));
            expectAllBackendsReject(pkg);
        }
    }
    // 6. LVF_PARAM_IN forwarded to LVF_PARAM_OUT / LVF_PARAM_INOUT rejected
    for (const LocalVarFlags dstFlag : { LVF_PARAM_OUT, LVF_PARAM_INOUT }) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t lv0 = b.addLocalVarEx(TYPE_FLOAT, dstFlag);
        const uint32_t b0 = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t f0 = b.addHelperFunc(b0, TYPE_VOID, 1u, lv0, 1u);
        const uint32_t lv1 = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_IN);
        const uint32_t b1 = b.beginBlock(); b.stmtCall(f0, { 0u }, 0u); b.endBlock();
        const uint16_t f1 = b.addHelperFunc(b1, TYPE_VOID, 1u, lv1, 1u);
        const uint32_t eLv = b.addLocalVarEx(TYPE_FLOAT, LVF_LOCAL);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(f1, { 0u }, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR, uint16_t(eLv), 1u), b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        expectAllBackendsReject(pkg);
    }
    // 7. LVF_PARAM_UC vs LVF_PARAM_UC_EXT mismatch (both directions, global & forwarded param)
    for (int mode = 0; mode < 4; ++mode) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint16_t gReg = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
                2u, 0u, "tReg");
        const uint16_t gExt = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
                2u, 1u, "tExt", GF_EXTERNAL_2D);
        const uint16_t rNm = b.rawMatGlobals()[gReg - kMaterialGlobalBase].abiNameStrId;
        const uint16_t eNm = b.rawMatGlobals()[gExt - kMaterialGlobalBase].abiNameStrId;
        const LocalVarFlags calleeF = (mode % 2 == 0) ? LVF_PARAM_UC : LVF_PARAM_UC_EXT;
        const LocalVarFlags callerF = (mode % 2 == 0) ? LVF_PARAM_UC_EXT : LVF_PARAM_UC;
        const uint16_t srcG = (mode % 2 == 0) ? gExt : gReg;
        const uint32_t lv0 = b.addLocalVarEx(TYPE_SIMG_2D, calleeF);
        const uint32_t b0 = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t f0 = b.addHelperFunc(b0, TYPE_VOID, 1u, lv0, 1u);
        uint16_t f1 = 0u;
        if (mode >= 2) {
            const uint32_t lv1 = b.addLocalVarEx(TYPE_SIMG_2D, callerF);
            const uint32_t b1 = b.beginBlock();
            b.stmtCall(f0, { UirTestBuilder::ucParamArg(0u) }, 0u);
            b.endBlock();
            f1 = b.addHelperFunc(b1, TYPE_VOID, 1u, lv1, 1u);
        }
        const uint32_t bR = b.beginBlock();
        if (mode < 2) {
            b.stmtCall(f0, { UirTestBuilder::ucGlobalArg(srcG) }, 0u);
        } else {
            b.stmtCall(f1, { UirTestBuilder::ucGlobalArg(srcG) }, 0u);
        }
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint8_t prof = b.addMslProfile({
            { 2u, 0u, 0x03u, 2u, rNm, 0u },
            { 2u, 1u, 0x03u, 6u, eNm, 0u },
        });
        b.addEntry(1u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gReg, gExt }), 3u,
                FEAT_NONE, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        expectAllBackendsReject(pkg);
    }
}

// Group 10c: Sampler-ref, local-flag, return, !hasFuncExt(), D1 hasLod>1, and backend-scoped
// FuncExtMeta (incl. SampleMask!) / entry.ifaceGlobals / missing MAT_UIRS rejections.
TEST(FilairTest, MultiFunc_NegativeSamplersLocalsReturnsAndBackendChecks) {
    // 1. OOB kSamplerParamFlag (0x10005, 0x10100, 0x20000) & non-UC param in TexOp/ImageQuery
    for (const uint32_t badRef : { 0x10005u, 0x10100u, 0x20000u, kSamplerParamFlag | 0u }) {
        for (const bool isQuery : { false, true }) {
            UirTestBuilder b;
            const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
            const uint32_t lv = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_VAL); // p0 is NOT UC!
            const uint32_t bH = b.beginBlock();
            b.stmtLet();
            if (isQuery) {
                b.exprImageQuery(TYPE_IVEC2, spv::Op::OpImageQuerySizeLod, badRef,
                        TYPE_IMG_2D, 1u);
                b.exprConst(CONST_I0);
            } else {
                b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, badRef,
                        TYPE_IMG_2D, 0u);
                b.exprConst(CONST_VEC2_0);
            }
            b.endBlock();
            const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lv, 1u);
            const uint32_t bR = b.beginBlock();
            b.stmtCall(fH, {}, 1u); b.exprConst(CONST_F0);
            b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
            b.endBlock();
            b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC }), 1u);
            const BuiltPackage bp = b.finalize();
            UirPackageView pkg;
            ASSERT_TRUE(bp.parseInto(pkg));
            expectAllBackendsReject(pkg);
        }
    }
    // 2. OpImageRead on valid non-subpass LVF_PARAM_UC Image; bare Image in SampleImplicitLod &
    //    QueryLod; bare Sampler in TexOp — all rejected across ALL 3 emitters!
    for (int kind = 0; kind < 4; ++kind) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint16_t ucTy = (kind == 3) ? TYPE_SAMPLER : TYPE_IMG_2D;
        const uint16_t gUc = b.addSetBndGlobal(spv::StorageClass::UniformConstant, ucTy,
                2u, 0u, "u");
        const uint16_t uNm = b.rawMatGlobals()[gUc - kMaterialGlobalBase].abiNameStrId;
        const uint32_t lv = b.addLocalVarEx(ucTy, LVF_PARAM_UC);
        const uint32_t bH = b.beginBlock();
        b.stmtLet();
        if (kind == 0) {
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, kSamplerParamFlag | 0u,
                    TYPE_IMG_2D, 0u);
            b.exprConst(CONST_IVEC2_0);
        } else if (kind == 1 || kind == 3) {
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, kSamplerParamFlag | 0u,
                    TYPE_IMG_2D, 0u);
            b.exprConst(CONST_VEC2_0);
        } else {
            b.exprImageQuery(TYPE_VEC2, spv::Op::OpImageQueryLod, kSamplerParamFlag | 0u,
                    TYPE_IMG_2D, 1u);
            b.exprConst(CONST_VEC2_0);
        }
        b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lv, 1u);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, { UirTestBuilder::ucGlobalArg(gUc) }, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint8_t prof = b.addMslProfile({ { 2u, 0u, 0x03u, 2u, uNm, 0u } });
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gUc }), 2u,
                FEAT_USES_IMAGE_QUERY, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        expectAllBackendsReject(pkg);
    }
    // 3. Disallowed local/param accesses:
    //    UC*: load, store, chain-load, chain-store; VAL: store, chain-load, chain-store;
    //    IN: store, chain-store.
    for (int opCase = 0; opCase < 9; ++opCase) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint16_t gTex = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
                2u, 0u, "t");
        const uint16_t tNm = b.rawMatGlobals()[gTex - kMaterialGlobalBase].abiNameStrId;
        const bool isUc = (opCase < 4);
        const bool isVal = (opCase >= 4 && opCase < 7);
        const uint16_t pTy = isUc ? TYPE_SIMG_2D : TYPE_VEC4;
        const LocalVarFlags pf = isUc ? LVF_PARAM_UC : (isVal ? LVF_PARAM_VAL : LVF_PARAM_IN);
        const uint32_t lv = b.addLocalVarEx(pTy, pf);
        const uint32_t bH = b.beginBlock();
        if (opCase == 0) {
            b.stmtLet(); b.exprLoadLocal(0u);
        } else if (opCase == 1 || opCase == 4 || opCase == 7) {
            b.stmtStoreLocal(0u); b.exprConst(CONST_VEC4_0);
        } else if (opCase == 2 || opCase == 5) {
            b.stmtLet(); b.exprLoadChainLocal(0u, 1u); b.exprConst(CONST_I0);
        } else {
            b.stmtStoreChainLocal(0u, 1u); b.exprConst(CONST_I0); b.exprConst(CONST_F0);
        }
        b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lv, 1u);
        const uint32_t eLv = b.addLocalVarEx(TYPE_VEC4, LVF_LOCAL);
        const uint32_t bR = b.beginBlock();
        if (isUc) {
            b.stmtCall(fH, { UirTestBuilder::ucGlobalArg(gTex) }, 0u);
        } else if (isVal) {
            b.stmtCall(fH, {}, 1u); b.exprConst(CONST_VEC4_0);
        } else {
            b.stmtCall(fH, { 0u }, 0u);
        }
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint8_t prof = b.addMslProfile({ { 2u, 0u, 0x03u, 2u, tNm, 0u } });
        b.addEntry(2u, 1u, 0u, b.addFunc(bR, uint16_t(eLv), 1u),
                b.addIfaceSlice({ outC, gTex }), 2u, FEAT_NONE, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        expectAllBackendsReject(pkg);
    }
    // 4. Trailing non-LVF_LOCAL slot at lv >= paramCount (both helper and entry)
    for (const bool onEntry : { false, true }) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t badLv = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_VAL);
        const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 0u, onEntry ? 0u : badLv,
                onEntry ? 0u : 1u);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR, onEntry ? uint16_t(badLv) : 0u, onEntry ? 1u : 0u),
                b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        expectAllBackendsReject(pkg);
    }
    // 5. StmtReturn in non-void callee; StmtReturnVal in void callee / mismatched return type
    for (int retCase = 0; retCase < 3; ++retCase) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint32_t bH = b.beginBlock();
        if (retCase == 0) {
            b.stmtReturn();
        } else if (retCase == 1) {
            b.stmtReturnVal(); b.exprConst(CONST_F1);
        } else {
            b.stmtReturnVal(); b.exprConst(CONST_I1); // int returned from float fn
        }
        b.endBlock();
        const uint16_t retTy = (retCase == 1) ? TYPE_VOID : TYPE_FLOAT;
        const uint16_t fH = b.addHelperFunc(bH, retTy, 0u, 0u, 0u);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        expectAllBackendsReject(pkg);
    }
    // 6. !hasFuncExt() package containing StmtCall, ExprCall, kSamplerParamFlag, or hasLod == 2u
    for (int sCase = 0; sCase < 4; ++sCase) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint16_t gTex = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
                2u, 0u, "t");
        const uint16_t tNm = b.rawMatGlobals()[gTex - kMaterialGlobalBase].abiNameStrId;
        const uint32_t bR = b.beginBlock();
        if (sCase == 0) {
            b.stmtCall(0u, {}, 0u);
        } else if (sCase == 1) {
            b.stmtLet(); b.exprCall(0u, {}, 0u);
        } else if (sCase == 2) {
            b.stmtLet();
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, kSamplerParamFlag | 0u,
                    TYPE_IMG_2D, 0u);
            b.exprConst(CONST_VEC2_0);
        } else {
            b.stmtLet();
            b.exprImageQuery(TYPE_IVEC2, spv::Op::OpImageQuerySizeLod, gTex, TYPE_IMG_2D, 2u);
            b.exprConst(CONST_I0);
        }
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint8_t prof = b.addMslProfile({ { 2u, 0u, 0x03u, 2u, tNm, 0u } });
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gTex }), 2u,
                FEAT_NONE, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        EXPECT_FALSE(pkg.hasFuncExt());
        expectAllBackendsReject(pkg);
    }
    // 7. Backend-scoped MSL FuncExtMeta omissions (Private global, SampleMask in/out, caller
    //    missing callee's global) and missing MAT_UIRS profile rejection.
#if defined(FILAIR_ENABLE_MSL)
    {
        // 7a: callee accesses Private global omitted from its FuncExtMeta slice
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        GlobalRecord pr{};
        pr.storageClass = uint8_t(spv::StorageClass::Private);
        pr.valueTypeId = TYPE_FLOAT;
        pr.ptrTypeId = b.addPtrType(spv::StorageClass::Private, TYPE_FLOAT);
        const uint16_t gPriv = b.addGlobal(pr);
        const uint32_t bH = b.beginBlock();
        b.stmtStoreGlobal(gPriv); b.exprConst(CONST_F1);
        b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 0u, 0u, 0u); // empty iface slice!
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gPriv }), 2u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string msl = "dirty";
        EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_TRUE(msl.empty());
    }
    // 7b: callee accesses SampleMask (in/out, direct/chain) omitted from its FuncExtMeta slice
    for (int smCase = 0; smCase < 4; ++smCase) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint16_t smArr = b.addArrayTypeInline(TYPE_INT, CONST_U1, 4u);
        const bool isIn = (smCase < 2);
        const bool isChain = (smCase % 2 == 1);
        GlobalRecord sm{};
        sm.storageClass = uint8_t(isIn ? spv::StorageClass::Input : spv::StorageClass::Output);
        sm.setBuiltIn(uint16_t(spv::BuiltIn::SampleMask));
        sm.valueTypeId = smArr;
        sm.ptrTypeId = b.addPtrType(spv::StorageClass(sm.storageClass), smArr);
        sm.flags = GF_HAS_BUILTIN;
        const uint16_t gSm = b.addGlobal(sm);
        const uint32_t bH = b.beginBlock();
        if (isIn && !isChain) {
            b.stmtLet(); b.exprLoadGlobal(gSm);
        } else if (isIn && isChain) {
            b.stmtLet(); b.exprLoadChainGlobal(gSm, 1u); b.exprConst(CONST_I0);
        } else if (!isIn && !isChain) {
            b.stmtStoreGlobal(gSm); b.exprConst(b.addConstNull(smArr));
        } else {
            b.stmtStoreChainGlobal(gSm, 1u); b.exprConst(CONST_I0); b.exprConst(CONST_I1);
        }
        b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 0u, 0u, 0u); // omits gSm!
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gSm }), 2u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string msl = "dirty";
        EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl)) << "smCase=" << smCase;
        EXPECT_TRUE(msl.empty());
    }
    // 7c: caller helper missing global required by callee's FuncExtMeta slice
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        GlobalRecord pr{};
        pr.storageClass = uint8_t(spv::StorageClass::Private);
        pr.valueTypeId = TYPE_FLOAT;
        pr.ptrTypeId = b.addPtrType(spv::StorageClass::Private, TYPE_FLOAT);
        const uint16_t gPriv = b.addGlobal(pr);
        const uint32_t bLeaf = b.beginBlock();
        b.stmtStoreGlobal(gPriv); b.exprConst(CONST_F1);
        b.endBlock();
        const uint16_t fLeaf = b.addHelperFunc(bLeaf, TYPE_VOID, 0u, 0u, 0u, FUNC_NONE,
                PrecisionClass::High32, b.addIfaceSlice({ gPriv }), 1u);
        const uint32_t bMid = b.beginBlock();
        b.stmtCall(fLeaf, {}, 0u);
        b.endBlock();
        const uint16_t fMid = b.addHelperFunc(bMid, TYPE_VOID, 0u, 0u, 0u); // omits gPriv!
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fMid, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gPriv }), 2u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string msl = "dirty";
        EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_TRUE(msl.empty());
    }
    // 7d: missing MAT_UIRS profile rejected in MSL (both threaded set & direct global UC arg)
    for (const bool directUcArg : { false, true }) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint16_t gTex = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
                2u, 0u, "t");
        uint16_t fH = 0u;
        if (directUcArg) {
            const uint32_t lv = b.addLocalVarEx(TYPE_SIMG_2D, LVF_PARAM_UC);
            const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
            fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lv, 1u);
        } else {
            const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
            fH = b.addHelperFunc(bH, TYPE_VOID, 0u, 0u, 0u, FUNC_NONE, PrecisionClass::High32,
                    b.addIfaceSlice({ gTex }), 1u);
        }
        const uint32_t bR = b.beginBlock();
        if (directUcArg) {
            b.stmtCall(fH, { UirTestBuilder::ucGlobalArg(gTex) }, 0u);
        } else {
            b.stmtCall(fH, {}, 0u);
        }
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        // Deliberately NO addMslProfile()!
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gTex }), 2u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string msl = "dirty";
        EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl));
        EXPECT_TRUE(msl.empty());
    }
#endif
    // 8. entry.ifaceGlobals omission (direct global UC* arg & helper global) -> SPIR-V & MSL reject
    for (const bool isUcArg : { false, true }) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u);
        const uint16_t gTex = b.addSetBndGlobal(spv::StorageClass::UniformConstant, TYPE_SIMG_2D,
                2u, 0u, "t");
        const uint16_t tNm = b.rawMatGlobals()[gTex - kMaterialGlobalBase].abiNameStrId;
        uint16_t fH = 0u;
        if (isUcArg) {
            const uint32_t lv = b.addLocalVarEx(TYPE_SIMG_2D, LVF_PARAM_UC);
            const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
            fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lv, 1u);
        } else {
            const uint32_t bH = b.beginBlock();
            b.stmtLet();
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, gTex, TYPE_IMG_2D, 0u);
            b.exprConst(CONST_VEC2_0);
            b.endBlock();
            fH = b.addHelperFunc(bH, TYPE_VOID, 0u, 0u, 0u, FUNC_NONE, PrecisionClass::High32,
                    b.addIfaceSlice({ gTex }), 1u);
        }
        const uint32_t bR = b.beginBlock();
        if (isUcArg) {
            b.stmtCall(fH, { UirTestBuilder::ucGlobalArg(gTex) }, 0u);
        } else {
            b.stmtCall(fH, {}, 0u);
        }
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint8_t prof = b.addMslProfile({ { 2u, 0u, 0x03u, 2u, tNm, 0u } });
        // Deliberately omit gTex from entry.ifaceGlobals!
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC }), 1u,
                FEAT_NONE, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        (void)pkg;
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl = "dirty";
            EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_TRUE(msl.empty());
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv = { 1u };
            EXPECT_FALSE(rehydrateSpirv(pkg, 0u, {}, spv));
            EXPECT_TRUE(spv.empty());
        }
#endif
    }
}

#if defined(FILAIR_ENABLE_GLSL)
TEST(FilairTest, MultiFunc_GlslFallbackReturnAndParamImageQueryValidation) {
    // 1. Non-void helpers with zero emitted StmtReturnVal receive a zero-initialized fallback
    // return (float, struct, vec4[2], float[2][3]; spec-const fold, empty body, direct discard).
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t scEn = b.addSpecBool(1u, false);
        const uint16_t stF0 = b.addField(TYPE_FLOAT, 0u);
        const uint16_t stTy = b.addStructType(TF_NONE, stF0, 1u);
        const uint16_t arrV4 = b.addArrayTypeInline(TYPE_VEC4, CONST_U2, 16u);
        const uint16_t arrF3 = b.addArrayTypeInline(TYPE_FLOAT, CONST_U3, 4u);
        const uint16_t arrF2x3 = b.addArrayTypeInline(arrF3, CONST_U2, 12u);
        const uint16_t cNullSt = b.addConstNull(stTy);
        const uint16_t cNullV4A = b.addConstNull(arrV4);
        const uint16_t cNull2D = b.addConstNull(arrF2x3);

        const uint32_t bDisc = b.beginBlock();
        b.stmtDiscard();
        b.endBlock();

        auto makeFoldedHelper = [&](uint16_t retTy, uint16_t retConst, bool withDiscard) {
            const uint32_t bRet = b.beginBlock();
            b.stmtReturnVal(); b.exprConst(retConst);
            b.endBlock();
            const uint32_t bBody = b.beginBlock();
            b.stmtIfElse(bRet + 1u, withDiscard ? (bDisc + 1u) : 0u);
            b.exprConst(scEn);
            b.endBlock();
            return b.addHelperFunc(bBody, retTy, 0u, 0u, 0u);
        };

        const uint16_t fFloat = makeFoldedHelper(TYPE_FLOAT, CONST_F1, true);
        const uint16_t fEmpty = makeFoldedHelper(TYPE_FLOAT, CONST_F1, false);
        const uint16_t fStruct = makeFoldedHelper(stTy, cNullSt, true);
        const uint16_t fVec4Arr = makeFoldedHelper(arrV4, cNullV4A, true);
        const uint16_t fDirectDisc = b.addHelperFunc(bDisc, TYPE_FLOAT, 0u, 0u, 0u);
        const uint16_t fArr2D = makeFoldedHelper(arrF2x3, cNull2D, true);

        const uint32_t bRoot = b.beginBlock();
        b.stmtCall(fFloat, {}, 0u);
        b.stmtCall(fEmpty, {}, 0u);
        b.stmtCall(fStruct, {}, 0u);
        b.stmtCall(fVec4Arr, {}, 0u);
        b.stmtCall(fDirectDisc, {}, 0u);
        b.stmtCall(fArr2D, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint32_t e0 = b.addEntry(1u, 1u, 0u, b.addFunc(bRoot),
                b.addIfaceSlice({ outC }), 1u);
        b.setEntrySpecConsts(e0, { scEn });
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

        const std::string stRet = "    return _S" + std::to_string(stTy) + "(0.0);\n}\n";
        for (const bool desktop : { false, true }) {
            for (const bool modern : { false, true }) {
                RehydrateOptions opts{};
                opts.forceDesktopGlsl = desktop;
                opts.es310 = modern;
                std::string glsl;
                ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
                const std::string pfx = desktop ? "" : "highp ";
                EXPECT_NE(glsl.find(pfx + "float _fn0() {\n    discard;\n    return 0.0;\n}\n"),
                        std::string::npos) << glsl;
                EXPECT_NE(glsl.find(pfx + "float _fn1() {\n    return 0.0;\n}\n"),
                        std::string::npos) << glsl;
                EXPECT_NE(glsl.find(stRet), std::string::npos) << glsl;
                EXPECT_NE(glsl.find("    return vec4[2](vec4(0.0), vec4(0.0));\n}\n"),
                        std::string::npos) << glsl;
                EXPECT_NE(glsl.find(pfx + "float _fn4() {\n    discard;\n    return 0.0;\n}\n"),
                        std::string::npos) << glsl;
                EXPECT_NE(glsl.find(
                        "    return float[2][3](float[3](0.0, 0.0, 0.0), "
                        "float[3](0.0, 0.0, 0.0));\n}\n"),
                        std::string::npos) << glsl;
            }
        }

        // When SPEC_BOOL folds to true, return 1.0 is emitted and NO fallback return 0.0 is added.
        {
            const SpecConstOverride ov{ 1u, true };
            RehydrateOptions opts{};
            opts.specOverrides = &ov;
            opts.specOverrideCount = 1u;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_NE(glsl.find("highp float _fn0() {\n    return 1.0;\n}\n"),
                    std::string::npos) << glsl;
            EXPECT_NE(glsl.find("highp float _fn1() {\n    return 1.0;\n}\n"),
                    std::string::npos) << glsl;
            // Direct-discard helper still receives fallback return 0.0.
            EXPECT_NE(glsl.find("highp float _fn4() {\n    discard;\n    return 0.0;\n}\n"),
                    std::string::npos) << glsl;
        }
    }

    // 2. Intrinsic SPEC_ID_EMULATE_TEXTURE_GATHER folds even in SpecConstMode::NATIVE.
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t scGather = b.addSpecBool(SPEC_ID_EMULATE_TEXTURE_GATHER, false);
        const uint32_t bDisc = b.beginBlock(); b.stmtDiscard(); b.endBlock();
        const uint32_t bRet = b.beginBlock();
        b.stmtReturnVal(); b.exprConst(CONST_F1);
        b.endBlock();
        const uint32_t bBody = b.beginBlock();
        b.stmtIfElse(bDisc + 1u, bRet + 1u);
        b.exprConst(scGather);
        b.endBlock();
        const uint16_t fH = b.addHelperFunc(bBody, TYPE_FLOAT, 0u, 0u, 0u);
        const uint32_t bRoot = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprConstruct(TYPE_VEC4, 4u);
        b.exprCall(fH, {}, 0u);
        b.exprConst(CONST_F1); b.exprConst(CONST_F1); b.exprConst(CONST_F1);
        b.endBlock();
        const uint32_t e0 = b.addEntry(1u, 1u, 0u, b.addFunc(bRoot),
                b.addIfaceSlice({ outC }), 1u);
        b.setEntrySpecConsts(e0, { scGather });
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));

        // es300 NATIVE -> emulated gather = true -> discard + fallback return 0.0.
        {
            RehydrateOptions opts{};
            opts.specMode = SpecConstMode::NATIVE;
            opts.es310 = false;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_NE(glsl.find("highp float _fn0() {\n    discard;\n    return 0.0;\n}\n"),
                    std::string::npos) << glsl;
        }
        // es310 + workaroundPowerVr=true NATIVE -> discard + fallback return 0.0.
        {
            RehydrateOptions opts{};
            opts.specMode = SpecConstMode::NATIVE;
            opts.es310 = true;
            opts.workaroundPowerVr = true;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_NE(glsl.find("highp float _fn0() {\n    discard;\n    return 0.0;\n}\n"),
                    std::string::npos) << glsl;
        }
        // es310 + workaroundPowerVr=false NATIVE -> return 1.0, NO fallback return 0.0.
        {
            RehydrateOptions opts{};
            opts.specMode = SpecConstMode::NATIVE;
            opts.es310 = true;
            opts.workaroundPowerVr = false;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_NE(glsl.find("highp float _fn0() {\n    return 1.0;\n}\n"),
                    std::string::npos) << glsl;
            EXPECT_EQ(glsl.find("return 0.0;"), std::string::npos) << glsl;
        }
    }

    // 3. ExprImageQuery & ExprTexOp validate imgTyRaw matches LVF_PARAM_UC underlying Image.
    for (int mode = 0; mode < 7; ++mode) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t gTex = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_2D, 0u, 0u, "t");
        const uint16_t f0 = b.addField(TYPE_FLOAT, 0u);
        const uint16_t stStd430 = b.addStructType(TF_STD430, f0, 1u);
        const uint16_t stMsBit = b.addStructType(TF_IMAGE_MS, f0, 1u);
        const uint16_t imgSubF0 = b.addImageType(spv::Dim::SubpassData, 0u, 0u);
        const uint16_t imgBufF0 = b.addImageType(spv::Dim::Buffer, 0u, 0u);

        uint16_t imgTy = TYPE_IMG_2D;
        if (mode == 0) imgTy = stStd430;
        else if (mode == 1) imgTy = stMsBit;
        else if (mode == 2) imgTy = imgSubF0;
        else if (mode == 3) imgTy = imgBufF0;
        else if (mode == 4 || mode == 5) imgTy = TYPE_IMG_2D_MS;

        const uint32_t lv = b.addLocalVarEx(TYPE_SIMG_2D, LVF_PARAM_UC);
        const uint32_t bH = b.beginBlock();
        b.stmtLet();
        if (mode == 5) {
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u,
                    kSamplerParamFlag | 0u, imgTy, 0u);
            b.exprConst(CONST_VEC2_0);
        } else {
            b.exprImageQuery(TYPE_IVEC2, spv::Op::OpImageQuerySizeLod,
                    kSamplerParamFlag | 0u, imgTy, 1u);
            b.exprConst(CONST_I0);
        }
        b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lv, 1u);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, { UirTestBuilder::ucGlobalArg(gTex) }, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gTex }), 2u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << "mode=" << mode;

        std::string glsl = "dirty";
        if (mode < 6) {
            EXPECT_FALSE(rehydrateGlsl(pkg, 0u, {}, glsl)) << "mode=" << mode << "\n" << glsl;
            EXPECT_TRUE(glsl.empty()) << "mode=" << mode;
        } else {
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glsl));
            EXPECT_NE(glsl.find("textureSize(_l0, int(0))"), std::string::npos) << glsl;
        }
    }
}
#endif

#if defined(FILAIR_ENABLE_MSL)
TEST(FilairTest, MultiFunc_MslArrayPrecBuiltinAndDynSidebandValidation) {
    // 1. Cross-precision TypeKind::Array rejection on LVF_PARAM_VAL & StmtReturnVal, plus
    // positive controls (High32<->RelaxedKeep32OnMsl, Array(Struct), Array(bool), Array(f16)).
    auto checkArrValParam = [](uint16_t elemKind, PrecisionClass srcPc, PrecisionClass dstPc,
            bool useNull, bool useNestedCall, bool expectOk, const char* label) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        uint16_t arrTy = 0u;
        if (elemKind == 0u) {
            arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U3, 4u);
        } else if (elemKind == 1u) {
            arrTy = b.addArrayTypeInline(TYPE_INT, CONST_U3, 4u);
        } else if (elemKind == 2u) {
            arrTy = b.addArrayTypeInline(TYPE_UINT, CONST_U3, 4u);
        } else if (elemKind == 3u) {
            const uint16_t inner = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 4u);
            arrTy = b.addArrayTypeInline(inner, CONST_U2, 8u);
        } else if (elemKind == 4u) {
            const uint16_t f0 = b.addField(TYPE_FLOAT, 0u);
            const uint16_t stTy = b.addStructType(TF_NONE, f0, 1u);
            arrTy = b.addArrayTypeInline(stTy, CONST_U2, 4u);
        } else if (elemKind == 5u) {
            arrTy = b.addArrayTypeInline(TYPE_BOOL, CONST_U2, 4u);
        } else {
            TypeRecord f16Tr{};
            f16Tr.kind = uint8_t(TypeKind::Float);
            f16Tr.widthOrDim = 16u;
            const uint16_t f16Ty = b.addType(f16Tr);
            arrTy = b.addArrayTypeInline(f16Ty, CONST_U3, 0u);
        }
        const uint16_t cNull = b.addConstNull(arrTy);

        const uint32_t lvDst = b.addLocalVarEx(arrTy, LVF_PARAM_VAL, dstPc);
        const uint32_t bDst = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t fDst = b.addHelperFunc(bDst, TYPE_VOID, 1u, lvDst, 1u);

        uint16_t fProd = 0u;
        if (useNestedCall) {
            const uint32_t lvP = b.addLocalVarEx(arrTy, LVF_LOCAL, srcPc);
            const uint32_t bProd = b.beginBlock();
            b.stmtReturnVal(); b.exprLoadLocal(0u, srcPc);
            b.endBlock();
            fProd = b.addHelperFunc(bProd, arrTy, 0u, lvP, 1u, FUNC_NONE, srcPc);
        }

        const uint32_t lvRoot = b.addLocalVarEx(arrTy, LVF_LOCAL, srcPc);
        const uint32_t bRoot = b.beginBlock();
        b.stmtCall(fDst, {}, 1u);
        if (useNull) {
            b.exprConst(cNull, false);
        } else if (useNestedCall) {
            b.exprCall(fProd, {}, 0u);
        } else {
            b.exprLoadLocal(0u, srcPc);
        }
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bRoot, uint16_t(lvRoot), 1u),
                b.addIfaceSlice({ outC }), 1u, FEAT_USES_UNSAFE_ARRAY);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << label;

        std::string msl = "dirty";
        if (expectOk) {
            EXPECT_TRUE(rehydrateMsl(pkg, 0u, {}, msl)) << label;
        } else {
            EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl)) << label << "\n" << msl;
            EXPECT_TRUE(msl.empty()) << label;
        }
    };

    checkArrValParam(0u, PrecisionClass::High32, PrecisionClass::RelaxedHalf16,
            false, false, false, "f32_to_half");
    checkArrValParam(0u, PrecisionClass::RelaxedHalf16, PrecisionClass::High32,
            false, false, false, "half_to_f32");
    checkArrValParam(0u, PrecisionClass::High32, PrecisionClass::RelaxedHalf16,
            true, false, false, "null_f32_to_half");
    checkArrValParam(0u, PrecisionClass::High32, PrecisionClass::RelaxedHalf16,
            false, true, false, "exprcall_f32_to_half");
    checkArrValParam(1u, PrecisionClass::High32, PrecisionClass::RelaxedHalf16,
            false, false, false, "i32_to_short");
    checkArrValParam(2u, PrecisionClass::High32, PrecisionClass::RelaxedHalf16,
            false, false, false, "u32_to_ushort");
    checkArrValParam(3u, PrecisionClass::High32, PrecisionClass::RelaxedHalf16,
            false, false, false, "f32_2d_to_half");

    // Positive controls
    checkArrValParam(0u, PrecisionClass::High32, PrecisionClass::RelaxedKeep32OnMsl,
            false, false, true, "f32_to_keep32");
    checkArrValParam(0u, PrecisionClass::RelaxedKeep32OnMsl, PrecisionClass::High32,
            false, false, true, "keep32_to_f32");
    checkArrValParam(4u, PrecisionClass::High32, PrecisionClass::RelaxedHalf16,
            false, false, true, "struct_arr_f32_to_half");
    checkArrValParam(4u, PrecisionClass::RelaxedHalf16, PrecisionClass::High32,
            false, false, true, "struct_arr_half_to_f32");
    checkArrValParam(5u, PrecisionClass::High32, PrecisionClass::RelaxedHalf16,
            false, false, true, "bool_arr_f32_to_half");
    checkArrValParam(5u, PrecisionClass::RelaxedHalf16, PrecisionClass::High32,
            false, false, true, "bool_arr_half_to_f32");
    checkArrValParam(6u, PrecisionClass::High32, PrecisionClass::Explicit16,
            true, false, true, "null_f16_arr_to_explicit16");

    // StmtReturnVal cross-precision Array(float, 3): High32 local -> RelaxedHalf16 return.
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U3, 4u);
        const uint32_t lv = b.addLocalVarEx(arrTy, LVF_LOCAL, PrecisionClass::High32);
        const uint32_t bH = b.beginBlock();
        b.stmtReturnVal(); b.exprLoadLocal(0u, PrecisionClass::High32);
        b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, arrTy, 0u, lv, 1u, FUNC_NONE,
                PrecisionClass::RelaxedHalf16);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC }), 1u,
                FEAT_USES_UNSAFE_ARRAY);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string msl = "dirty";
        EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl)) << msl;
        EXPECT_TRUE(msl.empty());
    }

    // 1b. Emitted MSL array precision enforcement (F-A1): all 13 bypasses + StmtLet / CopyObject /
    // ExprConstruct / ExprInsert rejected, plus positive controls (padded std140 UBO, non-spec
    // composite array, const-folded ExprSelect).
    auto checkMslCase = [](const BuiltPackage& bp, const RehydrateOptions& opts, bool expectOk,
            const char* label, const char* expectSubstr = nullptr) {
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << label;
        std::string msl = "dirty";
        if (expectOk) {
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, opts, msl)) << label;
            if (expectSubstr != nullptr) {
                EXPECT_NE(msl.find(expectSubstr), std::string::npos) << label << "\n" << msl;
            }
        } else {
            EXPECT_FALSE(rehydrateMsl(pkg, 0u, opts, msl)) << label << "\n" << msl;
            EXPECT_TRUE(msl.empty()) << label;
        }
    };

    // P1a (local High32 tagged RelaxedHalf16 -> half[3]) &
    // P1b (local RelaxedHalf16 tagged High32 -> float[3]).
    for (int dir = 0; dir < 2; ++dir) {
        UirTestBuilder b;
        const PrecisionClass varPc = (dir == 0)
                ? PrecisionClass::High32 : PrecisionClass::RelaxedHalf16;
        const PrecisionClass dstPc = (dir == 0)
                ? PrecisionClass::RelaxedHalf16 : PrecisionClass::High32;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U3, 4u);
        const uint32_t lvP = b.addLocalVarEx(arrTy, LVF_PARAM_VAL, dstPc);
        const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lvP, 1u);
        const uint32_t lvR = b.addLocalVarEx(arrTy, LVF_LOCAL, varPc);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 1u); b.exprLoadLocal(0u, dstPc);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR, uint16_t(lvR), 1u),
                b.addIfaceSlice({ outC }), 1u, FEAT_USES_UNSAFE_ARRAY);
        checkMslCase(b.finalize(), {}, false,
                (dir == 0) ? "P1a_local_hi_to_half" : "P1b_local_half_to_hi");
    }

    // P1c: Private float[3] (High32) loaded with RelaxedHalf16 tag -> half[3] param.
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U3, 4u);
        GlobalRecord priv{};
        priv.storageClass = uint8_t(spv::StorageClass::Private);
        priv.precClass = uint8_t(PrecisionClass::High32);
        priv.valueTypeId = arrTy;
        priv.ptrTypeId = b.addPtrType(spv::StorageClass::Private, arrTy);
        const uint16_t gPriv = b.addGlobal(priv);
        const uint32_t lvP = b.addLocalVarEx(arrTy, LVF_PARAM_VAL, PrecisionClass::RelaxedHalf16);
        const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lvP, 1u);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 1u); b.exprLoadGlobal(gPriv, PrecisionClass::RelaxedHalf16);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gPriv }), 2u,
                FEAT_USES_UNSAFE_ARRAY);
        checkMslCase(b.finalize(), {}, false, "P1c_priv_hi_to_half");
    }

    // P1d_struct_field_arr_to_half & P1h_extract_arr_to_half (value struct float[3] -> half[3]).
    for (int useExtract = 0; useExtract < 2; ++useExtract) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U3, 4u);
        const uint16_t f0 = b.addField(arrTy, 0xFFFFu, 0u, FF_RELAXED_PREC);
        const uint16_t stTy = b.addStructType(TF_NONE, f0, 1u);
        const uint32_t lvP = b.addLocalVarEx(arrTy, LVF_PARAM_VAL, PrecisionClass::RelaxedHalf16);
        const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lvP, 1u);
        const uint32_t lvR = b.addLocalVarEx(stTy, LVF_LOCAL, PrecisionClass::High32);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 1u);
        if (useExtract) {
            b.exprExtract({ 0u }, PrecisionClass::RelaxedHalf16);
            b.exprLoadLocal(0u, PrecisionClass::High32);
        } else {
            b.exprLoadChainLocal(0u, 1u, PrecisionClass::RelaxedHalf16);
            b.exprConst(CONST_I0);
        }
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR, uint16_t(lvR), 1u),
                b.addIfaceSlice({ outC }), 1u, FEAT_USES_UNSAFE_ARRAY);
        checkMslCase(b.finalize(), {}, false,
                useExtract ? "P1h_extract_arr_to_half" : "P1d_struct_field_arr_to_half");
    }

    // P1d_ubo_vec4_arr (unpadded, FAIL), P1d_ssbo_float_arr (std430 unpadded, FAIL),
    // and P1d_ubo_padded_ctrl (padded std140 float[3] stride 16, PASS).
    for (int mode = 0; mode < 3; ++mode) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t elemTy = (mode == 0) ? TYPE_VEC4 : TYPE_FLOAT;
        const uint32_t stride = (mode == 1) ? 4u : 16u;
        const uint16_t arrTy = b.addArrayTypeInline(elemTy, CONST_U3, stride);
        const uint16_t tyNm = b.addString("BufArr");
        const uint16_t f0 = b.addField(arrTy, 0u, uint16_t(stride), FF_RELAXED_PREC);
        const uint8_t stFlags = (mode == 1) ? uint8_t(TF_IS_BLOCK | TF_STD430)
                : uint8_t(TF_IS_BLOCK);
        const uint16_t blkTy = b.addStructType(stFlags, f0, 1u, tyNm);
        const spv::StorageClass sc = (mode == 1)
                ? spv::StorageClass::StorageBuffer : spv::StorageClass::Uniform;
        const uint16_t gBuf = b.addSetBndGlobal(sc, blkTy, 0u, 0u, "b0");
        const uint16_t varNm = b.rawMatGlobals()[gBuf - kMaterialGlobalBase].abiNameStrId;
        const uint32_t lvP = b.addLocalVarEx(arrTy, LVF_PARAM_VAL, PrecisionClass::RelaxedHalf16);
        const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lvP, 1u);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 1u);
        b.exprLoadChainGlobal(gBuf, 1u, PrecisionClass::RelaxedHalf16);
        b.exprConst(CONST_I0);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint8_t prof = b.addMslProfile({
            { 0u, 0u, 0x02u, uint8_t((mode == 1) ? 1u : 0u), varNm, tyNm }
        });
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gBuf }), 2u,
                FEAT_USES_UNSAFE_ARRAY, 0xFFFFu, prof);
        checkMslCase(b.finalize(), {}, mode == 2,
                (mode == 0) ? "P1d_ubo_vec4_arr"
                : (mode == 1) ? "P1d_ssbo_float_arr" : "P1d_ubo_padded_ctrl",
                (mode == 2) ? "spvUnpackStd140Array<half>(" : nullptr);
    }

    // P1e: StmtReturnVal of High32 local loaded with RelaxedHalf16 tag -> half[3] return.
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U3, 4u);
        const uint32_t lv = b.addLocalVarEx(arrTy, LVF_LOCAL, PrecisionClass::High32);
        const uint32_t bH = b.beginBlock();
        b.stmtReturnVal(); b.exprLoadLocal(0u, PrecisionClass::RelaxedHalf16);
        b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, arrTy, 0u, lv, 1u, FUNC_NONE,
                PrecisionClass::RelaxedHalf16);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC }), 1u,
                FEAT_USES_UNSAFE_ARRAY);
        checkMslCase(b.finalize(), {}, false, "P1e_retval_arr_hi_tag_half");
    }

    // P1f (NATIVE spec-const composite array -> half[2], FAIL) &
    // P1n (non-spec composite array with isHalf=true -> half[2], PASS).
    for (int isSpec = 0; isSpec < 2; ++isSpec) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 4u);
        const uint16_t elem0 = isSpec ? b.addSpecFloat(1u, 1.0f) : CONST_F1;
        const uint16_t cArr = b.addComposite(arrTy, { elem0, CONST_F2 });
        const uint32_t lvP = b.addLocalVarEx(arrTy, LVF_PARAM_VAL, PrecisionClass::RelaxedHalf16);
        const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lvP, 1u);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 1u); b.exprConst(cArr, /*isHalf=*/true);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint32_t e0 = b.addEntry(2u, 1u, 0u, b.addFunc(bR),
                b.addIfaceSlice({ outC }), 1u, FEAT_USES_UNSAFE_ARRAY);
        if (isSpec) {
            b.setEntrySpecConsts(e0, { elem0, cArr });
        }
        RehydrateOptions opts{};
        opts.specMode = isSpec ? SpecConstMode::NATIVE : SpecConstMode::FOLD_AND_PRUNE;
        checkMslCase(b.finalize(), opts, !isSpec,
                isSpec ? "P1f_native_spec_arr_to_half" : "P1n_nonspec_composite_arr_half",
                isSpec ? nullptr : "spvUnsafeArray<half, 2>{ 1.0h, 2.0h }");
    }

    // P1g: ExprSelect (NATIVE hi/hi -> half FAIL; NATIVE half/hi -> float FAIL;
    // FOLD_AND_PRUNE const-true half/hi -> half PASS).
    for (int mode = 0; mode < 3; ++mode) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 4u);
        const uint16_t scB = b.addSpecBool(2u, true);
        const PrecisionClass dstPc = (mode == 1)
                ? PrecisionClass::High32 : PrecisionClass::RelaxedHalf16;
        const uint32_t lvP = b.addLocalVarEx(arrTy, LVF_PARAM_VAL, dstPc);
        const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lvP, 1u);
        const uint32_t lv0 = b.addLocalVarEx(arrTy, LVF_LOCAL,
                (mode == 0) ? PrecisionClass::High32 : PrecisionClass::RelaxedHalf16);
        b.addLocalVarEx(arrTy, LVF_LOCAL, PrecisionClass::High32);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 1u);
        b.exprSelect(arrTy, dstPc);
        b.exprConst(scB);
        b.exprLoadLocal(0u, (mode == 0) ? PrecisionClass::High32 : PrecisionClass::RelaxedHalf16);
        b.exprLoadLocal(1u, PrecisionClass::High32);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint32_t e0 = b.addEntry(2u, 1u, 0u, b.addFunc(bR, uint16_t(lv0), 2u),
                b.addIfaceSlice({ outC }), 1u, FEAT_USES_UNSAFE_ARRAY);
        b.setEntrySpecConsts(e0, { scB });
        RehydrateOptions opts{};
        opts.specMode = (mode == 2) ? SpecConstMode::FOLD_AND_PRUNE : SpecConstMode::NATIVE;
        checkMslCase(b.finalize(), opts, mode == 2,
                (mode == 0) ? "P1g_select_arr_to_half"
                : (mode == 1) ? "P1g_select_mixed_branches" : "P1g_select_folded_live_half");
    }

    // P1k: ExprWidthCast on TypeKind::Array -> rejected.
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 4u);
        const uint32_t lvP = b.addLocalVarEx(arrTy, LVF_PARAM_VAL, PrecisionClass::RelaxedHalf16);
        const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lvP, 1u);
        const uint32_t lvR = b.addLocalVarEx(arrTy, LVF_LOCAL, PrecisionClass::High32);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 1u);
        b.exprWidthCast(arrTy, PrecisionClass::RelaxedHalf16);
        b.exprLoadLocal(0u, PrecisionClass::High32);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR, uint16_t(lvR), 1u),
                b.addIfaceSlice({ outC }), 1u, FEAT_USES_UNSAFE_ARRAY);
        checkMslCase(b.finalize(), {}, false, "P1k_widthcast_arr");
    }

    // P1i (StmtStoreLocal) & P1m (StmtStoreChainLocal) storing half[2] ExprCall into float[2].
    for (int isChain = 0; isChain < 2; ++isChain) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 4u);
        const uint16_t f0 = b.addField(arrTy);
        const uint16_t stTy = b.addStructType(TF_NONE, f0, 1u);
        const uint32_t lvProd = b.addLocalVarEx(arrTy, LVF_LOCAL, PrecisionClass::RelaxedHalf16);
        const uint32_t bProd = b.beginBlock();
        b.stmtReturnVal(); b.exprLoadLocal(0u, PrecisionClass::RelaxedHalf16);
        b.endBlock();
        const uint16_t fProd = b.addHelperFunc(bProd, arrTy, 0u, lvProd, 1u, FUNC_NONE,
                PrecisionClass::RelaxedHalf16);
        const uint32_t lvR = b.addLocalVarEx(isChain ? stTy : arrTy, LVF_LOCAL,
                PrecisionClass::High32);
        const uint32_t bR = b.beginBlock();
        if (isChain) {
            b.stmtStoreChainLocal(0u, 1u); b.exprConst(CONST_I0);
        } else {
            b.stmtStoreLocal(0u);
        }
        b.exprCall(fProd, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR, uint16_t(lvR), 1u),
                b.addIfaceSlice({ outC }), 1u, FEAT_USES_UNSAFE_ARRAY);
        checkMslCase(b.finalize(), {}, false,
                isChain ? "P1m_store_chain_struct_arr_half" : "P1i_store_call_half_to_hi_arr");
    }

    // StmtLet, UOP_COPY_OBJECT, 2D ExprConstruct, and Struct ExprInsert cross-precision bypasses.
    for (int mode = 0; mode < 4; ++mode) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 4u);
        const uint16_t arr2D = b.addArrayTypeInline(arrTy, CONST_U2, 8u);
        const uint16_t f0 = b.addField(arrTy);
        const uint16_t stTy = b.addStructType(TF_NONE, f0, 1u);
        const uint32_t lvP = b.addLocalVarEx(arrTy, LVF_PARAM_VAL, PrecisionClass::RelaxedHalf16);
        const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lvP, 1u);
        const uint32_t lv0 = b.addLocalVarEx(arrTy, LVF_LOCAL, PrecisionClass::High32);
        b.addLocalVarEx(arrTy, LVF_LOCAL, PrecisionClass::RelaxedHalf16);
        b.addLocalVarEx(stTy, LVF_LOCAL, PrecisionClass::High32);
        const uint32_t bR = b.beginBlock();
        if (mode == 0) {
            b.stmtLet(); b.exprLoadLocal(0u, PrecisionClass::RelaxedHalf16);
            b.stmtCall(fH, {}, 1u); b.exprLocalLet(0u);
        } else if (mode == 1) {
            b.stmtCall(fH, {}, 1u);
            b.exprUnary(UOP_COPY_OBJECT, PrecisionClass::RelaxedHalf16);
            b.exprLoadLocal(0u, PrecisionClass::RelaxedHalf16);
        } else if (mode == 2) {
            b.stmtLet();
            b.exprConstruct(arr2D, 2u, PrecisionClass::RelaxedHalf16);
            b.exprLoadLocal(0u, PrecisionClass::RelaxedHalf16);
            b.exprLoadLocal(0u, PrecisionClass::RelaxedHalf16);
        } else {
            b.stmtLet();
            b.exprInsert(stTy, { 0u }, PrecisionClass::High32);
            b.exprLoadLocal(1u, PrecisionClass::RelaxedHalf16);
            b.exprLoadLocal(2u, PrecisionClass::High32);
        }
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR, uint16_t(lv0), 3u),
                b.addIfaceSlice({ outC }), 1u, FEAT_USES_UNSAFE_ARRAY);
        checkMslCase(b.finalize(), {}, false,
                (mode == 0) ? "stmt_let_arr_mismatch"
                : (mode == 1) ? "copy_object_arr_mismatch"
                : (mode == 2) ? "construct_2d_arr_mismatch" : "insert_struct_arr_mismatch");
    }

    // 1c. R2-F1: ExprInsert preserved-element precision check uses curTy (not tr.subTypeId).
    // Rejects 1D arrays (vec4 hi->half & half->hi, float, int, mat2x2), UBO vec4[3], std430 SSBO
    // float[3], outer-len-1 2D Array(Array(vec4, 2), 1) {0, 0}, 1D Array(vec4, 2) {0, 1}, all 4
    // consumer forms (LVF_PARAM_VAL, StmtReturnVal, StmtStoreLocal, StmtLet), and unknown
    // compHalf == 2u (UOP_BITCAST), while accepting matching / len-1 / Struct / bool / f16 arrays.
    for (int mode = 0; mode < 18; ++mode) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t stF0 = b.addField(TYPE_FLOAT);
        const uint16_t stTy = b.addStructType(TF_NONE, stF0, 1u);

        const uint16_t elemTy = (mode == 0 || mode == 1 || mode == 5 || mode == 7 ||
                mode == 8 || mode == 9 || mode == 10 || mode == 11 || mode == 14) ? TYPE_VEC4
                : (mode == 3) ? TYPE_INT
                : (mode == 4) ? TYPE_MAT2X2
                : (mode == 16) ? stTy
                : (mode == 17) ? TYPE_BOOL
                : TYPE_FLOAT;
        const uint16_t lenCid = (mode == 5 || mode == 6) ? CONST_U3
                : (mode == 15) ? CONST_U1 : CONST_U2;
        const uint32_t stride = (elemTy == TYPE_VEC4) ? 16u
                : (elemTy == TYPE_MAT2X2) ? 32u : 4u;
        const uint16_t arr1D = b.addArrayTypeInline(elemTy, lenCid, stride);
        const uint16_t arr2D1x2 = b.addArrayTypeInline(arr1D, CONST_U1, 32u);
        const uint16_t arrTy = (mode == 7) ? arr2D1x2 : arr1D;

        const PrecisionClass srcPc = (mode == 1 || mode == 13)
                ? PrecisionClass::RelaxedHalf16 : PrecisionClass::High32;
        const PrecisionClass dstPc = (mode == 1 || mode == 12 || mode == 14)
                ? PrecisionClass::High32 : PrecisionClass::RelaxedHalf16;
        const bool isHalfDst = (dstPc == PrecisionClass::RelaxedHalf16);
        const uint16_t valTy = (mode == 8) ? TYPE_FLOAT : elemTy;
        const uint16_t valNull = b.addConstNull(valTy);
        const uint16_t vec2Null = b.addConstNull(TYPE_VEC2);

        const bool useBuf = (mode == 5 || mode == 6);
        uint16_t gBuf = 0u;
        uint8_t prof = 0xFFu;
        if (useBuf) {
            const uint16_t tyNm = b.addString("InsBuf");
            const uint16_t bf0 = b.addField(arr1D, 0u, uint16_t(stride), FF_RELAXED_PREC);
            const uint8_t sFlags = (mode == 6)
                    ? uint8_t(TF_IS_BLOCK | TF_STD430) : uint8_t(TF_IS_BLOCK);
            const uint16_t blkTy = b.addStructType(sFlags, bf0, 1u, tyNm);
            gBuf = b.addSetBndGlobal((mode == 6)
                    ? spv::StorageClass::StorageBuffer : spv::StorageClass::Uniform,
                    blkTy, 0u, 0u, "b0");
            const uint16_t varNm = b.rawMatGlobals()[gBuf - kMaterialGlobalBase].abiNameStrId;
            prof = b.addMslProfile({
                { 0u, 0u, 0x02u, uint8_t((mode == 6) ? 1u : 0u), varNm, tyNm }
            });
        }

        auto emitInsertExpr = [&](uint32_t compLv, uint32_t valLv) {
            if (mode == 7) {
                b.exprInsert(arrTy, { 0u, 0u }, dstPc);
            } else if (mode == 8) {
                b.exprInsert(arrTy, { 0u, 1u }, dstPc);
            } else {
                b.exprInsert(arrTy, { 0u }, dstPc);
            }
            if (mode == 4) {
                b.exprLoadLocal(valLv, dstPc);
            } else {
                b.exprConst(valNull, isHalfDst && valTy != TYPE_BOOL && valTy != stTy);
            }
            if (useBuf) {
                b.exprLoadChainGlobal(gBuf, 1u, dstPc);
                b.exprConst(CONST_I0);
            } else if (mode == 12) {
                b.exprUnary(UOP_BITCAST, dstPc, arrTy);
                b.exprConst(vec2Null);
            } else {
                b.exprLoadLocal(compLv, dstPc);
            }
        };

        if (mode == 9) {
            // StmtReturnVal consumer.
            const uint32_t lvH = b.addLocalVarEx(arrTy, LVF_LOCAL, srcPc);
            const uint32_t bH = b.beginBlock();
            b.stmtReturnVal(); emitInsertExpr(0u, 0u);
            b.endBlock();
            const uint16_t fH = b.addHelperFunc(bH, arrTy, 0u, lvH, 1u, FUNC_NONE, dstPc);
            const uint32_t bR = b.beginBlock();
            b.stmtCall(fH, {}, 0u);
            b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
            b.endBlock();
            b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC }), 1u,
                    FEAT_USES_UNSAFE_ARRAY);
        } else {
            const uint32_t lvP = b.addLocalVarEx(arrTy, LVF_PARAM_VAL, dstPc);
            const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
            const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lvP, 1u);
            const uint32_t lv0 = b.addLocalVarEx(arrTy, LVF_LOCAL, srcPc);
            b.addLocalVarEx(arrTy, LVF_LOCAL, dstPc);
            b.addLocalVarEx(valTy, LVF_LOCAL, dstPc);
            const uint32_t bR = b.beginBlock();
            if (mode == 10) {
                b.stmtStoreLocal(1u); emitInsertExpr(0u, 2u);
            } else if (mode == 11) {
                b.stmtLet(); emitInsertExpr(0u, 2u);
            } else {
                b.stmtCall(fH, {}, 1u); emitInsertExpr(0u, 2u);
            }
            b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
            b.endBlock();
            if (useBuf) {
                b.addEntry(2u, 1u, 0u, b.addFunc(bR, uint16_t(lv0), 3u),
                        b.addIfaceSlice({ outC, gBuf }), 2u, FEAT_USES_UNSAFE_ARRAY,
                        0xFFFFu, prof);
            } else {
                b.addEntry(2u, 1u, 0u, b.addFunc(bR, uint16_t(lv0), 3u),
                        b.addIfaceSlice({ outC }), 1u, FEAT_USES_UNSAFE_ARRAY);
            }
        }
        static const char* const kInsLabels[18] = {
            "R2F1_vec4_hi_to_half", "R2F1_vec4_half_to_hi", "R2F1_float_hi_to_half",
            "R2F1_int_hi_to_short", "R2F1_mat2_hi_to_half", "R2F1_ubo_vec4_to_half",
            "R2F1_ssbo_float_to_half", "R2F1_2d_1x2_vec4_numlit2", "R2F1_1d_vec4_numlit2",
            "R2F1_via_retval", "R2F1_via_storelocal", "R2F1_via_stmtlet",
            "R2F1_unknown_bitcast_comp", "R2F1_pos_matching_half", "R2F1_pos_matching_vec4",
            "R2F1_pos_len1_float", "R2F1_pos_arr_struct", "R2F1_pos_arr_bool",
        };
        checkMslCase(b.finalize(), {}, mode >= 13, kInsLabels[mode]);
    }

    // R2-F1 positive control: native Explicit16 Array(f16, 2) ExprInsert passes.
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        TypeRecord f16Tr{};
        f16Tr.kind = uint8_t(TypeKind::Float);
        f16Tr.widthOrDim = 16u;
        const uint16_t f16Ty = b.addType(f16Tr);
        const uint16_t arrF16 = b.addArrayTypeInline(f16Ty, CONST_U2, 4u);
        const uint32_t lvP = b.addLocalVarEx(arrF16, LVF_PARAM_VAL, PrecisionClass::Explicit16);
        const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lvP, 1u);
        const uint32_t lv0 = b.addLocalVarEx(arrF16, LVF_LOCAL, PrecisionClass::High32);
        b.addLocalVarEx(f16Ty, LVF_LOCAL, PrecisionClass::Explicit16);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 1u);
        b.exprInsert(arrF16, { 0u }, PrecisionClass::Explicit16);
        b.exprLoadLocal(1u, PrecisionClass::Explicit16);
        b.exprLoadLocal(0u, PrecisionClass::Explicit16);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR, uint16_t(lv0), 2u),
                b.addIfaceSlice({ outC }), 1u, FEAT_USES_UNSAFE_ARRAY);
        checkMslCase(b.finalize(), {}, true, "R2F1_pos_arr_f16");
    }

    // 1d. R2-F2: emitStd140Unpack rejects 2D padded half arrays when leaf width changes with
    // isHalfPrec() (std430 SSBO float[3][2] s16, UBO float[3][2] s32, UBO float[3][2] via
    // ExprExtract, UBO vec4[2][3] s64), while accepting High32 / bool / Struct 2D padded arrays.
    for (int mode = 0; mode < 7; ++mode) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t stF0 = b.addField(TYPE_FLOAT);
        const uint16_t stTy = b.addStructType(TF_NONE, stF0, 1u);
        const bool isVec4 = (mode == 3);
        const uint16_t leafTy = isVec4 ? TYPE_VEC4
                : (mode == 5) ? TYPE_BOOL
                : (mode == 6) ? stTy : TYPE_FLOAT;
        const uint32_t innerStride = isVec4 ? 16u : (mode == 5 ? 0u : 4u);
        const uint32_t outerStride = isVec4 ? 64u : (mode == 1 ? 32u : 16u);
        const uint16_t innerArr = b.addArrayTypeInline(leafTy,
                isVec4 ? CONST_U3 : CONST_U2, innerStride);
        const uint16_t outerArr = b.addArrayTypeInline(innerArr,
                isVec4 ? CONST_U2 : CONST_U3, outerStride);
        const uint16_t tyNm = b.addString("Pad2DBuf");
        const uint16_t bf0 = b.addField(outerArr, 0u, uint16_t(outerStride), FF_RELAXED_PREC);
        const bool isSsbo = (mode == 0);
        const uint16_t blkTy = b.addStructType(
                isSsbo ? uint8_t(TF_IS_BLOCK | TF_STD430) : uint8_t(TF_IS_BLOCK),
                bf0, 1u, tyNm);
        const uint16_t gBuf = b.addSetBndGlobal(
                isSsbo ? spv::StorageClass::StorageBuffer : spv::StorageClass::Uniform,
                blkTy, 0u, 0u, "b0");
        const uint16_t varNm = b.rawMatGlobals()[gBuf - kMaterialGlobalBase].abiNameStrId;
        const PrecisionClass pc = (mode == 4)
                ? PrecisionClass::High32 : PrecisionClass::RelaxedHalf16;
        const uint32_t lvP = b.addLocalVarEx(outerArr, LVF_PARAM_VAL, pc);
        const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lvP, 1u);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 1u);
        if (mode == 2) {
            b.exprExtract({ 0u }, pc);
            b.exprLoadGlobal(gBuf, PrecisionClass::High32);
        } else {
            b.exprLoadChainGlobal(gBuf, 1u, pc);
            b.exprConst(CONST_I0);
        }
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint8_t prof = b.addMslProfile({
            { 0u, 0u, 0x02u, uint8_t(isSsbo ? 1u : 0u), varNm, tyNm }
        });
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gBuf }), 2u,
                FEAT_USES_UNSAFE_ARRAY, 0xFFFFu, prof);
        static const char* const kPad2DLabels[7] = {
            "R2F2_ssbo_f32_3x2_s16_half", "R2F2_ubo_f32_3x2_s32_half",
            "R2F2_ubo_f32_3x2_s16_extract_half", "R2F2_ubo_v4_2x3_s64_half",
            "R2F2_pos_ubo_f32_3x2_s16_hi", "R2F2_pos_ubo_bool_3x2_s16_half",
            "R2F2_pos_ubo_struct_3x2_s16_half",
        };
        checkMslCase(b.finalize(), {}, mode >= 4, kPad2DLabels[mode],
                (mode >= 4) ? "spvUnpackStd140Array<spvUnsafeArray<" : nullptr);
    }

    // 1e. R2-F3: StmtStoreChainGlobal(..., numIdx=0) forces High32 on GF_HAS_BUILTIN and
    // PushConstant TypeKind::Array globals (matching StmtStoreGlobal).
    for (int mode = 0; mode < 4; ++mode) {
        UirTestBuilder b;
        const bool isClip = (mode < 2);
        const bool isHalf = ((mode & 1) == 0);
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 4u);
        uint16_t gTarget = 0u;
        uint16_t gExtra = 0u;
        if (isClip) {
            gExtra = b.addBuiltInGlobal(SGLOB_POSITION, spv::StorageClass::Output, TYPE_VEC4,
                    spv::BuiltIn::Position);
            GlobalRecord gr{};
            gr.storageClass = uint8_t(spv::StorageClass::Output);
            gr.setBuiltIn(uint16_t(spv::BuiltIn::ClipDistance));
            gr.precClass = uint8_t(PrecisionClass::RelaxedHalf16);
            gr.valueTypeId = arrTy;
            gr.ptrTypeId = b.addPtrType(spv::StorageClass::Output, arrTy);
            gr.flags = uint16_t(GF_HAS_BUILTIN);
            gTarget = b.addSharedGlobal(SGLOB_CLIP_DISTANCE, gr);
        } else {
            gExtra = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "o");
            GlobalRecord gr{};
            gr.storageClass = uint8_t(spv::StorageClass::PushConstant);
            gr.precClass = uint8_t(PrecisionClass::RelaxedHalf16);
            gr.valueTypeId = arrTy;
            gr.ptrTypeId = b.addPtrType(spv::StorageClass::PushConstant, arrTy);
            gTarget = b.addGlobal(gr);
        }
        const PrecisionClass valPc = isHalf ? PrecisionClass::RelaxedHalf16
                : PrecisionClass::High32;
        const uint32_t lv = b.addLocalVarEx(arrTy, LVF_LOCAL, valPc);
        const uint32_t bR = b.beginBlock();
        b.stmtStoreChainGlobal(gTarget, 0u);
        b.exprLoadLocal(0u, valPc);
        b.stmtStoreGlobal(gExtra); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, isClip ? 0u : 1u, 0u, b.addFunc(bR, uint16_t(lv), 1u),
                b.addIfaceSlice({ gExtra, gTarget }), 2u, FEAT_USES_UNSAFE_ARRAY);
        static const char* const kStoreLabels[4] = {
            "R2F3_clipdist_chain0_half_reject", "R2F3_clipdist_chain0_hi_ctrl",
            "R2F3_pushconst_chain0_half_reject", "R2F3_pushconst_chain0_hi_ctrl",
        };
        checkMslCase(b.finalize(), {}, !isHalf, kStoreLabels[mode]);
    }

    // 2. GF_HAS_BUILTIN precedence-skew (PushConstant/Uniform/StorageBuffer in VS & FS) and
    // vertex-only output built-ins (Position/PointSize/ClipDistance) in FS.
    const spv::StorageClass badScs[3] = {
        spv::StorageClass::PushConstant,
        spv::StorageClass::Uniform,
        spv::StorageClass::StorageBuffer,
    };
    for (const uint8_t stage : { uint8_t(0u), uint8_t(1u) }) {
        for (const spv::StorageClass sc : badScs) {
            UirTestBuilder b;
            const uint16_t outG = (stage == 0u)
                    ? b.addBuiltInGlobal(SGLOB_POSITION, spv::StorageClass::Output,
                            TYPE_VEC4, spv::BuiltIn::Position)
                    : b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "o");
            GlobalRecord bad{};
            bad.storageClass = uint8_t(sc);
            bad.setBuiltIn(uint16_t(spv::BuiltIn::Position));
            bad.precClass = uint8_t(PrecisionClass::High32);
            bad.valueTypeId = TYPE_VEC4;
            bad.ptrTypeId = b.addPtrType(sc, TYPE_VEC4);
            bad.flags = GF_HAS_BUILTIN;
            const uint16_t gBad = b.addGlobal(bad);

            // Empty helper body still triggers Pass 1 / emitMslThreadedParams.
            const uint32_t bH = b.beginBlock(); b.endBlock();
            const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 0u, 0u, 0u, FUNC_NONE,
                    PrecisionClass::High32, b.addIfaceSlice({ gBad }), 1u);
            const uint32_t bR = b.beginBlock();
            b.stmtCall(fH, {}, 0u);
            b.stmtStoreGlobal(outG); b.exprConst(CONST_VEC4_1);
            b.endBlock();
            b.addEntry(2u, stage, 0u, b.addFunc(bR), b.addIfaceSlice({ outG, gBad }), 2u);
            const BuiltPackage bp = b.finalize();
            UirPackageView pkg;
            ASSERT_TRUE(bp.parseInto(pkg));
            std::string msl = "dirty";
            EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl))
                    << "stage=" << int(stage) << " sc=" << int(sc) << "\n" << msl;
            EXPECT_TRUE(msl.empty());
        }
    }

    const spv::BuiltIn vsOnlyBis[3] = {
        spv::BuiltIn::Position,
        spv::BuiltIn::PointSize,
        spv::BuiltIn::ClipDistance,
    };
    for (const spv::BuiltIn bi : vsOnlyBis) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t valTy = (bi == spv::BuiltIn::Position) ? TYPE_VEC4
                : (bi == spv::BuiltIn::PointSize) ? TYPE_FLOAT
                : b.addArrayTypeInline(TYPE_FLOAT, CONST_U2, 4u);
        GlobalRecord bad{};
        bad.storageClass = uint8_t(spv::StorageClass::Output);
        bad.setBuiltIn(uint16_t(bi));
        bad.precClass = uint8_t(PrecisionClass::High32);
        bad.valueTypeId = valTy;
        bad.ptrTypeId = b.addPtrType(spv::StorageClass::Output, valTy);
        bad.flags = GF_HAS_BUILTIN;
        const uint16_t gBad = b.addGlobal(bad);

        const uint32_t bH = b.beginBlock(); b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 0u, 0u, 0u, FUNC_NONE,
                PrecisionClass::High32, b.addIfaceSlice({ gBad }), 1u);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gBad }), 2u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string msl = "dirty";
        EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl)) << "bi=" << int(bi) << "\n" << msl;
        EXPECT_TRUE(msl.empty());
    }

    // 3. Dynamic-offset UBO/SSBO address-space cross-check against MAT_UIRS kindAndFlags.
    auto checkDynSideband = [](spv::StorageClass sc, const std::vector<uint8_t>& kinds,
            bool expectOk, const char* expectSubstr) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t tyNm = b.addString("DynBuf");
        const uint16_t f0 = b.addField(TYPE_VEC4, 0u);
        const uint16_t blkTy = b.addStructType(TF_IS_BLOCK, f0, 1u, tyNm);
        const uint16_t gBuf = b.addSetBndGlobal(sc, blkTy, 0u, 0u, "buf0");
        const uint16_t varNm = b.rawMatGlobals()[gBuf - kMaterialGlobalBase].abiNameStrId;

        const uint32_t bH = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprLoadChainGlobal(gBuf, 1u); b.exprConst(CONST_I0);
        b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 0u, 0u, 0u, FUNC_NONE,
                PrecisionClass::High32, b.addIfaceSlice({ outC, gBuf }), 2u);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, {}, 0u);
        b.endBlock();

        std::vector<MslSidebandDesc> descs;
        for (const uint8_t k : kinds) {
            descs.push_back({ 0u, 0u, uint8_t(0x03u | (1u << 2u)), k, varNm, tyNm });
        }
        const uint8_t prof = b.addMslProfile(descs);
        b.addEntry(2u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gBuf }), 2u,
                FEAT_NONE, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string msl = "dirty";
        if (expectOk) {
            ASSERT_TRUE(rehydrateMsl(pkg, 0u, {}, msl));
            EXPECT_NE(msl.find(expectSubstr), std::string::npos) << msl;
        } else {
            EXPECT_FALSE(rehydrateMsl(pkg, 0u, {}, msl)) << msl;
            EXPECT_TRUE(msl.empty());
        }
    };

    checkDynSideband(spv::StorageClass::StorageBuffer, { 0x80u | 0u }, false, nullptr);
    checkDynSideband(spv::StorageClass::Uniform, { 0x80u | 1u }, false, nullptr);
    checkDynSideband(spv::StorageClass::Uniform, { 0x80u | 2u }, false, nullptr);
    checkDynSideband(spv::StorageClass::StorageBuffer, { 0x80u | 2u }, false, nullptr);
    checkDynSideband(spv::StorageClass::Uniform, { 0x80u | 0u, 0x80u | 1u }, false, nullptr);
    checkDynSideband(spv::StorageClass::Uniform, { 0x80u | 0u }, true,
            "constant DynBuf& buf0");
    checkDynSideband(spv::StorageClass::StorageBuffer, { 0x80u | 1u }, true,
            "device DynBuf& buf0");
}
#endif

TEST(FilairTest, MultiFunc_ParamImageTypeValidationAllBackends) {
    // F-A2: All enabled backends must validate that ExprTexOp / ExprImageQuery rawImgTy matches
    // an LVF_PARAM_UC* parameter's underlying non-subpass, non-storage Image type.
    for (int mode = 0; mode < 8; ++mode) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t imgStorage = b.addImageType(spv::Dim::Dim2D, TF_IMAGE_STORAGE, 0u);
        const uint16_t cIv2Zero = b.addComposite(TYPE_IVEC2, { CONST_I0, CONST_I0 });

        const bool is3dParam = (mode == 0);
        const bool isBareImgCtrl = (mode == 7);
        const uint16_t paramTy = is3dParam ? TYPE_SIMG_3D
                : (isBareImgCtrl ? TYPE_IMG_2D : TYPE_SIMG_2D);
        const uint16_t gTex = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                paramTy, 0u, 0u, "t0");
        const uint16_t varNm = b.rawMatGlobals()[gTex - kMaterialGlobalBase].abiNameStrId;

        uint16_t rawImgTy = TYPE_IMG_2D;
        if (mode == 0) rawImgTy = TYPE_IMG_2D;       // SampledImage(3D) w/ IMG_2D
        else if (mode == 1) rawImgTy = TYPE_IMG_2D_ARR; // SampledImage(2D) sample w/ IMG_2D_ARR
        else if (mode == 2) rawImgTy = TYPE_IMG_2D_ARR; // SampledImage(2D) query w/ IMG_2D_ARR
        else if (mode == 3) rawImgTy = TYPE_IMG_3D;     // SampledImage(2D) sample w/ IMG_3D
        else if (mode == 4) rawImgTy = TYPE_IMG_SUBPASS; // SampledImage(2D) query w/ SUBPASS
        else if (mode == 5) rawImgTy = TYPE_FLOAT;      // SampledImage(2D) query w/ FLOAT
        else if (mode == 6) rawImgTy = imgStorage;      // SampledImage(2D) sample w/ STORAGE

        const uint32_t lv = b.addLocalVarEx(paramTy, LVF_PARAM_UC);
        const uint32_t bH = b.beginBlock();
        if (isBareImgCtrl) {
            b.stmtLet();
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageFetch, 0x02u,
                    kSamplerParamFlag | 0u, TYPE_IMG_2D, 1u);
            b.exprConst(cIv2Zero);
            b.exprConst(CONST_I0);
            b.stmtLet();
            b.exprImageQuery(TYPE_IVEC2, spv::Op::OpImageQuerySizeLod,
                    kSamplerParamFlag | 0u, TYPE_IMG_2D, 1u);
            b.exprConst(CONST_I0);
        } else if (mode == 2 || mode == 4 || mode == 5) {
            b.stmtLet();
            b.exprImageQuery((mode == 2) ? TYPE_IVEC3 : TYPE_IVEC2,
                    spv::Op::OpImageQuerySizeLod, kSamplerParamFlag | 0u, rawImgTy, 1u);
            b.exprConst(CONST_I0);
        } else {
            b.stmtLet();
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u,
                    kSamplerParamFlag | 0u, rawImgTy, 0u);
            b.exprConst((mode == 1 || mode == 3) ? CONST_VEC3_0 : CONST_VEC2_0);
        }
        b.endBlock();
        const uint16_t fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lv, 1u);
        const uint32_t bR = b.beginBlock();
        b.stmtCall(fH, { UirTestBuilder::ucGlobalArg(gTex) }, 0u);
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint8_t prof = b.addMslProfile({
            { 0u, 0u, 0x02u, uint8_t(is3dParam ? 5u : 2u), varNm, 0u }
        });
        b.addEntry(1u, 1u, 0u, b.addFunc(bR), b.addIfaceSlice({ outC, gTex }), 2u,
                FEAT_NONE, 0xFFFFu, prof);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << "mode=" << mode;

        const bool expectOk = isBareImgCtrl;
#if defined(FILAIR_ENABLE_GLSL)
        {
            std::string glsl = "dirty";
            EXPECT_EQ(rehydrateGlsl(pkg, 0u, {}, glsl), expectOk)
                    << "glsl mode=" << mode << "\n" << glsl;
            if (!expectOk) {
                EXPECT_TRUE(glsl.empty()) << "glsl mode=" << mode;
            }
        }
#endif
#if defined(FILAIR_ENABLE_MSL)
        {
            std::string msl = "dirty";
            EXPECT_EQ(rehydrateMsl(pkg, 0u, {}, msl), expectOk)
                    << "msl mode=" << mode << "\n" << msl;
            if (!expectOk) {
                EXPECT_TRUE(msl.empty()) << "msl mode=" << mode;
            }
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            std::vector<uint32_t> spv = { 0xDEADBEEFu };
            EXPECT_EQ(rehydrateSpirv(pkg, 0u, {}, spv), expectOk) << "spv mode=" << mode;
            if (!expectOk) {
                EXPECT_TRUE(spv.empty()) << "spv mode=" << mode;
            }
        }
#endif
    }
}

TEST(FilairTest, MultiFunc_RejectOutOfRangeParamPrecClass) {
    // F-A3: LocalVarDecl::precClass > Explicit16 (3) on any helper parameter is rejected in
    // UirPackageView::parse() across all parameter kinds (LVF_PARAM_UC, LVF_PARAM_UC_EXT,
    // LVF_PARAM_VAL), while valid precClass <= 3 continues to parse.
    for (int mode = 0; mode < 4; ++mode) {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "o");
        const uint16_t gTexArr = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_2D_ARR, 0u, 0u, "ta");
        const uint16_t gTexExt = b.addSetBndGlobal(spv::StorageClass::UniformConstant,
                TYPE_SIMG_2D, 0u, 1u, "te", GF_EXTERNAL_2D);

        uint32_t lv = 0u;
        uint16_t fH = 0u;
        if (mode == 0) {
            lv = b.addLocalVarEx(TYPE_SIMG_2D_ARR, LVF_PARAM_UC, PrecisionClass::High32);
        } else if (mode == 1) {
            lv = b.addLocalVarEx(TYPE_SIMG_2D, LVF_PARAM_UC_EXT, PrecisionClass::High32);
        } else {
            lv = b.addLocalVarEx(TYPE_FLOAT, LVF_PARAM_VAL, PrecisionClass::Explicit16);
        }
        if (mode < 3) {
            b.rawLocalVars()[lv].precClass = 4u;
        }
        const uint32_t bH = b.beginBlock(); b.stmtReturn(); b.endBlock();
        fH = b.addHelperFunc(bH, TYPE_VOID, 1u, lv, 1u);
        const uint32_t bR = b.beginBlock();
        if (mode == 0) {
            b.stmtCall(fH, { UirTestBuilder::ucGlobalArg(gTexArr) }, 0u);
        } else if (mode == 1) {
            b.stmtCall(fH, { UirTestBuilder::ucGlobalArg(gTexExt) }, 0u);
        } else {
            b.stmtCall(fH, {}, 1u); b.exprConst(CONST_F1);
        }
        b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(bR),
                b.addIfaceSlice({ outC, gTexArr, gTexExt }), 3u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        EXPECT_EQ(bp.parseInto(pkg), mode == 3) << "mode=" << mode;
    }
}

TEST(FilairTest, ExplicitFloat16ScalarConstants) {
    // Explicit OpTypeFloat 16 constants store IEEE binary16 bits in the low 16 bits and must be
    // widened to binary32 before literal formatting and negative-sign precedence wrapping.
    UirTestBuilder b;
    TypeRecord f16Tr{};
    f16Tr.kind = uint8_t(TypeKind::Float);
    f16Tr.widthOrDim = 16u;
    const uint16_t f16Ty = b.addType(f16Tr);

    const uint16_t cPos1  = b.addConstScalar32(f16Ty, 0x3C00u); // +1.0h
    const uint16_t cNeg1  = b.addConstScalar32(f16Ty, 0xBC00u); // -1.0h
    const uint16_t cNeg0  = b.addConstScalar32(f16Ty, 0x8000u); // -0.0h
    const uint16_t cSub   = b.addConstScalar32(f16Ty, 0x0001u); // min positive subnormal 2^-24
    const uint16_t cMax   = b.addConstScalar32(f16Ty, 0x7BFFu); // 65504.0h
    const uint16_t cPInf  = b.addConstScalar32(f16Ty, 0x7C00u); // +inf
    const uint16_t cNInf  = b.addConstScalar32(f16Ty, 0xFC00u); // -inf
    const uint16_t cNan   = b.addConstScalar32(f16Ty, 0x7E00u); // NaN
    const uint16_t scHalf = b.addSpecScalar(f16Ty, 1u, 0x3800u); // spec const default 0.5h

    const uint16_t lv = b.addLocalVar(f16Ty, PrecisionClass::Explicit16);
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "o");

    const uint32_t rootB = b.beginBlock();
    // Test both isHalf=false (halfP=false, relies on tr.widthOrDim==16) and isHalf=true.
    b.stmtStoreLocal(lv); b.exprConst(cPos1, false);
    b.stmtStoreLocal(lv); b.exprConst(cPos1, true);
    // Unary negate of -1.0h must parenthesize (-1.0h) instead of emitting invalid --1.0h.
    b.stmtStoreLocal(lv); b.exprUnary(UOP_FNEGATE, PrecisionClass::Explicit16);
    b.exprConst(cNeg1, true);
    b.stmtStoreLocal(lv); b.exprConst(cNeg0, true);
    b.stmtStoreLocal(lv); b.exprConst(cSub, true);
    b.stmtStoreLocal(lv); b.exprConst(cMax, true);
    b.stmtStoreLocal(lv); b.exprConst(cPInf, true);
    b.stmtStoreLocal(lv); b.exprConst(cNInf, true);
    b.stmtStoreLocal(lv); b.exprConst(cNan, true);
    b.stmtStoreLocal(lv); b.exprConst(scHalf, true);
    b.stmtStoreGlobal(outC); b.exprConst(CONST_VEC4_1);
    b.endBlock();

    const uint32_t e = b.addEntry(2u, 1u, 0u, b.addFunc(rootB, 0u, 1u),
            b.addIfaceSlice({ outC }), 1u);
    b.setEntrySpecConsts(e, { scHalf });
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));
    (void)pkg;

    RehydrateOptions nativeOpts{};
    nativeOpts.specMode = SpecConstMode::NATIVE;
    (void)nativeOpts;

#if defined(FILAIR_ENABLE_MSL)
    {
        std::string msl;
        ASSERT_TRUE(rehydrateMsl(pkg, 0u, nativeOpts, msl));
        EXPECT_NE(msl.find("= 1.0h;"), std::string::npos) << msl;
        EXPECT_NE(msl.find("-(-1.0h)"), std::string::npos) << msl;
        EXPECT_EQ(msl.find("--1.0h"), std::string::npos) << msl;
        EXPECT_NE(msl.find("= -0.0h;"), std::string::npos) << msl;
        EXPECT_NE(msl.find("5.96046448e-08h"), std::string::npos) << msl;
        EXPECT_NE(msl.find("= 65504.0h;"), std::string::npos) << msl;
        EXPECT_NE(msl.find("half(INFINITY)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("half(-INFINITY)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("half(NAN)"), std::string::npos) << msl;
        EXPECT_NE(msl.find("0.5h"), std::string::npos) << msl;
    }
#endif
#if defined(FILAIR_ENABLE_GLSL)
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, nativeOpts, glsl));
        EXPECT_NE(glsl.find("= 1.0;"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("-(-1.0)"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("--1.0"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("= -0.0;"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("5.96046448e-08"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("= 65504.0;"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("(1.0 / 0.0)"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("(-1.0 / 0.0)"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("(0.0 / 0.0)"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("0.5\n"), std::string::npos) << glsl;
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    {
        std::vector<uint32_t> spv;
        ASSERT_TRUE(rehydrateSpirv(pkg, 0u, nativeOpts, spv));
        std::string diag;
        EXPECT_TRUE(validateSpirv13(spv, diag)) << diag;
    }
#endif
}

#if defined(FILAIR_ENABLE_GLSL) && defined(FILAIR_HAS_GLSLANG)

const TBuiltInResource kGlslangDefaultResource = {
    /* .MaxLights = */ 32,
    /* .MaxClipPlanes = */ 6,
    /* .MaxTextureUnits = */ 32,
    /* .MaxTextureCoords = */ 32,
    /* .MaxVertexAttribs = */ 64,
    /* .MaxVertexUniformComponents = */ 4096,
    /* .MaxVaryingFloats = */ 64,
    /* .MaxVertexTextureImageUnits = */ 32,
    /* .MaxCombinedTextureImageUnits = */ 80,
    /* .MaxTextureImageUnits = */ 32,
    /* .MaxFragmentUniformComponents = */ 4096,
    /* .MaxDrawBuffers = */ 32,
    /* .MaxVertexUniformVectors = */ 128,
    /* .MaxVaryingVectors = */ 8,
    /* .MaxFragmentUniformVectors = */ 16,
    /* .MaxVertexOutputVectors = */ 16,
    /* .MaxFragmentInputVectors = */ 15,
    /* .MinProgramTexelOffset = */ -8,
    /* .MaxProgramTexelOffset = */ 7,
    /* .MaxClipDistances = */ 8,
    /* .MaxComputeWorkGroupCountX = */ 65535,
    /* .MaxComputeWorkGroupCountY = */ 65535,
    /* .MaxComputeWorkGroupCountZ = */ 65535,
    /* .MaxComputeWorkGroupSizeX = */ 1024,
    /* .MaxComputeWorkGroupSizeY = */ 1024,
    /* .MaxComputeWorkGroupSizeZ = */ 64,
    /* .MaxComputeUniformComponents = */ 1024,
    /* .MaxComputeTextureImageUnits = */ 16,
    /* .MaxComputeImageUniforms = */ 8,
    /* .MaxComputeAtomicCounters = */ 8,
    /* .MaxComputeAtomicCounterBuffers = */ 1,
    /* .MaxVaryingComponents = */ 60,
    /* .MaxVertexOutputComponents = */ 64,
    /* .MaxGeometryInputComponents = */ 64,
    /* .MaxGeometryOutputComponents = */ 128,
    /* .MaxFragmentInputComponents = */ 128,
    /* .MaxImageUnits = */ 8,
    /* .MaxCombinedImageUnitsAndFragmentOutputs = */ 8,
    /* .MaxCombinedShaderOutputResources = */ 8,
    /* .MaxImageSamples = */ 0,
    /* .MaxVertexImageUniforms = */ 0,
    /* .MaxTessControlImageUniforms = */ 0,
    /* .MaxTessEvaluationImageUniforms = */ 0,
    /* .MaxGeometryImageUniforms = */ 0,
    /* .MaxFragmentImageUniforms = */ 8,
    /* .MaxCombinedImageUniforms = */ 8,
    /* .MaxGeometryTextureImageUnits = */ 16,
    /* .MaxGeometryOutputVertices = */ 256,
    /* .MaxGeometryTotalOutputComponents = */ 1024,
    /* .MaxGeometryUniformComponents = */ 1024,
    /* .MaxGeometryVaryingComponents = */ 64,
    /* .MaxTessControlInputComponents = */ 128,
    /* .MaxTessControlOutputComponents = */ 128,
    /* .MaxTessControlTextureImageUnits = */ 16,
    /* .MaxTessControlUniformComponents = */ 1024,
    /* .MaxTessControlTotalOutputComponents = */ 4096,
    /* .MaxTessEvaluationInputComponents = */ 128,
    /* .MaxTessEvaluationOutputComponents = */ 128,
    /* .MaxTessEvaluationTextureImageUnits = */ 16,
    /* .MaxTessEvaluationUniformComponents = */ 1024,
    /* .MaxTessPatchComponents = */ 120,
    /* .MaxPatchVertices = */ 32,
    /* .MaxTessGenLevel = */ 64,
    /* .MaxViewports = */ 16,
    /* .MaxVertexAtomicCounters = */ 0,
    /* .MaxTessControlAtomicCounters = */ 0,
    /* .MaxTessEvaluationAtomicCounters = */ 0,
    /* .MaxGeometryAtomicCounters = */ 0,
    /* .MaxFragmentAtomicCounters = */ 8,
    /* .MaxCombinedAtomicCounters = */ 8,
    /* .MaxAtomicCounterBindings = */ 1,
    /* .MaxVertexAtomicCounterBuffers = */ 0,
    /* .MaxTessControlAtomicCounterBuffers = */ 0,
    /* .MaxTessEvaluationAtomicCounterBuffers = */ 0,
    /* .MaxGeometryAtomicCounterBuffers = */ 0,
    /* .MaxFragmentAtomicCounterBuffers = */ 1,
    /* .MaxCombinedAtomicCounterBuffers = */ 1,
    /* .MaxAtomicCounterBufferSize = */ 16384,
    /* .MaxTransformFeedbackBuffers = */ 4,
    /* .MaxTransformFeedbackInterleavedComponents = */ 64,
    /* .MaxCullDistances = */ 8,
    /* .MaxCombinedClipAndCullDistances = */ 8,
    /* .MaxSamples = */ 4,
    /* .maxMeshOutputVerticesNV = */ 256,
    /* .maxMeshOutputPrimitivesNV = */ 512,
    /* .maxMeshWorkGroupSizeX_NV = */ 32,
    /* .maxMeshWorkGroupSizeY_NV = */ 1,
    /* .maxMeshWorkGroupSizeZ_NV = */ 1,
    /* .maxTaskWorkGroupSizeX_NV = */ 32,
    /* .maxTaskWorkGroupSizeY_NV = */ 1,
    /* .maxTaskWorkGroupSizeZ_NV = */ 1,
    /* .maxMeshViewCountNV = */ 4,
    /* .max_mesh_output_vertices_ext = */ 256,
    /* .max_mesh_output_primitives_ext = */ 256,
    /* .max_mesh_work_group_size_x_ext = */ 128,
    /* .max_mesh_work_group_size_y_ext = */ 128,
    /* .max_mesh_work_group_size_z_ext = */ 128,
    /* .max_task_work_group_size_x_ext = */ 128,
    /* .max_task_work_group_size_y_ext = */ 128,
    /* .max_task_work_group_size_z_ext = */ 128,
    /* .max_mesh_view_count_ext = */ 4,
    /* .maxDualSourceDrawBuffersEXT = */ 1,
    /* .limits = */ {
        /* .nonInductiveForLoops = */ 1,
        /* .whileLoops = */ 1,
        /* .doWhileLoops = */ 1,
        /* .generalUniformIndexing = */ 1,
        /* .generalAttributeMatrixVectorIndexing = */ 1,
        /* .generalVaryingIndexing = */ 1,
        /* .generalSamplerIndexing = */ 1,
        /* .generalVariableIndexing = */ 1,
        /* .generalConstantMatrixVectorIndexing = */ 1,
    },
};

testing::AssertionResult compileGlslWithGlslang(
        EShLanguage stage, const std::string& src, int defaultVersion) {
    glslang::TProgram program;
    glslang::TShader shader(stage);
    // Declared AFTER TProgram/TShader so cleaner pops & restores TLS pool while pools live.
    struct PoolCleaner {
        glslang::TPoolAllocator* prev = &glslang::GetThreadPoolAllocator();
        ~PoolCleaner() {
            glslang::GetThreadPoolAllocator().pop();
            glslang::SetThreadPoolAllocator(prev);
        }
    } cleaner;
    const char* ptr = src.c_str();
    shader.setStrings(&ptr, 1);
    if (!shader.parse(&kGlslangDefaultResource, defaultVersion, false, EShMsgDefault)) {
        return testing::AssertionFailure()
                << "glslang parse failed (defaultVersion=" << defaultVersion << "):\n"
                << shader.getInfoLog() << "\n--- GLSL ---\n" << src;
    }
    program.addShader(&shader);
    if (!program.link(EShMsgDefault)) {
        return testing::AssertionFailure()
                << "glslang link failed (defaultVersion=" << defaultVersion << "):\n"
                << program.getInfoLog() << "\n--- GLSL ---\n" << src;
    }
    return testing::AssertionSuccess();
}

testing::AssertionResult checkEssl300Unpack4x8AstHighp(
        EShLanguage stage, const std::string& src) {
    glslang::TShader shader(stage);
    struct PoolCleaner {
        glslang::TPoolAllocator* prev = &glslang::GetThreadPoolAllocator();
        ~PoolCleaner() {
            glslang::GetThreadPoolAllocator().pop();
            glslang::SetThreadPoolAllocator(prev);
        }
    } cleaner;
    const char* ptr = src.c_str();
    shader.setStrings(&ptr, 1);
    if (!shader.parse(&kGlslangDefaultResource, 100, false,
            EShMessages(EShMsgAST | EShMsgDebugInfo))) {
        return testing::AssertionFailure()
                << "glslang AST parse failed:\n" << shader.getInfoLog()
                << "\n--- GLSL ---\n" << src;
    }
    const std::string ast(shader.getInfoDebugLog());
    static constexpr const char* kFns[2] = {
        "Function Definition: _filair_unpackUnorm4x8(",
        "Function Definition: _filair_unpackSnorm4x8(",
    };
    static constexpr const char* kForbidden[4] = {
        "mediump 4-component vector of uint",
        "mediump 4-component vector of int",
        "mediump uint",
        "mediump int",
    };
    for (int f = 0; f < 2; ++f) {
        const size_t start = ast.find(kFns[f]);
        if (start == std::string::npos) {
            return testing::AssertionFailure()
                    << "Missing AST section " << kFns[f] << "\n--- AST ---\n" << ast;
        }
        const size_t nextFn = ast.find("Function Definition:", start + 1u);
        const std::string body = (nextFn == std::string::npos)
                ? ast.substr(start) : ast.substr(start, nextFn - start);
        if (body.find("highp 4-component vector of uint") == std::string::npos) {
            return testing::AssertionFailure()
                    << "Missing highp uvec4 node in " << kFns[f] << "\n" << body;
        }
        if (f == 1 && body.find("highp 4-component vector of int") == std::string::npos) {
            return testing::AssertionFailure()
                    << "Missing highp ivec4 node in " << kFns[f] << "\n" << body;
        }
        for (const char* bad : kForbidden) {
            if (body.find(bad) != std::string::npos) {
                return testing::AssertionFailure()
                        << "Found forbidden '" << bad << "' in " << kFns[f] << "\n" << body;
            }
        }
    }
    return testing::AssertionSuccess();
}

#endif // FILAIR_ENABLE_GLSL && FILAIR_HAS_GLSLANG

#if defined(FILAIR_ENABLE_GLSL)

bool hasRawCallWithoutFilairPrefix(const std::string& glsl, const char* fnNameWithParen) {
    const std::string needle(fnNameWithParen);
    size_t pos = glsl.find(needle);
    while (pos != std::string::npos) {
        const bool precededByIdent = pos > 0u &&
                ((glsl[pos - 1u] >= 'a' && glsl[pos - 1u] <= 'z') ||
                 (glsl[pos - 1u] >= 'A' && glsl[pos - 1u] <= 'Z') ||
                 (glsl[pos - 1u] >= '0' && glsl[pos - 1u] <= '9') ||
                 glsl[pos - 1u] == '_');
        if (!precededByIdent) {
            return true;
        }
        pos = glsl.find(needle, pos + 1u);
    }
    return false;
}

TEST(FilairTest, GlslPackingPolyfillsEssl300AndDesktop410) {
    // 1. All 6 packing ops + UOP_QUANTIZE_F16 on all 4 widths across all 5 GLSL profiles.
    UirTestBuilder b;
    const uint16_t inV2 = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u, GF_NONE, "inV2");
    const uint16_t inV4 = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC4, 1u, GF_NONE, "inV4");
    const uint16_t inU = b.addIoGlobal(spv::StorageClass::Input, TYPE_UINT, 2u, GF_FLAT, "inU");
    const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u, GF_NONE, "outC");
    const uint16_t lvU = b.addLocalVar(TYPE_UINT);
    const uint16_t lvF = b.addLocalVar(TYPE_FLOAT);
    const uint16_t lvV2 = b.addLocalVar(TYPE_VEC2);
    const uint16_t lvV3 = b.addLocalVar(TYPE_VEC3);
    const uint16_t lvV4 = b.addLocalVar(TYPE_VEC4);

    const uint32_t rootB = b.beginBlock();
    // u = packHalf2x16(inV2) ^ packUnorm4x8(inV4) ^ packSnorm4x8(inV4) ^ inU
    b.stmtStoreLocal(lvU);
    b.exprBinary(BOP_BIT_XOR, PrecisionClass::High32, TYPE_UINT);
    b.exprBinary(BOP_BIT_XOR, PrecisionClass::High32, TYPE_UINT);
    b.exprBinary(BOP_BIT_XOR, PrecisionClass::High32, TYPE_UINT);
    b.exprExtInst(EOP_PACK_HALF2X16);
    b.exprLoadGlobal(inV2);
    b.exprExtInst(EOP_PACK_UNORM4X8);
    b.exprLoadGlobal(inV4);
    b.exprExtInst(EOP_PACK_SNORM4X8);
    b.exprLoadGlobal(inV4);
    b.exprLoadGlobal(inU);
    // UOP_QUANTIZE_F16 on float, vec2, vec3, vec4
    b.stmtStoreLocal(lvF);
    b.exprUnary(UOP_QUANTIZE_F16);
    b.exprExtract({ 0u });
    b.exprLoadGlobal(inV4);
    b.stmtStoreLocal(lvV2);
    b.exprUnary(UOP_QUANTIZE_F16);
    b.exprLoadGlobal(inV2);
    b.stmtStoreLocal(lvV3);
    b.exprUnary(UOP_QUANTIZE_F16);
    b.exprSwizzleSame({ 0u, 1u, 2u });
    b.exprLoadGlobal(inV4);
    b.stmtStoreLocal(lvV4);
    b.exprUnary(UOP_QUANTIZE_F16);
    b.exprLoadGlobal(inV4);
    // outC = unpackUnorm4x8(lvU) + unpackSnorm4x8(lvU) + vec4(unpackHalf2x16(lvU), lvF, 1.0)
    //        + vec4(lvV2, lvV2) + vec4(lvV3, 0.0) + lvV4
    b.stmtStoreGlobal(outC);
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD);
    b.exprBinary(BOP_FADD);
    b.exprExtInst(EOP_UNPACK_U4X8);
    b.exprLoadLocal(lvU);
    b.exprExtInst(EOP_UNPACK_S4X8);
    b.exprLoadLocal(lvU);
    b.exprConstruct(TYPE_VEC4, 3u);
    b.exprExtInst(EOP_UNPACK_H2X16);
    b.exprLoadLocal(lvU);
    b.exprLoadLocal(lvF);
    b.exprConst(CONST_F1);
    b.exprConstruct(TYPE_VEC4, 2u);
    b.exprLoadLocal(lvV2);
    b.exprLoadLocal(lvV2);
    b.exprBinary(BOP_FADD);
    b.exprConstruct(TYPE_VEC4, 2u);
    b.exprLoadLocal(lvV3);
    b.exprConst(CONST_F0);
    b.exprLoadLocal(lvV4);
    b.endBlock();

    b.addEntry(1u, 1u, 0u, b.addFunc(rootB, 0u, 5u),
            b.addIfaceSlice({ inV2, inV4, inU, outC }), 4u);
    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

    // Profile 1: ESSL 3.00 -> polyfills 4x8 only, keeps native Half2x16.
    {
        RehydrateOptions opts{};
        opts.es310 = false;
        opts.forceDesktopGlsl = false;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("#version 300 es\n"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("GL_ARB_shading_language_packing"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("highp uint _filair_packUnorm4x8("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("highp uint _filair_packSnorm4x8("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("mediump vec4 _filair_unpackUnorm4x8("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("mediump vec4 _filair_unpackSnorm4x8("), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_packHalf2x16"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_unpackHalf2x16"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_fp32tou16"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_u16tofp32"), std::string::npos) << glsl;
        EXPECT_TRUE(hasRawCallWithoutFilairPrefix(glsl, "packHalf2x16(")) << glsl;
        EXPECT_TRUE(hasRawCallWithoutFilairPrefix(glsl, "unpackHalf2x16(")) << glsl;
        EXPECT_FALSE(hasRawCallWithoutFilairPrefix(glsl, "packUnorm4x8(")) << glsl;
        EXPECT_FALSE(hasRawCallWithoutFilairPrefix(glsl, "packSnorm4x8(")) << glsl;
        EXPECT_FALSE(hasRawCallWithoutFilairPrefix(glsl, "unpackUnorm4x8(")) << glsl;
        EXPECT_FALSE(hasRawCallWithoutFilairPrefix(glsl, "unpackSnorm4x8(")) << glsl;
        EXPECT_NE(glsl.find("uvec4(round(clamp(v, 0.0, 1.0) * 255.0)) & 0xFFu;"),
                std::string::npos) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glsl, 100));
        EXPECT_TRUE(checkEssl300Unpack4x8AstHighp(EShLangFragment, glsl));
#endif
    }

    // Profile 1b: ESSL 3.00 Vertex Shader -> unpackUnorm4x8/unpackSnorm4x8 keep highp int ops.
    {
        UirTestBuilder vb;
        const uint16_t vInU = vb.addIoGlobal(spv::StorageClass::Input, TYPE_UINT, 0u,
                GF_NONE, "inU");
        const uint16_t vPos = vb.addBuiltInGlobal(0u, spv::StorageClass::Output, TYPE_VEC4,
                spv::BuiltIn::Position);
        const uint32_t vBlk = vb.beginBlock();
        vb.stmtStoreGlobal(vPos);
        vb.exprBinary(BOP_FADD);
        vb.exprExtInst(EOP_UNPACK_U4X8);
        vb.exprLoadGlobal(vInU);
        vb.exprExtInst(EOP_UNPACK_S4X8);
        vb.exprLoadGlobal(vInU);
        vb.endBlock();
        vb.addEntry(1u, 0u, 0u, vb.addFunc(vBlk), vb.addIfaceSlice({ vInU, vPos }), 2u);
        const BuiltPackage vbp = vb.finalize();
        UirPackageView vpkg;
        ASSERT_TRUE(vbp.parseInto(vpkg));
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(vpkg, 0u, {}, glsl));
        EXPECT_NE(glsl.find("#version 300 es\n"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("mediump vec4 _filair_unpackUnorm4x8("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("mediump vec4 _filair_unpackSnorm4x8("), std::string::npos) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangVertex, glsl, 100));
        EXPECT_TRUE(checkEssl300Unpack4x8AstHighp(EShLangVertex, glsl));
#endif
    }

    // Profile 2: ESSL 3.10 -> native builtins only, zero packing polyfills.
    {
        RehydrateOptions opts{};
        opts.es310 = true;
        opts.forceDesktopGlsl = false;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("#version 310 es\n"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("GL_ARB_shading_language_packing"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_pack"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_unpack"), std::string::npos) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glsl, 100));
#endif
    }

    // Profile 3: Desktop GL 4.10 + emulateDesktopPacking=true -> all 6 polyfills + QuantizeF16.
    {
        RehydrateOptions opts{};
        opts.es310 = false;
        opts.forceDesktopGlsl = true;
        opts.emulateDesktopPacking = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("#version 410\n"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("GL_ARB_shading_language_packing"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("highp uint _filair_fp32tou16("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("highp uint _filair_packHalf2x16("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("highp float _filair_u16tofp32("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("highp vec2 _filair_unpackHalf2x16("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("highp uint _filair_packUnorm4x8("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("highp uint _filair_packSnorm4x8("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("mediump vec4 _filair_unpackUnorm4x8("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("mediump vec4 _filair_unpackSnorm4x8("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("_filair_unpackHalf2x16(_filair_packHalf2x16("),
                std::string::npos) << glsl;
        EXPECT_FALSE(hasRawCallWithoutFilairPrefix(glsl, "packHalf2x16(")) << glsl;
        EXPECT_FALSE(hasRawCallWithoutFilairPrefix(glsl, "unpackHalf2x16(")) << glsl;
        EXPECT_FALSE(hasRawCallWithoutFilairPrefix(glsl, "packUnorm4x8(")) << glsl;
        EXPECT_FALSE(hasRawCallWithoutFilairPrefix(glsl, "packSnorm4x8(")) << glsl;
        EXPECT_FALSE(hasRawCallWithoutFilairPrefix(glsl, "unpackUnorm4x8(")) << glsl;
        EXPECT_FALSE(hasRawCallWithoutFilairPrefix(glsl, "unpackSnorm4x8(")) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glsl, 110));
#endif
    }

    // Profile 4: Desktop GL 4.10 + emulateDesktopPacking=false -> ARB extension + native calls.
    {
        RehydrateOptions opts{};
        opts.es310 = false;
        opts.forceDesktopGlsl = true;
        opts.emulateDesktopPacking = false;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("#version 410\n"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("#extension GL_ARB_shading_language_packing : enable\n"),
                std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_pack"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_unpack"), std::string::npos) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glsl, 110));
#endif
    }

    // Profile 5: Desktop GL 4.30 + emulateDesktopPacking=true -> native, no ext, no polyfills.
    {
        RehydrateOptions opts{};
        opts.es310 = true;
        opts.forceDesktopGlsl = true;
        opts.emulateDesktopPacking = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("#version 430\n"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("GL_ARB_shading_language_packing"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_pack"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_unpack"), std::string::npos) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glsl, 110));
#endif
    }

    // 2. Single-op isolation: ONLY EOP_PACK_HALF2X16.
    {
        UirTestBuilder sb;
        const uint16_t sIn = sb.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u,
                GF_NONE, "inV2");
        const uint16_t sOut = sb.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t blk = sb.beginBlock();
        sb.stmtStoreGlobal(sOut);
        sb.exprConstruct(TYPE_VEC4, 4u);
        sb.exprUnary(UOP_CONV_U_TO_F, PrecisionClass::High32, TYPE_FLOAT);
        sb.exprExtInst(EOP_PACK_HALF2X16);
        sb.exprLoadGlobal(sIn);
        sb.exprConst(CONST_F0);
        sb.exprConst(CONST_F0);
        sb.exprConst(CONST_F1);
        sb.endBlock();
        sb.addEntry(2u, 1u, 0u, sb.addFunc(blk), sb.addIfaceSlice({ sIn, sOut }), 2u);
        const BuiltPackage sbp = sb.finalize();
        UirPackageView spkg;
        ASSERT_TRUE(sbp.parseInto(spkg));
        RehydrateOptions opts{};
        opts.emulateDesktopPacking = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(spkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("_filair_fp32tou16("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("_filair_packHalf2x16("), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_u16tofp32"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_unpackHalf2x16"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("Unorm4x8"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("Snorm4x8"), std::string::npos) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glsl, 110));
#endif
    }

    // 3. Single-op isolation: ONLY EOP_UNPACK_H2X16.
    {
        UirTestBuilder sb;
        const uint16_t sIn = sb.addIoGlobal(spv::StorageClass::Input, TYPE_UINT, 0u,
                GF_FLAT, "inU");
        const uint16_t sOut = sb.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t blk = sb.beginBlock();
        sb.stmtStoreGlobal(sOut);
        sb.exprConstruct(TYPE_VEC4, 3u);
        sb.exprExtInst(EOP_UNPACK_H2X16);
        sb.exprLoadGlobal(sIn);
        sb.exprConst(CONST_F0);
        sb.exprConst(CONST_F1);
        sb.endBlock();
        sb.addEntry(2u, 1u, 0u, sb.addFunc(blk), sb.addIfaceSlice({ sIn, sOut }), 2u);
        const BuiltPackage sbp = sb.finalize();
        UirPackageView spkg;
        ASSERT_TRUE(sbp.parseInto(spkg));
        RehydrateOptions opts{};
        opts.emulateDesktopPacking = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(spkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("_filair_u16tofp32("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("_filair_unpackHalf2x16("), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_fp32tou16"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_packHalf2x16"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("Unorm4x8"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("Snorm4x8"), std::string::npos) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glsl, 110));
#endif
    }

    // 4. Single-op isolation: ONLY UOP_QUANTIZE_F16 (no ExprExtInst).
    {
        UirTestBuilder sb;
        const uint16_t sIn = sb.addIoGlobal(spv::StorageClass::Input, TYPE_VEC4, 0u,
                GF_NONE, "inV4");
        const uint16_t sOut = sb.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t blk = sb.beginBlock();
        sb.stmtStoreGlobal(sOut);
        sb.exprUnary(UOP_QUANTIZE_F16);
        sb.exprLoadGlobal(sIn);
        sb.endBlock();
        sb.addEntry(2u, 1u, 0u, sb.addFunc(blk), sb.addIfaceSlice({ sIn, sOut }), 2u);
        const BuiltPackage sbp = sb.finalize();
        UirPackageView spkg;
        ASSERT_TRUE(sbp.parseInto(spkg));
        RehydrateOptions opts{};
        opts.emulateDesktopPacking = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(spkg, 0u, opts, glsl));
        EXPECT_EQ(glsl.find("GL_ARB_shading_language_packing"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("_filair_packHalf2x16("), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("_filair_unpackHalf2x16("), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("Unorm4x8"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("Snorm4x8"), std::string::npos) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glsl, 110));
#endif
    }

    // 5. No packing ops -> ZERO _filair_* helpers emitted under ESSL 3.00 or Desktop 4.10 emul.
    {
        UirTestBuilder sb;
        const uint16_t sOut = sb.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t blk = sb.beginBlock();
        sb.stmtStoreGlobal(sOut);
        sb.exprConst(CONST_VEC4_1);
        sb.endBlock();
        sb.addEntry(1u, 1u, 0u, sb.addFunc(blk), sb.addIfaceSlice({ sOut }), 1u);
        const BuiltPackage sbp = sb.finalize();
        UirPackageView spkg;
        ASSERT_TRUE(sbp.parseInto(spkg));
        std::string glslEs, glslDesk;
        ASSERT_TRUE(rehydrateGlsl(spkg, 0u, {}, glslEs));
        RehydrateOptions deskOpts{};
        deskOpts.forceDesktopGlsl = true;
        deskOpts.emulateDesktopPacking = true;
        ASSERT_TRUE(rehydrateGlsl(spkg, 0u, deskOpts, glslDesk));
        EXPECT_EQ(glslEs.find("_filair_"), std::string::npos) << glslEs;
        EXPECT_EQ(glslDesk.find("_filair_"), std::string::npos) << glslDesk;
    }

    // 5b. Auto-promotion (needsModernVer via StorageBuffer) on Desktop with es310=false &
    //     emulateDesktopPacking=true -> #version 430, 0 _filair_* helpers, 0 ARB extension.
    {
        UirTestBuilder sb;
        const uint16_t f0 = sb.addField(TYPE_VEC4, 0u, 0u, FF_NONE);
        const uint16_t ssboTy = sb.addStructType(TF_IS_BLOCK, f0, 1u, sb.addString("PackSsbo"));
        const uint16_t ssboG = sb.addSetBndGlobal(spv::StorageClass::StorageBuffer, ssboTy,
                0u, 0u, "packSsbo");
        const uint16_t sOut = sb.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t blk = sb.beginBlock();
        sb.stmtStoreGlobal(sOut);
        sb.exprBinary(BOP_FADD);
        sb.exprExtInst(EOP_UNPACK_S4X8);
        sb.exprBinary(BOP_BIT_XOR, PrecisionClass::High32, TYPE_UINT);
        sb.exprExtInst(EOP_PACK_UNORM4X8);
        sb.exprLoadChainGlobal(ssboG, 1u);
        sb.exprConst(CONST_I0);
        sb.exprExtInst(EOP_PACK_HALF2X16);
        sb.exprSwizzleSame({ 0u, 1u });
        sb.exprLoadChainGlobal(ssboG, 1u);
        sb.exprConst(CONST_I0);
        sb.exprUnary(UOP_QUANTIZE_F16);
        sb.exprLoadChainGlobal(ssboG, 1u);
        sb.exprConst(CONST_I0);
        sb.endBlock();
        sb.addEntry(2u, 1u, 0u, sb.addFunc(blk), sb.addIfaceSlice({ ssboG, sOut }), 2u);
        const BuiltPackage sbp = sb.finalize();
        UirPackageView spkg;
        ASSERT_TRUE(sbp.parseInto(spkg));
        RehydrateOptions opts{};
        opts.es310 = false;
        opts.emulateDesktopPacking = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(spkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("#version 430\n"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("GL_ARB_shading_language_packing"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_"), std::string::npos) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glsl, 110));
#endif
    }

    // 5c. EOP_PACK_UNORM2X16 / EOP_UNPACK_U2X16 remain unprefixed GLSL 4.00 core builtins under
    //     Desktop 4.10 emulateDesktopPacking=true (no ARB ext, no _filair_* helpers).
    {
        UirTestBuilder sb;
        const uint16_t sIn = sb.addIoGlobal(spv::StorageClass::Input, TYPE_VEC2, 0u,
                GF_NONE, "inV2");
        const uint16_t sOut = sb.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t blk = sb.beginBlock();
        sb.stmtStoreGlobal(sOut);
        sb.exprConstruct(TYPE_VEC4, 3u);
        sb.exprExtInst(EOP_UNPACK_U2X16);
        sb.exprExtInst(EOP_PACK_UNORM2X16);
        sb.exprLoadGlobal(sIn);
        sb.exprConst(CONST_F0);
        sb.exprConst(CONST_F1);
        sb.endBlock();
        sb.addEntry(2u, 1u, 0u, sb.addFunc(blk), sb.addIfaceSlice({ sIn, sOut }), 2u);
        const BuiltPackage sbp = sb.finalize();
        UirPackageView spkg;
        ASSERT_TRUE(sbp.parseInto(spkg));
        RehydrateOptions opts{};
        opts.es310 = false;
        opts.emulateDesktopPacking = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(spkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("#version 410\n"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("GL_ARB_shading_language_packing"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_filair_"), std::string::npos) << glsl;
        EXPECT_TRUE(hasRawCallWithoutFilairPrefix(glsl, "packUnorm2x16(")) << glsl;
        EXPECT_TRUE(hasRawCallWithoutFilairPrefix(glsl, "unpackUnorm2x16(")) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glsl, 110));
#endif
    }

    // 6. Non-entry helper function (HDR_HAS_FUNC_EXT) calling packing ops: helpers before _fn.
    {
        UirTestBuilder hb;
        const uint16_t hIn = hb.addIoGlobal(spv::StorageClass::Input, TYPE_VEC4, 0u,
                GF_NONE, "inV4");
        const uint16_t hOut = hb.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t lvFn = hb.addLocalVarEx(TYPE_VEC4, LVF_PARAM_VAL);
        const uint32_t bHelper = hb.beginBlock();
        hb.stmtReturnVal();
        hb.exprBinary(BOP_BIT_XOR, PrecisionClass::High32, TYPE_UINT);
        hb.exprExtInst(EOP_PACK_UNORM4X8);
        hb.exprLoadLocal(0u);
        hb.exprExtInst(EOP_PACK_HALF2X16);
        hb.exprSwizzleSame({ 0u, 1u });
        hb.exprLoadLocal(0u);
        hb.endBlock();

        const uint32_t bEntry = hb.beginBlock();
        hb.stmtStoreGlobal(hOut);
        hb.exprExtInst(EOP_UNPACK_U4X8);
        hb.exprCall(1u, {}, 1u);
        hb.exprLoadGlobal(hIn);
        hb.endBlock();

        const uint16_t fEntry = hb.addFunc(bEntry);
        const uint16_t fHelper = hb.addHelperFunc(bHelper, TYPE_UINT, 1u, lvFn, 1u);
        EXPECT_EQ(fHelper, 1u);
        hb.addEntry(1u, 1u, 0u, fEntry, hb.addIfaceSlice({ hIn, hOut }), 2u);
        const BuiltPackage hbp = hb.finalize();
        UirPackageView hpkg;
        ASSERT_TRUE(hbp.parseInto(hpkg));

        std::string glslEs;
        ASSERT_TRUE(rehydrateGlsl(hpkg, 0u, {}, glslEs));
        const size_t posPackEs = glslEs.find("highp uint _filair_packUnorm4x8(");
        const size_t posFnEs = glslEs.find(" _fn1(");
        ASSERT_NE(posPackEs, std::string::npos) << glslEs;
        ASSERT_NE(posFnEs, std::string::npos) << glslEs;
        EXPECT_LT(posPackEs, posFnEs) << glslEs;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glslEs, 100));
#endif

        RehydrateOptions deskOpts{};
        deskOpts.forceDesktopGlsl = true;
        deskOpts.emulateDesktopPacking = true;
        std::string glslDesk;
        ASSERT_TRUE(rehydrateGlsl(hpkg, 0u, deskOpts, glslDesk));
        const size_t posHalfD = glslDesk.find("highp uint _filair_packHalf2x16(");
        const size_t posPackD = glslDesk.find("highp uint _filair_packUnorm4x8(");
        const size_t posFnD = glslDesk.find(" _fn1(");
        ASSERT_NE(posHalfD, std::string::npos) << glslDesk;
        ASSERT_NE(posPackD, std::string::npos) << glslDesk;
        ASSERT_NE(posFnD, std::string::npos) << glslDesk;
        EXPECT_LT(posHalfD, posFnD) << glslDesk;
        EXPECT_LT(posPackD, posFnD) << glslDesk;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glslDesk, 110));
#endif
    }

    // 7. Zero warm heap allocations on packing-emulated GLSL (ESSL 3.00 + Desktop 4.10).
    {
        RehydrateOptions esOpts{};
        RehydrateOptions deskOpts{};
        deskOpts.forceDesktopGlsl = true;
        deskOpts.emulateDesktopPacking = true;

        TextBuffer reuseGlsl;
        reuseGlsl.reserve(16384u);
        ASSERT_TRUE(filair::rehydrateGlsl(pkg, 0u, esOpts, reuseGlsl));
        ASSERT_TRUE(filair::rehydrateGlsl(pkg, 0u, deskOpts, reuseGlsl));
        const char* const ptrBefore = reuseGlsl.data();

        bool ok = true;
        uint64_t warmAllocs = 0u;
        {
            ScopedAllocTracker tracker;
            ok = ok && filair::rehydrateGlsl(pkg, 0u, esOpts, reuseGlsl);
            ok = ok && filair::rehydrateGlsl(pkg, 0u, deskOpts, reuseGlsl);
            warmAllocs = tracker.stop();
        }
        EXPECT_TRUE(ok);
        EXPECT_EQ(warmAllocs, 0u);
        EXPECT_EQ(reuseGlsl.data(), ptrBefore);
    }
}

TEST(FilairTest, GlslFramebufferFetchSubpass) {
    auto addSubpassGlobal = [](UirTestBuilder& b, uint16_t imgTy, uint8_t attIdx,
            const char* name, PrecisionClass pc = PrecisionClass::RelaxedHalf16) {
        GlobalRecord gr{};
        gr.storageClass = uint8_t(spv::StorageClass::UniformConstant);
        gr.setOrBuiltIn = uint8_t(2u | (attIdx << 4u));
        gr.bindingOrLoc = 0u;
        gr.precClass = uint8_t(pc);
        gr.valueTypeId = imgTy;
        gr.ptrTypeId = b.addPtrType(spv::StorageClass::UniformConstant, imgTy);
        gr.abiNameStrId = b.addString(name);
        gr.flags = GF_HAS_SET_BND | GF_HAS_INPUT_ATT;
        return b.addGlobal(gr);
    };

    // 1. Paired subpass (customResolveAsSubpass pattern) + ESSL 3.00 / 3.10 + Desktop no-op.
    UirTestBuilder bPaired;
    {
        const uint16_t imgSub = bPaired.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t subG = addSubpassGlobal(bPaired, imgSub, 0u, "materialParams_colorBuffer",
                PrecisionClass::RelaxedHalf16);
        const uint16_t outC = bPaired.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC", PrecisionClass::RelaxedHalf16);
        const uint32_t blk = bPaired.beginBlock();
        bPaired.stmtStoreGlobal(outC);
        bPaired.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u,
                PrecisionClass::RelaxedHalf16);
        bPaired.exprConst(CONST_IVEC2_0);
        bPaired.endBlock();
        bPaired.addEntry(1u, 1u, 0u, bPaired.addFunc(blk),
                bPaired.addIfaceSlice({ subG, outC }), 2u, FEAT_USES_SUBPASS);
    }
    const BuiltPackage bpPaired = bPaired.finalize();
    UirPackageView pkgPaired;
    ASSERT_TRUE(bpPaired.parseInto(pkgPaired));

    // 1a. Default (useFramebufferFetch = false): texelFetch + sampler2D, compiles in glslang.
    {
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkgPaired, 0u, {}, glsl));
        EXPECT_EQ(glsl.find("GL_EXT_shader_framebuffer_fetch"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("uniform mediump sampler2D materialParams_colorBuffer;"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find("layout(location = 0) out mediump vec4 outC;"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find("texelFetch(materialParams_colorBuffer, ivec2(gl_FragCoord.xy), 0)"),
                std::string::npos) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glsl, 100));
#endif
    }

    // 1b. Paired ESSL 3.00 & ESSL 3.10 with useFramebufferFetch = true.
    for (bool es310 : { false, true }) {
        RehydrateOptions opts{};
        opts.es310 = es310;
        opts.useFramebufferFetch = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkgPaired, 0u, opts, glsl));
        EXPECT_NE(glsl.find(es310 ? "#version 310 es\n" : "#version 300 es\n"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find("#extension GL_EXT_shader_framebuffer_fetch : require\n"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find("layout(location = 0) inout mediump vec4 outC;\n"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find("mediump vec4 _fbf0;\n"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("void main() {\n    _fbf0 = outC;\n"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("outC = _fbf0;"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("outC = outC;"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("sampler2D"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("texelFetch"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("gl_FragCoord"), std::string::npos) << glsl;
    }

    // 1d. Paired write-before-read subpass shader: writing outC before reading subpassInput must
    //     snapshot pre-invocation outC into _fbf0 at the top of main() and read _fbf0 afterward.
    {
        UirTestBuilder bWbr;
        const uint16_t imgSubF = bWbr.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t imgSubI = bWbr.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 1u);
        const uint16_t sub0 = addSubpassGlobal(bWbr, imgSubF, 0u, "subColor",
                PrecisionClass::RelaxedHalf16);
        const uint16_t sub2 = addSubpassGlobal(bWbr, imgSubI, 2u, "subId",
                PrecisionClass::High32);
        const uint16_t out0 = bWbr.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outColor", PrecisionClass::RelaxedHalf16);
        const uint16_t out2 = bWbr.addIoGlobal(spv::StorageClass::Output, TYPE_IVEC4, 2u,
                GF_NONE, "outId", PrecisionClass::High32);
        const uint16_t outAux = bWbr.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 1u,
                GF_NONE, "outAux", PrecisionClass::High32);
        const uint32_t lvTmp = bWbr.addLocalVar(TYPE_VEC4, PrecisionClass::High32);
        const uint32_t blk = bWbr.beginBlock();
        // Write paired outputs FIRST before reading the subpass inputs.
        bWbr.stmtStoreGlobal(out0);
        bWbr.exprConst(CONST_VEC4_1);
        bWbr.stmtStoreGlobal(out2);
        bWbr.exprConstruct(TYPE_IVEC4, 4u);
        bWbr.exprConst(CONST_I1);
        bWbr.exprConst(CONST_I1);
        bWbr.exprConst(CONST_I1);
        bWbr.exprConst(CONST_I1);
        // Now read sub0 into local and combine with overwritten out0 into outAux.
        bWbr.stmtStoreLocal(lvTmp);
        bWbr.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sub0, imgSubF, 0u,
                PrecisionClass::RelaxedHalf16);
        bWbr.exprConst(CONST_IVEC2_0);
        bWbr.stmtStoreGlobal(outAux);
        bWbr.exprBinary(BOP_FADD);
        bWbr.exprLoadLocal(lvTmp);
        bWbr.exprLoadGlobal(out0);
        // Also overwrite out2 using the pre-invocation sub2 value.
        bWbr.stmtStoreGlobal(out2);
        bWbr.exprTexOp(TYPE_IVEC4, spv::Op::OpImageRead, 0u, sub2, imgSubI, 0u,
                PrecisionClass::High32);
        bWbr.exprConst(CONST_IVEC2_0);
        bWbr.endBlock();
        bWbr.addEntry(1u, 1u, 0u, bWbr.addFunc(blk, 0u, 1u),
                bWbr.addIfaceSlice({ sub0, sub2, out0, outAux, out2 }), 5u, FEAT_USES_SUBPASS);
        const BuiltPackage bpWbr = bWbr.finalize();
        UirPackageView pkgWbr;
        ASSERT_TRUE(bpWbr.parseInto(pkgWbr));

        for (bool es310 : { false, true }) {
            RehydrateOptions opts{};
            opts.es310 = es310;
            opts.useFramebufferFetch = true;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkgWbr, 0u, opts, glsl));
            const size_t pDecl0 = glsl.find("layout(location = 0) inout mediump vec4 outColor;\n"
                                            "mediump vec4 _fbf0;\n");
            const size_t pDecl2 = glsl.find("layout(location = 2) inout highp ivec4 outId;\n"
                                            "highp ivec4 _fbf2;\n");
            const size_t pMain = glsl.find("void main() {\n");
            const size_t pSnap0 = glsl.find("    _fbf0 = outColor;\n");
            const size_t pSnap2 = glsl.find("    _fbf2 = outId;\n");
            const size_t pFirstWrite0 = glsl.find("    outColor = vec4(1.0, 1.0, 1.0, 1.0);\n");
            const size_t pRead0 = glsl.find("    _l0 = _fbf0;\n");
            const size_t pRead2 = glsl.find("    outId = _fbf2;\n");
            ASSERT_NE(pDecl0, std::string::npos) << glsl;
            ASSERT_NE(pDecl2, std::string::npos) << glsl;
            ASSERT_NE(pMain, std::string::npos) << glsl;
            ASSERT_NE(pSnap0, std::string::npos) << glsl;
            ASSERT_NE(pSnap2, std::string::npos) << glsl;
            ASSERT_NE(pFirstWrite0, std::string::npos) << glsl;
            ASSERT_NE(pRead0, std::string::npos) << glsl;
            ASSERT_NE(pRead2, std::string::npos) << glsl;
            EXPECT_LT(pDecl0, pMain) << glsl;
            EXPECT_LT(pDecl2, pMain) << glsl;
            EXPECT_LT(pMain, pSnap0) << glsl;
            EXPECT_LT(pSnap0, pSnap2) << glsl;
            EXPECT_LT(pSnap2, pFirstWrite0) << glsl;
            EXPECT_LT(pFirstWrite0, pRead0) << glsl;
            EXPECT_LT(pRead0, pRead2) << glsl;
            EXPECT_EQ(glsl.find("    _l0 = outColor;\n"), std::string::npos) << glsl;
            EXPECT_EQ(glsl.find("    outId = outId;\n"), std::string::npos) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
            // Strip FBF extension & inout->out to validate ESSL syntax, precision, and types.
            std::string stripped = glsl;
            const std::string extLine = "#extension GL_EXT_shader_framebuffer_fetch : require\n";
            const size_t extPos = stripped.find(extLine);
            ASSERT_NE(extPos, std::string::npos);
            stripped.erase(extPos, extLine.size());
            size_t pos = 0u;
            while ((pos = stripped.find(") inout ", pos)) != std::string::npos) {
                stripped.replace(pos, 8u, ") out ");
                pos += 6u;
            }
            EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, stripped, 100)) << stripped;
#endif
        }
    }

    // 1c. Desktop GL (forceDesktopGlsl = true) ignores useFramebufferFetch.
    {
        RehydrateOptions opts{};
        opts.forceDesktopGlsl = true;
        opts.useFramebufferFetch = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkgPaired, 0u, opts, glsl));
        EXPECT_EQ(glsl.find("GL_EXT_shader_framebuffer_fetch"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("inout "), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("texelFetch("), std::string::npos) << glsl;
    }

    // 2. Standalone unpaired subpass (colorGradingAsSubpass -O pattern).
    UirTestBuilder bStandalone;
    {
        const uint16_t imgSub = bStandalone.addImageType(spv::Dim::SubpassData,
                TF_IMAGE_SUBPASS, 0u);
        const uint16_t subG = addSubpassGlobal(bStandalone, imgSub, 0u,
                "materialParams_colorBuffer", PrecisionClass::RelaxedHalf16);
        const uint16_t outTonemap = bStandalone.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4,
                1u, GF_NONE, "output_tonemappedOutput", PrecisionClass::RelaxedHalf16);
        const uint32_t blk = bStandalone.beginBlock();
        bStandalone.stmtStoreGlobal(outTonemap);
        bStandalone.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u,
                PrecisionClass::RelaxedHalf16);
        bStandalone.exprConst(CONST_IVEC2_0);
        bStandalone.endBlock();
        bStandalone.addEntry(1u, 1u, 0u, bStandalone.addFunc(blk),
                bStandalone.addIfaceSlice({ subG, outTonemap }), 2u, FEAT_USES_SUBPASS);
    }
    const BuiltPackage bpStandalone = bStandalone.finalize();
    UirPackageView pkgStandalone;
    ASSERT_TRUE(bpStandalone.parseInto(pkgStandalone));
    {
        RehydrateOptions opts{};
        opts.useFramebufferFetch = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkgStandalone, 0u, opts, glsl));
        EXPECT_NE(glsl.find("#extension GL_EXT_shader_framebuffer_fetch : require\n"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find(
                "layout(location = 0) inout mediump vec4 materialParams_colorBuffer;\n"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find("layout(location = 1) out mediump vec4 output_tonemappedOutput;\n"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find("output_tonemappedOutput = materialParams_colorBuffer;"),
                std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("_fbf"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("sampler2D"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("texelFetch"), std::string::npos) << glsl;
    }

    // 3. Multi-attachment vec4/ivec4/uvec4 + attIdx=15 + helper function + repeated reads.
    {
        UirTestBuilder b;
        const uint16_t imgF = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t imgI = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 1u);
        const uint16_t imgU = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 2u);
        const uint16_t subF0 = addSubpassGlobal(b, imgF, 0u, "subF0", PrecisionClass::High32);
        const uint16_t subI1 = addSubpassGlobal(b, imgI, 1u, "subI1", PrecisionClass::High32);
        const uint16_t subU2 = addSubpassGlobal(b, imgU, 2u, "subU2", PrecisionClass::High32);
        const uint16_t subF15 = addSubpassGlobal(b, imgF, 15u, "subF15",
                PrecisionClass::RelaxedHalf16);
        const uint16_t out0 = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outF0", PrecisionClass::High32);
        const uint16_t out3 = b.addIoGlobal(spv::StorageClass::Output, TYPE_IVEC4, 3u,
                GF_NONE, "outI3", PrecisionClass::High32);
        const uint16_t out4 = b.addIoGlobal(spv::StorageClass::Output, TYPE_UVEC4, 4u,
                GF_NONE, "outU4", PrecisionClass::High32);

        // Helper _fn1 reads subF0 twice (verifying repeated reads & global inout before _fn1).
        const uint32_t bHelp = b.beginBlock();
        b.stmtReturnVal();
        b.exprBinary(BOP_FADD);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subF0, imgF, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subF0, imgF, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();

        const uint32_t bMain = b.beginBlock();
        b.stmtStoreGlobal(out0);
        b.exprBinary(BOP_FADD);
        b.exprCall(1u, {}, 0u);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subF15, imgF, 0u,
                PrecisionClass::RelaxedHalf16);
        b.exprConst(CONST_IVEC2_0);
        b.stmtStoreGlobal(out3);
        b.exprTexOp(TYPE_IVEC4, spv::Op::OpImageRead, 0u, subI1, imgI, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.stmtStoreGlobal(out4);
        b.exprTexOp(TYPE_UVEC4, spv::Op::OpImageRead, 0u, subU2, imgU, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();

        const uint16_t fMain = b.addFunc(bMain);
        const uint16_t fHelp = b.addHelperFunc(bHelp, TYPE_VEC4, 0u, 0u, 0u);
        EXPECT_EQ(fHelp, 1u);
        b.addEntry(1u, 1u, 0u, fMain,
                b.addIfaceSlice({ subF0, subI1, subU2, subF15, out0, out3, out4 }), 7u,
                FEAT_USES_SUBPASS);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        RehydrateOptions opts{};
        opts.useFramebufferFetch = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        const size_t pOut0 = glsl.find("layout(location = 0) inout highp vec4 outF0;\n"
                                       "highp vec4 _fbf0;\n");
        const size_t pI1 = glsl.find("layout(location = 1) inout highp ivec4 subI1;\n");
        const size_t pU2 = glsl.find("layout(location = 2) inout highp uvec4 subU2;\n");
        const size_t pF15 = glsl.find("layout(location = 15) inout mediump vec4 subF15;\n");
        const size_t pFn1 = glsl.find(" _fn1(");
        const size_t pMainSnap = glsl.find("void main() {\n    _fbf0 = outF0;\n");
        ASSERT_NE(pOut0, std::string::npos) << glsl;
        ASSERT_NE(pI1, std::string::npos) << glsl;
        ASSERT_NE(pU2, std::string::npos) << glsl;
        ASSERT_NE(pF15, std::string::npos) << glsl;
        ASSERT_NE(pFn1, std::string::npos) << glsl;
        ASSERT_NE(pMainSnap, std::string::npos) << glsl;
        EXPECT_LT(pOut0, pFn1) << glsl;
        EXPECT_LT(pF15, pFn1) << glsl;
        EXPECT_LT(pFn1, pMainSnap) << glsl;
        EXPECT_NE(glsl.find("return _fbf0 + _fbf0;"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("return outF0 + outF0;"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("sampler2D"), std::string::npos) << glsl;
    }

    // 4. Dead-pruned subpass under FOLD_AND_PRUNE: no ext, out (not inout), no sampler2D, compiles.
    {
        UirTestBuilder b;
        const uint16_t scFalse = b.addSpecBool(1u, false);
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t subG = addSubpassGlobal(b, imgSub, 0u, "subPruned");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t bThen = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        const uint32_t bElse = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprConst(CONST_VEC4_1);
        b.endBlock();
        const uint32_t bRoot = b.beginBlock();
        b.stmtIfElse(bThen + 1u, bElse + 1u);
        b.exprConst(scFalse);
        b.endBlock();
        const uint32_t e = b.addEntry(1u, 1u, 0u, b.addFunc(bRoot),
                b.addIfaceSlice({ subG, outC }), 2u, FEAT_USES_SUBPASS);
        b.setEntrySpecConsts(e, { scFalse });
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        RehydrateOptions opts{};
        opts.specMode = SpecConstMode::FOLD_AND_PRUNE;
        opts.useFramebufferFetch = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_EQ(glsl.find("GL_EXT_shader_framebuffer_fetch"), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("layout(location = 0) out highp vec4 outC;\n"),
                std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("inout "), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("sampler2D"), std::string::npos) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, glsl, 100));
#endif
    }

    // 5. Dead subpass global ordered BEFORE live subpass global on same attIdx -> emits live name.
    {
        UirTestBuilder b;
        const uint16_t scFalse = b.addSpecBool(1u, false);
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t subDead = addSubpassGlobal(b, imgSub, 0u, "subDead");
        const uint16_t subLive = addSubpassGlobal(b, imgSub, 0u, "subLive");
        const uint16_t out1 = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 1u,
                GF_NONE, "out1");
        const uint32_t bThen = b.beginBlock();
        b.stmtStoreGlobal(out1);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subDead, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        const uint32_t bElse = b.beginBlock();
        b.stmtStoreGlobal(out1);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subLive, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        const uint32_t bRoot = b.beginBlock();
        b.stmtIfElse(bThen + 1u, bElse + 1u);
        b.exprConst(scFalse);
        b.endBlock();
        const uint32_t e = b.addEntry(1u, 1u, 0u, b.addFunc(bRoot),
                b.addIfaceSlice({ subDead, subLive, out1 }), 3u, FEAT_USES_SUBPASS);
        b.setEntrySpecConsts(e, { scFalse });
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        RehydrateOptions opts{};
        opts.useFramebufferFetch = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("layout(location = 0) inout mediump vec4 subLive;\n"),
                std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("subDead"), std::string::npos) << glsl;
    }

    // 6. Non-subpass FS byte-for-byte identical; storage-image OpImageRead unaffected; VS no-op.
    {
        UirTestBuilder b;
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ outC }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string glslOff, glslOn;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glslOff));
        RehydrateOptions opts{};
        opts.useFramebufferFetch = true;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glslOn));
        EXPECT_EQ(glslOff, glslOn);
    }
    {
        UirTestBuilder b;
        const uint16_t imgStor = b.addImageType(spv::Dim::Dim2D, TF_IMAGE_STORAGE, 0u,
                uint16_t(spv::ImageFormat::Rgba16f));
        const uint16_t storG = b.addSetBndGlobal(spv::StorageClass::UniformConstant, imgStor,
                2u, 0u, "storImg");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, storG, imgStor, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ storG, outC }), 2u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        RehydrateOptions opts{};
        opts.useFramebufferFetch = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_EQ(glsl.find("GL_EXT_shader_framebuffer_fetch"), std::string::npos) << glsl;
        EXPECT_EQ(glsl.find("inout "), std::string::npos) << glsl;
        EXPECT_NE(glsl.find("texelFetch("), std::string::npos) << glsl;
    }
    {
        UirTestBuilder b;
        const uint16_t posG = b.addBuiltInGlobal(0u, spv::StorageClass::Output, TYPE_VEC4,
                spv::BuiltIn::Position);
        const uint32_t blk = b.beginBlock();
        b.stmtStoreGlobal(posG);
        b.exprConst(CONST_VEC4_1);
        b.endBlock();
        b.addEntry(1u, 0u, 0u, b.addFunc(blk), b.addIfaceSlice({ posG }), 1u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        std::string glslOff, glslOn;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glslOff));
        RehydrateOptions opts{};
        opts.useFramebufferFetch = true;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glslOn));
        EXPECT_EQ(glslOff, glslOn);
    }

    // 7. Fail-closed malformed FBF cases (must return false AND leave TextBuffer empty).
    auto expectFbfFail = [](const BuiltPackage& bp, const char* label) {
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << label;
        RehydrateOptions opts{};
        opts.useFramebufferFetch = true;
        TextBuffer out;
        out.assign("sentinel");
        EXPECT_FALSE(filair::rehydrateGlsl(pkg, 0u, opts, out)) << label;
        EXPECT_TRUE(out.empty()) << label;
    };

    // 7a. Duplicate distinct live subpass globals mapped to same attIdx.
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t subA = addSubpassGlobal(b, imgSub, 0u, "subA");
        const uint16_t subB = addSubpassGlobal(b, imgSub, 0u, "subB");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprBinary(BOP_FADD);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subA, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subB, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ subA, subB, outC }), 3u);
        expectFbfFail(b.finalize(), "duplicate distinct live subpass globals");
    }

    // 7b. Duplicate distinct paired Output globals at same location.
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t subG = addSubpassGlobal(b, imgSub, 0u, "sub0");
        const uint16_t outA = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outA");
        const uint16_t outB = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outB");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreGlobal(outA);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ subG, outA, outB }), 3u);
        expectFbfFail(b.finalize(), "duplicate paired outputs");
    }

    // 7c. Incompatible paired Output types: Array, Struct, vec3, ivec4-vs-float.
    for (int mode = 0; mode < 4; ++mode) {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t subG = addSubpassGlobal(b, imgSub, 0u, "sub0");
        uint16_t badOutTy = TYPE_VEC3;
        const char* label = "vec3 paired output";
        if (mode == 0) {
            badOutTy = b.addArrayTypeInline(TYPE_VEC4, CONST_U2, 16u);
            label = "array paired output";
        } else if (mode == 1) {
            const uint16_t f0 = b.addField(TYPE_VEC4, 0u);
            badOutTy = b.addStructType(TF_NONE, f0, 1u);
            label = "struct paired output";
        } else if (mode == 3) {
            badOutTy = TYPE_IVEC4;
            label = "ivec4 paired with float subpass";
        }
        const uint16_t badOut = b.addIoGlobal(spv::StorageClass::Output, badOutTy, 0u,
                GF_NONE, "badOut");
        const uint16_t otherOut = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 1u,
                GF_NONE, "otherOut");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreGlobal(otherOut);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk),
                b.addIfaceSlice({ subG, badOut, otherOut }), 3u);
        expectFbfFail(b.finalize(), label);
    }

    // 7d. Non-OpImageRead (OpImageSampleImplicitLod) on subpass global.
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t subG = addSubpassGlobal(b, imgSub, 0u, "sub0");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageSampleImplicitLod, 0u, subG, TYPE_IMG_2D, 0u);
        b.exprConst(CONST_VEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ subG, outC }), 2u);
        expectFbfFail(b.finalize(), "non-OpImageRead on subpass global");
    }

    // 7e. ExprImageQuery on subpass global.
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t subG = addSubpassGlobal(b, imgSub, 0u, "sub0");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_IVEC2, 0u,
                GF_NONE, "outSz");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprImageQuery(TYPE_IVEC2, spv::Op::OpImageQuerySize, subG, imgSub, 0u);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ subG, outC }), 2u);
        expectFbfFail(b.finalize(), "ExprImageQuery on subpass global");
    }

    // 7f. TF_IMAGE_MS | TF_IMAGE_SUBPASS rejected.
    {
        UirTestBuilder b;
        const uint16_t imgMsSub = b.addImageType(spv::Dim::SubpassData,
                uint8_t(TF_IMAGE_SUBPASS | TF_IMAGE_MS), 0u);
        const uint16_t subG = addSubpassGlobal(b, imgMsSub, 0u, "subMs");
        const uint16_t outC = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "outC");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreGlobal(outC);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgMsSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ subG, outC }), 2u);
        expectFbfFail(b.finalize(), "TF_IMAGE_MS | TF_IMAGE_SUBPASS");
    }

    // 7g. Unpaired live subpass global omitted from entry.ifaceGlobals.
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t subG = addSubpassGlobal(b, imgSub, 0u, "subMissing");
        const uint16_t out1 = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 1u,
                GF_NONE, "out1");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreGlobal(out1);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ out1 }), 1u);
        expectFbfFail(b.finalize(), "unpaired live subpass omitted from ifaceGlobals");
    }

    // 7h. Multi-location fragment Output aliasing matrix (C1-C5, Matrix, Struct) + positive ctrl.
    // C1: out vec4 outArr[2] @loc=0 + subpassInput @attIdx=1 -> fail closed.
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t sub1 = addSubpassGlobal(b, imgSub, 1u, "sub1");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_VEC4, CONST_U2, 16u);
        const uint16_t outArr = b.addIoGlobal(spv::StorageClass::Output, arrTy, 0u,
                GF_NONE, "outArr");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreChainGlobal(outArr, 1u);
        b.exprConst(CONST_I0);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sub1, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ sub1, outArr }), 2u);
        expectFbfFail(b.finalize(), "C1: outArr[2] @loc=0 + attIdx=1");
    }
    // C2: out vec4 out2d[2][2] @loc=0 + subpassInput @attIdx=3 -> fail closed.
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t sub3 = addSubpassGlobal(b, imgSub, 3u, "sub3");
        const uint16_t innerArr = b.addArrayTypeInline(TYPE_VEC4, CONST_U2, 16u);
        const uint16_t outerArr = b.addArrayTypeInline(innerArr, CONST_U2, 32u);
        const uint16_t out2d = b.addIoGlobal(spv::StorageClass::Output, outerArr, 0u,
                GF_NONE, "out2d");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreChainGlobal(out2d, 2u);
        b.exprConst(CONST_I0);
        b.exprConst(CONST_I0);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sub3, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ sub3, out2d }), 2u);
        expectFbfFail(b.finalize(), "C2: out2d[2][2] @loc=0 + attIdx=3");
    }
    // C3: SpecConst-sized out vec4 outSpecArr[specN=3] @loc=0 + attIdx=2 -> fail closed by
    //     default (span=3), succeeds when specN is overridden to 2 (non-overlapping).
    {
        UirTestBuilder b;
        const uint16_t scN = b.addSpecScalar(TYPE_UINT, 1u, 3u);
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t sub2 = addSubpassGlobal(b, imgSub, 2u, "sub2");
        const uint16_t specArrTy = b.addArrayTypeInline(
                TYPE_VEC4, scN, 16u, TF_SPEC_CONST_SIZED);
        const uint16_t outSpecArr = b.addIoGlobal(spv::StorageClass::Output, specArrTy, 0u,
                GF_NONE, "outSpecArr");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreChainGlobal(outSpecArr, 1u);
        b.exprConst(CONST_I0);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sub2, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        const uint32_t e = b.addEntry(1u, 1u, 0u, b.addFunc(blk),
                b.addIfaceSlice({ sub2, outSpecArr }), 2u);
        b.setEntrySpecConsts(e, { scN });
        const BuiltPackage bp = b.finalize();
        expectFbfFail(bp, "C3: outSpecArr[specN=3] @loc=0 + attIdx=2");

        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        const SpecConstOverride ov{ 1u, uint32_t(2u) };
        RehydrateOptions opts{};
        opts.useFramebufferFetch = true;
        opts.specOverrides = &ov;
        opts.specOverrideCount = 1u;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("layout(location = 2) inout mediump vec4 sub2;\n"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find("layout(location = 0) out highp vec4 outSpecArr[2];\n"),
                std::string::npos) << glsl;
    }
    // C4: out vec4 outArr14[2] @loc=14 + subpassInput @attIdx=15 -> fail closed.
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t sub15 = addSubpassGlobal(b, imgSub, 15u, "sub15");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_VEC4, CONST_U2, 16u);
        const uint16_t outArr14 = b.addIoGlobal(spv::StorageClass::Output, arrTy, 14u,
                GF_NONE, "outArr14");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreChainGlobal(outArr14, 1u);
        b.exprConst(CONST_I0);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sub15, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ sub15, outArr14 }), 2u);
        expectFbfFail(b.finalize(), "C4: outArr14[2] @loc=14 + attIdx=15");
    }
    // C5: out vec4 outArr[2] @loc=0 + out vec4 out1 @loc=1 + subpassInput @attIdx=1 (both orders).
    for (int order = 0; order < 2; ++order) {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t sub1 = addSubpassGlobal(b, imgSub, 1u, "sub1");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_VEC4, CONST_U2, 16u);
        const uint16_t outArr = b.addIoGlobal(spv::StorageClass::Output, arrTy, 0u,
                GF_NONE, "outArr");
        const uint16_t out1 = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 1u,
                GF_NONE, "out1");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreGlobal(out1);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sub1, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        const uint32_t slice = (order == 0)
                ? b.addIfaceSlice({ sub1, outArr, out1 })
                : b.addIfaceSlice({ sub1, out1, outArr });
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), slice, 3u);
        expectFbfFail(b.finalize(), order == 0
                ? "C5: outArr[2]@0 + out1@1 + attIdx=1"
                : "C5-rev: out1@1 + outArr[2]@0 + attIdx=1");
    }
    // Matrix & non-block Struct multi-location aliasing: mat4 @loc=0 + attIdx=3, struct + attIdx=5.
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t sub3 = addSubpassGlobal(b, imgSub, 3u, "sub3");
        const uint16_t outMat = b.addIoGlobal(spv::StorageClass::Output, TYPE_MAT4X4, 0u,
                GF_NONE, "outMat");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreChainGlobal(outMat, 1u);
        b.exprConst(CONST_I0);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sub3, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ sub3, outMat }), 2u);
        expectFbfFail(b.finalize(), "mat4 @loc=0 + attIdx=3");
    }
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t sub5 = addSubpassGlobal(b, imgSub, 5u, "sub5");
        const uint16_t f0 = b.addField(TYPE_VEC4, 0u);
        const uint16_t sTy = b.addStructType(TF_NONE, f0, 1u);
        const uint16_t outS = b.addIoGlobal(spv::StorageClass::Output, sTy, 0u, GF_NONE, "outS");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreChainGlobal(outS, 1u);
        b.exprConst(CONST_I0);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sub5, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ sub5, outS }), 2u);
        expectFbfFail(b.finalize(), "non-block struct @loc=0 + attIdx=5");
    }
    // Positive control: out vec4 outArr[2] @loc=0 + subpassInput @attIdx=2 (non-overlapping!).
    {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t sub2 = addSubpassGlobal(b, imgSub, 2u, "sub2");
        const uint16_t arrTy = b.addArrayTypeInline(TYPE_VEC4, CONST_U2, 16u);
        const uint16_t outArr = b.addIoGlobal(spv::StorageClass::Output, arrTy, 0u,
                GF_NONE, "outArr");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreChainGlobal(outArr, 1u);
        b.exprConst(CONST_I0);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sub2, imgSub, 0u);
        b.exprConst(CONST_IVEC2_0);
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ sub2, outArr }), 2u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg));
        RehydrateOptions opts{};
        opts.useFramebufferFetch = true;
        std::string glsl;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
        EXPECT_NE(glsl.find("#extension GL_EXT_shader_framebuffer_fetch : require\n"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find("layout(location = 2) inout mediump vec4 sub2;\n"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find("layout(location = 0) out highp vec4 outArr[2];\n"),
                std::string::npos) << glsl;
        EXPECT_NE(glsl.find("outArr[0] = sub2;"), std::string::npos) << glsl;
#if defined(FILAIR_HAS_GLSLANG)
        // Strip FBF extension & inout->out so vendored glslang verifies non-overlapping locations.
        std::string stripped = glsl;
        const std::string extLine = "#extension GL_EXT_shader_framebuffer_fetch : require\n";
        const size_t extPos = stripped.find(extLine);
        ASSERT_NE(extPos, std::string::npos);
        stripped.erase(extPos, extLine.size());
        const size_t inoutPos = stripped.find(") inout ");
        ASSERT_NE(inoutPos, std::string::npos);
        stripped.replace(inoutPos, 8u, ") out ");
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, stripped, 100));
#endif
    }

    // 7i. Malformed coord in FBF OpImageRead must fail closed identically to FBF=false:
    //     Kind 0 = invalid opcode 0xFF + trailing stmt;
    //     Kind 1 = truncated ExprSpvBinary(BOP_IADD) missing 2nd child (with & without trailing).
    for (int kind = 0; kind < 3; ++kind) {
        UirTestBuilder b;
        const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
        const uint16_t sub0 = addSubpassGlobal(b, imgSub, 0u, "sub0");
        const uint16_t out0 = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                GF_NONE, "out0");
        const uint16_t out1 = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 1u,
                GF_NONE, "out1");
        const uint32_t blk = b.beginBlock();
        b.stmtStoreGlobal(out0);
        b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sub0, imgSub, 0u);
        if (kind == 0) {
            b.rawOpcodes().push_back(0xFFu);
            b.stmtStoreGlobal(out1);
            b.exprConst(CONST_VEC4_1);
        } else {
            b.exprBinary(BOP_IADD);
            b.exprConst(CONST_IVEC2_0);
            if (kind == 1) {
                b.stmtStoreGlobal(out1);
                b.exprConst(CONST_VEC4_1);
            }
        }
        b.endBlock();
        b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ sub0, out0, out1 }), 3u);
        const BuiltPackage bp = b.finalize();
        UirPackageView pkg;
        ASSERT_TRUE(bp.parseInto(pkg)) << "kind=" << kind;
        for (bool fbf : { false, true }) {
            RehydrateOptions opts{};
            opts.useFramebufferFetch = fbf;
            TextBuffer out;
            out.assign("sentinel");
            EXPECT_FALSE(filair::rehydrateGlsl(pkg, 0u, opts, out))
                    << "kind=" << kind << " fbf=" << fbf;
            EXPECT_TRUE(out.empty()) << "kind=" << kind << " fbf=" << fbf;
        }
    }

    // 7j. Unlocated fragment StorageClass::Output alongside live subpass input must fail closed
    //     under useFramebufferFetch (both attIdx=0 and attIdx=1), while dead-pruned subpass,
    //     built-in gl_FragDepth output, and useFramebufferFetch=false remain allowed.
    {
        auto addUnlocatedOut = [](UirTestBuilder& b, uint16_t valTy, const char* name) {
            GlobalRecord gr{};
            gr.storageClass = uint8_t(spv::StorageClass::Output);
            gr.bindingOrLoc = 0u;
            gr.precClass = uint8_t(PrecisionClass::High32);
            gr.valueTypeId = valTy;
            gr.ptrTypeId = b.addPtrType(spv::StorageClass::Output, valTy);
            gr.abiNameStrId = b.addString(name);
            gr.flags = GF_NONE; // omits GF_HAS_LOC and GF_HAS_BUILTIN
            return b.addGlobal(gr);
        };

        for (uint8_t attIdx : { uint8_t(0u), uint8_t(1u) }) {
            UirTestBuilder b;
            const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
            const uint16_t subG = addSubpassGlobal(b, imgSub, attIdx, "subUnloc");
            const uint16_t unlocOut = addUnlocatedOut(b, TYPE_VEC4, "unlocatedOut");
            const uint32_t blk = b.beginBlock();
            b.stmtStoreGlobal(unlocOut);
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u);
            b.exprConst(CONST_IVEC2_0);
            b.endBlock();
            b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ subG, unlocOut }), 2u,
                    FEAT_USES_SUBPASS);
            const BuiltPackage bp = b.finalize();
            expectFbfFail(bp, attIdx == 0u
                    ? "unlocated fragment output + live subpass attIdx=0"
                    : "unlocated fragment output + live subpass attIdx=1");

            // Control: useFramebufferFetch = false still succeeds (legacy texelFetch path).
            UirPackageView pkg;
            ASSERT_TRUE(bp.parseInto(pkg));
            std::string glslOff;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, {}, glslOff));
            EXPECT_NE(glslOff.find("texelFetch("), std::string::npos) << glslOff;
        }

        // Mixed located output @0 + unlocated output + live subpass @0 must also fail closed.
        {
            UirTestBuilder b;
            const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
            const uint16_t subG = addSubpassGlobal(b, imgSub, 0u, "subMix");
            const uint16_t locOut = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                    GF_NONE, "outLoc0");
            const uint16_t unlocOut = addUnlocatedOut(b, TYPE_VEC4, "outUnloc");
            const uint32_t blk = b.beginBlock();
            b.stmtStoreGlobal(locOut);
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u);
            b.exprConst(CONST_IVEC2_0);
            b.stmtStoreGlobal(unlocOut);
            b.exprConst(CONST_VEC4_1);
            b.endBlock();
            b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ subG, locOut, unlocOut }), 3u,
                    FEAT_USES_SUBPASS);
            const BuiltPackage bp = b.finalize();
            expectFbfFail(bp, "located output @0 + unlocated output + live subpass @0");
        }

        // Paired MRT outputs (loc 0 & 2) + standalone unpaired subpass (loc 1) + unpaired output
        // (loc 3): only paired locs 0 & 2 get _fbf snapshots.
        {
            UirTestBuilder b;
            const uint16_t imgSubF = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
            const uint16_t imgSubU = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 2u);
            const uint16_t sub0 = addSubpassGlobal(b, imgSubF, 0u, "sub0");
            const uint16_t sub1 = addSubpassGlobal(b, imgSubF, 1u, "sub1Standalone");
            const uint16_t sub2 = addSubpassGlobal(b, imgSubU, 2u, "sub2");
            const uint16_t out0 = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                    GF_NONE, "out0");
            const uint16_t out2 = b.addIoGlobal(spv::StorageClass::Output, TYPE_UVEC4, 2u,
                    GF_NONE, "out2");
            const uint16_t out3 = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 3u,
                    GF_NONE, "out3Plain");
            const uint32_t blk = b.beginBlock();
            b.stmtStoreGlobal(out0);
            b.exprBinary(BOP_FADD);
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sub0, imgSubF, 0u);
            b.exprConst(CONST_IVEC2_0);
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, sub1, imgSubF, 0u);
            b.exprConst(CONST_IVEC2_0);
            b.stmtStoreGlobal(out2);
            b.exprTexOp(TYPE_UVEC4, spv::Op::OpImageRead, 0u, sub2, imgSubU, 0u);
            b.exprConst(CONST_IVEC2_0);
            b.stmtStoreGlobal(out3);
            b.exprConst(CONST_VEC4_1);
            b.endBlock();
            b.addEntry(1u, 1u, 0u, b.addFunc(blk),
                    b.addIfaceSlice({ sub0, sub1, sub2, out0, out2, out3 }), 6u, FEAT_USES_SUBPASS);
            const BuiltPackage bp = b.finalize();
            UirPackageView pkg;
            ASSERT_TRUE(bp.parseInto(pkg));
            RehydrateOptions opts{};
            opts.useFramebufferFetch = true;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_NE(glsl.find("layout(location = 0) inout highp vec4 out0;\n"
                                "highp vec4 _fbf0;\n"), std::string::npos) << glsl;
            EXPECT_NE(glsl.find("layout(location = 1) inout mediump vec4 sub1Standalone;\n"),
                    std::string::npos) << glsl;
            EXPECT_NE(glsl.find("layout(location = 2) inout highp uvec4 out2;\n"
                                "highp uvec4 _fbf2;\n"), std::string::npos) << glsl;
            EXPECT_NE(glsl.find("layout(location = 3) out highp vec4 out3Plain;\n"),
                    std::string::npos) << glsl;
            EXPECT_NE(glsl.find("void main() {\n    _fbf0 = out0;\n    _fbf2 = out2;\n"),
                    std::string::npos) << glsl;
            EXPECT_EQ(glsl.find("_fbf1"), std::string::npos) << glsl;
            EXPECT_EQ(glsl.find("_fbf3"), std::string::npos) << glsl;
            EXPECT_NE(glsl.find("out0 = _fbf0 + sub1Standalone;"), std::string::npos) << glsl;
        }

        // Paired FBF snapshot crossing MAX_REHYDRATED_SHADER_SIZE boundary: header (~2 MiB) +
        // body (~2 MiB) fit before snapshot, then `_fbf0 = <longName>;` overflows the 4 MiB cap
        // and must fail cleanly with empty output and full scratch recovery.
        {
            const std::string longOutName(MAX_REHYDRATED_SHADER_SIZE / 2u - 1024u, 'a');
            UirTestBuilder b;
            const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
            const uint16_t subG = addSubpassGlobal(b, imgSub, 0u, "subBig");
            const uint16_t out0 = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                    GF_NONE, longOutName.c_str());
            const uint32_t blk = b.beginBlock();
            b.stmtStoreGlobal(out0);
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u);
            b.exprConst(CONST_IVEC2_0);
            b.endBlock();
            b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ subG, out0 }), 2u,
                    FEAT_USES_SUBPASS);
            const BuiltPackage bp = b.finalize();
            UirPackageView pkg;
            ASSERT_TRUE(bp.parseInto(pkg));
            RehydrateOptions opts{};
            opts.useFramebufferFetch = true;
            TextBuffer out;
            out.assign("sentinel");
            EXPECT_FALSE(filair::rehydrateGlsl(pkg, 0u, opts, out));
            EXPECT_TRUE(out.empty());
            // Verify TLS scratch recovers cleanly after snapshot-cap bailout.
            std::string recovered;
            ASSERT_TRUE(rehydrateGlsl(pkgPaired, 0u, opts, recovered));
            EXPECT_NE(recovered.find("    _fbf0 = outC;\n"), std::string::npos);
        }

        // Control: unlocated fragment output with a DEAD-PRUNED subpass succeeds under FBF.
        {
            UirTestBuilder b;
            const uint16_t scFalse = b.addSpecBool(1u, false);
            const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
            const uint16_t subG = addSubpassGlobal(b, imgSub, 0u, "subDead");
            const uint16_t unlocOut = addUnlocatedOut(b, TYPE_VEC4, "unlocatedOut");
            const uint32_t bThen = b.beginBlock();
            b.stmtStoreGlobal(unlocOut);
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u);
            b.exprConst(CONST_IVEC2_0);
            b.endBlock();
            const uint32_t bElse = b.beginBlock();
            b.stmtStoreGlobal(unlocOut);
            b.exprConst(CONST_VEC4_1);
            b.endBlock();
            const uint32_t bRoot = b.beginBlock();
            b.stmtIfElse(bThen + 1u, bElse + 1u);
            b.exprConst(scFalse);
            b.endBlock();
            const uint32_t e = b.addEntry(1u, 1u, 0u, b.addFunc(bRoot),
                    b.addIfaceSlice({ subG, unlocOut }), 2u, FEAT_USES_SUBPASS);
            b.setEntrySpecConsts(e, { scFalse });
            const BuiltPackage bp = b.finalize();
            UirPackageView pkg;
            ASSERT_TRUE(bp.parseInto(pkg));
            RehydrateOptions opts{};
            opts.specMode = SpecConstMode::FOLD_AND_PRUNE;
            opts.useFramebufferFetch = true;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_EQ(glsl.find("GL_EXT_shader_framebuffer_fetch"), std::string::npos) << glsl;
            EXPECT_NE(glsl.find("out highp vec4 unlocatedOut;\n"), std::string::npos) << glsl;
        }

        // Control: built-in gl_FragDepth output (GF_HAS_BUILTIN, no GF_HAS_LOC) alongside live
        // subpass input succeeds under FBF.
        {
            UirTestBuilder b;
            const uint16_t imgSub = b.addImageType(spv::Dim::SubpassData, TF_IMAGE_SUBPASS, 0u);
            const uint16_t subG = addSubpassGlobal(b, imgSub, 0u, "subDepth");
            const uint16_t out0 = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
                    GF_NONE, "outC");
            const uint16_t depthG = b.addBuiltInGlobal(SGLOB_FRAG_DEPTH, spv::StorageClass::Output,
                    TYPE_FLOAT, spv::BuiltIn::FragDepth);
            const uint32_t blk = b.beginBlock();
            b.stmtStoreGlobal(out0);
            b.exprTexOp(TYPE_VEC4, spv::Op::OpImageRead, 0u, subG, imgSub, 0u);
            b.exprConst(CONST_IVEC2_0);
            b.stmtStoreGlobal(depthG);
            b.exprConst(CONST_F0P5);
            b.endBlock();
            b.addEntry(1u, 1u, 0u, b.addFunc(blk), b.addIfaceSlice({ subG, out0, depthG }), 3u,
                    FEAT_USES_SUBPASS);
            const BuiltPackage bp = b.finalize();
            UirPackageView pkg;
            ASSERT_TRUE(bp.parseInto(pkg));
            RehydrateOptions opts{};
            opts.useFramebufferFetch = true;
            std::string glsl;
            ASSERT_TRUE(rehydrateGlsl(pkg, 0u, opts, glsl));
            EXPECT_NE(glsl.find("layout(location = 0) inout highp vec4 outC;\n"
                                "highp vec4 _fbf0;\n"), std::string::npos) << glsl;
            EXPECT_NE(glsl.find("gl_FragDepth = 0.5;"), std::string::npos) << glsl;
        }
    }

    // 8. Zero warm heap allocations on paired & standalone FBF rehydration.
    {
        RehydrateOptions opts{};
        opts.useFramebufferFetch = true;
        TextBuffer reuseGlsl;
        reuseGlsl.reserve(16384u);
        ASSERT_TRUE(filair::rehydrateGlsl(pkgPaired, 0u, opts, reuseGlsl));
        ASSERT_TRUE(filair::rehydrateGlsl(pkgStandalone, 0u, opts, reuseGlsl));
        const char* const ptrBefore = reuseGlsl.data();

        bool ok = true;
        uint64_t warmAllocs = 0u;
        {
            ScopedAllocTracker tracker;
            ok = ok && filair::rehydrateGlsl(pkgPaired, 0u, opts, reuseGlsl);
            ok = ok && filair::rehydrateGlsl(pkgStandalone, 0u, opts, reuseGlsl);
            warmAllocs = tracker.stop();
        }
        EXPECT_TRUE(ok);
        EXPECT_EQ(warmAllocs, 0u);
        EXPECT_EQ(reuseGlsl.data(), ptrBefore);
    }
}

TEST(FilairTest, OmitVaryingLocationsPreservesAttributesOutputsAndNames) {
    UirTestBuilder b;
    // Entry 0: Mobile VS with vertex attribute @loc=0, varyings @loc=11 and @loc=10 (flat),
    // and gl_Position built-in.
    const uint16_t inPos = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC4, 0u,
            GF_NONE, "mesh_position");
    const uint16_t glPos = b.addBuiltInGlobal(SGLOB_POSITION, spv::StorageClass::Output,
            TYPE_VEC4, spv::BuiltIn::Position);
    const uint16_t outCurr = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 11u,
            GF_NONE, "vertex_motionCurrClip");
    const uint16_t outInst = b.addIoGlobal(spv::StorageClass::Output, TYPE_INT, 10u,
            GF_FLAT, "instance_index");

    const uint32_t vsBlk = b.beginBlock();
    b.stmtStoreGlobal(glPos);
    b.exprLoadGlobal(inPos);
    b.stmtStoreGlobal(outCurr);
    b.exprLoadGlobal(inPos);
    b.stmtStoreGlobal(outInst);
    b.exprConst(CONST_I1);
    b.endBlock();

    b.addEntry(1u, 0u, 0u, b.addFunc(vsBlk),
            b.addIfaceSlice({ inPos, glPos, outCurr, outInst }), 4u);

    // Entry 1: Mobile FS with varyings @loc=11 and @loc=10 (flat), and color output @loc=0.
    const uint16_t inCurr = b.addIoGlobal(spv::StorageClass::Input, TYPE_VEC4, 11u,
            GF_NONE, "vertex_motionCurrClip");
    const uint16_t inInst = b.addIoGlobal(spv::StorageClass::Input, TYPE_INT, 10u,
            GF_FLAT, "instance_index");
    const uint16_t outMv = b.addIoGlobal(spv::StorageClass::Output, TYPE_VEC4, 0u,
            GF_NONE, "outMotionVector");

    const uint32_t fsBlk = b.beginBlock();
    b.stmtStoreGlobal(outMv);
    b.exprBinary(BOP_FADD);
    b.exprLoadGlobal(inCurr);
    b.exprConstruct(TYPE_VEC4, 4u);
    b.exprUnary(UOP_CONV_S_TO_F, PrecisionClass::High32, TYPE_FLOAT);
    b.exprLoadGlobal(inInst);
    b.exprConst(CONST_F0);
    b.exprConst(CONST_F0);
    b.exprConst(CONST_F0);
    b.endBlock();

    b.addEntry(1u, 1u, 0u, b.addFunc(fsBlk),
            b.addIfaceSlice({ inCurr, inInst, outMv }), 3u);

    const BuiltPackage bp = b.finalize();
    UirPackageView pkg;
    ASSERT_TRUE(bp.parseInto(pkg));

    for (bool const isDesktop : { true, false }) {
        SCOPED_TRACE(isDesktop ? "Desktop GL 4.3" : "Mobile GLES 3.1");
        const char* const expectedVer = isDesktop ? "#version 430\n" : "#version 310 es\n";
        const int glslangDefVer = isDesktop ? 110 : 100;

        RehydrateOptions optsWithLoc{};
        optsWithLoc.forceDesktopGlsl = isDesktop;
        optsWithLoc.es310 = true;
        optsWithLoc.omitVaryingLocations = false;

        RehydrateOptions optsNoLoc = optsWithLoc;
        optsNoLoc.omitVaryingLocations = true;

        std::string vsWithLoc, fsWithLoc, vsNoLoc, fsNoLoc;
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, optsWithLoc, vsWithLoc));
        ASSERT_TRUE(rehydrateGlsl(pkg, 1u, optsWithLoc, fsWithLoc));
        ASSERT_TRUE(rehydrateGlsl(pkg, 0u, optsNoLoc, vsNoLoc));
        ASSERT_TRUE(rehydrateGlsl(pkg, 1u, optsNoLoc, fsNoLoc));

        EXPECT_EQ(vsWithLoc.find(expectedVer), 0u) << vsWithLoc;
        EXPECT_EQ(fsWithLoc.find(expectedVer), 0u) << fsWithLoc;
        EXPECT_EQ(vsNoLoc.find(expectedVer), 0u) << vsNoLoc;
        EXPECT_EQ(fsNoLoc.find(expectedVer), 0u) << fsNoLoc;

        const std::string prec = isDesktop ? "" : "highp ";

        // Default (omitVaryingLocations = false): attributes, varyings, and outputs have locations.
        EXPECT_NE(vsWithLoc.find("layout(location = 0) in " + prec + "vec4 mesh_position;\n"),
                std::string::npos) << vsWithLoc;
        EXPECT_NE(vsWithLoc.find(
                "layout(location = 11) out " + prec + "vec4 vertex_motionCurrClip;\n"),
                std::string::npos) << vsWithLoc;
        EXPECT_NE(vsWithLoc.find(
                "layout(location = 10) flat out " + prec + "int instance_index;\n"),
                std::string::npos) << vsWithLoc;
        EXPECT_NE(fsWithLoc.find(
                "layout(location = 11) in " + prec + "vec4 vertex_motionCurrClip;\n"),
                std::string::npos) << fsWithLoc;
        EXPECT_NE(fsWithLoc.find(
                "layout(location = 10) flat in " + prec + "int instance_index;\n"),
                std::string::npos) << fsWithLoc;
        EXPECT_NE(fsWithLoc.find("layout(location = 0) out " + prec + "vec4 outMotionVector;\n"),
                std::string::npos) << fsWithLoc;

        // With omitVaryingLocations = true: VS attributes and FS color outputs KEEP locations,
        // while inter-stage varyings OMIT layout(location = ...) and keep exact ABI names.
        EXPECT_NE(vsNoLoc.find("layout(location = 0) in " + prec + "vec4 mesh_position;\n"),
                std::string::npos) << vsNoLoc;
        EXPECT_EQ(vsNoLoc.find("layout(location = 11)"), std::string::npos) << vsNoLoc;
        EXPECT_EQ(vsNoLoc.find("layout(location = 10)"), std::string::npos) << vsNoLoc;
        EXPECT_NE(vsNoLoc.find("\nout " + prec + "vec4 vertex_motionCurrClip;\n"),
                std::string::npos) << vsNoLoc;
        EXPECT_NE(vsNoLoc.find("\nflat out " + prec + "int instance_index;\n"),
                std::string::npos) << vsNoLoc;

        EXPECT_EQ(fsNoLoc.find("layout(location = 11)"), std::string::npos) << fsNoLoc;
        EXPECT_EQ(fsNoLoc.find("layout(location = 10)"), std::string::npos) << fsNoLoc;
        EXPECT_NE(fsNoLoc.find("\nin " + prec + "vec4 vertex_motionCurrClip;\n"),
                std::string::npos) << fsNoLoc;
        EXPECT_NE(fsNoLoc.find("\nflat in " + prec + "int instance_index;\n"),
                std::string::npos) << fsNoLoc;
        EXPECT_NE(fsNoLoc.find("layout(location = 0) out " + prec + "vec4 outMotionVector;\n"),
                std::string::npos) << fsNoLoc;

#if defined(FILAIR_HAS_GLSLANG)
        EXPECT_TRUE(compileGlslWithGlslang(EShLangVertex, vsWithLoc, glslangDefVer));
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, fsWithLoc, glslangDefVer));
        EXPECT_TRUE(compileGlslWithGlslang(EShLangVertex, vsNoLoc, glslangDefVer));
        EXPECT_TRUE(compileGlslWithGlslang(EShLangFragment, fsNoLoc, glslangDefVer));

        // Link mixed stage pair against un-located legacy companion shader in glslang.
        auto linkPair = [&](const std::string& vsSrc, const std::string& fsSrc) -> bool {
            glslang::TProgram prog;
            glslang::TShader vs(EShLangVertex);
            glslang::TShader fs(EShLangFragment);
            struct PoolCleaner {
                glslang::TPoolAllocator* prev = &glslang::GetThreadPoolAllocator();
                ~PoolCleaner() {
                    glslang::GetThreadPoolAllocator().pop();
                    glslang::SetThreadPoolAllocator(prev);
                }
            } cleaner;
            const char* vPtr = vsSrc.c_str();
            const char* fPtr = fsSrc.c_str();
            vs.setStrings(&vPtr, 1);
            fs.setStrings(&fPtr, 1);
            if (!vs.parse(&kGlslangDefaultResource, glslangDefVer, false, EShMsgDefault) ||
                    !fs.parse(&kGlslangDefaultResource, glslangDefVer, false, EShMsgDefault)) {
                return false;
            }
            prog.addShader(&vs);
            prog.addShader(&fs);
            return prog.link(EShMsgDefault);
        };
        const std::string legacyUnlocatedVs = std::string(expectedVer) +
                "layout(location = 0) in highp vec4 mesh_position;\n"
                "out highp vec4 vertex_motionCurrClip;\n"
                "flat out highp int instance_index;\n"
                "void main() {\n"
                "    gl_Position = mesh_position;\n"
                "    vertex_motionCurrClip = mesh_position;\n"
                "    instance_index = 1;\n"
                "}\n";
        const std::string legacyUnlocatedFs = std::string(expectedVer) +
                (isDesktop ? "" : "precision mediump float;\nprecision mediump int;\n") +
                "in highp vec4 vertex_motionCurrClip;\n"
                "flat in highp int instance_index;\n"
                "layout(location = 0) out highp vec4 outMotionVector;\n"
                "void main() {\n"
                "    outMotionVector = vertex_motionCurrClip + "
                "vec4(float(instance_index), 0.0, 0.0, 0.0);\n"
                "}\n";
        EXPECT_TRUE(linkPair(legacyUnlocatedVs, fsNoLoc));
        EXPECT_TRUE(linkPair(vsNoLoc, legacyUnlocatedFs));
#endif
    }

    // Zero warm heap allocations with omitVaryingLocations = true.
    {
        RehydrateOptions opts{};
        opts.es310 = true;
        opts.omitVaryingLocations = true;
        TextBuffer reuseGlsl;
        reuseGlsl.reserve(16384u);
        ASSERT_TRUE(filair::rehydrateGlsl(pkg, 0u, opts, reuseGlsl));
        ASSERT_TRUE(filair::rehydrateGlsl(pkg, 1u, opts, reuseGlsl));
        opts.forceDesktopGlsl = true;
        ASSERT_TRUE(filair::rehydrateGlsl(pkg, 0u, opts, reuseGlsl));
        ASSERT_TRUE(filair::rehydrateGlsl(pkg, 1u, opts, reuseGlsl));
        const char* const ptrBefore = reuseGlsl.data();

        bool ok = true;
        uint64_t warmAllocs = 0u;
        {
            ScopedAllocTracker tracker;
            opts.forceDesktopGlsl = false;
            ok = ok && filair::rehydrateGlsl(pkg, 0u, opts, reuseGlsl);
            ok = ok && filair::rehydrateGlsl(pkg, 1u, opts, reuseGlsl);
            opts.forceDesktopGlsl = true;
            ok = ok && filair::rehydrateGlsl(pkg, 0u, opts, reuseGlsl);
            ok = ok && filair::rehydrateGlsl(pkg, 1u, opts, reuseGlsl);
            warmAllocs = tracker.stop();
        }
        EXPECT_TRUE(ok);
        EXPECT_EQ(warmAllocs, 0u);
        EXPECT_EQ(reuseGlsl.data(), ptrBefore);
    }
}

#endif // FILAIR_ENABLE_GLSL

} // namespace

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
#if defined(FILAIR_HAS_GLSLANG)
    struct GlslangProcessGuard {
        GlslangProcessGuard() { glslang::InitializeProcess(); }
        ~GlslangProcessGuard() { glslang::FinalizeProcess(); }
    } glslangGuard;
#endif
    const int rv = RUN_ALL_TESTS();
    if (::testing::UnitTest::GetInstance()->test_to_run_count() == 0) {
        return 1;
    }
    return rv;
}
