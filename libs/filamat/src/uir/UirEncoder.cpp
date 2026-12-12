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

#include "UirEncoder.h"

#include "CalleeMergeReturnPass.h"
#include "DualPrecisionPass.h"
#include "ExternalSamplerCloner.h"
#include "SharedIdDictionary.h"

#include "../GLSLPostProcessor.h"
#include "../PushConstantDefinitions.h"
#include "../shaders/CodeGenerator.h"
#include "../shaders/MaterialInfo.h"
#include "../SpirvFixup.h"

#include <private/filament/EngineEnums.h>
#include <private/filament/SamplerInterfaceBlock.h>
#include <private/filament/SubpassInfo.h>
#include <private/filament/Variant.h>

#include <filamat/MaterialBuilder.h>

#include <backend/DriverEnums.h>

#include <filair/EncoderHelpers.h>
#include <filair/Format.h>
#include <filair/Reader.h>

#include <utils/CString.h>

#include <source/opcode.h>
#include <source/operand.h>
#include <source/opt/aggressive_dead_code_elim_pass.h>
#include <source/opt/basic_block.h>
#include <source/opt/block_merge_pass.h>
#include <source/opt/build_module.h>
#include <source/opt/ccp_pass.h>
#include <source/opt/cfg.h>
#include <source/opt/cfg_cleanup_pass.h>
#include <source/opt/combine_access_chains.h>
#include <source/opt/compact_ids_pass.h>
#include <source/opt/copy_prop_arrays.h>
#include <source/opt/dead_branch_elim_pass.h>
#include <source/opt/dead_insert_elim_pass.h>
#include <source/opt/def_use_manager.h>
#include <source/opt/eliminate_dead_functions_pass.h>
#include <source/opt/flatten_decoration_pass.h>
#include <source/opt/function.h>
#include <source/opt/if_conversion.h>
#include <source/opt/inline_exhaustive_pass.h>
#include <source/opt/instruction.h>
#include <source/opt/ir_context.h>
#include <source/opt/local_access_chain_convert_pass.h>
#include <source/opt/local_single_block_elim_pass.h>
#include <source/opt/local_single_store_elim_pass.h>
#include <source/opt/merge_return_pass.h>
#include <source/opt/module.h>
#include <source/opt/pass.h>
#include <source/opt/pass_manager.h>
#include <source/opt/private_to_local_pass.h>
#include <source/opt/reduce_load_size.h>
#include <source/opt/redundancy_elimination.h>
#include <source/opt/reflect.h>
#include <source/opt/scalar_replacement_pass.h>
#include <source/opt/ssa_rewrite_pass.h>
#include <source/opt/strip_debug_info_pass.h>
#include <source/opt/vector_dce.h>
#include <source/opt/wrap_opkill.h>
#include <spirv-tools/libspirv.h>
#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp11>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

static_assert(std::is_same_v<filamat::uir::DescriptorInfo, filamat::DescriptorInfo>);
static_assert(std::is_same_v<filamat::uir::DescriptorSetInfo, filamat::DescriptorSetInfo>);
static_assert(std::is_same_v<filamat::uir::DescriptorSets, filamat::DescriptorSets>);

namespace filamat::uir {
namespace {

using namespace filair;

using spvtools::MessageConsumer;
using spvtools::SpirvTools;
using spvtools::opt::BasicBlock;
using spvtools::opt::Function;
using spvtools::opt::IRContext;
using spvtools::opt::Instruction;
using spvtools::opt::Module;
using spvtools::opt::Operand;
using spvtools::opt::Pass;
using spvtools::opt::PassManager;
using spvtools::opt::analysis::DefUseManager;

constexpr uint32_t kSpirvMagic = 0x07230203u;
constexpr size_t kSpirvHeaderWords = 5u;
constexpr uint32_t kFnv1aOffset = 2166136261u;
constexpr uint32_t kFnv1aPrime = 16777619u;

constexpr uint32_t kMaxTypeNesting = 32u;
constexpr uint32_t kMaxConstDepth = 32u;
constexpr uint32_t kMaxTotalStructFieldRefs = 131072u;
constexpr uint32_t kMaxTotalConstChildRefs = 262144u;
constexpr uint32_t kMaxTotalFuncParamRefs = 131072u;
constexpr size_t kMaxTotalLocalVars = 0x1FFFFFFEu;
constexpr uint32_t kMaxCallDepth = 64u;
constexpr uint32_t kMaxReachableFuncs = 4096u;
constexpr uint32_t kMaxFuncParams = 255u;
constexpr uint32_t kMaxVerifyExprOps = 2u * 1024u * 1024u;
constexpr uint32_t kMaxFoldDepth = 64u;
constexpr uint32_t kMaxFoldIterations = 64u;
constexpr uint32_t kMaxPointerUnwrapDepth = 128u;
constexpr uint32_t kMaxAccessChainIndices = 128u;
constexpr uint32_t kMaxExtractInsertIndices = 8u;
constexpr uint32_t kMaxSwitchCasesPerSwitch = 32766u;
constexpr uint32_t kMaxCumulativeSwitchCases = 65536u;
constexpr uint32_t kMaxBlockDepth = 64u;
constexpr uint32_t kMaxBlockVisits = 65536u;
constexpr uint32_t kMaxStmtVisits = 262144u;
constexpr uint32_t kMaxInferWork = 1048576u;
constexpr size_t kMaxInferBytes = 8u * 1024u * 1024u;
constexpr uint32_t kMaxFoldExprDepth = 128u;
constexpr uint32_t kMaxEmitExprDepth = 256u;
constexpr uint32_t kMaxDryRunPasses = 8u;
constexpr uint32_t kMaxMslProfiles = 16u;
constexpr uint32_t kMaxMslDescriptorSets = 4u;
constexpr uint32_t kMaxDynamicOffsetSlots = 3u;
constexpr uint32_t kValidGlobalStorageClassMask = 0x1E7Fu;
constexpr uint8_t kMslComputeStageBit = 0x10u;

constexpr uint32_t kLoopFlagPureStores = 1u << 0;
constexpr uint32_t kLoopFlagBodyHasContinue = 1u << 1;

constexpr char kClipSpaceSentinelName[] = "filament_uirClipSpaceFixup";
constexpr char kClipSpaceSentinelPrefix[] = "filament_uirClipSpaceFixup(";
constexpr char kClipDistanceVarName[] = "filament_gl_ClipDistance";

constexpr uint32_t kScalarElemKindMask =
        (1u << uint32_t(TypeKind::Bool)) |
        (1u << uint32_t(TypeKind::Int)) |
        (1u << uint32_t(TypeKind::UInt)) |
        (1u << uint32_t(TypeKind::Float));
constexpr uint32_t kNumScalarKindMask =
        (1u << uint32_t(TypeKind::Int)) |
        (1u << uint32_t(TypeKind::UInt)) |
        (1u << uint32_t(TypeKind::Float));
constexpr uint32_t kCompositeKindMask =
        (1u << uint32_t(TypeKind::Vector)) |
        (1u << uint32_t(TypeKind::Matrix)) |
        (1u << uint32_t(TypeKind::Array)) |
        (1u << uint32_t(TypeKind::Struct));
constexpr uint32_t kNullValidKindMask = kScalarElemKindMask | kCompositeKindMask;
constexpr uint32_t kNonValueTypeKindMask =
        (1u << uint32_t(TypeKind::Pointer)) |
        (1u << uint32_t(TypeKind::Image)) |
        (1u << uint32_t(TypeKind::Sampler)) |
        (1u << uint32_t(TypeKind::SampledImage)) |
        (1u << uint32_t(TypeKind::RuntimeArray));
constexpr uint32_t kNonValueOrVoidTypeKindMask =
        kNonValueTypeKindMask | (1u << uint32_t(TypeKind::Void));

inline bool isHalfPrec(PrecisionClass pc) noexcept {
    return pc == PrecisionClass::RelaxedHalf16 || pc == PrecisionClass::Explicit16;
}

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

inline constexpr bool isAnonymousGlobalStorageClass(spv::StorageClass sc) noexcept {
    return sc == spv::StorageClass::Private ||
            sc == spv::StorageClass::Workgroup ||
            sc == spv::StorageClass::CrossWorkgroup;
}

inline uint32_t saturatingAddU32(uint32_t a, uint32_t b) noexcept {
    const uint32_t maxVal = std::numeric_limits<uint32_t>::max();
    return (b > maxVal - a) ? maxVal : (a + b);
}

void accumulateStageBStats(DualPrecisionStats& dst, const DualPrecisionStats& src) noexcept {
    dst.totalInstCount = saturatingAddU32(dst.totalInstCount, src.totalInstCount);
    dst.halfOpCountAll = saturatingAddU32(dst.halfOpCountAll, src.halfOpCountAll);
    dst.halfOpCountNoFConvert =
            saturatingAddU32(dst.halfOpCountNoFConvert, src.halfOpCountNoFConvert);
    dst.float32OpCount = saturatingAddU32(dst.float32OpCount, src.float32OpCount);
    dst.explicit16OpCount = saturatingAddU32(dst.explicit16OpCount, src.explicit16OpCount);
    dst.promotedUnpackHalf2x16Count = saturatingAddU32(
            dst.promotedUnpackHalf2x16Count, src.promotedUnpackHalf2x16Count);
    dst.relaxedFConvertCount =
            saturatingAddU32(dst.relaxedFConvertCount, src.relaxedFConvertCount);
    dst.relaxedFConvertToCopyCount = saturatingAddU32(
            dst.relaxedFConvertToCopyCount, src.relaxedFConvertToCopyCount);
    dst.halfCompareCount = saturatingAddU32(dst.halfCompareCount, src.halfCompareCount);
    dst.zeroUserClosureSkippedCount = saturatingAddU32(
            dst.zeroUserClosureSkippedCount, src.zeroUserClosureSkippedCount);
    dst.unsafeHalfConstCount =
            saturatingAddU32(dst.unsafeHalfConstCount, src.unsafeHalfConstCount);
    dst.demotedUnsafeConstOpCount = saturatingAddU32(
            dst.demotedUnsafeConstOpCount, src.demotedUnsafeConstOpCount);
}

std::string formatHexByte(uint8_t v) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string s = "0x";
    s.push_back(kHex[(v >> 4u) & 0xFu]);
    s.push_back(kHex[v & 0xFu]);
    return s;
}

std::string formatEntryPrefix(uint8_t model, uint8_t variant, uint8_t stage) {
    const char* modelStr = (model == uint8_t(filament::backend::ShaderModel::MOBILE)) ? "mobile"
            : (model == uint8_t(filament::backend::ShaderModel::DESKTOP)) ? "desktop" : "unknown";
    const char* stageStr = (stage == uint8_t(filament::backend::ShaderStage::VERTEX)) ? "vertex"
            : (stage == uint8_t(filament::backend::ShaderStage::FRAGMENT)) ? "fragment"
            : (stage == uint8_t(filament::backend::ShaderStage::COMPUTE)) ? "compute" : "unknown";
    return "entry(model=" + std::string(modelStr) + "(" + std::to_string(model) +
            "), variant=" + formatHexByte(variant) +
            ", stage=" + std::string(stageStr) + "(" + std::to_string(stage) + "))";
}

std::string formatEntryPrefix(const InputEntry& e) {
    return formatEntryPrefix(uint8_t(e.model), uint8_t(e.variant.key), uint8_t(e.stage));
}

std::string formatSpvOp(spv::Op op) {
    const char* nm = spvOpcodeString(op);
    if (nm && nm[0] != '\0') {
        return std::string("Op") + nm + "(" + std::to_string(uint32_t(op)) + ")";
    }
    return "Op#" + std::to_string(uint32_t(op));
}

std::string formatEntryOpId(const std::string& prefix, spv::Op op, uint32_t id,
        const std::string& detail) {
    return "UirEncoder: " + prefix + " [" + formatSpvOp(op) + " id=%" +
            std::to_string(id) + "]: " + detail;
}

uint32_t fnv1aBytes(uint32_t h, const void* data, size_t len) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0u; i < len; ++i) {
        h ^= uint32_t(p[i]);
        h *= kFnv1aPrime;
    }
    return h;
}

uint32_t fnv1aU8(uint32_t h, uint8_t v) noexcept {
    h ^= uint32_t(v);
    h *= kFnv1aPrime;
    return h;
}

uint32_t fnv1aU16(uint32_t h, uint16_t v) noexcept {
    const uint8_t b[2] = { uint8_t(v & 0xFFu), uint8_t((v >> 8u) & 0xFFu) };
    return fnv1aBytes(h, b, 2u);
}

uint32_t fnv1aU32(uint32_t h, uint32_t v) noexcept {
    const uint8_t b[4] = {
        uint8_t(v & 0xFFu),
        uint8_t((v >> 8u) & 0xFFu),
        uint8_t((v >> 16u) & 0xFFu),
        uint8_t((v >> 24u) & 0xFFu),
    };
    return fnv1aBytes(h, b, 4u);
}

uint32_t readLebChecked(const uint8_t*& p, const uint8_t* end, bool& failed,
        bool isSigned) noexcept {
    uint32_t res = 0u;
    unsigned shift = 0u;
    for (uint32_t n = 0u; n < 5u && p < end; ++n) {
        const uint8_t b = *p++;
        res |= uint32_t(b & 0x7Fu) << shift;
        shift += 7u;
        if ((b & 0x80u) == 0u) {
            if (isSigned && shift < 32u && (b & 0x40u) != 0u) {
                res |= (~0u << shift);
            }
            return res;
        }
    }
    failed = true;
    return 0u;
}

uint32_t readUlebChecked(const uint8_t*& p, const uint8_t* end, bool& failed) noexcept {
    return readLebChecked(p, end, failed, false);
}

int32_t readSlebChecked(const uint8_t*& p, const uint8_t* end, bool& failed) noexcept {
    return int32_t(readLebChecked(p, end, failed, true));
}

bool isMetaInstruction(const Instruction* inst) noexcept {
    if (!inst) {
        return true;
    }
    const spv::Op op = inst->opcode();
    return spvtools::opt::IsAnnotationInst(op) ||
            spvtools::opt::IsDebug1Inst(op) ||
            spvtools::opt::IsDebug2Inst(op) ||
            spvtools::opt::IsDebug3Inst(op) ||
            spvtools::opt::IsOpLineInst(op);
}

bool hasSingleWordOperand(const Instruction& inst, uint32_t idx) noexcept {
    return idx < inst.NumInOperands() && inst.GetInOperand(idx).words.size() == 1u;
}

// Strict RFC 3629 UTF-8 validation (rejects overlongs, UTF-16 surrogates, and > U+10FFFF).
bool isValidUtf8(const std::string& s) noexcept {
    const size_t n = s.size();
    size_t i = 0u;
    while (i < n) {
        const uint8_t b0 = static_cast<uint8_t>(s[i]);
        if (b0 <= 0x7Fu) {
            ++i;
        } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1u >= n) {
                return false;
            }
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1u]);
            if (b1 < 0x80u || b1 > 0xBFu) {
                return false;
            }
            i += 2u;
        } else if (b0 == 0xE0u) {
            if (i + 2u >= n) {
                return false;
            }
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1u]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2u]);
            if (b1 < 0xA0u || b1 > 0xBFu || b2 < 0x80u || b2 > 0xBFu) {
                return false;
            }
            i += 3u;
        } else if ((b0 >= 0xE1u && b0 <= 0xECu) || (b0 >= 0xEEu && b0 <= 0xEFu)) {
            if (i + 2u >= n) {
                return false;
            }
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1u]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2u]);
            if (b1 < 0x80u || b1 > 0xBFu || b2 < 0x80u || b2 > 0xBFu) {
                return false;
            }
            i += 3u;
        } else if (b0 == 0xEDu) {
            if (i + 2u >= n) {
                return false;
            }
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1u]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2u]);
            if (b1 < 0x80u || b1 > 0x9Fu || b2 < 0x80u || b2 > 0xBFu) {
                return false;
            }
            i += 3u;
        } else if (b0 == 0xF0u) {
            if (i + 3u >= n) {
                return false;
            }
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1u]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2u]);
            const uint8_t b3 = static_cast<uint8_t>(s[i + 3u]);
            if (b1 < 0x90u || b1 > 0xBFu || b2 < 0x80u || b2 > 0xBFu ||
                    b3 < 0x80u || b3 > 0xBFu) {
                return false;
            }
            i += 4u;
        } else if (b0 >= 0xF1u && b0 <= 0xF3u) {
            if (i + 3u >= n) {
                return false;
            }
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1u]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2u]);
            const uint8_t b3 = static_cast<uint8_t>(s[i + 3u]);
            if (b1 < 0x80u || b1 > 0xBFu || b2 < 0x80u || b2 > 0xBFu ||
                    b3 < 0x80u || b3 > 0xBFu) {
                return false;
            }
            i += 4u;
        } else if (b0 == 0xF4u) {
            if (i + 3u >= n) {
                return false;
            }
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1u]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2u]);
            const uint8_t b3 = static_cast<uint8_t>(s[i + 3u]);
            if (b1 < 0x80u || b1 > 0x8Fu || b2 < 0x80u || b2 > 0xBFu ||
                    b3 < 0x80u || b3 > 0xBFu) {
                return false;
            }
            i += 4u;
        } else {
            return false;
        }
    }
    return true;
}

// Safely decodes a SPIR-V SPV_OPERAND_TYPE_LITERAL_STRING operand without calling AsString() on
// malformed/unterminated words. Rejects embedded NUL bytes and invalid RFC 3629 UTF-8.
bool extractLiteralString(const Instruction& inst, uint32_t opndIdx, std::string& out) {
    out.clear();
    if (opndIdx >= inst.NumInOperands()) {
        return false;
    }
    const Operand& opnd = inst.GetInOperand(opndIdx);
    if (opnd.type != SPV_OPERAND_TYPE_LITERAL_STRING || opnd.words.empty()) {
        return false;
    }
    bool foundNul = false;
    const size_t totalBytes = opnd.words.size() * 4u;
    out.reserve(totalBytes);
    for (uint32_t w : opnd.words) {
        for (uint32_t byteIdx = 0u; byteIdx < 4u; ++byteIdx) {
            const uint8_t ch = uint8_t((w >> (byteIdx * 8u)) & 0xFFu);
            if (!foundNul) {
                if (ch == 0u) {
                    foundNul = true;
                } else {
                    out.push_back(static_cast<char>(ch));
                }
            } else if (ch != 0u) {
                out.clear();
                return false;
            }
        }
    }
    if (!foundNul) {
        out.clear();
        return false;
    }
    // SPIR-V requires the string to occupy the minimal number of 32-bit words.
    const size_t expectedWords = (out.size() + 4u) / 4u;
    if (opnd.words.size() != expectedWords || !isValidUtf8(out)) {
        out.clear();
        return false;
    }
    return true;
}

std::vector<uint32_t> packLiteralStringWords(const char* str) {
    const size_t len = std::strlen(str);
    const size_t wordCount = (len + 4u) / 4u;
    std::vector<uint32_t> words(wordCount, 0u);
    for (size_t i = 0u; i < len; ++i) {
        words[i / 4u] |= uint32_t(static_cast<unsigned char>(str[i])) << ((i % 4u) * 8u);
    }
    return words;
}

bool containsEmbeddedNul(const std::string& s) noexcept {
    return s.find('\0') != std::string::npos;
}

MessageConsumer makeDiagnosticConsumer(std::string& sink) {
    return [&sink](spv_message_level_t level, const char*, const spv_position_t& pos,
            const char* message) {
        if (level == SPV_MSG_FATAL || level == SPV_MSG_INTERNAL_ERROR ||
                level == SPV_MSG_ERROR) {
            if (!sink.empty()) {
                sink += "; ";
            }
            if (pos.index != 0u || pos.line != 0u) {
                sink += "[word=" + std::to_string(pos.index) + "] ";
            }
            sink += (message ? message : "unknown SPIR-V error");
        }
    };
}

// Identifies SPIR-V opcodes corresponding to reserved irVersion = 1 compute IrOps 34..40.
bool isReservedComputeOp(spv::Op op, const char*& outIrOpName) noexcept {
    if (op == spv::Op::OpImageWrite) {
        outIrOpName = "StmtImageStore(34)";
        return true;
    }
    if (op == spv::Op::OpControlBarrier) {
        outIrOpName = "StmtControlBarrier(35)";
        return true;
    }
    if (op == spv::Op::OpMemoryBarrier || op == spv::Op::OpMemoryNamedBarrier) {
        outIrOpName = "StmtMemoryBarrier(36)";
        return true;
    }
    if (spvOpcodeIsAtomicOp(op)) {
        outIrOpName = "ExprAtomicChainGlobal(37)/ExprAtomicImage(38)";
        return true;
    }
    if (op == spv::Op::OpArrayLength) {
        outIrOpName = "ExprArrayLength(39)";
        return true;
    }
    if (spvOpcodeIsNonUniformGroupOperation(op)) {
        outIrOpName = "ExprSubgroupOp(40)";
        return true;
    }
    const uint32_t raw = uint32_t(op);
    if ((raw >= 259u && raw <= 271u) ||
            (raw >= 285u && raw <= 288u) ||
            (raw >= 333u && raw <= 366u) ||
            raw == 4421u || raw == 4422u ||
            (raw >= 4428u && raw <= 4432u) ||
            (raw >= 5000u && raw <= 5007u) ||
            raw == 5110u || raw == 5111u ||
            raw == 5296u ||
            (raw >= 6401u && raw <= 6408u)) {
        outIrOpName = "ExprSubgroupOp(40)";
        return true;
    }
    const char* name = spvOpcodeString(op);
    if (name && op != spv::Op::OpGroupDecorate && op != spv::Op::OpGroupMemberDecorate) {
        if (std::strncmp(name, "Group", 5u) == 0 || std::strncmp(name, "Subgroup", 8u) == 0) {
            outIrOpName = "ExprSubgroupOp(40)";
            return true;
        }
    }
    return false;
}

bool validateMemoryAccessOperands(const Instruction& inst, uint32_t maskOpndIdx,
        std::string& outDetail) {
    if (inst.NumInOperands() <= maskOpndIdx) {
        return true;
    }
    if (!hasSingleWordOperand(inst, maskOpndIdx)) {
        outDetail = "malformed memory access operand mask";
        return false;
    }
    const uint32_t mask = inst.GetSingleWordInOperand(maskOpndIdx);
    const uint32_t allowedHintBits = uint32_t(spv::MemoryAccessMask::Aligned) |
            uint32_t(spv::MemoryAccessMask::Nontemporal);
    if ((mask & ~allowedHintBits) != 0u) {
        outDetail = "unsupported MemoryAccessMask bits (" + std::to_string(mask) +
                "); volatile and memory-model qualifiers are not supported";
        return false;
    }
    const uint32_t expectedWords = maskOpndIdx + 1u +
            (((mask & uint32_t(spv::MemoryAccessMask::Aligned)) != 0u) ? 1u : 0u);
    if (inst.NumInOperands() != expectedWords) {
        outDetail = "unexpected MemoryAccess operand word count";
        return false;
    }
    return true;
}

bool isFloatComparisonOp(spv::Op op) noexcept {
    switch (op) {
        case spv::Op::OpFOrdEqual:
        case spv::Op::OpFUnordEqual:
        case spv::Op::OpFOrdNotEqual:
        case spv::Op::OpFUnordNotEqual:
        case spv::Op::OpFOrdLessThan:
        case spv::Op::OpFUnordLessThan:
        case spv::Op::OpFOrdGreaterThan:
        case spv::Op::OpFUnordGreaterThan:
        case spv::Op::OpFOrdLessThanEqual:
        case spv::Op::OpFUnordLessThanEqual:
        case spv::Op::OpFOrdGreaterThanEqual:
        case spv::Op::OpFUnordGreaterThanEqual:
            return true;
        default:
            return false;
    }
}

uint32_t unwrapCopyObject(DefUseManager* defUse, uint32_t id, bool& outOverflow) noexcept {
    outOverflow = false;
    for (uint32_t depth = 0u; depth < kMaxPointerUnwrapDepth; ++depth) {
        Instruction* d = defUse->GetDef(id);
        if (!d || d->opcode() != spv::Op::OpCopyObject) {
            return id;
        }
        if (!hasSingleWordOperand(*d, 0u)) {
            outOverflow = true;
            return 0u;
        }
        const uint32_t next = d->GetSingleWordInOperand(0u);
        if (next == id) {
            outOverflow = true;
            return 0u;
        }
        id = next;
    }
    outOverflow = true;
    return 0u;
}

// ============================================================================
// Stage A: ClipDistance Guard, ABI Name Harvest, Sentinel Tracking, & spirv-opt
// ============================================================================

void collectClipDistanceLocationVars(const Module& mod, std::set<uint32_t>& outVarIds) {
    outVarIds.clear();
    std::unordered_set<uint32_t> modVarIds;
    for (const Instruction& tv : mod.types_values()) {
        if (tv.opcode() == spv::Op::OpVariable && tv.result_id() != 0u &&
                hasSingleWordOperand(tv, 0u) &&
                spv::StorageClass(tv.GetSingleWordInOperand(0u)) !=
                        spv::StorageClass::Function) {
            modVarIds.insert(tv.result_id());
        }
    }
    std::unordered_set<uint32_t> clipVarIds;
    std::string nm;
    for (const Instruction& d : mod.debugs2()) {
        if (d.opcode() == spv::Op::OpName && hasSingleWordOperand(d, 0u) &&
                extractLiteralString(d, 1u, nm) && nm == kClipDistanceVarName) {
            const uint32_t target = d.GetSingleWordInOperand(0u);
            if (modVarIds.count(target) != 0u) {
                clipVarIds.insert(target);
            }
        }
    }
    if (clipVarIds.empty()) {
        return;
    }
    std::unordered_set<uint32_t> locationGroups;
    for (const Instruction& ann : mod.annotations()) {
        if (ann.opcode() == spv::Op::OpDecorate && ann.NumInOperands() >= 2u &&
                hasSingleWordOperand(ann, 0u) && hasSingleWordOperand(ann, 1u) &&
                spv::Decoration(ann.GetSingleWordInOperand(1u)) == spv::Decoration::Location) {
            const uint32_t target = ann.GetSingleWordInOperand(0u);
            if (clipVarIds.count(target) != 0u) {
                outVarIds.insert(target);
            } else {
                locationGroups.insert(target);
            }
        }
    }
    if (!locationGroups.empty()) {
        for (const Instruction& ann : mod.annotations()) {
            if (ann.opcode() == spv::Op::OpGroupDecorate && ann.NumInOperands() >= 2u &&
                    hasSingleWordOperand(ann, 0u) &&
                    locationGroups.count(ann.GetSingleWordInOperand(0u)) != 0u) {
                for (uint32_t k = 1u; k < ann.NumInOperands(); ++k) {
                    if (hasSingleWordOperand(ann, k)) {
                        const uint32_t target = ann.GetSingleWordInOperand(k);
                        if (clipVarIds.count(target) != 0u) {
                            outVarIds.insert(target);
                        }
                    }
                }
            }
        }
    }
}

bool needsClipDistanceFixup(const Module& mod) {
    std::set<uint32_t> vars;
    collectClipDistanceLocationVars(mod, vars);
    return !vars.empty();
}

bool applyClipDistanceFixupIfNeeded(const InputEntry& entry, const std::string& prefix,
        std::string& ctxDiagSink, std::unique_ptr<IRContext>& ctx, std::string& outError) {
    if (!entry.usesClipDistance) {
        return true;
    }
    std::set<uint32_t> clipLocVars;
    collectClipDistanceLocationVars(*ctx->module(), clipLocVars);
    if (clipLocVars.empty()) {
        return true;
    }
    if (clipLocVars.size() > 1u) {
        outError = formatEntryOpId(prefix, spv::Op::OpVariable, *clipLocVars.begin(),
                "ambiguous ClipDistance fixup: multiple OpVariables named "
                "'filament_gl_ClipDistance' carry Location decoration");
        return false;
    }

    const uint32_t clipVarId = *clipLocVars.begin();
    std::unordered_set<uint32_t> matchingNameIds;
    std::string nm;
    for (const Instruction& d : ctx->module()->debugs2()) {
        if (d.opcode() == spv::Op::OpName && hasSingleWordOperand(d, 0u)) {
            if (!extractLiteralString(d, 1u, nm)) {
                outError = formatEntryOpId(prefix, d.opcode(), d.GetSingleWordInOperand(0u),
                        "malformed or invalid UTF-8 OpName literal string");
                return false;
            }
            if (nm == kClipDistanceVarName) {
                matchingNameIds.insert(d.GetSingleWordInOperand(0u));
            }
        }
    }
    bool clipInGroupDecorate = false;
    for (const Instruction& ann : ctx->module()->annotations()) {
        if (ann.opcode() == spv::Op::OpGroupDecorate && ann.NumInOperands() >= 2u) {
            for (uint32_t k = 1u; k < ann.NumInOperands(); ++k) {
                if (hasSingleWordOperand(ann, k) &&
                        ann.GetSingleWordInOperand(k) == clipVarId) {
                    clipInGroupDecorate = true;
                    break;
                }
            }
            if (clipInGroupDecorate) {
                break;
            }
        }
    }

    std::string diag;
    SpirvTools tools(SPV_ENV_UNIVERSAL_1_3);
    tools.SetMessageConsumer(makeDiagnosticConsumer(diag));

    std::vector<uint32_t> fixedSpv;
    bool fixedByText = false;
    if (matchingNameIds.size() == 1u && !clipInGroupDecorate) {
        std::string disasm;
        if (!tools.Disassemble(entry.spirv, &disasm)) {
            outError = "UirEncoder: " + prefix + ": ClipDistance fixup Disassemble failed" +
                    (diag.empty() ? "" : (": " + diag));
            return false;
        }
        if (filamat::fixupClipDistance(disasm)) {
            diag.clear();
            if (!tools.Assemble(disasm, &fixedSpv)) {
                outError = "UirEncoder: " + prefix + ": ClipDistance fixup Assemble failed" +
                        (diag.empty() ? "" : (": " + diag));
                return false;
            }
            fixedByText = true;
        }
    }
    if (!fixedByText) {
        // Targeted IR rewrite when text fixup is skipped (multiple OpNames sharing
        // filament_gl_ClipDistance or OpGroupDecorate targeting clipVarId) or could not match.
        // Do NOT invoke FlattenDecorationPass here because OpMemberName is still in debugs2().
        Module* mod = ctx->module();
        std::unordered_set<uint32_t> allLocGroups;
        bool hasBuiltInClip = false;
        for (const Instruction& ann : mod->annotations()) {
            if (ann.opcode() == spv::Op::OpDecorate && ann.NumInOperands() >= 2u &&
                    hasSingleWordOperand(ann, 0u) && hasSingleWordOperand(ann, 1u)) {
                const uint32_t target = ann.GetSingleWordInOperand(0u);
                const auto dec = spv::Decoration(ann.GetSingleWordInOperand(1u));
                if (dec == spv::Decoration::Location) {
                    allLocGroups.insert(target);
                } else if (target == clipVarId && dec == spv::Decoration::BuiltIn &&
                        ann.NumInOperands() == 3u && hasSingleWordOperand(ann, 2u) &&
                        spv::BuiltIn(ann.GetSingleWordInOperand(2u)) ==
                                spv::BuiltIn::ClipDistance) {
                    hasBuiltInClip = true;
                }
            }
        }
        std::set<uint32_t> targetLocGroups;
        for (const Instruction& ann : mod->annotations()) {
            if (ann.opcode() == spv::Op::OpGroupDecorate && ann.NumInOperands() >= 2u &&
                    hasSingleWordOperand(ann, 0u)) {
                const uint32_t grpId = ann.GetSingleWordInOperand(0u);
                if (allLocGroups.count(grpId) == 0u) {
                    continue;
                }
                for (uint32_t k = 1u; k < ann.NumInOperands(); ++k) {
                    if (hasSingleWordOperand(ann, k) &&
                            ann.GetSingleWordInOperand(k) == clipVarId) {
                        targetLocGroups.insert(grpId);
                        break;
                    }
                }
            }
        }
        if (!targetLocGroups.empty()) {
            for (const Instruction& ann : mod->annotations()) {
                const spv::Op aop = ann.opcode();
                if (aop == spv::Op::OpDecorateId || aop == spv::Op::OpDecorateString ||
                        aop == spv::Op::OpMemberDecorateString) {
                    const uint32_t target = hasSingleWordOperand(ann, 0u)
                            ? ann.GetSingleWordInOperand(0u) : 0u;
                    if (targetLocGroups.count(target) != 0u) {
                        outError = formatEntryOpId(prefix, aop, target,
                                "unsupported decoration opcode on OpDecorationGroup targeting "
                                "filament_gl_ClipDistance");
                        return false;
                    }
                }
            }
        }
        for (Instruction& ann : mod->annotations()) {
            if (ann.opcode() == spv::Op::OpDecorate && ann.NumInOperands() >= 2u &&
                    hasSingleWordOperand(ann, 0u) && hasSingleWordOperand(ann, 1u) &&
                    ann.GetSingleWordInOperand(0u) == clipVarId &&
                    spv::Decoration(ann.GetSingleWordInOperand(1u)) ==
                            spv::Decoration::Location) {
                if (!hasBuiltInClip) {
                    ann.SetInOperands({
                            { SPV_OPERAND_TYPE_ID, { clipVarId } },
                            { SPV_OPERAND_TYPE_DECORATION,
                              { uint32_t(spv::Decoration::BuiltIn) } },
                            { SPV_OPERAND_TYPE_BUILT_IN,
                              { uint32_t(spv::BuiltIn::ClipDistance) } },
                    });
                    hasBuiltInClip = true;
                } else {
                    ann.ToNop();
                }
            } else if (ann.opcode() == spv::Op::OpGroupDecorate && ann.NumInOperands() >= 2u &&
                    hasSingleWordOperand(ann, 0u) &&
                    targetLocGroups.count(ann.GetSingleWordInOperand(0u)) != 0u) {
                Instruction::OperandList keptOps;
                keptOps.push_back(ann.GetInOperand(0u));
                bool removedAny = false;
                for (uint32_t k = 1u; k < ann.NumInOperands(); ++k) {
                    if (hasSingleWordOperand(ann, k) &&
                            ann.GetSingleWordInOperand(k) == clipVarId) {
                        removedAny = true;
                    } else {
                        keptOps.push_back(ann.GetInOperand(k));
                    }
                }
                if (removedAny) {
                    if (keptOps.size() == 1u) {
                        ann.ToNop();
                    } else {
                        ann.SetInOperands(std::move(keptOps));
                    }
                }
            }
        }
        std::vector<std::unique_ptr<Instruction>> pendingAnns;
        if (!targetLocGroups.empty()) {
            for (const Instruction& ann : mod->annotations()) {
                if (ann.opcode() == spv::Op::OpDecorate && ann.NumInOperands() >= 2u &&
                        hasSingleWordOperand(ann, 0u) && hasSingleWordOperand(ann, 1u) &&
                        targetLocGroups.count(ann.GetSingleWordInOperand(0u)) != 0u) {
                    const auto dec = spv::Decoration(ann.GetSingleWordInOperand(1u));
                    if (dec == spv::Decoration::Location) {
                        continue;
                    }
                    if (dec == spv::Decoration::BuiltIn && ann.NumInOperands() == 3u &&
                            hasSingleWordOperand(ann, 2u) &&
                            spv::BuiltIn(ann.GetSingleWordInOperand(2u)) ==
                                    spv::BuiltIn::ClipDistance) {
                        if (hasBuiltInClip) {
                            continue;
                        }
                        hasBuiltInClip = true;
                    }
                    Instruction::OperandList ops;
                    ops.reserve(ann.NumInOperands());
                    ops.push_back(Operand{ SPV_OPERAND_TYPE_ID, { clipVarId } });
                    for (uint32_t k = 1u; k < ann.NumInOperands(); ++k) {
                        ops.push_back(ann.GetInOperand(k));
                    }
                    pendingAnns.push_back(std::make_unique<Instruction>(
                            ctx.get(), spv::Op::OpDecorate, 0u, 0u, std::move(ops)));
                }
            }
        }
        if (!hasBuiltInClip) {
            pendingAnns.push_back(std::make_unique<Instruction>(
                    ctx.get(), spv::Op::OpDecorate, 0u, 0u,
                    Instruction::OperandList{
                            { SPV_OPERAND_TYPE_ID, { clipVarId } },
                            { SPV_OPERAND_TYPE_DECORATION,
                              { uint32_t(spv::Decoration::BuiltIn) } },
                            { SPV_OPERAND_TYPE_BUILT_IN,
                              { uint32_t(spv::BuiltIn::ClipDistance) } },
                    }));
        }
        for (auto& pa : pendingAnns) {
            mod->AddAnnotationInst(std::move(pa));
        }
        bool hasClipCap = false;
        for (const Instruction& cap : mod->capabilities()) {
            if (cap.opcode() == spv::Op::OpCapability && hasSingleWordOperand(cap, 0u) &&
                    spv::Capability(cap.GetSingleWordInOperand(0u)) ==
                            spv::Capability::ClipDistance) {
                hasClipCap = true;
                break;
            }
        }
        if (!hasClipCap) {
            mod->AddCapability(std::make_unique<Instruction>(
                    ctx.get(), spv::Op::OpCapability, 0u, 0u,
                    Instruction::OperandList{
                            { SPV_OPERAND_TYPE_CAPABILITY,
                              { uint32_t(spv::Capability::ClipDistance) } },
                    }));
        }
        ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);
        if (ctx->id_overflow()) {
            outError = "UirEncoder: " + prefix + ": ClipDistance fixup IR ID bound overflow";
            return false;
        }
        mod->ToBinary(&fixedSpv, /*skip_nop=*/true);
        if (ctx->id_overflow() || fixedSpv.empty()) {
            outError = "UirEncoder: " + prefix + ": ClipDistance fixup ToBinary failed";
            return false;
        }
    }

    diag.clear();
    if (!tools.Validate(fixedSpv.data(), fixedSpv.size())) {
        outError = "UirEncoder: " + prefix + ": ClipDistance fixup Validate failed" +
                (diag.empty() ? "" : (": " + diag));
        return false;
    }
    ctxDiagSink.clear();
    auto rebuilt = spvtools::BuildModule(SPV_ENV_UNIVERSAL_1_3, makeDiagnosticConsumer(ctxDiagSink),
            fixedSpv.data(), fixedSpv.size(), /*extra_line_tracking=*/false);
    if (!rebuilt || !rebuilt->module()) {
        outError = "UirEncoder: " + prefix + ": ClipDistance fixup BuildModule failed" +
                (ctxDiagSink.empty() ? "" : (": " + ctxDiagSink));
        return false;
    }
    if (needsClipDistanceFixup(*rebuilt->module())) {
        outError = formatEntryOpId(prefix, spv::Op::OpVariable, *clipLocVars.begin(),
                "ClipDistance fixup left Location decoration on filament_gl_ClipDistance");
        return false;
    }
    ctx = std::move(rebuilt);
    return true;
}

struct RawDescEntry {
    uint8_t set = 0u;
    uint8_t binding = 0u;
    uint8_t stageMask = 0u;
    uint8_t kindAndFlags = 0u;
    std::string name;
    std::string typeName;

    bool operator==(const RawDescEntry& o) const noexcept {
        return set == o.set && binding == o.binding && stageMask == o.stageMask &&
                kindAndFlags == o.kindAndFlags && name == o.name && typeName == o.typeName;
    }
};

struct EntryAbiNames {
    std::map<std::pair<uint32_t, uint32_t>, std::pair<std::string, std::string>> descNames;
    std::map<std::pair<uint32_t, uint32_t>, std::pair<std::string, std::string>> metalDescNames;
    std::map<uint32_t, std::string> inputAttNames;
    std::map<std::tuple<uint8_t, uint32_t, uint32_t>, std::string> ioNames;
    std::string pushConstBlockName;
    std::string pushConstVarName;
    std::vector<std::string> pushConstFieldNames;
};

struct AbiSymbolTable {
    std::map<std::pair<uint32_t, uint32_t>, std::pair<std::string, std::string>> descNames;
    std::map<uint32_t, std::string> subpassInfoNames;
    std::set<std::pair<uint32_t, uint32_t>> externalSamplerDescs;
    std::map<std::tuple<uint8_t, uint32_t, uint32_t>, std::string> ioNames;
    std::string pushConstBlockName;
    std::string pushConstVarName;
    std::vector<std::string> pushConstFieldNames[3];
};

std::pair<std::string, std::string> resolveDescriptorAbiName(const EntryAbiNames& entryAbi,
        const AbiSymbolTable& abiSyms, spv::StorageClass sc, uint32_t setVal, uint32_t bndVal) {
    const std::pair<uint32_t, uint32_t> key{ setVal, bndVal };
    std::string varName;
    std::string structName;
    if (auto it = entryAbi.descNames.find(key); it != entryAbi.descNames.end()) {
        varName = it->second.first;
        structName = it->second.second;
    }
    if (varName.empty() || structName.empty()) {
        if (auto it = entryAbi.metalDescNames.find(key); it != entryAbi.metalDescNames.end()) {
            if (varName.empty()) {
                varName = it->second.first;
            }
            if (structName.empty()) {
                structName = it->second.second;
            }
        }
    }
    if (varName.empty() || structName.empty()) {
        if (auto it = abiSyms.descNames.find(key); it != abiSyms.descNames.end()) {
            if (varName.empty()) {
                varName = it->second.first;
            }
            // Only borrow a cross-entry structName when varNames agree (or are absent), so a
            // colliding descriptor with a stripped struct name never inherits another's type name.
            if (structName.empty() &&
                    (varName.empty() || it->second.first.empty() ||
                            varName == it->second.first)) {
                structName = it->second.second;
            }
        }
    }
    if (setVal == 0u && bndVal == 0u && sc == spv::StorageClass::Uniform) {
        if (varName.empty()) {
            varName = "frameUniforms";
        }
        if (structName.empty() && varName == "frameUniforms") {
            structName = "FrameUniforms";
        }
    }
    return { std::move(varName), std::move(structName) };
}

bool harvestAbiNamesPreStrip(IRContext* ctx, uint8_t stage, const std::string& prefix,
        AbiSymbolTable& sym, EntryAbiNames& entryAbi,
        std::unordered_map<const Function*, std::string>& outFuncNames,
        std::string& outError) {
    Module* mod = ctx->module();
    std::unordered_map<uint32_t, std::string> names;
    std::map<std::pair<uint32_t, uint32_t>, std::string> memberNames;
    for (const Instruction& d : mod->debugs2()) {
        std::string s;
        if (d.opcode() == spv::Op::OpName) {
            if (!hasSingleWordOperand(d, 0u) || !extractLiteralString(d, 1u, s)) {
                outError = formatEntryOpId(prefix, d.opcode(),
                        hasSingleWordOperand(d, 0u) ? d.GetSingleWordInOperand(0u) : 0u,
                        "malformed or invalid UTF-8 OpName literal string");
                return false;
            }
            names[d.GetSingleWordInOperand(0u)] = std::move(s);
        } else if (d.opcode() == spv::Op::OpMemberName) {
            if (!hasSingleWordOperand(d, 0u) || !hasSingleWordOperand(d, 1u) ||
                    !extractLiteralString(d, 2u, s)) {
                outError = formatEntryOpId(prefix, d.opcode(),
                        hasSingleWordOperand(d, 0u) ? d.GetSingleWordInOperand(0u) : 0u,
                        "malformed or invalid UTF-8 OpMemberName literal string");
                return false;
            }
            memberNames[{ d.GetSingleWordInOperand(0u), d.GetSingleWordInOperand(1u) }] =
                    std::move(s);
        }
    }

    for (const Function& fn : *mod) {
        auto it = names.find(fn.result_id());
        if (it != names.end() && !it->second.empty()) {
            outFuncNames[&fn] = it->second;
        }
    }

    // Collect DescriptorSet, Binding, Location, and InputAttachmentIndex (incl. OpGroupDecorate).
    std::unordered_map<uint32_t, uint32_t> setMap;
    std::unordered_map<uint32_t, uint32_t> bndMap;
    std::unordered_map<uint32_t, uint32_t> locMap;
    std::unordered_map<uint32_t, uint32_t> iaMap;
    std::unordered_map<uint32_t, std::vector<std::pair<spv::Decoration, uint32_t>>> groupDecs;

    auto recordDec = [&](uint32_t id, spv::Decoration dec, uint32_t val) {
        if (dec == spv::Decoration::DescriptorSet) {
            setMap[id] = val;
        } else if (dec == spv::Decoration::Binding) {
            bndMap[id] = val;
        } else if (dec == spv::Decoration::Location) {
            locMap[id] = val;
        } else if (dec == spv::Decoration::InputAttachmentIndex) {
            iaMap[id] = val;
        }
    };

    for (const Instruction& a : mod->annotations()) {
        if (a.opcode() == spv::Op::OpDecorate && a.NumInOperands() == 3u &&
                hasSingleWordOperand(a, 0u) && hasSingleWordOperand(a, 1u) &&
                hasSingleWordOperand(a, 2u)) {
            const uint32_t id = a.GetSingleWordInOperand(0u);
            const auto dec = spv::Decoration(a.GetSingleWordInOperand(1u));
            const uint32_t val = a.GetSingleWordInOperand(2u);
            if (dec == spv::Decoration::DescriptorSet || dec == spv::Decoration::Binding ||
                    dec == spv::Decoration::Location ||
                    dec == spv::Decoration::InputAttachmentIndex) {
                recordDec(id, dec, val);
                groupDecs[id].emplace_back(dec, val);
            }
        }
    }
    for (const Instruction& a : mod->annotations()) {
        if (a.opcode() == spv::Op::OpGroupDecorate && a.NumInOperands() >= 2u &&
                hasSingleWordOperand(a, 0u)) {
            auto git = groupDecs.find(a.GetSingleWordInOperand(0u));
            if (git == groupDecs.end()) {
                continue;
            }
            for (uint32_t k = 1u; k < a.NumInOperands(); ++k) {
                if (hasSingleWordOperand(a, k)) {
                    const uint32_t target = a.GetSingleWordInOperand(k);
                    for (const auto& [dec, val] : git->second) {
                        recordDec(target, dec, val);
                    }
                }
            }
        }
    }

    DefUseManager* defUse = ctx->get_def_use_mgr();
    for (const Instruction& tv : mod->types_values()) {
        if (tv.opcode() != spv::Op::OpVariable || !hasSingleWordOperand(tv, 0u)) {
            continue;
        }
        const uint32_t vid = tv.result_id();
        const auto sc = spv::StorageClass(tv.GetSingleWordInOperand(0u));
        Instruction* ptrDef = defUse->GetDef(tv.type_id());
        const uint32_t valTyId = (ptrDef && ptrDef->opcode() == spv::Op::OpTypePointer &&
                hasSingleWordOperand(*ptrDef, 1u)) ? ptrDef->GetSingleWordInOperand(1u) : 0u;
        std::string vname;
        if (auto it = names.find(vid); it != names.end()) {
            vname = it->second;
        }
        std::string tname;
        if (auto it = names.find(valTyId); it != names.end()) {
            tname = it->second;
        }
        if (sc == spv::StorageClass::Uniform || sc == spv::StorageClass::UniformConstant ||
                sc == spv::StorageClass::StorageBuffer) {
            auto iaIt = iaMap.find(vid);
            if (iaIt != iaMap.end()) {
                if (iaIt->second <= 0x0Fu && !vname.empty()) {
                    std::string& eIa = entryAbi.inputAttNames[iaIt->second];
                    if (eIa.empty()) {
                        eIa = vname;
                    }
                    auto& sIa = sym.descNames[{ 0x100u, iaIt->second }];
                    if (sIa.first.empty()) {
                        sIa.first = vname;
                    }
                }
            } else {
                auto sit = setMap.find(vid);
                auto bit = bndMap.find(vid);
                if (sit != setMap.end() && bit != bndMap.end() &&
                        sit->second <= 0x0Fu && bit->second <= 0xFFu) {
                    if (vname.empty() && !tname.empty()) {
                        vname = tname;
                        vname[0] = static_cast<char>(
                                std::tolower(static_cast<unsigned char>(vname[0])));
                    }
                    if (!vname.empty() || !tname.empty()) {
                        const std::pair<uint32_t, uint32_t> dKey{ sit->second, bit->second };
                        auto& edst = entryAbi.descNames[dKey];
                        if (edst.first.empty() && !vname.empty()) {
                            edst.first = vname;
                        }
                        if (edst.second.empty() && !tname.empty() &&
                                (edst.first.empty() || vname.empty() ||
                                        edst.first == vname)) {
                            edst.second = tname;
                        }
                        auto& sdst = sym.descNames[dKey];
                        if (sdst.first.empty() && !vname.empty()) {
                            sdst.first = vname;
                        }
                        if (sdst.second.empty() && !tname.empty() &&
                                (sdst.first.empty() || vname.empty() ||
                                        sdst.first == vname)) {
                            sdst.second = tname;
                        }
                    }
                }
            }
        } else if (sc == spv::StorageClass::PushConstant) {
            if (!tname.empty()) {
                if (entryAbi.pushConstBlockName.empty()) {
                    entryAbi.pushConstBlockName = tname;
                }
                if (sym.pushConstBlockName.empty()) {
                    sym.pushConstBlockName = tname;
                }
            }
            if (!vname.empty()) {
                if (entryAbi.pushConstVarName.empty()) {
                    entryAbi.pushConstVarName = vname;
                }
                if (sym.pushConstVarName.empty()) {
                    sym.pushConstVarName = vname;
                }
            }
            Instruction* stDef = defUse->GetDef(valTyId);
            if (stDef && stDef->opcode() == spv::Op::OpTypeStruct && stage < 3u) {
                const uint32_t mcnt = stDef->NumInOperands();
                bool anyNonEmpty = false;
                for (uint32_t m = 0u; m < mcnt; ++m) {
                    auto mit = memberNames.find({ valTyId, m });
                    if (mit != memberNames.end() && !mit->second.empty()) {
                        anyNonEmpty = true;
                        break;
                    }
                }
                if (anyNonEmpty) {
                    if (mcnt > entryAbi.pushConstFieldNames.size()) {
                        entryAbi.pushConstFieldNames.resize(mcnt);
                    }
                    if (mcnt > sym.pushConstFieldNames[stage].size()) {
                        sym.pushConstFieldNames[stage].resize(mcnt);
                    }
                    for (uint32_t m = 0u; m < mcnt; ++m) {
                        auto mit = memberNames.find({ valTyId, m });
                        if (mit != memberNames.end() && !mit->second.empty()) {
                            if (entryAbi.pushConstFieldNames[m].empty()) {
                                entryAbi.pushConstFieldNames[m] = mit->second;
                            }
                            if (sym.pushConstFieldNames[stage][m].empty()) {
                                sym.pushConstFieldNames[stage][m] = mit->second;
                            }
                        }
                    }
                }
            }
        } else if (sc == spv::StorageClass::Input || sc == spv::StorageClass::Output) {
            auto lit = locMap.find(vid);
            if (lit != locMap.end() && lit->second <= 0xFFu && !vname.empty()) {
                const auto ioKey = std::make_tuple(stage, uint32_t(sc), lit->second);
                if (entryAbi.ioNames[ioKey].empty()) {
                    entryAbi.ioNames[ioKey] = vname;
                }
                if (sym.ioNames[ioKey].empty()) {
                    sym.ioNames[ioKey] = vname;
                }
            }
        }
    }
    return true;
}

bool isFloat32VecType(DefUseManager* defUse, uint32_t typeId, uint32_t minDim,
        uint32_t maxDim) noexcept {
    Instruction* ty = defUse->GetDef(typeId);
    if (!ty || ty->opcode() != spv::Op::OpTypeVector ||
            !hasSingleWordOperand(*ty, 0u) || !hasSingleWordOperand(*ty, 1u)) {
        return false;
    }
    const uint32_t dim = ty->GetSingleWordInOperand(1u);
    if (dim < minDim || dim > maxDim) {
        return false;
    }
    Instruction* elem = defUse->GetDef(ty->GetSingleWordInOperand(0u));
    return elem && elem->opcode() == spv::Op::OpTypeFloat &&
            hasSingleWordOperand(*elem, 0u) && elem->GetSingleWordInOperand(0u) == 32u;
}

bool isSentinelParamType(DefUseManager* defUse, uint32_t typeId, uint32_t minDim,
        uint32_t maxDim) noexcept {
    if (isFloat32VecType(defUse, typeId, minDim, maxDim)) {
        return true;
    }
    Instruction* ptr = defUse->GetDef(typeId);
    if (!ptr || ptr->opcode() != spv::Op::OpTypePointer ||
            !hasSingleWordOperand(*ptr, 0u) || !hasSingleWordOperand(*ptr, 1u)) {
        return false;
    }
    const auto sc = spv::StorageClass(ptr->GetSingleWordInOperand(0u));
    if (sc != spv::StorageClass::Function && sc != spv::StorageClass::Uniform) {
        return false;
    }
    // Parameter 0 (pos) only accepts direct vec4 or Function pointer to vec4.
    if (minDim == 4u && maxDim == 4u && sc != spv::StorageClass::Function) {
        return false;
    }
    return isFloat32VecType(defUse, ptr->GetSingleWordInOperand(1u), minDim, maxDim);
}

bool findAndMarkClipSpaceSentinel(IRContext* ctx, uint32_t entryPointFnId,
        const std::string& prefix, uint32_t& outSentinelId, std::string& outError) {
    outSentinelId = 0u;
    Module* mod = ctx->module();
    std::unordered_map<uint32_t, Function*> fnById;
    for (Function& fn : *mod) {
        fnById[fn.result_id()] = &fn;
    }

    std::set<uint32_t> matchedFnIds;
    std::string nm;
    for (const Instruction& d : mod->debugs2()) {
        if (d.opcode() != spv::Op::OpName) {
            continue;
        }
        if (!hasSingleWordOperand(d, 0u) || !extractLiteralString(d, 1u, nm)) {
            outError = formatEntryOpId(prefix, d.opcode(),
                    hasSingleWordOperand(d, 0u) ? d.GetSingleWordInOperand(0u) : 0u,
                    "malformed or invalid UTF-8 OpName literal string");
            return false;
        }
        if (nm == kClipSpaceSentinelName ||
                nm.rfind(kClipSpaceSentinelPrefix, 0u) == 0u) {
            const uint32_t targetId = d.GetSingleWordInOperand(0u);
            if (fnById.count(targetId) != 0u) {
                matchedFnIds.insert(targetId);
            }
        }
    }

    if (matchedFnIds.empty()) {
        return true;
    }
    if (matchedFnIds.size() > 1u) {
        outError = formatEntryOpId(prefix, spv::Op::OpFunction, *matchedFnIds.begin(),
                "multiple distinct functions match sentinel 'filament_uirClipSpaceFixup'");
        return false;
    }

    const uint32_t sentinelId = *matchedFnIds.begin();
    Function* sentinelFn = fnById[sentinelId];
    if (sentinelId == entryPointFnId) {
        outError = formatEntryOpId(prefix, spv::Op::OpFunction, sentinelId,
                "sentinel 'filament_uirClipSpaceFixup' cannot be the entry point");
        return false;
    }
    if (sentinelFn->IsDeclaration()) {
        outError = formatEntryOpId(prefix, spv::Op::OpFunction, sentinelId,
                "sentinel 'filament_uirClipSpaceFixup' cannot be a declaration without a body");
        return false;
    }

    DefUseManager* defUse = ctx->get_def_use_mgr();
    if (!isFloat32VecType(defUse, sentinelFn->type_id(), 4u, 4u)) {
        outError = formatEntryOpId(prefix, spv::Op::OpFunction, sentinelId,
                "sentinel 'filament_uirClipSpaceFixup' must return vec4<f32>");
        return false;
    }
    std::vector<uint32_t> paramTypeIds;
    sentinelFn->ForEachParam([&](const Instruction* p) {
        paramTypeIds.push_back(p->type_id());
    });
    if (paramTypeIds.size() != 2u ||
            !isSentinelParamType(defUse, paramTypeIds[0], 4u, 4u) ||
            !isSentinelParamType(defUse, paramTypeIds[1], 2u, 4u)) {
        outError = formatEntryOpId(prefix, spv::Op::OpFunction, sentinelId,
                "sentinel 'filament_uirClipSpaceFixup' must take vec4 (by value or Function "
                "pointer) and vec2..vec4 (by value, Function pointer, or Uniform pointer)");
        return false;
    }

    const uint32_t oldMask = sentinelFn->control_mask();
    const uint32_t newMask = (oldMask & ~uint32_t(spv::FunctionControlMask::Inline)) |
            uint32_t(spv::FunctionControlMask::DontInline);
    sentinelFn->DefInst().SetInOperand(0u, { newMask });
    outSentinelId = sentinelId;
    return true;
}

bool runPassManagerChecked(IRContext* ctx, PassManager& pm, const std::string& prefix,
        const char* phaseName, std::string& diag, std::string& outError) {
    diag.clear();
    const Pass::Status status = pm.Run(ctx);
    if (status == Pass::Status::Failure) {
        outError = "UirEncoder: " + prefix + ": SPIR-V optimization failed in " + phaseName +
                (diag.empty() ? "" : (": " + diag));
        return false;
    }
    if (ctx->id_overflow()) {
        outError = "UirEncoder: " + prefix + ": SPIR-V ID bound overflow in " + phaseName;
        return false;
    }
    return true;
}

bool flattenGroupDecorationsIfPresent(IRContext* ctx, const std::string& prefix,
        std::string& diag, std::string& outError) {
    Module* mod = ctx->module();
    std::unordered_set<uint32_t> groupIds;
    bool hasGroupOps = false;
    for (const Instruction& ann : mod->annotations()) {
        const spv::Op op = ann.opcode();
        if (op == spv::Op::OpDecorationGroup) {
            hasGroupOps = true;
            groupIds.insert(ann.result_id());
        } else if (op == spv::Op::OpGroupDecorate) {
            hasGroupOps = true;
            if (ann.NumInOperands() < 1u) {
                outError = formatEntryOpId(prefix, op, 0u,
                        "OpGroupDecorate missing decoration group operand");
                return false;
            }
        } else if (op == spv::Op::OpGroupMemberDecorate) {
            hasGroupOps = true;
            if (ann.NumInOperands() < 1u || ((ann.NumInOperands() - 1u) % 2u) != 0u) {
                outError = formatEntryOpId(prefix, op,
                        hasSingleWordOperand(ann, 0u) ? ann.GetSingleWordInOperand(0u) : 0u,
                        "OpGroupMemberDecorate has malformed operand count");
                return false;
            }
        }
    }
    if (!hasGroupOps) {
        return true;
    }

    // Guard against upstream FlattenDecorationPass infinite loop when debugs2() holds OpMemberName.
    for (const Instruction& d : mod->debugs2()) {
        if (d.opcode() == spv::Op::OpMemberName) {
            outError = formatEntryOpId(prefix, d.opcode(),
                    hasSingleWordOperand(d, 0u) ? d.GetSingleWordInOperand(0u) : 0u,
                    "unexpected OpMemberName survived StripDebugInfo before FlattenDecoration");
            return false;
        }
    }

    // FlattenDecorationPass only expands OpDecorate, not OpDecorateId / Op*DecorateString.
    for (const Instruction& ann : mod->annotations()) {
        const spv::Op op = ann.opcode();
        if (op == spv::Op::OpDecorateId || op == spv::Op::OpDecorateString ||
                op == spv::Op::OpMemberDecorateString) {
            const uint32_t target = hasSingleWordOperand(ann, 0u)
                    ? ann.GetSingleWordInOperand(0u) : 0u;
            if (groupIds.count(target) != 0u) {
                outError = formatEntryOpId(prefix, op, target,
                        "unsupported decoration opcode targeting OpDecorationGroup");
                return false;
            }
        }
    }

    PassManager pm;
    pm.SetTargetEnv(SPV_ENV_UNIVERSAL_1_3);
    pm.SetMessageConsumer(makeDiagnosticConsumer(diag));
    pm.AddPass<spvtools::opt::FlattenDecorationPass>();
    return runPassManagerChecked(ctx, pm, prefix, "FlattenDecorationPass", diag, outError);
}

struct FoldDecSummary {
    bool relaxed = false;
    bool hasOther = false;
};

uint32_t getVectorElemCountRaw(DefUseManager* defUse, uint32_t typeId) noexcept {
    Instruction* ty = defUse->GetDef(typeId);
    if (!ty || ty->opcode() != spv::Op::OpTypeVector || !hasSingleWordOperand(*ty, 1u)) {
        return 0u;
    }
    return ty->GetSingleWordInOperand(1u);
}

uint32_t getCompositeElemCountRaw(DefUseManager* defUse, uint32_t typeId) noexcept {
    Instruction* ty = defUse->GetDef(typeId);
    if (!ty) {
        return 0u;
    }
    if (ty->opcode() == spv::Op::OpTypeVector || ty->opcode() == spv::Op::OpTypeMatrix) {
        return hasSingleWordOperand(*ty, 1u) ? ty->GetSingleWordInOperand(1u) : 0u;
    }
    if (ty->opcode() == spv::Op::OpTypeStruct) {
        return ty->NumInOperands();
    }
    return 0u;
}

bool foldHasBlockingDec(const std::unordered_map<uint32_t, FoldDecSummary>& decMap,
        uint32_t id) noexcept {
    auto it = decMap.find(id);
    return it != decMap.end() && it->second.hasOther;
}

bool foldDecsMatch(const std::unordered_map<uint32_t, FoldDecSummary>& decMap,
        uint32_t idA, uint32_t idB) noexcept {
    // RelaxedPrecision does not block composite extract/insert/shuffle data-movement folding:
    // structs and constants never carry OpDecorate RelaxedPrecision, and DualPrecisionPass +
    // emitValueExpr preserve exact consumer widths. Non-relaxed decorations (e.g., NoContraction)
    // still block folding.
    return !foldHasBlockingDec(decMap, idA) && !foldHasBlockingDec(decMap, idB);
}

bool foldCopyDecsSubset(const std::unordered_map<uint32_t, FoldDecSummary>& decMap,
        uint32_t rid, uint32_t srcId) noexcept {
    FoldDecSummary a{};
    if (auto it = decMap.find(rid); it != decMap.end()) {
        a = it->second;
    }
    FoldDecSummary b{};
    if (auto it = decMap.find(srcId); it != decMap.end()) {
        b = it->second;
    }
    return !a.hasOther && !b.hasOther && (!a.relaxed || b.relaxed);
}

uint32_t resolveCompositeExtractRec(DefUseManager* defUse,
        const std::unordered_map<uint32_t, FoldDecSummary>& decMap,
        uint32_t expectedDecId, uint32_t compId, const uint32_t* idxs, uint32_t numIdx,
        uint32_t depth) noexcept {
    if (depth >= kMaxFoldDepth) {
        return 0u;
    }
    if (numIdx == 0u) {
        return compId;
    }
    Instruction* def = defUse->GetDef(compId);
    uint32_t copySteps = 0u;
    while (def && def->opcode() == spv::Op::OpCopyObject) {
        if (++copySteps > kMaxFoldDepth || !hasSingleWordOperand(*def, 0u)) {
            return 0u;
        }
        if (!foldDecsMatch(decMap, expectedDecId, compId)) {
            return 0u;
        }
        const uint32_t nextId = def->GetSingleWordInOperand(0u);
        if (nextId == compId) {
            return 0u;
        }
        compId = nextId;
        def = defUse->GetDef(compId);
    }
    if (!def) {
        return 0u;
    }

    if (def->opcode() == spv::Op::OpCompositeInsert && def->NumInOperands() >= 3u) {
        if (!foldDecsMatch(decMap, expectedDecId, compId) ||
                !hasSingleWordOperand(*def, 0u) || !hasSingleWordOperand(*def, 1u)) {
            return 0u;
        }
        const uint32_t insDepth = def->NumInOperands() - 2u;
        const uint32_t minD = std::min(numIdx, insDepth);
        bool prefixMatch = true;
        for (uint32_t k = 0u; k < minD; ++k) {
            if (!hasSingleWordOperand(*def, 2u + k)) {
                return 0u;
            }
            if (def->GetSingleWordInOperand(2u + k) != idxs[k]) {
                prefixMatch = false;
                break;
            }
        }
        if (!prefixMatch) {
            return resolveCompositeExtractRec(defUse, decMap, expectedDecId,
                    def->GetSingleWordInOperand(1u), idxs, numIdx, depth + 1u);
        }
        if (insDepth <= numIdx) {
            return resolveCompositeExtractRec(defUse, decMap, expectedDecId,
                    def->GetSingleWordInOperand(0u), idxs + insDepth, numIdx - insDepth,
                    depth + 1u);
        }
        return 0u;
    }

    if (def->opcode() == spv::Op::OpCompositeConstruct) {
        if (!foldDecsMatch(decMap, expectedDecId, compId)) {
            return 0u;
        }
        Instruction* compTy = defUse->GetDef(def->type_id());
        if (!compTy) {
            return 0u;
        }
        const spv::Op cto = compTy->opcode();
        const uint32_t i0 = idxs[0];
        const uint32_t vecLen = getVectorElemCountRaw(defUse, def->type_id());
        if (cto == spv::Op::OpTypeStruct || cto == spv::Op::OpTypeArray ||
                cto == spv::Op::OpTypeMatrix ||
                (vecLen != 0u && def->NumInOperands() == vecLen)) {
            if (i0 < def->NumInOperands() && hasSingleWordOperand(*def, i0)) {
                return resolveCompositeExtractRec(defUse, decMap, expectedDecId,
                        def->GetSingleWordInOperand(i0), idxs + 1u, numIdx - 1u, depth + 1u);
            }
        } else if (vecLen != 0u && numIdx == 1u) {
            uint32_t curLane = 0u;
            for (uint32_t k = 0u; k < def->NumInOperands(); ++k) {
                if (!hasSingleWordOperand(*def, k)) {
                    return 0u;
                }
                const uint32_t subId = def->GetSingleWordInOperand(k);
                Instruction* sDef = defUse->GetDef(subId);
                if (!sDef) {
                    return 0u;
                }
                const uint32_t sw = getVectorElemCountRaw(defUse, sDef->type_id());
                const uint32_t w = (sw != 0u) ? sw : 1u;
                if (i0 >= curLane && i0 < curLane + w) {
                    if (w == 1u) {
                        return subId;
                    }
                    const uint32_t subIdx = i0 - curLane;
                    return resolveCompositeExtractRec(defUse, decMap, expectedDecId,
                            subId, &subIdx, 1u, depth + 1u);
                }
                curLane += w;
            }
        }
        return 0u;
    }

    if (def->opcode() == spv::Op::OpVectorShuffle && numIdx == 1u) {
        if (!foldDecsMatch(decMap, expectedDecId, compId) ||
                !hasSingleWordOperand(*def, 0u) || !hasSingleWordOperand(*def, 1u)) {
            return 0u;
        }
        const uint32_t lane = idxs[0];
        if (2u + lane < def->NumInOperands() && hasSingleWordOperand(*def, 2u + lane)) {
            const uint32_t m = def->GetSingleWordInOperand(2u + lane);
            if (m != 0xFFFFFFFFu) {
                const uint32_t v1 = def->GetSingleWordInOperand(0u);
                const uint32_t v2 = def->GetSingleWordInOperand(1u);
                Instruction* d1 = defUse->GetDef(v1);
                Instruction* d2 = defUse->GetDef(v2);
                if (!d1 || !d2) {
                    return 0u;
                }
                const uint32_t n1 = getVectorElemCountRaw(defUse, d1->type_id());
                const uint32_t n2 = getVectorElemCountRaw(defUse, d2->type_id());
                if (n1 == 0u || n2 == 0u) {
                    return 0u;
                }
                if (m < n1) {
                    return resolveCompositeExtractRec(defUse, decMap, expectedDecId,
                            v1, &m, 1u, depth + 1u);
                }
                const uint32_t m2 = m - n1;
                if (m2 < n2) {
                    return resolveCompositeExtractRec(defUse, decMap, expectedDecId,
                            v2, &m2, 1u, depth + 1u);
                }
            }
        }
    }
    return 0u;
}

// In-place composite extract/copy/insert folder. Avoids get_type_mgr(), allows composite
// extract/insert/shuffle data-movement folds across RelaxedPrecision differences (matching
// SPIRV-Tools SimplificationPass, while blocking non-RelaxedPrecision decorations such as
// NoContraction and retaining subset safety on standalone OpCopyObject), updates DefUseManager
// via ForgetUses/AnalyzeUses, skips unreachable blocks, and bounds all traversals.
bool foldCompositeExtractsSafe(IRContext* ctx) {
    DefUseManager* defUse = ctx->get_def_use_mgr();
    spvtools::opt::CFG* cfg = ctx->cfg();

    std::unordered_map<uint32_t, FoldDecSummary> decMap;
    for (const Instruction& ann : ctx->module()->annotations()) {
        if (ann.opcode() == spv::Op::OpDecorate && ann.NumInOperands() >= 2u &&
                hasSingleWordOperand(ann, 0u) && hasSingleWordOperand(ann, 1u)) {
            const uint32_t id = ann.GetSingleWordInOperand(0u);
            const auto dec = spv::Decoration(ann.GetSingleWordInOperand(1u));
            if (dec == spv::Decoration::RelaxedPrecision) {
                decMap[id].relaxed = true;
            } else {
                decMap[id].hasOther = true;
            }
        } else if ((ann.opcode() == spv::Op::OpDecorateId ||
                ann.opcode() == spv::Op::OpDecorateString) &&
                ann.NumInOperands() >= 1u && hasSingleWordOperand(ann, 0u)) {
            decMap[ann.GetSingleWordInOperand(0u)].hasOther = true;
        }
    }

    auto hasNonMetaUse = [&](const Instruction* inst) -> bool {
        bool found = false;
        defUse->WhileEachUser(inst, [&](Instruction* u) {
            if (!isMetaInstruction(u)) {
                found = true;
                return false;
            }
            return true;
        });
        return found;
    };

    auto isNonMetaUser = [](Instruction* u) -> bool {
        return !isMetaInstruction(u);
    };

    bool changed = false;
    for (uint32_t iter = 0u; iter < kMaxFoldIterations; ++iter) {
        bool iterChanged = false;
        for (Function& fn : *ctx->module()) {
            if (fn.IsDeclaration()) {
                continue;
            }
            std::unordered_set<uint32_t> reachableBbs;
            cfg->ForEachBlockInReversePostOrder(fn.entry().get(),
                    [&](BasicBlock* rbb) {
                        reachableBbs.insert(rbb->id());
                    });
            for (BasicBlock& bb : fn) {
                if (reachableBbs.count(bb.id()) == 0u) {
                    continue;
                }
                auto it = bb.begin();
                while (it != bb.end()) {
                    Instruction* inst = &*it;
                    ++it;
                    const uint32_t rid = inst->result_id();
                    if (rid == 0u || defUse->NumUses(rid) == 0u || !hasNonMetaUse(inst)) {
                        continue;
                    }
                    const spv::Op op = inst->opcode();
                    if (op == spv::Op::OpCopyObject) {
                        if (!hasSingleWordOperand(*inst, 0u)) {
                            continue;
                        }
                        const uint32_t srcId = inst->GetSingleWordInOperand(0u);
                        if (srcId == 0u || srcId == rid) {
                            continue;
                        }
                        Instruction* srcDef = defUse->GetDef(srcId);
                        if (!srcDef || srcDef->type_id() != inst->type_id()) {
                            continue;
                        }
                        if (!foldCopyDecsSubset(decMap, rid, srcId)) {
                            continue;
                        }
                        if (ctx->ReplaceAllUsesWithPredicate(rid, srcId, isNonMetaUser)) {
                            ctx->KillInst(inst);
                            iterChanged = true;
                            changed = true;
                        }
                    } else if (op == spv::Op::OpCompositeExtract && inst->NumInOperands() >= 2u) {
                        const uint32_t numIdx = inst->NumInOperands() - 1u;
                        if (numIdx > kMaxExtractInsertIndices || !hasSingleWordOperand(*inst, 0u)) {
                            continue;
                        }
                        uint32_t idxs[kMaxExtractInsertIndices];
                        bool validIdxs = true;
                        for (uint32_t k = 0u; k < numIdx; ++k) {
                            if (!hasSingleWordOperand(*inst, 1u + k)) {
                                validIdxs = false;
                                break;
                            }
                            idxs[k] = inst->GetSingleWordInOperand(1u + k);
                        }
                        if (!validIdxs) {
                            continue;
                        }
                        const uint32_t compId = inst->GetSingleWordInOperand(0u);
                        const uint32_t repl = resolveCompositeExtractRec(
                                defUse, decMap, rid, compId, idxs, numIdx, 0u);
                        if (repl == 0u || repl == rid) {
                            continue;
                        }
                        Instruction* replDef = defUse->GetDef(repl);
                        if (!replDef || replDef->type_id() != inst->type_id()) {
                            continue;
                        }
                        if (!foldDecsMatch(decMap, rid, repl)) {
                            continue;
                        }
                        if (ctx->ReplaceAllUsesWithPredicate(rid, repl, isNonMetaUser)) {
                            ctx->KillInst(inst);
                            iterChanged = true;
                            changed = true;
                        }
                    } else if (op == spv::Op::OpCompositeInsert && inst->NumInOperands() == 3u) {
                        const uint32_t elemCnt = getCompositeElemCountRaw(defUse, inst->type_id());
                        if (elemCnt < 2u || elemCnt > 16u) {
                            continue;
                        }
                        uint32_t slots[16] = {};
                        uint32_t filled = 0u;
                        Instruction* cur = inst;
                        bool chainValid = true;
                        uint32_t steps = 0u;
                        while (cur && cur->opcode() == spv::Op::OpCompositeInsert &&
                                cur->NumInOperands() == 3u) {
                            if (++steps > kMaxFoldDepth ||
                                    cur->type_id() != inst->type_id() ||
                                    !foldDecsMatch(decMap, rid, cur->result_id()) ||
                                    !hasSingleWordOperand(*cur, 0u) ||
                                    !hasSingleWordOperand(*cur, 1u) ||
                                    !hasSingleWordOperand(*cur, 2u)) {
                                chainValid = false;
                                break;
                            }
                            const uint32_t slot = cur->GetSingleWordInOperand(2u);
                            const uint32_t valId = cur->GetSingleWordInOperand(0u);
                            if (slot < elemCnt && slots[slot] == 0u) {
                                if (valId == 0u || valId == rid || !defUse->GetDef(valId)) {
                                    chainValid = false;
                                    break;
                                }
                                slots[slot] = valId;
                                ++filled;
                            }
                            const uint32_t nextId = cur->GetSingleWordInOperand(1u);
                            if (nextId == cur->result_id()) {
                                chainValid = false;
                                break;
                            }
                            cur = defUse->GetDef(nextId);
                        }
                        if (chainValid && filled < elemCnt && cur &&
                                cur->opcode() == spv::Op::OpCompositeConstruct &&
                                cur->type_id() == inst->type_id() &&
                                cur->NumInOperands() == elemCnt &&
                                foldDecsMatch(decMap, rid, cur->result_id())) {
                            for (uint32_t s = 0u; s < elemCnt; ++s) {
                                if (slots[s] == 0u) {
                                    if (!hasSingleWordOperand(*cur, s)) {
                                        chainValid = false;
                                        break;
                                    }
                                    const uint32_t elemId = cur->GetSingleWordInOperand(s);
                                    if (elemId == 0u || elemId == rid || !defUse->GetDef(elemId)) {
                                        chainValid = false;
                                        break;
                                    }
                                    slots[s] = elemId;
                                    ++filled;
                                }
                            }
                        }
                        if (chainValid && filled == elemCnt) {
                            Instruction::OperandList newOps;
                            newOps.reserve(elemCnt);
                            for (uint32_t s = 0u; s < elemCnt; ++s) {
                                newOps.push_back({ SPV_OPERAND_TYPE_ID, { slots[s] } });
                            }
                            ctx->ForgetUses(inst);
                            inst->SetOpcode(spv::Op::OpCompositeConstruct);
                            inst->SetInOperands(std::move(newOps));
                            ctx->AnalyzeUses(inst);
                            iterChanged = true;
                            changed = true;
                        }
                    }
                }
            }
        }
        if (!iterChanged) {
            break;
        }
    }

    if (changed) {
        ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);
    }
    return changed;
}

bool isTrivialKillHelper(DefUseManager* defUse, const Function& fn, uint32_t entryFnId,
        uint32_t sentinelFnId) noexcept {
    if (fn.cbegin() == fn.cend() || fn.result_id() == entryFnId ||
            fn.result_id() == sentinelFnId) {
        return false;
    }
    if ((fn.control_mask() & uint32_t(spv::FunctionControlMask::DontInline)) != 0u) {
        return false;
    }
    Instruction* retTy = defUse->GetDef(fn.type_id());
    if (!retTy || retTy->opcode() != spv::Op::OpTypeVoid) {
        return false;
    }
    bool hasParam = false;
    fn.ForEachParam([&](const Instruction*) { hasParam = true; });
    if (hasParam) {
        return false;
    }
    const Instruction& defInst = fn.DefInst();
    if (!hasSingleWordOperand(defInst, 1u)) {
        return false;
    }
    Instruction* fnTy = defUse->GetDef(defInst.GetSingleWordInOperand(1u));
    if (!fnTy || fnTy->opcode() != spv::Op::OpTypeFunction || fnTy->NumInOperands() != 1u) {
        return false;
    }
    auto bbIt = fn.cbegin();
    if (bbIt == fn.cend()) {
        return false;
    }
    const BasicBlock& bb = *bbIt;
    ++bbIt;
    if (bbIt != fn.cend()) {
        return false;
    }
    uint32_t realInstCount = 0u;
    spv::Op onlyOp = spv::Op::OpNop;
    for (const Instruction& ins : bb) {
        const spv::Op op = ins.opcode();
        if (op == spv::Op::OpNop || op == spv::Op::OpLine || op == spv::Op::OpNoLine) {
            continue;
        }
        ++realInstCount;
        onlyOp = op;
        if (realInstCount > 1u) {
            return false;
        }
    }
    return realInstCount == 1u &&
            (onlyOp == spv::Op::OpKill || onlyOp == spv::Op::OpTerminateInvocation);
}

struct PreparedEntry {
    size_t entryIdx = 0u;
    std::string prefix;
    // Heap-stable diagnostic sink for ctx->consumer_; declared before ctx so it outlives ctx.
    std::unique_ptr<std::string> diagSink = std::make_unique<std::string>();
    std::unique_ptr<IRContext> ctx;
    DualPrecisionInfo precInfo;
    uint32_t entryFnId = 0u;
    uint32_t sentinelFuncId = 0u;
    std::unordered_set<uint32_t> killHelperFuncIds;
    std::unordered_map<const Function*, std::string> preStripFuncNames;
    std::vector<uint32_t> reachableFuncs; // Post-order (callees before callers, entryFnId last).
    std::set<std::pair<const Function*, uint32_t>> externalSamplerParams; // (fn, 0-based paramIdx).
    EntryAbiNames abiNames;

    std::unordered_map<uint32_t, uint32_t> specIdMap;
    std::unordered_map<uint32_t, uint32_t> arrayStrideMap;
    std::unordered_map<uint32_t, uint32_t> setMap;
    std::unordered_map<uint32_t, uint32_t> bndMap;
    std::unordered_map<uint32_t, uint32_t> locMap;
    std::unordered_map<uint32_t, uint32_t> builtInMap;
    std::unordered_map<uint32_t, uint32_t> inputAttMap;
    std::unordered_set<uint32_t> blockStructSet;
    std::unordered_set<uint32_t> flatSet;
    std::unordered_set<uint32_t> centroidSet;
    std::unordered_set<uint32_t> relaxedSet;
    std::unordered_set<uint32_t> invariantSet;
    std::unordered_set<uint32_t> restrictSet;
    std::unordered_set<uint32_t> volatileSet;
    std::unordered_set<uint32_t> coherentSet;
    std::unordered_set<uint32_t> nonWritableSet;
    std::unordered_set<uint32_t> nonReadableSet;

    struct MemDec {
        uint16_t offset = 0xFFFFu;
        bool hasOffset = false;
        uint16_t matStride = 0u;
        bool hasMatStride = false;
        bool hasRowMajor = false;
        bool hasColMajor = false;
        bool hasRestrict = false;
        bool hasCullDistance = false;
        uint16_t flags = 0u;
    };
    std::map<std::pair<uint32_t, uint32_t>, MemDec> memDecs;
    std::set<std::pair<uint32_t, uint32_t>> cullDistanceMembers;
    std::unordered_map<uint32_t, std::string> structAbiNames;
    uint32_t pushConstStructSpvId = 0u;

    // Compute workgroup size sources (stage == COMPUTE only).
    bool hasLocalSize = false;
    uint32_t localSize[3] = { 0u, 0u, 0u };
    bool hasLocalSizeId = false;
    uint32_t localSizeIdSpv[3] = { 0u, 0u, 0u };
    uint32_t workgroupSizeConstSpvId = 0u;
    uint16_t computeMetaIdx = 0xFFFFu;

    std::unordered_map<uint32_t, uint16_t> spvToTypeId;
    std::unordered_map<uint32_t, uint16_t> spvToConstId;
    std::unordered_map<uint32_t, uint16_t> spvToGlobalId;
    uint32_t featureFlags = 0u;
};

bool validateSingleEntryPoint(IRContext* ctx, uint8_t stage, const std::string& prefix,
        uint32_t& outEntryFnId, std::string& outError) {
    outEntryFnId = 0u;
    Module* mod = ctx->module();
    uint32_t epCount = 0u;
    const Instruction* epInst = nullptr;
    for (const Instruction& ep : mod->entry_points()) {
        ++epCount;
        epInst = &ep;
    }
    if (epCount != 1u || !epInst) {
        outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, 0u,
                "expected exactly 1 OpEntryPoint, found " + std::to_string(epCount));
        return false;
    }
    if (epInst->NumInOperands() < 3u || !hasSingleWordOperand(*epInst, 0u) ||
            !hasSingleWordOperand(*epInst, 1u)) {
        outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, 0u,
                "malformed OpEntryPoint operands");
        return false;
    }
    std::string epName;
    if (!extractLiteralString(*epInst, 2u, epName)) {
        outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint,
                epInst->GetSingleWordInOperand(1u),
                "malformed or invalid UTF-8 OpEntryPoint name literal string");
        return false;
    }
    const auto execModel = spv::ExecutionModel(epInst->GetSingleWordInOperand(0u));
    spv::ExecutionModel expectedModel = spv::ExecutionModel::Vertex;
    if (stage == uint8_t(filament::backend::ShaderStage::VERTEX)) {
        expectedModel = spv::ExecutionModel::Vertex;
    } else if (stage == uint8_t(filament::backend::ShaderStage::FRAGMENT)) {
        expectedModel = spv::ExecutionModel::Fragment;
    } else if (stage == uint8_t(filament::backend::ShaderStage::COMPUTE)) {
        expectedModel = spv::ExecutionModel::GLCompute;
    } else {
        outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, 0u,
                "unsupported shader stage value " + std::to_string(stage));
        return false;
    }
    const uint32_t fnId = epInst->GetSingleWordInOperand(1u);
    if (execModel != expectedModel) {
        outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, fnId,
                "ExecutionModel (" + std::to_string(uint32_t(execModel)) +
                ") does not match InputEntry::stage (" + std::to_string(stage) + ")");
        return false;
    }
    Function* fn = ctx->GetFunction(fnId);
    if (!fn || fn->IsDeclaration()) {
        outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, fnId,
                "entry point function is missing or declaration-only");
        return false;
    }
    bool hasParam = false;
    fn->ForEachParam([&](const Instruction*) { hasParam = true; });
    if (hasParam) {
        outError = formatEntryOpId(prefix, spv::Op::OpFunction, fnId,
                "entry point function must take 0 parameters");
        return false;
    }
    Instruction* retTy = ctx->get_def_use_mgr()->GetDef(fn->type_id());
    if (!retTy || retTy->opcode() != spv::Op::OpTypeVoid) {
        outError = formatEntryOpId(prefix, spv::Op::OpFunction, fnId,
                "entry point function must return OpTypeVoid");
        return false;
    }
    outEntryFnId = fnId;
    return true;
}

bool runStageAOnEntry(const InputEntry& entry, const EncodeOptions& opts, bool isOptimized,
        AbiSymbolTable& abiSyms, PreparedEntry& pe, std::string& outError) {
    const std::string& prefix = pe.prefix;
    if (entry.spirv.size() < kSpirvHeaderWords || entry.spirv[0] != kSpirvMagic) {
        outError = "UirEncoder: " + prefix + ": invalid SPIR-V header or empty binary";
        return false;
    }

    std::string diag;
    {
        SpirvTools tools(SPV_ENV_UNIVERSAL_1_3);
        tools.SetMessageConsumer(makeDiagnosticConsumer(diag));
        if (!tools.Validate(entry.spirv.data(), entry.spirv.size())) {
            outError = "UirEncoder: " + prefix + ": input SPIR-V 1.3 validation failed" +
                    (diag.empty() ? "" : (": " + diag));
            return false;
        }
    }

    if (!pe.diagSink) {
        pe.diagSink = std::make_unique<std::string>();
    }
    pe.diagSink->clear();
    pe.ctx = spvtools::BuildModule(SPV_ENV_UNIVERSAL_1_3, makeDiagnosticConsumer(*pe.diagSink),
            entry.spirv.data(), entry.spirv.size(), /*extra_line_tracking=*/false);
    if (!pe.ctx || !pe.ctx->module()) {
        outError = "UirEncoder: " + prefix + ": failed to parse input SPIR-V module" +
                (pe.diagSink->empty() ? "" : (": " + *pe.diagSink));
        return false;
    }

    uint32_t preStripEntryFnId = 0u;
    if (!validateSingleEntryPoint(pe.ctx.get(), uint8_t(entry.stage), prefix,
            preStripEntryFnId, outError)) {
        return false;
    }

    if (!applyClipDistanceFixupIfNeeded(entry, prefix, *pe.diagSink, pe.ctx, outError)) {
        return false;
    }
    if (!validateSingleEntryPoint(pe.ctx.get(), uint8_t(entry.stage), prefix,
            preStripEntryFnId, outError)) {
        return false;
    }

    if (!harvestAbiNamesPreStrip(pe.ctx.get(), uint8_t(entry.stage), prefix, abiSyms,
            pe.abiNames, pe.preStripFuncNames, outError)) {
        return false;
    }

    uint32_t preStripSentinelId = 0u;
    if (!findAndMarkClipSpaceSentinel(pe.ctx.get(), preStripEntryFnId, prefix,
            preStripSentinelId, outError)) {
        return false;
    }

    // Strip debug info, then immediately re-attach a single canonical OpName for the sentinel so
    // CompactIdsPass remaps it and EliminateDeadFunctionsPass drops it when uncalled.
    {
        PassManager pm;
        pm.SetTargetEnv(SPV_ENV_UNIVERSAL_1_3);
        pm.SetMessageConsumer(makeDiagnosticConsumer(diag));
        pm.AddPass<spvtools::opt::StripDebugInfoPass>();
        if (!runPassManagerChecked(pe.ctx.get(), pm, prefix, "StripDebugInfoPass",
                diag, outError)) {
            return false;
        }
    }
    if (preStripSentinelId != 0u) {
        auto nameInst = std::make_unique<Instruction>(
                pe.ctx.get(), spv::Op::OpName, 0u, 0u,
                Instruction::OperandList{
                        { SPV_OPERAND_TYPE_ID, { preStripSentinelId } },
                        { SPV_OPERAND_TYPE_LITERAL_STRING,
                          packLiteralStringWords(kClipSpaceSentinelName) },
                });
        pe.ctx->AddDebug2Inst(std::move(nameInst));
    }

    // Conditionally flatten OpGroupDecorate / OpGroupMemberDecorate strictly post-StripDebugInfo.
    if (!flattenGroupDecorationsIfPresent(pe.ctx.get(), prefix, diag, outError)) {
        return false;
    }

    if (!isOptimized) {
        // Un-inlined debug mode (NONE / PREPROCESSOR): keep helper functions and Private globals
        // intact while pruning statically dead branches and unreachable functions.
        PassManager pm;
        pm.SetTargetEnv(SPV_ENV_UNIVERSAL_1_3);
        pm.SetMessageConsumer(makeDiagnosticConsumer(diag));
        pm.AddPass<spvtools::opt::DeadBranchElimPass>();
        pm.AddPass<spvtools::opt::EliminateDeadFunctionsPass>();
        pm.AddPass<spvtools::opt::CompactIdsPass>();
        if (!runPassManagerChecked(pe.ctx.get(), pm, prefix, "StageA-Debug", diag, outError)) {
            return false;
        }
    } else {
        // Pre-inline structuring (PERFORMANCE / SIZE).
        {
            PassManager pm;
            pm.SetTargetEnv(SPV_ENV_UNIVERSAL_1_3);
            pm.SetMessageConsumer(makeDiagnosticConsumer(diag));
            pm.AddPass<spvtools::opt::WrapOpKill>();
            pm.AddPass<spvtools::opt::DeadBranchElimPass>();
            if (!runPassManagerChecked(pe.ctx.get(), pm, prefix, "WrapOpKill/DeadBranchElim",
                    diag, outError)) {
                return false;
            }
        }

        bool cmrChanged = false;
        bool hasLoopMultiReturnCallee = false;
        std::string cmrErr;
        if (!runCalleeMergeReturnPass(pe.ctx.get(), cmrChanged, hasLoopMultiReturnCallee, cmrErr)) {
            outError = "UirEncoder: " + prefix + ": CalleeMergeReturnPass failed: " + cmrErr;
            return false;
        }
        (void)cmrChanged;
        if (pe.ctx->id_overflow()) {
            outError = "UirEncoder: " + prefix +
                    ": SPIR-V ID bound overflow in CalleeMergeReturnPass";
            return false;
        }

        if (hasLoopMultiReturnCallee) {
            std::unordered_set<uint32_t> preMergeFnVars;
            for (Function& fn : *pe.ctx->module()) {
                if (fn.IsDeclaration() || !fn.entry()) {
                    continue;
                }
                for (const Instruction& ins : *fn.entry()) {
                    if (ins.opcode() == spv::Op::OpVariable && ins.result_id() != 0u) {
                        preMergeFnVars.insert(ins.result_id());
                    }
                }
            }

            PassManager pm;
            pm.SetTargetEnv(SPV_ENV_UNIVERSAL_1_3);
            pm.SetMessageConsumer(makeDiagnosticConsumer(diag));
            pm.AddPass<spvtools::opt::CFGCleanupPass>();
            pm.AddPass<spvtools::opt::DeadBranchElimPass>();
            pm.AddPass<spvtools::opt::MergeReturnPass>();
            if (!runPassManagerChecked(pe.ctx.get(), pm, prefix, "MergeReturnFallback",
                    diag, outError)) {
                return false;
            }

            // Desugar Function-scope OpVariable initializers newly synthesized by MergeReturnPass
            // (e.g. %returnFlag = OpVariable %ptr_bool Function %false) into leading OpStore
            // instructions, keeping pre-existing user-supplied initializers untouched for A21.
            bool desugaredAny = false;
            for (Function& fn : *pe.ctx->module()) {
                if (fn.IsDeclaration() || !fn.entry()) {
                    continue;
                }
                BasicBlock* entryBb = fn.entry().get();
                std::vector<std::pair<uint32_t, uint32_t>> pendingStores;
                for (Instruction& ins : *entryBb) {
                    if (ins.opcode() != spv::Op::OpVariable) {
                        continue;
                    }
                    if (ins.NumInOperands() == 2u && preMergeFnVars.count(ins.result_id()) == 0u) {
                        const uint32_t varId = ins.result_id();
                        if (varId == 0u || !hasSingleWordOperand(ins, 0u) ||
                                !hasSingleWordOperand(ins, 1u) ||
                                spv::StorageClass(ins.GetSingleWordInOperand(0u)) !=
                                        spv::StorageClass::Function) {
                            outError = formatEntryOpId(prefix, spv::Op::OpVariable, varId,
                                    "malformed MergeReturnPass synthesized OpVariable initializer");
                            return false;
                        }
                        const uint32_t initId = ins.GetSingleWordInOperand(1u);
                        if (initId == 0u) {
                            outError = formatEntryOpId(prefix, spv::Op::OpVariable, varId,
                                    "invalid MergeReturnPass synthesized OpVariable initializer "
                                    "ID");
                            return false;
                        }
                        pe.ctx->ForgetUses(&ins);
                        ins.RemoveInOperand(1u);
                        pe.ctx->AnalyzeUses(&ins);
                        pendingStores.emplace_back(varId, initId);
                    }
                }
                if (!pendingStores.empty()) {
                    auto insertIt = entryBb->begin();
                    while (insertIt != entryBb->end() &&
                            (insertIt->opcode() == spv::Op::OpVariable ||
                                    insertIt->opcode() == spv::Op::OpNop)) {
                        ++insertIt;
                    }
                    for (const auto& [varId, initId] : pendingStores) {
                        insertIt.InsertBefore(std::make_unique<Instruction>(
                                pe.ctx.get(), spv::Op::OpStore, 0u, 0u,
                                Instruction::OperandList{
                                        { SPV_OPERAND_TYPE_ID, { varId } },
                                        { SPV_OPERAND_TYPE_ID, { initId } },
                                }));
                    }
                    desugaredAny = true;
                }
            }
            if (desugaredAny) {
                pe.ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);
                if (pe.ctx->id_overflow()) {
                    outError = "UirEncoder: " + prefix +
                            ": SPIR-V ID bound overflow desugaring MergeReturnPass variables";
                    return false;
                }
            }
        }

        {
            PassManager inlinePm;
            inlinePm.SetTargetEnv(SPV_ENV_UNIVERSAL_1_3);
            inlinePm.SetMessageConsumer(makeDiagnosticConsumer(diag));
            inlinePm.AddPass<spvtools::opt::InlineExhaustivePass>();
            inlinePm.AddPass<spvtools::opt::CompactIdsPass>();
            inlinePm.AddPass<spvtools::opt::EliminateDeadFunctionsPass>();
            inlinePm.AddPass<spvtools::opt::AggressiveDCEPass>(false, false);
            if (!runPassManagerChecked(pe.ctx.get(), inlinePm, prefix, "StageA-Inline",
                    diag, outError)) {
                return false;
            }
        }

        // Skip PrivateToLocalPass when any defined non-entry function other than the clip-space
        // fixup sentinel or a trivial { OpKill } / { OpTerminateInvocation } helper survives
        // inlining: SPIRV-Tools' pass demotes Private globals referenced solely inside one callee
        // into per-call Function locals, silently breaking cross-call state (e.g. DontInline
        // helpers). The sentinel is marked DontInline solely to preserve its call site for later
        // lowering and its body is never emitted as a runtime callee.
        std::unordered_set<uint32_t> ignoredFnIds;
        for (const Instruction& ep : pe.ctx->module()->entry_points()) {
            if (hasSingleWordOperand(ep, 1u)) {
                ignoredFnIds.insert(ep.GetSingleWordInOperand(1u));
            }
        }
        if (preStripSentinelId != 0u) {
            std::string nm;
            for (const Instruction& d : pe.ctx->module()->debugs2()) {
                if (d.opcode() == spv::Op::OpName && hasSingleWordOperand(d, 0u) &&
                        extractLiteralString(d, 1u, nm) && nm == kClipSpaceSentinelName) {
                    ignoredFnIds.insert(d.GetSingleWordInOperand(0u));
                }
            }
        }
        DefUseManager* postInlineDefUse = pe.ctx->get_def_use_mgr();
        bool hasSurvivingNonEntryCallee = false;
        for (const Function& fn : *pe.ctx->module()) {
            if (fn.cbegin() == fn.cend() || ignoredFnIds.count(fn.result_id()) != 0u) {
                continue;
            }
            if (!isTrivialKillHelper(postInlineDefUse, fn, /*entryFnId=*/0u,
                    /*sentinelFnId=*/0u)) {
                hasSurvivingNonEntryCallee = true;
                break;
            }
        }

        PassManager pm;
        pm.SetTargetEnv(SPV_ENV_UNIVERSAL_1_3);
        pm.SetMessageConsumer(makeDiagnosticConsumer(diag));
        if (!hasSurvivingNonEntryCallee) {
            pm.AddPass<spvtools::opt::PrivateToLocalPass>();
        }
        // Pass scalarReplacementLimit verbatim: 0 means unlimited in ScalarReplacementPass.
        pm.AddPass<spvtools::opt::ScalarReplacementPass>(opts.scalarReplacementLimit);
        pm.AddPass<spvtools::opt::CompactIdsPass>();
        pm.AddPass<spvtools::opt::LocalAccessChainConvertPass>();
        pm.AddPass<spvtools::opt::LocalSingleBlockLoadStoreElimPass>();
        pm.AddPass<spvtools::opt::LocalSingleStoreElimPass>();
        pm.AddPass<spvtools::opt::AggressiveDCEPass>(false, false);
        pm.AddPass<spvtools::opt::SSARewritePass>();
        pm.AddPass<spvtools::opt::AggressiveDCEPass>(false, false);
        pm.AddPass<spvtools::opt::CCPPass>();
        pm.AddPass<spvtools::opt::AggressiveDCEPass>(false, false);
        pm.AddPass<spvtools::opt::RedundancyEliminationPass>();
        pm.AddPass<spvtools::opt::CombineAccessChains>();
        pm.AddPass<spvtools::opt::VectorDCE>();
        pm.AddPass<spvtools::opt::DeadInsertElimPass>();
        pm.AddPass<spvtools::opt::DeadBranchElimPass>();
        pm.AddPass<spvtools::opt::IfConversion>();
        pm.AddPass<spvtools::opt::CopyPropagateArrays>();
        pm.AddPass<spvtools::opt::ReduceLoadSize>(0.9);
        pm.AddPass<spvtools::opt::AggressiveDCEPass>(false, false);
        pm.AddPass<spvtools::opt::BlockMergePass>();
        pm.AddPass<spvtools::opt::RedundancyEliminationPass>();
        pm.AddPass<spvtools::opt::DeadBranchElimPass>();
        pm.AddPass<spvtools::opt::BlockMergePass>();
        pm.AddPass<spvtools::opt::CompactIdsPass>();
        if (!runPassManagerChecked(pe.ctx.get(), pm, prefix, "StageA-Opt", diag, outError)) {
            return false;
        }

        if (foldCompositeExtractsSafe(pe.ctx.get())) {
            PassManager cleanPm;
            cleanPm.SetTargetEnv(SPV_ENV_UNIVERSAL_1_3);
            cleanPm.SetMessageConsumer(makeDiagnosticConsumer(diag));
            cleanPm.AddPass<spvtools::opt::AggressiveDCEPass>(false, false);
            cleanPm.AddPass<spvtools::opt::DeadBranchElimPass>();
            cleanPm.AddPass<spvtools::opt::BlockMergePass>();
            cleanPm.AddPass<spvtools::opt::RedundancyEliminationPass>();
            cleanPm.AddPass<spvtools::opt::AggressiveDCEPass>(false, false);
            cleanPm.AddPass<spvtools::opt::CompactIdsPass>();
            if (!runPassManagerChecked(pe.ctx.get(), cleanPm, prefix, "StageA-PostFoldCleanup",
                    diag, outError)) {
                return false;
            }
        }
    }

    if (!validateSingleEntryPoint(pe.ctx.get(), uint8_t(entry.stage), prefix,
            pe.entryFnId, outError)) {
        return false;
    }

    // Recover compacted sentinel function ID from the preserved OpName, then remove the OpName.
    pe.sentinelFuncId = 0u;
    std::vector<Instruction*> sentinelNameInsts;
    std::string nm;
    for (Instruction& d : pe.ctx->module()->debugs2()) {
        if (d.opcode() == spv::Op::OpName && hasSingleWordOperand(d, 0u) &&
                extractLiteralString(d, 1u, nm) && nm == kClipSpaceSentinelName) {
            const uint32_t sid = d.GetSingleWordInOperand(0u);
            if (pe.ctx->GetFunction(sid) != nullptr) {
                if (pe.sentinelFuncId != 0u && pe.sentinelFuncId != sid) {
                    outError = formatEntryOpId(prefix, spv::Op::OpFunction, sid,
                            "multiple post-StageA sentinel functions found");
                    return false;
                }
                pe.sentinelFuncId = sid;
            }
            sentinelNameInsts.push_back(&d);
        }
    }
    for (Instruction* ni : sentinelNameInsts) {
        pe.ctx->KillInst(ni);
    }

    pe.killHelperFuncIds.clear();
    if (isOptimized) {
        DefUseManager* defUse = pe.ctx->get_def_use_mgr();
        for (const Function& fn : *pe.ctx->module()) {
            if (isTrivialKillHelper(defUse, fn, pe.entryFnId, pe.sentinelFuncId)) {
                pe.killHelperFuncIds.insert(fn.result_id());
            }
        }
    }
    return true;
}

// ============================================================================
// Stage C: MaterialInfo & Metal Sideband (MAT_UIRS) Collection (Direct Metadata)
// ============================================================================

bool mapDescTypeToKindFmt(filament::backend::DescriptorType type,
        uint8_t& outKind, uint8_t& outFmt, bool& outIsInputAttachment) noexcept {
    using DT = filament::backend::DescriptorType;
    outIsInputAttachment = false;
    switch (type) {
        case DT::UNIFORM_BUFFER:              outKind = 0u; outFmt = 0u; return true;
        case DT::SHADER_STORAGE_BUFFER:       outKind = 1u; outFmt = 0u; return true;
        case DT::SAMPLER_2D_FLOAT:
        case DT::SAMPLER_2D_DEPTH:            outKind = 2u; outFmt = 0u; return true;
        case DT::SAMPLER_2D_INT:              outKind = 2u; outFmt = 1u; return true;
        case DT::SAMPLER_2D_UINT:             outKind = 2u; outFmt = 2u; return true;
        case DT::SAMPLER_2D_ARRAY_FLOAT:
        case DT::SAMPLER_2D_ARRAY_DEPTH:      outKind = 3u; outFmt = 0u; return true;
        case DT::SAMPLER_2D_ARRAY_INT:        outKind = 3u; outFmt = 1u; return true;
        case DT::SAMPLER_2D_ARRAY_UINT:       outKind = 3u; outFmt = 2u; return true;
        case DT::SAMPLER_CUBE_FLOAT:
        case DT::SAMPLER_CUBE_DEPTH:          outKind = 4u; outFmt = 0u; return true;
        case DT::SAMPLER_CUBE_INT:            outKind = 4u; outFmt = 1u; return true;
        case DT::SAMPLER_CUBE_UINT:           outKind = 4u; outFmt = 2u; return true;
        case DT::SAMPLER_3D_FLOAT:            outKind = 5u; outFmt = 0u; return true;
        case DT::SAMPLER_3D_INT:              outKind = 5u; outFmt = 1u; return true;
        case DT::SAMPLER_3D_UINT:             outKind = 5u; outFmt = 2u; return true;
        case DT::SAMPLER_EXTERNAL:            outKind = 6u; outFmt = 0u; return true;
        case DT::SAMPLER_CUBE_ARRAY_FLOAT:
        case DT::SAMPLER_CUBE_ARRAY_DEPTH:    outKind = 7u; outFmt = 0u; return true;
        case DT::SAMPLER_CUBE_ARRAY_INT:      outKind = 7u; outFmt = 1u; return true;
        case DT::SAMPLER_CUBE_ARRAY_UINT:     outKind = 7u; outFmt = 2u; return true;
        case DT::SAMPLER_2D_MS_FLOAT:         outKind = 8u; outFmt = 0u; return true;
        case DT::SAMPLER_2D_MS_INT:           outKind = 8u; outFmt = 1u; return true;
        case DT::SAMPLER_2D_MS_UINT:          outKind = 8u; outFmt = 2u; return true;
        case DT::SAMPLER_2D_MS_ARRAY_FLOAT:   outKind = 9u; outFmt = 0u; return true;
        case DT::SAMPLER_2D_MS_ARRAY_INT:     outKind = 9u; outFmt = 1u; return true;
        case DT::SAMPLER_2D_MS_ARRAY_UINT:    outKind = 9u; outFmt = 2u; return true;
        case DT::INPUT_ATTACHMENT:
            outKind = 10u;
            outFmt = 0u;
            outIsInputAttachment = true;
            return true;
        default:
            return false;
    }
}

void populateMaterialInfoSymbols(const MaterialInfo& info, AbiSymbolTable& abiSyms) {
    const uint32_t perMatSet = uint32_t(filament::DescriptorSetBindingPoints::PER_MATERIAL);
    for (const auto& s : info.sib.getSamplerInfoList()) {
        if (s.type == filament::SamplerInterfaceBlock::Type::SAMPLER_EXTERNAL) {
            abiSyms.externalSamplerDescs.insert({ perMatSet, uint32_t(s.binding) });
        }
    }
    if (info.subpass.isValid && info.subpass.block.c_str() &&
            info.subpass.block.c_str()[0] != '\0' && info.subpass.name.c_str() &&
            info.subpass.name.c_str()[0] != '\0') {
        utils::CString uniformName = filament::SamplerInterfaceBlock::generateUniformName(
                info.subpass.block.c_str(), info.subpass.name.c_str());
        if (uniformName.c_str() && uniformName.c_str()[0] != '\0') {
            abiSyms.subpassInfoNames[uint32_t(info.subpass.attachmentIndex)] =
                    std::string(uniformName.c_str());
        }
    }
}

std::string resolvePushConstantFieldName(const EntryAbiNames& entryAbi,
        const AbiSymbolTable& abiSyms, uint8_t stage, uint32_t memberIdx) {
    if (memberIdx < entryAbi.pushConstFieldNames.size() &&
            !entryAbi.pushConstFieldNames[memberIdx].empty()) {
        return entryAbi.pushConstFieldNames[memberIdx];
    }
    if (stage < 3u && memberIdx < abiSyms.pushConstFieldNames[stage].size() &&
            !abiSyms.pushConstFieldNames[stage][memberIdx].empty()) {
        return abiSyms.pushConstFieldNames[stage][memberIdx];
    }
    uint32_t stageOrdinal = 0u;
    for (const auto& pc : filamat::PUSH_CONSTANTS) {
        if (uint8_t(pc.stage) == stage) {
            if (stageOrdinal == memberIdx && !pc.name.empty()) {
                return std::string(pc.name.c_str());
            }
            ++stageOrdinal;
        }
    }
    return "pc" + std::to_string(memberIdx);
}

bool buildMetalSidebandProfiles(const std::vector<const InputEntry*>& sortedEntries,
        const EncodeOptions& opts, std::vector<PreparedEntry>& prepared,
        std::vector<std::vector<RawDescEntry>>& outUniqueProfiles,
        std::vector<uint8_t>& outEntryProfileIdx,
        std::string& outError) {
    outUniqueProfiles.clear();
    outEntryProfileIdx.assign(sortedEntries.size(), 0u);
    if (!opts.emitMetalSideband) {
        return true;
    }

    std::vector<PreparedEntry*> entryToPrepared(sortedEntries.size(), nullptr);
    for (PreparedEntry& pe : prepared) {
        if (pe.entryIdx < entryToPrepared.size()) {
            entryToPrepared[pe.entryIdx] = &pe;
        }
    }

    for (size_t i = 0u; i < sortedEntries.size(); ++i) {
        const InputEntry& entry = *sortedEntries[i];
        const std::string prefix = formatEntryPrefix(entry);
        const auto stage = entry.stage;
        uint8_t stBit = 0u;
        if (stage == filament::backend::ShaderStage::VERTEX) {
            stBit = 0x01u;
        } else if (stage == filament::backend::ShaderStage::FRAGMENT) {
            stBit = 0x02u;
        } else if (stage == filament::backend::ShaderStage::COMPUTE) {
            stBit = kMslComputeStageBit;
        } else {
            outError = "UirEncoder: " + prefix + ": unsupported stage for Metal sideband";
            return false;
        }

        std::vector<RawDescEntry> profile;
        uint32_t dynCounter = 0u;

        for (size_t setIdx = 0u; setIdx < entry.metalDescriptors.size(); ++setIdx) {
            if (setIdx >= kMaxMslDescriptorSets) {
                outError = "UirEncoder: " + prefix + ": Metal descriptor set index " +
                        std::to_string(setIdx) + " exceeds limit 3";
                return false;
            }
            const DescriptorSetInfo& setInfo = entry.metalDescriptors[setIdx];
            if (setInfo.empty()) {
                continue;
            }
            std::vector<const DescriptorInfo*> sortedDescs;
            sortedDescs.reserve(setInfo.size());
            for (const DescriptorInfo& di : setInfo) {
                sortedDescs.push_back(&di);
            }
            std::sort(sortedDescs.begin(), sortedDescs.end(),
                    [](const DescriptorInfo* a, const DescriptorInfo* b) {
                        return std::get<1>(*a).binding < std::get<1>(*b).binding;
                    });

            bool hasPrevBinding = false;
            uint32_t prevBinding = 0u;
            for (const DescriptorInfo* diPtr : sortedDescs) {
                const utils::CString& rawName = std::get<0>(*diPtr);
                const auto& layout = std::get<1>(*diPtr);
                const auto& samplerOpt = std::get<2>(*diPtr);
                const uint32_t binding = uint32_t(layout.binding);
                if (binding > 0xFFu) {
                    outError = "UirEncoder: " + prefix + ": Metal descriptor binding " +
                            std::to_string(binding) + " in set " + std::to_string(setIdx) +
                            " exceeds uint8_t";
                    return false;
                }
                if (hasPrevBinding && binding == prevBinding) {
                    outError = "UirEncoder: " + prefix + ": duplicate Metal descriptor binding " +
                            std::to_string(binding) + " in set " + std::to_string(setIdx);
                    return false;
                }
                hasPrevBinding = true;
                prevBinding = binding;

                uint8_t kind = 0u;
                uint8_t fmt = 0u;
                bool isInputAtt = false;
                if (!mapDescTypeToKindFmt(layout.type, kind, fmt, isInputAtt)) {
                    outError = "UirEncoder: " + prefix + ": unknown DescriptorType (" +
                            std::to_string(uint32_t(layout.type)) + ") at set " +
                            std::to_string(setIdx) + " binding " + std::to_string(binding);
                    return false;
                }
                if (samplerOpt.has_value() && samplerOpt->multisample) {
                    if (samplerOpt->format == filament::backend::SamplerFormat::SHADOW) {
                        outError = "UirEncoder: " + prefix +
                                ": multisample shadow sampler is not supported at set " +
                                std::to_string(setIdx) + " binding " + std::to_string(binding);
                        return false;
                    }
                    if (kind == 2u) {
                        kind = 8u;
                    } else if (kind == 3u) {
                        kind = 9u;
                    } else if (kind != 8u && kind != 9u) {
                        outError = "UirEncoder: " + prefix +
                                ": unsupported multisample sampler kind at set " +
                                std::to_string(setIdx) + " binding " + std::to_string(binding);
                        return false;
                    }
                }

                const bool hasDyn = any(
                        layout.flags & filament::backend::DescriptorFlags::DYNAMIC_OFFSET);
                if (hasDyn && (isInputAtt || kind > 1u)) {
                    outError = "UirEncoder: " + prefix +
                            ": DYNAMIC_OFFSET flag set on non-buffer descriptor at set " +
                            std::to_string(setIdx) + " binding " + std::to_string(binding);
                    return false;
                }
                // Increment dynCounter across sets 0..3 in ascending binding order BEFORE stage
                // filtering to match GLSLPostProcessor::spirvToMsl().
                uint8_t myDynPlus1 = 0u;
                if (hasDyn) {
                    ++dynCounter;
                    if (dynCounter > kMaxDynamicOffsetSlots) {
                        outError = "UirEncoder: " + prefix +
                                ": Metal dynamic-offset buffer count (" +
                                std::to_string(dynCounter) + ") exceeds 2-bit stageMask limit (3)";
                        return false;
                    }
                    myDynPlus1 = uint8_t(dynCounter);
                }

                if (!filament::backend::hasShaderType(layout.stageFlags, stage)) {
                    continue;
                }
                if (isInputAtt) {
                    continue;
                }

                const char* cstr = rawName.c_str();
                if (!cstr || cstr[0] == '\0') {
                    outError = "UirEncoder: " + prefix +
                            ": empty Metal descriptor name at set " + std::to_string(setIdx) +
                            " binding " + std::to_string(binding);
                    return false;
                }
                std::string name(cstr, rawName.size());
                if (containsEmbeddedNul(name)) {
                    outError = "UirEncoder: " + prefix +
                            ": Metal descriptor name contains embedded NUL at set " +
                            std::to_string(setIdx) + " binding " + std::to_string(binding);
                    return false;
                }

                std::string typeName;
                std::string fieldName = name;
                if (kind <= 1u) {
                    typeName = name;
                    fieldName[0] = static_cast<char>(
                            std::tolower(static_cast<unsigned char>(fieldName[0])));
                }
                if (entryToPrepared[i]) {
                    entryToPrepared[i]->abiNames.metalDescNames[{ uint32_t(setIdx), binding }] = {
                        fieldName, typeName
                    };
                }

                RawDescEntry rde{};
                rde.set = uint8_t(setIdx);
                rde.binding = uint8_t(binding);
                rde.stageMask = uint8_t(stBit | uint8_t(myDynPlus1 << 2u));
                rde.kindAndFlags = uint8_t(kind | uint8_t(fmt << 5u) | (hasDyn ? 0x80u : 0u));
                rde.name = std::move(fieldName);
                rde.typeName = std::move(typeName);
                profile.push_back(std::move(rde));
            }
        }

        size_t foundIdx = outUniqueProfiles.size();
        for (size_t p = 0u; p < outUniqueProfiles.size(); ++p) {
            if (outUniqueProfiles[p] == profile) {
                foundIdx = p;
                break;
            }
        }
        if (foundIdx == outUniqueProfiles.size()) {
            if (outUniqueProfiles.size() >= kMaxMslProfiles) {
                outError = "UirEncoder: " + prefix +
                        ": unique Metal sideband profile count exceeds 4-bit limit (16)";
                return false;
            }
            outUniqueProfiles.push_back(std::move(profile));
        }
        outEntryProfileIdx[i] = uint8_t(foundIdx);
    }
    return true;
}

// ============================================================================
// Module-Wide Pool Builder (3ba9753ff Decoupled Wire Layout, Checked Bounds)
// ============================================================================

struct ModuleBuilder {
    const SharedIdDictionary& sharedDict = getFilamentSharedIdDictionary();

    std::vector<uint8_t> stringPool = { 0u };
    std::unordered_map<std::string, uint16_t> stringMap;

    // Types: 0..63 built-ins, 64..95 shared (sparse u32 mask), >= 96 material-local (< 0xFFFF).
    uint32_t sharedTypeMask = 0u;
    TypeRecord sharedTypes[kSharedTypeCount] = {};
    std::vector<TypeRecord> matTypes;
    std::vector<StructFieldRecord> fields;
    uint32_t totalStructFieldRefs = 0u;
    std::unordered_map<std::string, uint16_t> typeMap;

    // Constants: 0..31 built-ins, >= 32 stored (< 0xFFFF; 0xFFFF is kInvalidConstId).
    std::vector<ConstRecord> storedConsts;
    std::vector<uint32_t> constLit32;
    std::unordered_map<uint32_t, uint16_t> lit32Map;
    std::vector<uint16_t> constChildren;
    uint32_t totalConstChildRefs = 0u;
    std::unordered_map<std::string, uint16_t> constMap;

    // Globals: 0..63 shared (sparse u64 mask), >= 64 material-local (< 0xFFFF).
    uint64_t sharedGlobalMask = 0u;
    GlobalRecord sharedGlobals[kSharedGlobalCount] = {};
    std::vector<GlobalRecord> matGlobals;
    std::unordered_map<std::string, uint16_t> globalMap;
    std::vector<uint16_t> ifaceGlobalPool;

    std::vector<EntryRecord> entries;
    std::vector<ComputeEntryMeta> computeMetas;
    std::vector<FuncRecord> funcs;
    std::vector<LocalVarDecl> localVars;
    std::vector<FuncExtMeta> funcExtMeta; // Parallel 1:1 with funcs (pushed in lockstep).
    uint32_t totalFuncParamRefs = 0u;     // Enforces kMaxTotalFuncParamRefs (131072).
    bool needsFuncExt = false;            // Emits HDR_HAS_FUNC_EXT iff true.
    std::unordered_map<std::string, uint16_t> funcDedupMap;
    // Non-entry FuncExtMeta slice dedup: raw sorted uint16_t[] bytes -> ifaceGlobalPool start.
    std::unordered_map<std::string, uint32_t> ifaceSliceDedupMap;

    std::vector<RawBlockRecord> blocks;
    std::vector<uint8_t> opcodes;
    std::vector<uint8_t> typetags;
    std::vector<uint8_t> operands;
    std::unordered_map<std::string, uint32_t> blockDedupMap;
    uint32_t totalBlocksCreated = 0u;

    const char* getStr(uint16_t off) const noexcept {
        if (off >= stringPool.size()) {
            return "";
        }
        return reinterpret_cast<const char*>(stringPool.data() + off);
    }

    const TypeRecord* tryGetType(uint16_t id) const noexcept {
        if (id < kBuiltinTypeCount) {
            if (id != 0u && kBuiltinTypes[id].kind == 0u) {
                return nullptr;
            }
            return &kBuiltinTypes[id];
        }
        if (id < kMaterialTypeBase) {
            const uint32_t slot = uint32_t(id - kSharedTypeBase);
            if (slot >= kSharedTypeCount || (sharedTypeMask & (uint32_t(1u) << slot)) == 0u) {
                return nullptr;
            }
            return &sharedTypes[slot];
        }
        const size_t idx = size_t(id - kMaterialTypeBase);
        if (idx >= matTypes.size()) {
            return nullptr;
        }
        return &matTypes[idx];
    }

    const ConstRecord* tryGetConst(uint16_t id) const noexcept {
        if (id < kBuiltinConstCount) {
            return (id < 28u) ? &kBuiltinConsts[id] : nullptr;
        }
        const size_t idx = size_t(id - kBuiltinConstCount);
        if (idx >= storedConsts.size()) {
            return nullptr;
        }
        return &storedConsts[idx];
    }

    bool tryGetConstChild(uint16_t constId, uint16_t elemIdx, uint16_t& outChild) const noexcept {
        const ConstRecord* cr = tryGetConst(constId);
        if (!cr) {
            return false;
        }
        const uint32_t pos = uint32_t(cr->payloadIdx) + uint32_t(elemIdx);
        if (constId < kBuiltinConstCount) {
            if (pos >= 16u) {
                return false;
            }
            outChild = kBuiltinConstChildren[pos];
            return true;
        }
        if (pos >= constChildren.size()) {
            return false;
        }
        outChild = constChildren[pos];
        return true;
    }

    const GlobalRecord* tryGetGlobal(uint16_t id) const noexcept {
        if (id < kSharedGlobalCount) {
            if ((sharedGlobalMask & (uint64_t(1u) << uint32_t(id))) == 0u) {
                return nullptr;
            }
            return &sharedGlobals[id];
        }
        const size_t idx = size_t(id - kMaterialGlobalBase);
        if (idx >= matGlobals.size()) {
            return nullptr;
        }
        return &matGlobals[idx];
    }

    bool internString(const std::string& s, uint16_t& outOff, std::string& outError) {
        if (s.empty()) {
            outOff = 0u;
            return true;
        }
        if (containsEmbeddedNul(s)) {
            outError = "UirEncoder: string pool entry contains embedded NUL byte";
            return false;
        }
        auto it = stringMap.find(s);
        if (it != stringMap.end()) {
            outOff = it->second;
            return true;
        }
        if (stringPool.size() > 0xFFFFu) {
            outError = "UirEncoder: SEC_STRINGS start offset exceeds uint16_t limit (65535)";
            return false;
        }
        const size_t maxU32 = size_t(std::numeric_limits<uint32_t>::max());
        if (s.size() >= maxU32 - stringPool.size()) {
            outError = "UirEncoder: SEC_STRINGS total byte size exceeds uint32_t limit";
            return false;
        }
        const uint16_t off = uint16_t(stringPool.size());
        stringPool.insert(stringPool.end(), s.begin(), s.end());
        stringPool.push_back(0u);
        stringMap.emplace(s, off);
        outOff = off;
        return true;
    }

    bool internLit32(uint32_t v, uint16_t& outIdx, std::string& outError) {
        auto it = lit32Map.find(v);
        if (it != lit32Map.end()) {
            outIdx = it->second;
            return true;
        }
        if (constLit32.size() > 0xFFFFu) {
            outError = "UirEncoder: SEC_CONSTS literal-32 pool exceeds uint16_t index (65536)";
            return false;
        }
        const uint16_t idx = uint16_t(constLit32.size());
        constLit32.push_back(v);
        lit32Map.emplace(v, idx);
        outIdx = idx;
        return true;
    }

    bool internConst(const ConstRecord& cr, uint32_t rawLitWord, const uint16_t* children,
            uint16_t childCnt, uint16_t& outId, std::string& outError) {
        const int builtinId = findBuiltinConstId(cr, rawLitWord, children, childCnt);
        if (builtinId >= 0) {
            outId = uint16_t(builtinId);
            return true;
        }
        ConstRecord copy = cr;
        const auto ck = ConstKind(copy.kind);
        if (ck == ConstKind::Scalar32 || ck == ConstKind::SpecScalar) {
            uint16_t litIdx = 0u;
            if (!internLit32(rawLitWord, litIdx, outError)) {
                return false;
            }
            copy.payloadIdx = litIdx;
        } else if (ck == ConstKind::Composite || ck == ConstKind::SpecOp) {
            copy.payloadIdx = 0u;
        }
        std::string key(reinterpret_cast<const char*>(&copy), sizeof(copy));
        if (childCnt > 0u) {
            key.append(reinterpret_cast<const char*>(children), size_t(childCnt) * 2u);
        }
        auto it = constMap.find(key);
        if (it != constMap.end()) {
            outId = it->second;
            return true;
        }
        if (childCnt > 0u) {
            if (constChildren.size() > 0xFFFFu) {
                outError = "UirEncoder: SEC_CONSTS child pool start exceeds uint16_t payloadIdx";
                return false;
            }
            if (uint32_t(childCnt) > kMaxTotalConstChildRefs - totalConstChildRefs) {
                outError = "UirEncoder: SEC_CONSTS total constant child refs exceeds 262144";
                return false;
            }
            if (size_t(childCnt) > size_t(std::numeric_limits<uint32_t>::max()) -
                    constChildren.size()) {
                outError = "UirEncoder: SEC_CONSTS child pool size exceeds uint32_t";
                return false;
            }
            copy.payloadIdx = uint16_t(constChildren.size());
            constChildren.insert(constChildren.end(), children, children + childCnt);
            totalConstChildRefs += uint32_t(childCnt);
        }
        // Strict < 0xFFFFu: constCount <= 0xFFFFu in UirReader and 0xFFFFu is kInvalidConstId.
        const size_t id = size_t(kBuiltinConstCount) + storedConsts.size();
        if (id >= 0xFFFFu) {
            outError = "UirEncoder: SEC_CONSTS constant pool exceeds maximum count (65535)";
            return false;
        }
        storedConsts.push_back(copy);
        const uint16_t id16 = uint16_t(id);
        constMap.emplace(std::move(key), id16);
        outId = id16;
        return true;
    }

    bool internType(const TypeRecord& tr, const StructFieldRecord* sfields, uint8_t fcnt,
            uint16_t& outId, std::string& outError) {
        if (fcnt == 0u) {
            const int bid = findBuiltinTypeId(tr);
            if (bid >= 0) {
                outId = uint16_t(bid);
                return true;
            }
        }
        TypeRecord keyTr = tr;
        if (TypeKind(tr.kind) == TypeKind::Struct) {
            keyTr.subTypeId = 0u;
        }
        std::string key;
        key.reserve(sizeof(keyTr) + size_t(fcnt) * sizeof(StructFieldRecord));
        key.append(reinterpret_cast<const char*>(&keyTr), sizeof(keyTr));
        if (fcnt > 0u) {
            key.append(reinterpret_cast<const char*>(sfields),
                    size_t(fcnt) * sizeof(StructFieldRecord));
        }
        auto it = typeMap.find(key);
        if (it != typeMap.end()) {
            outId = it->second;
            return true;
        }

        TypeRecord copy = tr;
        if (TypeKind(tr.kind) == TypeKind::Struct && fcnt == 0u) {
            copy.subTypeId = 0u;
        }

        int targetSharedSlot = -1;
        if (TypeKind(tr.kind) == TypeKind::Struct) {
            bool isPerVertex = false;
            for (uint8_t f = 0u; f < fcnt; ++f) {
                if ((sfields[f].flags & (FF_BUILTIN_POS | FF_BUILTIN_PTSZ | FF_BUILTIN_CLIP)) !=
                        0u) {
                    isPerVertex = true;
                    break;
                }
            }
            const int cslot = findSharedTypeSlot(sharedDict, getStr(tr.countOrNameId), isPerVertex);
            if (cslot >= 0 && uint32_t(cslot) < kSharedTypeCount &&
                    (sharedTypeMask & (uint32_t(1u) << uint32_t(cslot))) == 0u) {
                targetSharedSlot = cslot;
            }
        }

        // Check pool capacity before mutating fields.
        if (targetSharedSlot < 0) {
            const size_t nextMatId = size_t(kMaterialTypeBase) + matTypes.size();
            if (nextMatId >= 0xFFFFu) {
                outError = "UirEncoder: SEC_TYPES type pool exceeds maximum count (65535)";
                return false;
            }
        }
        if (fcnt > 0u) {
            if (fields.size() > 0xFFFFu) {
                outError = "UirEncoder: SEC_TYPES struct field start exceeds uint16_t (65535)";
                return false;
            }
            if (uint32_t(fcnt) > kMaxTotalStructFieldRefs - totalStructFieldRefs) {
                outError = "UirEncoder: SEC_TYPES total struct field refs exceeds 131072";
                return false;
            }
            copy.subTypeId = uint16_t(fields.size());
            fields.insert(fields.end(), sfields, sfields + fcnt);
            totalStructFieldRefs += uint32_t(fcnt);
        }

        if (targetSharedSlot >= 0) {
            sharedTypeMask |= (uint32_t(1u) << uint32_t(targetSharedSlot));
            sharedTypes[targetSharedSlot] = copy;
            const uint16_t cid = uint16_t(kSharedTypeBase + uint16_t(targetSharedSlot));
            typeMap.emplace(std::move(key), cid);
            outId = cid;
            return true;
        }

        const uint16_t id16 = uint16_t(size_t(kMaterialTypeBase) + matTypes.size());
        matTypes.push_back(copy);
        typeMap.emplace(std::move(key), id16);
        outId = id16;
        return true;
    }

    bool internGlobal(const GlobalRecord& gr, uint16_t& outId, std::string& outError,
            uint32_t anonOrdinal = 0u) {
        static_assert(std::has_unique_object_representations_v<GlobalRecord>,
                "GlobalRecord must have no implicit padding bytes");
        // Keep the exact 12-byte key and shared-slot lookup for anonOrdinal == 0 (preserves
        // single-function -O bit-identity); append the 4-byte per-entry ordinal for subsequent
        // anonymous globals (Private/Workgroup/CrossWorkgroup) so distinct same-type variables
        // within an entry never alias while matching ordinals still deduplicate across entries.
        std::string key;
        if (anonOrdinal == 0u) {
            key.assign(reinterpret_cast<const char*>(&gr), sizeof(gr));
        } else {
            char keyBuf[sizeof(gr) + sizeof(anonOrdinal)];
            std::memcpy(keyBuf, &gr, sizeof(gr));
            std::memcpy(keyBuf + sizeof(gr), &anonOrdinal, sizeof(anonOrdinal));
            key.assign(keyBuf, sizeof(keyBuf));
        }
        auto it = globalMap.find(key);
        if (it != globalMap.end()) {
            outId = it->second;
            return true;
        }

        const TypeRecord* vt = tryGetType(gr.valueTypeId);
        if (!vt) {
            outError = "UirEncoder: internGlobal references missing valueTypeId " +
                    std::to_string(gr.valueTypeId);
            return false;
        }
        bool isPerVertex = false;
        bool isDepthImg = false;
        if (TypeKind(vt->kind) == TypeKind::Struct && vt->rowsOrFmt > 0u) {
            if (size_t(vt->subTypeId) + size_t(vt->rowsOrFmt) > fields.size()) {
                outError = "UirEncoder: internGlobal struct field slice out of bounds";
                return false;
            }
            for (uint32_t f = 0u; f < vt->rowsOrFmt; ++f) {
                if ((fields[uint32_t(vt->subTypeId) + f].flags &
                        (FF_BUILTIN_POS | FF_BUILTIN_PTSZ | FF_BUILTIN_CLIP)) != 0u) {
                    isPerVertex = true;
                    break;
                }
            }
        } else if (TypeKind(vt->kind) == TypeKind::SampledImage) {
            const TypeRecord* imgTr = tryGetType(vt->subTypeId);
            isDepthImg = imgTr && ((imgTr->flags & TF_IMAGE_DEPTH) != 0u);
        } else if (TypeKind(vt->kind) == TypeKind::Image) {
            isDepthImg = (vt->flags & TF_IMAGE_DEPTH) != 0u;
        }

        if (anonOrdinal == 0u) {
            // Exact 12-byte GlobalRecord match ran above; if the shared slot is already occupied
            // by a different GlobalRecord (same-binding multi-type collision), fall back to >= 64.
            const int cslot = findSharedGlobalSlot(sharedDict, gr, isPerVertex, isDepthImg);
            if (cslot >= 0 && uint32_t(cslot) < kSharedGlobalCount &&
                    (sharedGlobalMask & (uint64_t(1u) << uint32_t(cslot))) == 0u) {
                sharedGlobalMask |= (uint64_t(1u) << uint32_t(cslot));
                sharedGlobals[cslot] = gr;
                const uint16_t gid = uint16_t(cslot);
                globalMap.emplace(std::move(key), gid);
                outId = gid;
                return true;
            }
        }

        // Strict < 0xFFFFu: globalCount <= 0xFFFFu in UirReader.
        const size_t id = size_t(kMaterialGlobalBase) + matGlobals.size();
        if (id >= 0xFFFFu) {
            outError = "UirEncoder: SEC_GLOBALS global pool exceeds maximum count (65535)";
            return false;
        }
        matGlobals.push_back(gr);
        const uint16_t id16 = uint16_t(id);
        globalMap.emplace(std::move(key), id16);
        outId = id16;
        return true;
    }

    bool internBlock(const std::vector<uint8_t>& bOps, const std::vector<uint8_t>& bTags,
            const std::vector<uint8_t>& bOpnds, uint32_t& outBlockId, std::string& outError,
            uint16_t bFlags = 0u) {
        totalBlocksCreated = saturatingAddU32(totalBlocksCreated, 1u);
        if (bOps.size() > 0xFFFFu) {
            outError = "UirEncoder: block opcode count (" + std::to_string(bOps.size()) +
                    ") exceeds uint16_t limit (65535)";
            return false;
        }
        const size_t maxU32 = size_t(std::numeric_limits<uint32_t>::max());
        if (bTags.size() > maxU32 || bOpnds.size() > maxU32) {
            outError = "UirEncoder: block typetag or operand stream exceeds uint32_t";
            return false;
        }
        const uint32_t ol = uint32_t(bOps.size());
        const uint32_t tl = uint32_t(bTags.size());
        const uint32_t pl = uint32_t(bOpnds.size());

        std::string key;
        key.reserve(14u + ol + tl + pl);
        key.append(reinterpret_cast<const char*>(&ol), 4u);
        key.append(reinterpret_cast<const char*>(&tl), 4u);
        key.append(reinterpret_cast<const char*>(&pl), 4u);
        key.append(reinterpret_cast<const char*>(&bFlags), 2u);
        if (ol > 0u) {
            key.append(reinterpret_cast<const char*>(bOps.data()), ol);
        }
        if (tl > 0u) {
            key.append(reinterpret_cast<const char*>(bTags.data()), tl);
        }
        if (pl > 0u) {
            key.append(reinterpret_cast<const char*>(bOpnds.data()), pl);
        }

        auto it = blockDedupMap.find(key);
        if (it != blockDedupMap.end()) {
            outBlockId = it->second;
            return true;
        }

        // Strict < UINT32_MAX so (blockId + 1u) in PlusOne operands never wraps uint32_t.
        if (blocks.size() >= maxU32 ||
                bOps.size() > maxU32 - opcodes.size() ||
                bTags.size() > maxU32 - typetags.size() ||
                bOpnds.size() > maxU32 - operands.size()) {
            outError = "UirEncoder: SEC_BLOCKS or SoA bytecode stream exceeds uint32_t";
            return false;
        }

        RawBlockRecord rec{};
        rec.opStart = uint32_t(opcodes.size());
        rec.opCount = uint16_t(ol);
        rec.flags = bFlags;
        rec.tagStart = uint32_t(typetags.size());
        rec.opndStart = uint32_t(operands.size());

        opcodes.insert(opcodes.end(), bOps.begin(), bOps.end());
        typetags.insert(typetags.end(), bTags.begin(), bTags.end());
        operands.insert(operands.end(), bOpnds.begin(), bOpnds.end());

        const uint32_t id = uint32_t(blocks.size());
        blocks.push_back(rec);
        blockDedupMap.emplace(std::move(key), id);
        outBlockId = id;
        return true;
    }
};

// ============================================================================
// Phase 1: Strict Module-Declaration Whitelist & Metadata Collection
// ============================================================================

bool isWhitelistedCapability(spv::Capability c) noexcept {
    switch (c) {
        case spv::Capability::Matrix:
        case spv::Capability::Shader:
        case spv::Capability::ImageQuery:
        case spv::Capability::ClipDistance:
        case spv::Capability::InputAttachment:
        case spv::Capability::MultiView:
        case spv::Capability::SampleRateShading:
        case spv::Capability::Sampled1D:
        case spv::Capability::Image1D:
        case spv::Capability::SampledRect:
        case spv::Capability::ImageRect:
        case spv::Capability::SampledCubeArray:
        case spv::Capability::ImageCubeArray:
        case spv::Capability::SampledBuffer:
        case spv::Capability::ImageBuffer:
        case spv::Capability::ImageMSArray:
        case spv::Capability::StorageImageMultisample:
        case spv::Capability::StorageImageExtendedFormats:
        case spv::Capability::DerivativeControl:
        case spv::Capability::ImageGatherExtended:
        case spv::Capability::MinLod:
        case spv::Capability::Float16:
        case spv::Capability::Int16:
            return true;
        default:
            return false;
    }
}

bool isWhitelistedExtension(const std::string& ext) noexcept {
    return ext == "SPV_KHR_multiview" ||
            ext == "SPV_KHR_storage_buffer_storage_class" ||
            ext == "SPV_KHR_terminate_invocation";
}

bool isWhitelistedGlobalBuiltIn(spv::BuiltIn bi, uint8_t stage) noexcept {
    switch (bi) {
        case spv::BuiltIn::Position:
        case spv::BuiltIn::PointSize:
        case spv::BuiltIn::ClipDistance:
        case spv::BuiltIn::VertexId:
        case spv::BuiltIn::InstanceId:
        case spv::BuiltIn::PrimitiveId:
        case spv::BuiltIn::FragCoord:
        case spv::BuiltIn::PointCoord:
        case spv::BuiltIn::FrontFacing:
        case spv::BuiltIn::SampleId:
        case spv::BuiltIn::SamplePosition:
        case spv::BuiltIn::SampleMask:
        case spv::BuiltIn::FragDepth:
        case spv::BuiltIn::VertexIndex:
        case spv::BuiltIn::InstanceIndex:
        case spv::BuiltIn::ViewIndex:
            return true;
        case spv::BuiltIn::NumWorkgroups:
        case spv::BuiltIn::WorkgroupId:
        case spv::BuiltIn::LocalInvocationId:
        case spv::BuiltIn::GlobalInvocationId:
        case spv::BuiltIn::LocalInvocationIndex:
            return stage == uint8_t(filament::backend::ShaderStage::COMPUTE);
        default:
            return false;
    }
}

bool isWhitelistedTypeOpcode(spv::Op op) noexcept {
    switch (op) {
        case spv::Op::OpTypeVoid:
        case spv::Op::OpTypeBool:
        case spv::Op::OpTypeInt:
        case spv::Op::OpTypeFloat:
        case spv::Op::OpTypeVector:
        case spv::Op::OpTypeMatrix:
        case spv::Op::OpTypeArray:
        case spv::Op::OpTypeRuntimeArray:
        case spv::Op::OpTypeStruct:
        case spv::Op::OpTypeImage:
        case spv::Op::OpTypeSampler:
        case spv::Op::OpTypeSampledImage:
        case spv::Op::OpTypePointer:
            return true;
        default:
            return false;
    }
}

bool isWhitelistedConstOpcode(spv::Op op) noexcept {
    switch (op) {
        case spv::Op::OpConstantTrue:
        case spv::Op::OpConstantFalse:
        case spv::Op::OpConstant:
        case spv::Op::OpConstantNull:
        case spv::Op::OpConstantComposite:
        case spv::Op::OpSpecConstantTrue:
        case spv::Op::OpSpecConstantFalse:
        case spv::Op::OpSpecConstant:
        case spv::Op::OpSpecConstantComposite:
        case spv::Op::OpSpecConstantOp:
        case spv::Op::OpUndef:
            return true;
        default:
            return false;
    }
}

bool insertUniqueU32Map(std::unordered_map<uint32_t, uint32_t>& map, uint32_t key, uint32_t val,
        const std::string& prefix, spv::Op op, const char* decName, std::string& outError) {
    auto [it, inserted] = map.emplace(key, val);
    if (!inserted && it->second != val) {
        outError = formatEntryOpId(prefix, op, key,
                std::string("conflicting duplicate ") + decName + " decoration (" +
                std::to_string(it->second) + " vs " + std::to_string(val) + ")");
        return false;
    }
    return true;
}

bool isSupportedUcImageShape(const TypeRecord& img) noexcept {
    constexpr uint8_t kAllowedImgFlags =
            uint8_t(TF_IMAGE_DEPTH | TF_IMAGE_ARRAYED | TF_IMAGE_MS);
    if (img.rowsOrFmt > 2u || (img.flags & ~kAllowedImgFlags) != 0u) {
        return false;
    }
    switch (spv::Dim(img.widthOrDim)) {
        case spv::Dim::Dim2D:
            return true;
        case spv::Dim::Dim3D:
            return (img.flags & (TF_IMAGE_ARRAYED | TF_IMAGE_MS)) == 0u;
        case spv::Dim::Cube:
            return (img.flags & TF_IMAGE_MS) == 0u;
        default:
            return false;
    }
}

bool validateUcParamPointeeType(const ModuleBuilder& mb, uint16_t valTid, bool isExt,
        std::string& outReason) {
    const TypeRecord* vtr = mb.tryGetType(valTid);
    if (!vtr) {
        outReason = "missing UniformConstant parameter pointee type";
        return false;
    }
    const auto vk = TypeKind(vtr->kind);
    if (vk == TypeKind::Sampler) {
        outReason = isExt
                ? "external sampler parameter cannot be a bare OpTypeSampler"
                : "bare OpTypeSampler UniformConstant parameters are not supported "
                  "(separate OpSampledImage is unsupported)";
        return false;
    }
    if (vk == TypeKind::SampledImage || vk == TypeKind::Image) {
        const TypeRecord* img = (vk == TypeKind::SampledImage)
                ? mb.tryGetType(vtr->subTypeId) : vtr;
        if (!img || TypeKind(img->kind) != TypeKind::Image) {
            outReason = "UniformConstant sampler/image parameter does not wrap an Image type";
            return false;
        }
        if ((img->flags & (TF_IMAGE_SUBPASS | TF_IMAGE_STORAGE)) != 0u ||
                spv::Dim(img->widthOrDim) == spv::Dim::SubpassData) {
            outReason = "SubpassData and storage-image UniformConstant parameters are not "
                    "supported";
            return false;
        }
        if (isExt && (spv::Dim(img->widthOrDim) != spv::Dim::Dim2D ||
                img->rowsOrFmt != 0u || img->flags != TF_NONE)) {
            outReason = "external sampler parameter must be a non-depth, non-arrayed, non-MS "
                    "float 2D image/sampler";
            return false;
        }
        if (!isSupportedUcImageShape(*img)) {
            outReason = "unsupported image dimension or flags on UniformConstant parameter "
                    "(only 2D, non-arrayed non-MS 3D, and non-MS Cube are supported)";
            return false;
        }
        return true;
    }
    outReason = "UniformConstant parameter must point to SampledImage or Image";
    return false;
}

void pruneStaleFuncNameEntries(const Module* mod,
        std::unordered_map<const Function*, std::string>& preStripFuncNames) {
    if (preStripFuncNames.empty() || !mod) {
        return;
    }
    std::unordered_set<const Function*> liveFns;
    for (const Function& fn : *mod) {
        liveFns.insert(&fn);
    }
    for (auto it = preStripFuncNames.begin(); it != preStripFuncNames.end(); ) {
        if (liveFns.count(it->first) == 0u) {
            it = preStripFuncNames.erase(it);
        } else {
            ++it;
        }
    }
}

bool discoverAndValidateCallGraph(IRContext* ctx, const PreparedEntry& pe,
        std::vector<uint32_t>& outReachableFuncs, std::string& outError) {
    outReachableFuncs.clear();
    const Module* mod = ctx ? ctx->module() : nullptr;
    if (!mod) {
        outError = "UirEncoder: " + pe.prefix + ": null module in call-graph discovery";
        return false;
    }

    std::unordered_map<uint32_t, const Function*> fnById;
    for (const Function& fn : *mod) {
        const uint32_t fid = fn.result_id();
        if (fid == 0u) {
            outError = formatEntryOpId(pe.prefix, spv::Op::OpFunction, 0u,
                    "encountered function with result ID 0");
            return false;
        }
        if (!fnById.emplace(fid, &fn).second) {
            outError = formatEntryOpId(pe.prefix, spv::Op::OpFunction, fid,
                    "duplicate function result ID");
            return false;
        }
    }

    auto calleeNameOf = [&](const Function* fn) -> std::string {
        if (fn) {
            auto nit = pe.preStripFuncNames.find(fn);
            if (nit != pe.preStripFuncNames.end() && !nit->second.empty()) {
                return nit->second;
            }
        }
        return "<unnamed>";
    };

    auto entryIt = fnById.find(pe.entryFnId);
    if (entryIt == fnById.end() || entryIt->second->cbegin() == entryIt->second->cend()) {
        outError = formatEntryOpId(pe.prefix, spv::Op::OpEntryPoint, pe.entryFnId,
                "entry point function missing or declaration-only");
        return false;
    }
    const Function* const entryFn = entryIt->second;

    auto collectDirectCallees = [&](const Function* fn, std::vector<uint32_t>& outCallees) -> bool {
        outCallees.clear();
        const uint32_t fid = fn->result_id();
        uint32_t paramCount = 0u;
        fn->ForEachParam([&](const Instruction*) { ++paramCount; },
                /*run_on_debug_line_insts=*/false);
        if (fid == pe.entryFnId && paramCount != 0u) {
            outError = formatEntryOpId(pe.prefix, spv::Op::OpEntryPoint, fid,
                    "entry point function must have 0 parameters");
            return false;
        }
        if (paramCount > kMaxFuncParams) {
            outError = formatEntryOpId(pe.prefix, spv::Op::OpFunction, fid,
                    "function %" + std::to_string(fid) + " ('" + calleeNameOf(fn) +
                    "') parameter count (" + std::to_string(paramCount) +
                    ") exceeds limit (255)");
            return false;
        }

        std::unordered_set<uint32_t> seenInFn;
        for (const BasicBlock& bb : *fn) {
            for (const Instruction& ins : bb) {
                if (ins.opcode() != spv::Op::OpFunctionCall) {
                    continue;
                }
                if (ins.NumInOperands() < 1u || !hasSingleWordOperand(ins, 0u)) {
                    outError = formatEntryOpId(pe.prefix, spv::Op::OpFunctionCall,
                            ins.result_id(), "malformed OpFunctionCall callee operand");
                    return false;
                }
                const uint32_t cid = ins.GetSingleWordInOperand(0u);
                if ((pe.sentinelFuncId != 0u && cid == pe.sentinelFuncId) ||
                        pe.killHelperFuncIds.count(cid) != 0u) {
                    continue;
                }
                if (cid == pe.entryFnId) {
                    outError = formatEntryOpId(pe.prefix, spv::Op::OpFunctionCall, cid,
                            "recursive call to entry point function %" + std::to_string(cid) +
                            " ('" + calleeNameOf(entryFn) + "')");
                    return false;
                }
                auto cit = fnById.find(cid);
                if (cit == fnById.end()) {
                    outError = formatEntryOpId(pe.prefix, spv::Op::OpFunctionCall, cid,
                            "call to unknown callee function %" + std::to_string(cid));
                    return false;
                }
                const Function* cfn = cit->second;
                if (cfn->cbegin() == cfn->cend()) {
                    outError = formatEntryOpId(pe.prefix, spv::Op::OpFunctionCall, cid,
                            "call to declaration-only callee function %" + std::to_string(cid) +
                            " ('" + calleeNameOf(cfn) + "')");
                    return false;
                }
                if (seenInFn.insert(cid).second) {
                    outCallees.push_back(cid);
                }
            }
        }
        return true;
    };

    struct DfsFrame {
        uint32_t fnId = 0u;
        std::vector<uint32_t> callees;
        size_t nextIdx = 0u;
    };

    std::unordered_map<uint32_t, uint8_t> color;
    std::unordered_map<uint32_t, uint32_t> subtreeHeight;
    std::vector<DfsFrame> stack;
    uint32_t nonEntryCount = 0u;

    auto foldChildHeight = [&](uint32_t parentId, uint32_t parentDepth,
            uint32_t childId) -> bool {
        const uint32_t ch = subtreeHeight[childId];
        if (ch >= kMaxCallDepth - parentDepth) {
            outError = formatEntryOpId(pe.prefix, spv::Op::OpFunctionCall, childId,
                    "call graph depth exceeds maximum (" + std::to_string(kMaxCallDepth) + ")");
            return false;
        }
        const uint32_t cand = ch + 1u;
        uint32_t& ph = subtreeHeight[parentId];
        if (cand > ph) {
            ph = cand;
        }
        return true;
    };

    DfsFrame rootFrame;
    rootFrame.fnId = pe.entryFnId;
    if (!collectDirectCallees(entryFn, rootFrame.callees)) {
        return false;
    }
    color[pe.entryFnId] = 1u;
    subtreeHeight[pe.entryFnId] = 0u;
    stack.push_back(std::move(rootFrame));

    while (!stack.empty()) {
        const uint32_t curDepth = uint32_t(stack.size() - 1u);
        DfsFrame& top = stack.back();
        if (top.nextIdx < top.callees.size()) {
            const uint32_t parentId = top.fnId;
            const uint32_t cid = top.callees[top.nextIdx++];
            const uint8_t st = color[cid];
            if (st == 1u) {
                const Function* cfn = fnById.at(cid);
                outError = formatEntryOpId(pe.prefix, spv::Op::OpFunctionCall, cid,
                        "recursive call cycle involving callee function %" + std::to_string(cid) +
                        " ('" + calleeNameOf(cfn) + "')");
                return false;
            }
            if (st == 2u) {
                if (!foldChildHeight(parentId, curDepth, cid)) {
                    return false;
                }
                continue;
            }
            if (curDepth >= kMaxCallDepth) {
                outError = formatEntryOpId(pe.prefix, spv::Op::OpFunctionCall, cid,
                        "call graph depth exceeds maximum (" + std::to_string(kMaxCallDepth) + ")");
                return false;
            }
            if (++nonEntryCount > kMaxReachableFuncs) {
                outError = formatEntryOpId(pe.prefix, spv::Op::OpFunctionCall, cid,
                        "reachable non-entry function count exceeds maximum (" +
                        std::to_string(kMaxReachableFuncs) + ")");
                return false;
            }
            DfsFrame childFrame;
            childFrame.fnId = cid;
            if (!collectDirectCallees(fnById.at(cid), childFrame.callees)) {
                return false;
            }
            color[cid] = 1u;
            subtreeHeight[cid] = 0u;
            stack.push_back(std::move(childFrame));
        } else {
            const uint32_t finishedId = top.fnId;
            color[finishedId] = 2u;
            outReachableFuncs.push_back(finishedId);
            stack.pop_back();
            if (!stack.empty()) {
                const uint32_t parentDepth = uint32_t(stack.size() - 1u);
                if (!foldChildHeight(stack.back().fnId, parentDepth, finishedId)) {
                    return false;
                }
            }
        }
    }
    return true;
}

bool collectExternalSamplerGlobalIds(const Module* mod, const AbiSymbolTable& abiSyms,
        const std::string& prefix, std::unordered_set<uint32_t>& outExtIds,
        std::string& outError) {
    outExtIds.clear();
    if (abiSyms.externalSamplerDescs.empty() || !mod) {
        return true;
    }

    std::unordered_map<uint32_t, uint32_t> setMap;
    std::unordered_map<uint32_t, uint32_t> bndMap;
    std::unordered_set<uint32_t> inputAttSet;
    std::unordered_set<uint32_t> builtInSet;
    std::unordered_set<uint32_t> locSet;

    for (const Instruction& ann : mod->annotations()) {
        if (ann.opcode() != spv::Op::OpDecorate || ann.NumInOperands() < 2u ||
                !hasSingleWordOperand(ann, 0u) || !hasSingleWordOperand(ann, 1u)) {
            continue;
        }
        const uint32_t id = ann.GetSingleWordInOperand(0u);
        const auto dec = spv::Decoration(ann.GetSingleWordInOperand(1u));
        if (dec == spv::Decoration::DescriptorSet) {
            if (ann.NumInOperands() == 3u && hasSingleWordOperand(ann, 2u)) {
                if (!insertUniqueU32Map(setMap, id, ann.GetSingleWordInOperand(2u), prefix,
                        ann.opcode(), "DescriptorSet", outError)) {
                    return false;
                }
            }
        } else if (dec == spv::Decoration::Binding) {
            if (ann.NumInOperands() == 3u && hasSingleWordOperand(ann, 2u)) {
                if (!insertUniqueU32Map(bndMap, id, ann.GetSingleWordInOperand(2u), prefix,
                        ann.opcode(), "Binding", outError)) {
                    return false;
                }
            }
        } else if (dec == spv::Decoration::InputAttachmentIndex) {
            inputAttSet.insert(id);
        } else if (dec == spv::Decoration::BuiltIn) {
            builtInSet.insert(id);
        } else if (dec == spv::Decoration::Location) {
            locSet.insert(id);
        }
    }

    for (const Instruction& tv : mod->types_values()) {
        if (tv.opcode() != spv::Op::OpVariable || tv.result_id() == 0u ||
                !hasSingleWordOperand(tv, 0u)) {
            continue;
        }
        if (spv::StorageClass(tv.GetSingleWordInOperand(0u)) !=
                spv::StorageClass::UniformConstant) {
            continue;
        }
        const uint32_t vid = tv.result_id();
        if (builtInSet.count(vid) != 0u || locSet.count(vid) != 0u ||
                inputAttSet.count(vid) != 0u) {
            continue;
        }
        auto sit = setMap.find(vid);
        auto bit = bndMap.find(vid);
        if (sit != setMap.end() && bit != bndMap.end() &&
                abiSyms.externalSamplerDescs.count({ sit->second, bit->second }) != 0u) {
            outExtIds.insert(vid);
        }
    }
    return true;
}

bool validateAndCollectEntryDeclarations(const InputEntry& entry, const EncodeOptions& opts,
        const AbiSymbolTable& abiSyms, PreparedEntry& pe, std::string& outError) {
    Module* mod = pe.ctx->module();
    DefUseManager* defUse = pe.ctx->get_def_use_mgr();
    const std::string& prefix = pe.prefix;
    const uint8_t stage = uint8_t(entry.stage);

    // 1. Memory model: Logical + GLSL450 only.
    const Instruction* mm = mod->GetMemoryModel();
    if (!mm || mm->opcode() != spv::Op::OpMemoryModel || mm->NumInOperands() != 2u ||
            !hasSingleWordOperand(*mm, 0u) || !hasSingleWordOperand(*mm, 1u) ||
            spv::AddressingModel(mm->GetSingleWordInOperand(0u)) !=
                    spv::AddressingModel::Logical ||
            spv::MemoryModel(mm->GetSingleWordInOperand(1u)) != spv::MemoryModel::GLSL450) {
        outError = formatEntryOpId(prefix, spv::Op::OpMemoryModel, 0u,
                "only Logical addressing model with GLSL450 memory model is supported");
        return false;
    }

    // 2. Extensions whitelist & OpExtInstImport literal-string UTF-8 validation.
    for (const Instruction& ext : mod->extensions()) {
        if (ext.opcode() != spv::Op::OpExtension || ext.NumInOperands() != 1u) {
            outError = formatEntryOpId(prefix, ext.opcode(), 0u,
                    "unsupported extension instruction");
            return false;
        }
        std::string extName;
        if (!extractLiteralString(ext, 0u, extName) || !isWhitelistedExtension(extName)) {
            outError = formatEntryOpId(prefix, ext.opcode(), 0u,
                    "unsupported SPIR-V extension '" + extName + "'");
            return false;
        }
    }
    for (const Instruction& ei : mod->ext_inst_imports()) {
        std::string importName;
        if (!extractLiteralString(ei, 0u, importName)) {
            outError = formatEntryOpId(prefix, ei.opcode(), ei.result_id(),
                    "malformed or invalid UTF-8 OpExtInstImport literal string");
            return false;
        }
    }

    // 3. Capabilities whitelist (strict: rejects OpConditionalCapabilityINTEL and unsupported).
    for (const Instruction& cap : mod->capabilities()) {
        if (cap.opcode() != spv::Op::OpCapability || cap.NumInOperands() != 1u ||
                !hasSingleWordOperand(cap, 0u)) {
            outError = formatEntryOpId(prefix, cap.opcode(), 0u,
                    "unsupported capability instruction");
            return false;
        }
        const auto c = spv::Capability(cap.GetSingleWordInOperand(0u));
        if (!isWhitelistedCapability(c)) {
            outError = formatEntryOpId(prefix, spv::Op::OpCapability, uint32_t(c),
                    "unsupported SPIR-V capability (" + std::to_string(uint32_t(c)) + ")");
            return false;
        }
        if (c == spv::Capability::ImageQuery) {
            pe.featureFlags |= FEAT_USES_IMAGE_QUERY;
        } else if (c == spv::Capability::MultiView) {
            pe.featureFlags |= FEAT_USES_MULTIVIEW;
        } else if (c == spv::Capability::ClipDistance) {
            pe.featureFlags |= FEAT_USES_CLIP_DISTANCE;
        } else if (c == spv::Capability::InputAttachment) {
            pe.featureFlags |= FEAT_USES_SUBPASS;
        }
    }

    // 4. Execution modes (OpExecutionMode = 16, OpExecutionModeId = 331).
    for (const Instruction& em : mod->execution_modes()) {
        const spv::Op op = em.opcode();
        if (op != spv::Op::OpExecutionMode && op != spv::Op::OpExecutionModeId) {
            outError = formatEntryOpId(prefix, op, 0u, "unsupported execution mode opcode");
            return false;
        }
        if (em.NumInOperands() < 2u || !hasSingleWordOperand(em, 0u) ||
                !hasSingleWordOperand(em, 1u)) {
            outError = formatEntryOpId(prefix, op, 0u, "malformed execution mode operands");
            return false;
        }
        const uint32_t target = em.GetSingleWordInOperand(0u);
        if (target != pe.entryFnId) {
            outError = formatEntryOpId(prefix, op, target,
                    "execution mode targets non-entry function");
            return false;
        }
        const auto mode = spv::ExecutionMode(em.GetSingleWordInOperand(1u));
        if (stage == uint8_t(filament::backend::ShaderStage::VERTEX)) {
            outError = formatEntryOpId(prefix, op, target,
                    "unsupported vertex execution mode (" + std::to_string(uint32_t(mode)) + ")");
            return false;
        }
        if (stage == uint8_t(filament::backend::ShaderStage::FRAGMENT)) {
            if (op == spv::Op::OpExecutionMode && em.NumInOperands() == 2u &&
                    mode == spv::ExecutionMode::OriginUpperLeft) {
                continue;
            }
            if (op == spv::Op::OpExecutionMode && em.NumInOperands() == 2u &&
                    mode == spv::ExecutionMode::DepthReplacing) {
                pe.featureFlags |= FEAT_USES_FRAG_DEPTH;
                continue;
            }
            outError = formatEntryOpId(prefix, op, target,
                    "unsupported fragment execution mode (" + std::to_string(uint32_t(mode)) + ")");
            return false;
        }
        // Compute stage.
        if (op == spv::Op::OpExecutionMode && mode == spv::ExecutionMode::LocalSize) {
            if (em.NumInOperands() != 5u || !hasSingleWordOperand(em, 2u) ||
                    !hasSingleWordOperand(em, 3u) || !hasSingleWordOperand(em, 4u)) {
                outError = formatEntryOpId(prefix, op, target, "malformed LocalSize operands");
                return false;
            }
            const uint32_t lx = em.GetSingleWordInOperand(2u);
            const uint32_t ly = em.GetSingleWordInOperand(3u);
            const uint32_t lz = em.GetSingleWordInOperand(4u);
            if (lx == 0u || ly == 0u || lz == 0u) {
                outError = formatEntryOpId(prefix, op, target,
                        "compute LocalSize dimensions must all be non-zero");
                return false;
            }
            if (pe.hasLocalSize && (pe.localSize[0] != lx || pe.localSize[1] != ly ||
                    pe.localSize[2] != lz)) {
                outError = formatEntryOpId(prefix, op, target,
                        "conflicting duplicate compute LocalSize execution mode");
                return false;
            }
            pe.hasLocalSize = true;
            pe.localSize[0] = lx;
            pe.localSize[1] = ly;
            pe.localSize[2] = lz;
        } else if (op == spv::Op::OpExecutionModeId && mode == spv::ExecutionMode::LocalSizeId) {
            if (em.NumInOperands() != 5u || !hasSingleWordOperand(em, 2u) ||
                    !hasSingleWordOperand(em, 3u) || !hasSingleWordOperand(em, 4u)) {
                outError = formatEntryOpId(prefix, op, target, "malformed LocalSizeId operands");
                return false;
            }
            const uint32_t ix = em.GetSingleWordInOperand(2u);
            const uint32_t iy = em.GetSingleWordInOperand(3u);
            const uint32_t iz = em.GetSingleWordInOperand(4u);
            if (pe.hasLocalSizeId && (pe.localSizeIdSpv[0] != ix || pe.localSizeIdSpv[1] != iy ||
                    pe.localSizeIdSpv[2] != iz)) {
                outError = formatEntryOpId(prefix, op, target,
                        "conflicting duplicate compute LocalSizeId execution mode");
                return false;
            }
            pe.hasLocalSizeId = true;
            pe.localSizeIdSpv[0] = ix;
            pe.localSizeIdSpv[1] = iy;
            pe.localSizeIdSpv[2] = iz;
        } else {
            outError = formatEntryOpId(prefix, op, target,
                    "unsupported compute execution mode (" + std::to_string(uint32_t(mode)) + ")");
            return false;
        }
    }
    if (pe.hasLocalSize && pe.hasLocalSizeId) {
        outError = formatEntryOpId(prefix, spv::Op::OpExecutionModeId, pe.entryFnId,
                "compute entry cannot specify both LocalSize and LocalSizeId");
        return false;
    }

    // 5. Annotations whitelist (group decorations must already be flattened in Stage A).
    auto isModuleVar = [&](uint32_t id) -> bool {
        Instruction* d = defUse->GetDef(id);
        return d && d->opcode() == spv::Op::OpVariable && hasSingleWordOperand(*d, 0u) &&
                spv::StorageClass(d->GetSingleWordInOperand(0u)) != spv::StorageClass::Function;
    };

    for (const Instruction& ann : mod->annotations()) {
        const spv::Op op = ann.opcode();
        if (op == spv::Op::OpDecorate) {
            if (ann.NumInOperands() < 2u || !hasSingleWordOperand(ann, 0u) ||
                    !hasSingleWordOperand(ann, 1u)) {
                outError = formatEntryOpId(prefix, op, 0u, "malformed OpDecorate operands");
                return false;
            }
            const uint32_t id = ann.GetSingleWordInOperand(0u);
            const auto dec = spv::Decoration(ann.GetSingleWordInOperand(1u));
            Instruction* targetDef = defUse->GetDef(id);
            if (!targetDef) {
                outError = formatEntryOpId(prefix, op, id, "OpDecorate targets undefined ID");
                return false;
            }
            switch (dec) {
                case spv::Decoration::RelaxedPrecision:
                    if (ann.NumInOperands() != 2u) {
                        outError = formatEntryOpId(prefix, op, id,
                                "malformed RelaxedPrecision decoration");
                        return false;
                    }
                    pe.relaxedSet.insert(id);
                    break;
                case spv::Decoration::SpecId: {
                    if (ann.NumInOperands() != 3u || !hasSingleWordOperand(ann, 2u)) {
                        outError = formatEntryOpId(prefix, op, id, "malformed SpecId decoration");
                        return false;
                    }
                    const spv::Op top = targetDef->opcode();
                    if (top != spv::Op::OpSpecConstantTrue &&
                            top != spv::Op::OpSpecConstantFalse &&
                            top != spv::Op::OpSpecConstant) {
                        outError = formatEntryOpId(prefix, op, id,
                                "SpecId decoration must target OpSpecConstant{True,False,}");
                        return false;
                    }
                    const uint32_t rawSpecId = ann.GetSingleWordInOperand(2u);
                    if (rawSpecId > 0xFFFFu) {
                        outError = formatEntryOpId(prefix, op, id,
                                "SpecId " + std::to_string(rawSpecId) + " exceeds uint16_t");
                        return false;
                    }
                    if (rawSpecId >= kIntrinsicSpecIdFirst && rawSpecId <= kIntrinsicSpecIdLast &&
                            rawSpecId != SPEC_ID_EMULATE_TEXTURE_GATHER &&
                            rawSpecId != SPEC_ID_FLIP_RT_Y) {
                        outError = formatEntryOpId(prefix, op, id,
                                "SpecId " + std::to_string(rawSpecId) +
                                " is in reserved intrinsic range [2032, 2046]");
                        return false;
                    }
                    if ((rawSpecId == SPEC_ID_EMULATE_TEXTURE_GATHER ||
                            rawSpecId == SPEC_ID_FLIP_RT_Y) &&
                            top == spv::Op::OpSpecConstant) {
                        outError = formatEntryOpId(prefix, op, id,
                                "intrinsic SpecId " + std::to_string(rawSpecId) +
                                " must be a boolean specialization constant");
                        return false;
                    }
                    if (!insertUniqueU32Map(pe.specIdMap, id, rawSpecId, prefix, op, "SpecId",
                            outError)) {
                        return false;
                    }
                    break;
                }
                case spv::Decoration::Block:
                    if (ann.NumInOperands() != 2u ||
                            targetDef->opcode() != spv::Op::OpTypeStruct) {
                        outError = formatEntryOpId(prefix, op, id,
                                "Block decoration must target OpTypeStruct");
                        return false;
                    }
                    pe.blockStructSet.insert(id);
                    break;
                case spv::Decoration::ArrayStride: {
                    if (ann.NumInOperands() != 3u || !hasSingleWordOperand(ann, 2u)) {
                        outError = formatEntryOpId(prefix, op, id,
                                "malformed ArrayStride decoration");
                        return false;
                    }
                    if (targetDef->opcode() != spv::Op::OpTypeArray &&
                            targetDef->opcode() != spv::Op::OpTypeRuntimeArray) {
                        outError = formatEntryOpId(prefix, op, id,
                                "ArrayStride decoration is only supported on OpTypeArray and "
                                "OpTypeRuntimeArray");
                        return false;
                    }
                    const uint32_t stride = ann.GetSingleWordInOperand(2u);
                    if (stride == 0u || stride > kMaxArrayStrideBytes) {
                        outError = formatEntryOpId(prefix, op, id,
                                "ArrayStride " + std::to_string(stride) +
                                " is outside valid range [1, 16777216]");
                        return false;
                    }
                    if (!insertUniqueU32Map(pe.arrayStrideMap, id, stride, prefix, op,
                            "ArrayStride", outError)) {
                        return false;
                    }
                    break;
                }
                case spv::Decoration::BuiltIn: {
                    if (ann.NumInOperands() != 3u || !hasSingleWordOperand(ann, 2u)) {
                        outError = formatEntryOpId(prefix, op, id, "malformed BuiltIn decoration");
                        return false;
                    }
                    const uint32_t rawBi = ann.GetSingleWordInOperand(2u);
                    if (rawBi > 0xFFFFu) {
                        outError = formatEntryOpId(prefix, op, id,
                                "BuiltIn " + std::to_string(rawBi) + " exceeds uint16_t");
                        return false;
                    }
                    const auto bi = spv::BuiltIn(rawBi);
                    if (bi == spv::BuiltIn::WorkgroupSize) {
                        if (stage != uint8_t(filament::backend::ShaderStage::COMPUTE)) {
                            outError = formatEntryOpId(prefix, op, id,
                                    "BuiltIn WorkgroupSize is only valid in compute shaders");
                            return false;
                        }
                        if (targetDef->opcode() != spv::Op::OpConstantComposite &&
                                targetDef->opcode() != spv::Op::OpSpecConstantComposite) {
                            outError = formatEntryOpId(prefix, op, id,
                                    "BuiltIn WorkgroupSize must target a composite constant");
                            return false;
                        }
                        if (pe.workgroupSizeConstSpvId != 0u &&
                                pe.workgroupSizeConstSpvId != id) {
                            outError = formatEntryOpId(prefix, op, id,
                                    "duplicate BuiltIn WorkgroupSize decoration");
                            return false;
                        }
                        pe.workgroupSizeConstSpvId = id;
                        break;
                    }
                    if (!isModuleVar(id)) {
                        outError = formatEntryOpId(prefix, op, id,
                                "BuiltIn decoration must target a module-scope OpVariable");
                        return false;
                    }
                    if (!isWhitelistedGlobalBuiltIn(bi, stage)) {
                        outError = formatEntryOpId(prefix, op, id,
                                "unsupported BuiltIn decoration (" + std::to_string(rawBi) + ")");
                        return false;
                    }
                    if (!insertUniqueU32Map(pe.builtInMap, id, rawBi, prefix, op, "BuiltIn",
                            outError)) {
                        return false;
                    }
                    break;
                }
                case spv::Decoration::Flat:
                case spv::Decoration::Centroid:
                case spv::Decoration::Invariant:
                case spv::Decoration::Restrict:
                case spv::Decoration::Volatile:
                case spv::Decoration::Coherent:
                case spv::Decoration::NonWritable:
                case spv::Decoration::NonReadable:
                    if (ann.NumInOperands() != 2u || !isModuleVar(id)) {
                        outError = formatEntryOpId(prefix, op, id,
                                "variable qualifier decoration (" +
                                std::to_string(uint32_t(dec)) +
                                ") must target a module-scope OpVariable");
                        return false;
                    }
                    if (dec == spv::Decoration::Flat) pe.flatSet.insert(id);
                    else if (dec == spv::Decoration::Centroid) pe.centroidSet.insert(id);
                    else if (dec == spv::Decoration::Invariant) pe.invariantSet.insert(id);
                    else if (dec == spv::Decoration::Restrict) pe.restrictSet.insert(id);
                    else if (dec == spv::Decoration::Volatile) pe.volatileSet.insert(id);
                    else if (dec == spv::Decoration::Coherent) pe.coherentSet.insert(id);
                    else if (dec == spv::Decoration::NonWritable) pe.nonWritableSet.insert(id);
                    else pe.nonReadableSet.insert(id);
                    break;
                case spv::Decoration::Location: {
                    if (ann.NumInOperands() != 3u || !hasSingleWordOperand(ann, 2u) ||
                            !isModuleVar(id)) {
                        outError = formatEntryOpId(prefix, op, id,
                                "malformed Location decoration");
                        return false;
                    }
                    const uint32_t loc = ann.GetSingleWordInOperand(2u);
                    if (loc > 0xFFu) {
                        outError = formatEntryOpId(prefix, op, id,
                                "Location " + std::to_string(loc) + " exceeds uint8_t (255)");
                        return false;
                    }
                    if (!insertUniqueU32Map(pe.locMap, id, loc, prefix, op, "Location", outError)) {
                        return false;
                    }
                    break;
                }
                case spv::Decoration::Binding: {
                    if (ann.NumInOperands() != 3u || !hasSingleWordOperand(ann, 2u) ||
                            !isModuleVar(id)) {
                        outError = formatEntryOpId(prefix, op, id,
                                "malformed Binding decoration");
                        return false;
                    }
                    const uint32_t bnd = ann.GetSingleWordInOperand(2u);
                    if (bnd > 0xFFu) {
                        outError = formatEntryOpId(prefix, op, id,
                                "Binding " + std::to_string(bnd) + " exceeds uint8_t (255)");
                        return false;
                    }
                    if (!insertUniqueU32Map(pe.bndMap, id, bnd, prefix, op, "Binding", outError)) {
                        return false;
                    }
                    break;
                }
                case spv::Decoration::DescriptorSet: {
                    if (ann.NumInOperands() != 3u || !hasSingleWordOperand(ann, 2u) ||
                            !isModuleVar(id)) {
                        outError = formatEntryOpId(prefix, op, id,
                                "malformed DescriptorSet decoration");
                        return false;
                    }
                    const uint32_t set = ann.GetSingleWordInOperand(2u);
                    if (set > 0x0Fu) {
                        outError = formatEntryOpId(prefix, op, id,
                                "DescriptorSet " + std::to_string(set) +
                                " exceeds 4-bit limit (15)");
                        return false;
                    }
                    if (opts.emitMetalSideband && set >= kMaxMslDescriptorSets) {
                        outError = formatEntryOpId(prefix, op, id,
                                "DescriptorSet " + std::to_string(set) +
                                " exceeds Metal limit (3) when emitMetalSideband is true");
                        return false;
                    }
                    if (!insertUniqueU32Map(pe.setMap, id, set, prefix, op, "DescriptorSet",
                            outError)) {
                        return false;
                    }
                    break;
                }
                case spv::Decoration::InputAttachmentIndex: {
                    if (ann.NumInOperands() != 3u || !hasSingleWordOperand(ann, 2u) ||
                            !isModuleVar(id)) {
                        outError = formatEntryOpId(prefix, op, id,
                                "malformed InputAttachmentIndex decoration");
                        return false;
                    }
                    const uint32_t ia = ann.GetSingleWordInOperand(2u);
                    if (ia > 0x0Fu) {
                        outError = formatEntryOpId(prefix, op, id,
                                "InputAttachmentIndex " + std::to_string(ia) +
                                " exceeds 4-bit limit (15)");
                        return false;
                    }
                    if (!insertUniqueU32Map(pe.inputAttMap, id, ia, prefix, op,
                            "InputAttachmentIndex", outError)) {
                        return false;
                    }
                    break;
                }
                default:
                    outError = formatEntryOpId(prefix, op, id,
                            "unsupported OpDecorate decoration (" +
                            std::to_string(uint32_t(dec)) + ")");
                    return false;
            }
        } else if (op == spv::Op::OpMemberDecorate) {
            if (ann.NumInOperands() < 3u || !hasSingleWordOperand(ann, 0u) ||
                    !hasSingleWordOperand(ann, 1u) || !hasSingleWordOperand(ann, 2u)) {
                outError = formatEntryOpId(prefix, op, 0u, "malformed OpMemberDecorate operands");
                return false;
            }
            const uint32_t sid = ann.GetSingleWordInOperand(0u);
            const uint32_t midx = ann.GetSingleWordInOperand(1u);
            const auto dec = spv::Decoration(ann.GetSingleWordInOperand(2u));
            Instruction* stDef = defUse->GetDef(sid);
            if (!stDef || stDef->opcode() != spv::Op::OpTypeStruct) {
                outError = formatEntryOpId(prefix, op, sid,
                        "OpMemberDecorate must target OpTypeStruct");
                return false;
            }
            if (midx >= stDef->NumInOperands() || midx >= 255u) {
                outError = formatEntryOpId(prefix, op, sid,
                        "OpMemberDecorate member index " + std::to_string(midx) + " out of range");
                return false;
            }
            PreparedEntry::MemDec& md = pe.memDecs[{ sid, midx }];
            switch (dec) {
                case spv::Decoration::RelaxedPrecision:
                    if (ann.NumInOperands() != 3u) {
                        outError = formatEntryOpId(prefix, op, sid,
                                "malformed member RelaxedPrecision");
                        return false;
                    }
                    md.flags |= FF_RELAXED_PREC;
                    break;
                case spv::Decoration::RowMajor:
                    if (ann.NumInOperands() != 3u) {
                        outError = formatEntryOpId(prefix, op, sid, "malformed member RowMajor");
                        return false;
                    }
                    if (opts.emitMetalSideband) {
                        outError = formatEntryOpId(prefix, op, sid,
                                "RowMajor matrix member decoration is not supported when "
                                "emitMetalSideband is true");
                        return false;
                    }
                    if (md.hasColMajor) {
                        outError = formatEntryOpId(prefix, op, sid,
                                "conflicting RowMajor and ColMajor on struct member " +
                                std::to_string(midx));
                        return false;
                    }
                    md.hasRowMajor = true;
                    break;
                case spv::Decoration::ColMajor:
                    if (ann.NumInOperands() != 3u) {
                        outError = formatEntryOpId(prefix, op, sid, "malformed member ColMajor");
                        return false;
                    }
                    if (md.hasRowMajor) {
                        outError = formatEntryOpId(prefix, op, sid,
                                "conflicting RowMajor and ColMajor on struct member " +
                                std::to_string(midx));
                        return false;
                    }
                    md.hasColMajor = true;
                    md.flags |= FF_COL_MAJOR;
                    break;
                case spv::Decoration::MatrixStride: {
                    if (ann.NumInOperands() != 4u || !hasSingleWordOperand(ann, 3u)) {
                        outError = formatEntryOpId(prefix, op, sid,
                                "malformed member MatrixStride");
                        return false;
                    }
                    const uint32_t ms = ann.GetSingleWordInOperand(3u);
                    if (ms == 0u || ms > 0xFFFFu) {
                        outError = formatEntryOpId(prefix, op, sid,
                                "MatrixStride " + std::to_string(ms) +
                                " outside valid range [1, 65535]");
                        return false;
                    }
                    if (md.hasMatStride && md.matStride != uint16_t(ms)) {
                        outError = formatEntryOpId(prefix, op, sid,
                                "conflicting duplicate MatrixStride on member " +
                                std::to_string(midx));
                        return false;
                    }
                    md.hasMatStride = true;
                    md.matStride = uint16_t(ms);
                    break;
                }
                case spv::Decoration::BuiltIn: {
                    if (ann.NumInOperands() != 4u || !hasSingleWordOperand(ann, 3u)) {
                        outError = formatEntryOpId(prefix, op, sid, "malformed member BuiltIn");
                        return false;
                    }
                    const auto bi = spv::BuiltIn(ann.GetSingleWordInOperand(3u));
                    if (bi == spv::BuiltIn::Position) {
                        md.flags |= FF_BUILTIN_POS;
                    } else if (bi == spv::BuiltIn::PointSize) {
                        md.flags |= FF_BUILTIN_PTSZ;
                    } else if (bi == spv::BuiltIn::ClipDistance) {
                        md.flags |= FF_BUILTIN_CLIP;
                    } else if (bi == spv::BuiltIn::CullDistance) {
                        md.hasCullDistance = true;
                        pe.cullDistanceMembers.insert({ sid, midx });
                    } else {
                        outError = formatEntryOpId(prefix, op, sid,
                                "unsupported member BuiltIn (" +
                                std::to_string(uint32_t(bi)) + ")");
                        return false;
                    }
                    break;
                }
                case spv::Decoration::Invariant:
                    if (ann.NumInOperands() != 3u) {
                        outError = formatEntryOpId(prefix, op, sid, "malformed member Invariant");
                        return false;
                    }
                    md.flags |= FF_INVARIANT;
                    break;
                case spv::Decoration::Restrict:
                    if (ann.NumInOperands() != 3u) {
                        outError = formatEntryOpId(prefix, op, sid, "malformed member Restrict");
                        return false;
                    }
                    // Benign aliasing hint allowed only on Block structs (verified below).
                    md.hasRestrict = true;
                    break;
                case spv::Decoration::Volatile:
                    if (ann.NumInOperands() != 3u) {
                        outError = formatEntryOpId(prefix, op, sid, "malformed member Volatile");
                        return false;
                    }
                    md.flags |= FF_VOLATILE;
                    break;
                case spv::Decoration::Coherent:
                    if (ann.NumInOperands() != 3u) {
                        outError = formatEntryOpId(prefix, op, sid, "malformed member Coherent");
                        return false;
                    }
                    md.flags |= FF_COHERENT;
                    break;
                case spv::Decoration::NonWritable:
                    if (ann.NumInOperands() != 3u) {
                        outError = formatEntryOpId(prefix, op, sid,
                                "malformed member NonWritable");
                        return false;
                    }
                    md.flags |= FF_READONLY;
                    break;
                case spv::Decoration::NonReadable:
                    if (ann.NumInOperands() != 3u) {
                        outError = formatEntryOpId(prefix, op, sid,
                                "malformed member NonReadable");
                        return false;
                    }
                    md.flags |= FF_WRITEONLY;
                    break;
                case spv::Decoration::Offset: {
                    if (ann.NumInOperands() != 4u || !hasSingleWordOperand(ann, 3u)) {
                        outError = formatEntryOpId(prefix, op, sid, "malformed member Offset");
                        return false;
                    }
                    const uint32_t off = ann.GetSingleWordInOperand(3u);
                    // 0xFFFFu is the non-block value-struct sentinel in StructFieldRecord.
                    if (off > 0xFFFEu) {
                        outError = formatEntryOpId(prefix, op, sid,
                                "struct member Offset " + std::to_string(off) +
                                " exceeds maximum 65534");
                        return false;
                    }
                    if (md.hasOffset && md.offset != uint16_t(off)) {
                        outError = formatEntryOpId(prefix, op, sid,
                                "conflicting duplicate Offset on member " + std::to_string(midx));
                        return false;
                    }
                    md.hasOffset = true;
                    md.offset = uint16_t(off);
                    break;
                }
                default:
                    outError = formatEntryOpId(prefix, op, sid,
                            "unsupported OpMemberDecorate decoration (" +
                            std::to_string(uint32_t(dec)) + ") on member " +
                            std::to_string(midx));
                    return false;
            }
        } else {
            const uint32_t id = (ann.result_id() != 0u) ? ann.result_id()
                    : (hasSingleWordOperand(ann, 0u) ? ann.GetSingleWordInOperand(0u) : 0u);
            outError = formatEntryOpId(prefix, op, id,
                    "unsupported or unflattened annotation instruction");
            return false;
        }
    }

    if (pe.workgroupSizeConstSpvId != 0u && pe.hasLocalSizeId) {
        outError = formatEntryOpId(prefix, spv::Op::OpExecutionModeId, pe.entryFnId,
                "compute entry cannot specify both LocalSizeId and BuiltIn WorkgroupSize");
        return false;
    }

    // Validate deferred member decoration constraints (Restrict on Block only; CullDistance as
    // unused trailing member of a gl_PerVertex block only).
    for (const auto& [key, md] : pe.memDecs) {
        const uint32_t sid = key.first;
        const uint32_t midx = key.second;
        if (md.hasRestrict && pe.blockStructSet.count(sid) == 0u) {
            outError = formatEntryOpId(prefix, spv::Op::OpMemberDecorate, sid,
                    "member Restrict decoration is only allowed on Block structs");
            return false;
        }
        if (md.hasCullDistance) {
            if (pe.blockStructSet.count(sid) == 0u) {
                outError = formatEntryOpId(prefix, spv::Op::OpMemberDecorate, sid,
                        "BuiltIn CullDistance member is only allowed on gl_PerVertex Block");
                return false;
            }
            Instruction* stDef = defUse->GetDef(sid);
            bool hasPerVertexBuiltIn = false;
            for (uint32_t m = 0u; m < stDef->NumInOperands(); ++m) {
                auto mit = pe.memDecs.find({ sid, m });
                if (mit == pe.memDecs.end()) {
                    if (m > midx) {
                        outError = formatEntryOpId(prefix, spv::Op::OpMemberDecorate, sid,
                                "BuiltIn CullDistance member must be trailing in gl_PerVertex");
                        return false;
                    }
                    continue;
                }
                const bool isPv = (mit->second.flags &
                        (FF_BUILTIN_POS | FF_BUILTIN_PTSZ | FF_BUILTIN_CLIP)) != 0u;
                if (isPv) {
                    hasPerVertexBuiltIn = true;
                    if (m > midx) {
                        outError = formatEntryOpId(prefix, spv::Op::OpMemberDecorate, sid,
                                "BuiltIn CullDistance member must be trailing in gl_PerVertex");
                        return false;
                    }
                } else if (m > midx && !mit->second.hasCullDistance) {
                    outError = formatEntryOpId(prefix, spv::Op::OpMemberDecorate, sid,
                            "BuiltIn CullDistance member must be trailing in gl_PerVertex");
                    return false;
                }
            }
            if (!hasPerVertexBuiltIn) {
                outError = formatEntryOpId(prefix, spv::Op::OpMemberDecorate, sid,
                        "BuiltIn CullDistance member outside gl_PerVertex block");
                return false;
            }
        }
    }

    // 6. Whitelist all module types_values() opcodes.
    for (const Instruction& tv : mod->types_values()) {
        const spv::Op op = tv.opcode();
        if (op == spv::Op::OpTypeFunction || op == spv::Op::OpVariable ||
                isWhitelistedTypeOpcode(op) || isWhitelistedConstOpcode(op)) {
            continue;
        }
        outError = formatEntryOpId(prefix, op, tv.result_id(),
                "unsupported module-scope type/value instruction");
        return false;
    }

    // 7. Propagate struct ABI names across Uniform, StorageBuffer, and PushConstant blocks,
    //    unwrapping both OpTypeArray and OpTypeRuntimeArray.
    std::function<void(uint32_t, const std::string&, uint32_t)> nameNestedBlockStructs =
            [&](uint32_t stSpv, const std::string& namePrefix, uint32_t depth) {
        if (depth >= kMaxTypeNesting) {
            return;
        }
        Instruction* stDef = defUse->GetDef(stSpv);
        if (!stDef || stDef->opcode() != spv::Op::OpTypeStruct) {
            return;
        }
        for (uint32_t m = 0u; m < stDef->NumInOperands(); ++m) {
            if (!hasSingleWordOperand(*stDef, m)) {
                continue;
            }
            uint32_t fSpv = stDef->GetSingleWordInOperand(m);
            Instruction* fDef = defUse->GetDef(fSpv);
            uint32_t arrDepth = 0u;
            while (fDef && (fDef->opcode() == spv::Op::OpTypeArray ||
                    fDef->opcode() == spv::Op::OpTypeRuntimeArray) &&
                    hasSingleWordOperand(*fDef, 0u) && arrDepth < kMaxTypeNesting) {
                fSpv = fDef->GetSingleWordInOperand(0u);
                fDef = defUse->GetDef(fSpv);
                ++arrDepth;
            }
            if (fDef && fDef->opcode() == spv::Op::OpTypeStruct &&
                    pe.structAbiNames.count(fSpv) == 0u) {
                const std::string subNm = namePrefix + "_S" + std::to_string(m);
                pe.structAbiNames[fSpv] = subNm;
                nameNestedBlockStructs(fSpv, subNm, depth + 1u);
            }
        }
    };

    for (const Instruction& tv : mod->types_values()) {
        if (tv.opcode() != spv::Op::OpVariable || !hasSingleWordOperand(tv, 0u)) {
            continue;
        }
        const uint32_t vid = tv.result_id();
        const auto sc = spv::StorageClass(tv.GetSingleWordInOperand(0u));
        Instruction* ptrDef = defUse->GetDef(tv.type_id());
        if (!ptrDef || ptrDef->opcode() != spv::Op::OpTypePointer ||
                !hasSingleWordOperand(*ptrDef, 1u)) {
            outError = formatEntryOpId(prefix, spv::Op::OpVariable, vid,
                    "global variable does not have an OpTypePointer type");
            return false;
        }
        const uint32_t valTySpv = ptrDef->GetSingleWordInOperand(1u);
        if (sc == spv::StorageClass::Uniform || sc == spv::StorageClass::StorageBuffer) {
            auto sit = pe.setMap.find(vid);
            auto bit = pe.bndMap.find(vid);
            if (sit != pe.setMap.end() && bit != pe.bndMap.end()) {
                const auto resolved = resolveDescriptorAbiName(
                        pe.abiNames, abiSyms, sc, sit->second, bit->second);
                if (!resolved.second.empty()) {
                    pe.structAbiNames[valTySpv] = resolved.second;
                    nameNestedBlockStructs(valTySpv, resolved.second, 0u);
                }
            }
        } else if (sc == spv::StorageClass::PushConstant) {
            if (pe.pushConstStructSpvId != 0u && pe.pushConstStructSpvId != valTySpv) {
                outError = formatEntryOpId(prefix, spv::Op::OpVariable, vid,
                        "multiple distinct PushConstant struct types are not supported");
                return false;
            }
            pe.pushConstStructSpvId = valTySpv;
            pe.structAbiNames[valTySpv] = !pe.abiNames.pushConstBlockName.empty()
                    ? pe.abiNames.pushConstBlockName
                    : (!abiSyms.pushConstBlockName.empty()
                            ? abiSyms.pushConstBlockName
                            : std::string(CodeGenerator::PUSH_CONSTANT_STRUCT_NAME));
        }
    }

    // StructFieldRecord::stride holds push-constant field name strId, so MatrixStride cannot also
    // occupy it on the PushConstant struct.
    if (pe.pushConstStructSpvId != 0u) {
        Instruction* pcSt = defUse->GetDef(pe.pushConstStructSpvId);
        if (pcSt && pcSt->opcode() == spv::Op::OpTypeStruct) {
            for (uint32_t m = 0u; m < pcSt->NumInOperands(); ++m) {
                auto mit = pe.memDecs.find({ pe.pushConstStructSpvId, m });
                if (mit != pe.memDecs.end() && mit->second.hasMatStride) {
                    outError = formatEntryOpId(prefix, spv::Op::OpMemberDecorate,
                            pe.pushConstStructSpvId,
                            "MatrixStride decoration is not supported on PushConstant struct "
                            "member " + std::to_string(m));
                    return false;
                }
            }
        }
    }
    return true;
}

// ============================================================================
// Phase 2: Deterministic Pool Pre-Interning & Per-Entry Type/Const/Global Maps
// ============================================================================

bool mapSimpleScalarType(const Instruction* tdef, const std::string& prefix, uint32_t ownerId,
        ModuleBuilder& mb, uint16_t& outTid, std::string& outError) {
    if (!tdef) {
        outError = formatEntryOpId(prefix, spv::Op::OpConstant, ownerId,
                "constant references undefined type ID");
        return false;
    }
    TypeRecord tr{};
    if (tdef->opcode() == spv::Op::OpTypeBool) {
        outTid = TYPE_BOOL;
        return true;
    }
    if (tdef->opcode() == spv::Op::OpTypeInt) {
        if (tdef->NumInOperands() != 2u || !hasSingleWordOperand(*tdef, 0u) ||
                !hasSingleWordOperand(*tdef, 1u)) {
            outError = formatEntryOpId(prefix, spv::Op::OpTypeInt, tdef->result_id(),
                    "malformed OpTypeInt");
            return false;
        }
        const uint32_t width = tdef->GetSingleWordInOperand(0u);
        const uint32_t sign = tdef->GetSingleWordInOperand(1u);
        if ((width != 16u && width != 32u) || (sign != 0u && sign != 1u)) {
            outError = formatEntryOpId(prefix, spv::Op::OpTypeInt, tdef->result_id(),
                    "unsupported integer width (" + std::to_string(width) + ") or signedness (" +
                    std::to_string(sign) + "); only 16-bit and 32-bit are supported");
            return false;
        }
        tr.kind = uint8_t(sign ? TypeKind::Int : TypeKind::UInt);
        tr.widthOrDim = uint8_t(width);
        return mb.internType(tr, nullptr, 0u, outTid, outError);
    }
    if (tdef->opcode() == spv::Op::OpTypeFloat) {
        if (tdef->NumInOperands() != 1u || !hasSingleWordOperand(*tdef, 0u)) {
            outError = formatEntryOpId(prefix, spv::Op::OpTypeFloat, tdef->result_id(),
                    "unsupported or malformed OpTypeFloat");
            return false;
        }
        const uint32_t width = tdef->GetSingleWordInOperand(0u);
        if (width != 16u && width != 32u) {
            outError = formatEntryOpId(prefix, spv::Op::OpTypeFloat, tdef->result_id(),
                    "unsupported float width (" + std::to_string(width) +
                    "); only 16-bit and 32-bit are supported");
            return false;
        }
        tr.kind = uint8_t(TypeKind::Float);
        tr.widthOrDim = uint8_t(width);
        return mb.internType(tr, nullptr, 0u, outTid, outError);
    }
    outError = formatEntryOpId(prefix, tdef->opcode(), tdef->result_id(),
            "expected scalar boolean, integer, or float type");
    return false;
}

bool preInternSpecConstants(const std::vector<PreparedEntry>& prepared, ModuleBuilder& mb,
        std::string& outError) {
    struct SpecItem {
        uint16_t specId;
        uint8_t kind;
        uint16_t typeId;
        uint32_t defWord;
    };
    std::vector<SpecItem> allSpecs;
    std::unordered_map<uint16_t, SpecItem> globalSpecById;

    for (const PreparedEntry& pe : prepared) {
        DefUseManager* defUse = pe.ctx->get_def_use_mgr();
        std::unordered_set<uint16_t> entrySeenSpecIds;
        for (const Instruction& tv : pe.ctx->module()->types_values()) {
            const spv::Op op = tv.opcode();
            if (op != spv::Op::OpSpecConstantTrue && op != spv::Op::OpSpecConstantFalse &&
                    op != spv::Op::OpSpecConstant) {
                continue;
            }
            const uint32_t cidSpv = tv.result_id();
            auto sit = pe.specIdMap.find(cidSpv);
            if (sit == pe.specIdMap.end()) {
                outError = formatEntryOpId(pe.prefix, op, cidSpv,
                        "specialization constant is missing required SpecId decoration");
                return false;
            }
            const uint16_t specId = uint16_t(sit->second);
            if (!entrySeenSpecIds.insert(specId).second) {
                outError = formatEntryOpId(pe.prefix, op, cidSpv,
                        "duplicate SpecId " + std::to_string(specId) + " within the same entry");
                return false;
            }

            Instruction* tdef = defUse->GetDef(tv.type_id());
            uint16_t tid = TYPE_VOID;
            if (!mapSimpleScalarType(tdef, pe.prefix, cidSpv, mb, tid, outError)) {
                return false;
            }
            uint8_t ck = uint8_t(ConstKind::SpecBool);
            uint32_t defWord = 0u;
            if (op == spv::Op::OpSpecConstant) {
                if (tid == TYPE_BOOL) {
                    outError = formatEntryOpId(pe.prefix, op, cidSpv,
                            "OpSpecConstant cannot have OpTypeBool type");
                    return false;
                }
                if (tv.NumInOperands() != 1u || !hasSingleWordOperand(tv, 0u)) {
                    outError = formatEntryOpId(pe.prefix, op, cidSpv,
                            "OpSpecConstant must have a single 32-bit literal word");
                    return false;
                }
                ck = uint8_t(ConstKind::SpecScalar);
                defWord = tv.GetSingleWordInOperand(0u);
            } else {
                if (tid != TYPE_BOOL) {
                    outError = formatEntryOpId(pe.prefix, op, cidSpv,
                            "OpSpecConstantTrue/False must have OpTypeBool type");
                    return false;
                }
                defWord = (op == spv::Op::OpSpecConstantTrue) ? 1u : 0u;
            }

            const SpecItem item{ specId, ck, tid, defWord };
            auto git = globalSpecById.find(specId);
            if (git != globalSpecById.end()) {
                if (git->second.kind != item.kind || git->second.typeId != item.typeId ||
                        git->second.defWord != item.defWord) {
                    outError = formatEntryOpId(pe.prefix, op, cidSpv,
                            "SpecId " + std::to_string(specId) +
                            " has conflicting type or default value across material entries");
                    return false;
                }
            } else {
                globalSpecById.emplace(specId, item);
            }
            allSpecs.push_back(item);
        }
    }

    std::sort(allSpecs.begin(), allSpecs.end(), [](const SpecItem& a, const SpecItem& b) {
        if (a.specId != b.specId) return a.specId < b.specId;
        if (a.kind != b.kind) return a.kind < b.kind;
        if (a.typeId != b.typeId) return a.typeId < b.typeId;
        return a.defWord < b.defWord;
    });
    for (const SpecItem& sp : allSpecs) {
        ConstRecord cr{};
        cr.kind = sp.kind;
        cr.typeId = sp.typeId;
        cr.specIdOrOp = sp.specId;
        cr.payloadIdx = (sp.kind == uint8_t(ConstKind::SpecBool)) ? uint16_t(sp.defWord) : 0u;
        uint16_t ignoredId = 0u;
        if (!mb.internConst(cr, sp.defWord, nullptr, 0u, ignoredId, outError)) {
            return false;
        }
    }
    return true;
}

bool preInternScalarConstants(const std::vector<PreparedEntry>& prepared, ModuleBuilder& mb,
        std::string& outError) {
    struct LitItem {
        uint16_t typeId;
        uint32_t bits;
    };
    std::vector<LitItem> allLits;
    for (const PreparedEntry& pe : prepared) {
        DefUseManager* defUse = pe.ctx->get_def_use_mgr();
        for (const Instruction& tv : pe.ctx->module()->types_values()) {
            if (tv.opcode() != spv::Op::OpConstant) {
                continue;
            }
            const uint32_t cidSpv = tv.result_id();
            Instruction* tdef = defUse->GetDef(tv.type_id());
            uint16_t tid = TYPE_VOID;
            if (!mapSimpleScalarType(tdef, pe.prefix, cidSpv, mb, tid, outError)) {
                return false;
            }
            if (tid == TYPE_BOOL) {
                outError = formatEntryOpId(pe.prefix, spv::Op::OpConstant, cidSpv,
                        "OpConstant cannot have OpTypeBool type");
                return false;
            }
            if (tv.NumInOperands() != 1u || !hasSingleWordOperand(tv, 0u)) {
                outError = formatEntryOpId(pe.prefix, spv::Op::OpConstant, cidSpv,
                        "OpConstant must have a single 32-bit literal word");
                return false;
            }
            allLits.push_back({ tid, tv.GetSingleWordInOperand(0u) });
        }
    }
    std::sort(allLits.begin(), allLits.end(), [](const LitItem& a, const LitItem& b) {
        if (a.typeId != b.typeId) return a.typeId < b.typeId;
        return a.bits < b.bits;
    });
    for (const LitItem& li : allLits) {
        ConstRecord cr{};
        cr.kind = uint8_t(ConstKind::Scalar32);
        cr.typeId = li.typeId;
        uint16_t ignoredId = 0u;
        if (!mb.internConst(cr, li.bits, nullptr, 0u, ignoredId, outError)) {
            return false;
        }
    }
    return true;
}

// Validates static scalar types (Bool or 32-bit Int/UInt) and supported non-convert opcodes across
// all branches of a compute workgroup-size constant DAG, including default-untaken OpSelect arms,
// without evaluating numeric values (preserving div/mod-by-zero short-circuiting).
bool validateComputeConstExprTypes(const ModuleBuilder& mb, uint16_t cid, uint32_t depth,
        std::unordered_set<uint16_t>& validated, const char*& outFailReason) {
    if (depth > kMaxConstDepth) {
        outFailReason = "constant expression depth exceeds limit (32)";
        return false;
    }
    if (validated.find(cid) != validated.end()) {
        return true;
    }
    if (cid >= 28u && cid < kBuiltinConstCount) {
        outFailReason = "invalid built-in constant ID";
        return false;
    }
    const ConstRecord* cr = mb.tryGetConst(cid);
    const TypeRecord* tr = cr ? mb.tryGetType(cr->typeId) : nullptr;
    if (!cr || !tr) {
        outFailReason = "missing constant record";
        return false;
    }
    const auto tk = TypeKind(tr->kind);
    const bool isInt32 = (tk == TypeKind::Int || tk == TypeKind::UInt) && tr->widthOrDim == 32u;
    if (cid < kBuiltinConstCount) {
        if (tk != TypeKind::Bool && !isInt32) {
            outFailReason = "non-32-bit integer width is not supported in compute workgroup size";
            return false;
        }
        validated.insert(cid);
        return true;
    }
    const auto ck = ConstKind(cr->kind);
    if (ck == ConstKind::Bool || ck == ConstKind::SpecBool) {
        if (tk != TypeKind::Bool) {
            outFailReason = "non-boolean type on boolean constant in compute workgroup size";
            return false;
        }
    } else if (ck == ConstKind::Null) {
        if (tk != TypeKind::Bool && !isInt32) {
            outFailReason = "non-32-bit integer width is not supported in compute workgroup size";
            return false;
        }
    } else if (ck == ConstKind::Scalar32 || ck == ConstKind::SpecScalar) {
        if (!isInt32) {
            outFailReason = "non-32-bit integer width is not supported in compute workgroup size";
            return false;
        }
        if (cr->payloadIdx >= mb.constLit32.size()) {
            outFailReason = "constant literal index out of range";
            return false;
        }
    } else if (ck == ConstKind::SpecOp) {
        if (tk != TypeKind::Bool && !isInt32) {
            outFailReason = "non-32-bit integer width is not supported in compute workgroup size";
            return false;
        }
        const auto sop = spv::Op(cr->specIdOrOp);
        if (sop == spv::Op::OpSConvert) {
            outFailReason = "OpSConvert is not supported in compute workgroup size";
            return false;
        }
        if (sop == spv::Op::OpUConvert) {
            outFailReason = "OpUConvert is not supported in compute workgroup size";
            return false;
        }
        if (sop == spv::Op::OpFConvert) {
            outFailReason = "OpFConvert is not supported in compute workgroup size";
            return false;
        }
        if (!filair::isSupportedSpecOp(cr->specIdOrOp, cr->arity)) {
            outFailReason = "unsupported OpSpecConstantOp sub-opcode";
            return false;
        }
        for (uint8_t i = 0u; i < cr->arity; ++i) {
            uint16_t childCid = 0u;
            if (!mb.tryGetConstChild(cid, i, childCid)) {
                outFailReason = "missing OpSpecConstantOp operand";
                return false;
            }
            if (!validateComputeConstExprTypes(mb, childCid, depth + 1u, validated,
                    outFailReason)) {
                return false;
            }
        }
    } else {
        outFailReason = "unsupported constant kind in default-value evaluation";
        return false;
    }
    validated.insert(cid);
    return true;
}

// Evaluates the default 32-bit word of a scalar/SpecScalar/SpecOp constant using UB-free
// arithmetic (mirroring UirReader's evalSpecOpWord, while rejecting div/mod by zero,
// non-32-bit widths, and OpSConvert/OpUConvert/OpFConvert on evaluated paths).
bool evalConstDefaultWord(const ModuleBuilder& mb, uint16_t cid, uint32_t depth,
        std::unordered_map<uint16_t, uint32_t>& memo, uint32_t& outWord,
        const char*& outFailReason) {
    if (auto mit = memo.find(cid); mit != memo.end()) {
        outWord = mit->second;
        return true;
    }
    if (depth > kMaxConstDepth) {
        outFailReason = "constant expression depth exceeds limit (32)";
        return false;
    }
    if (cid >= 28u && cid < kBuiltinConstCount) {
        outFailReason = "invalid built-in constant ID";
        return false;
    }
    const ConstRecord* cr = mb.tryGetConst(cid);
    const TypeRecord* tr = cr ? mb.tryGetType(cr->typeId) : nullptr;
    if (!cr || !tr) {
        outFailReason = "missing constant record";
        return false;
    }
    const auto tk = TypeKind(tr->kind);
    const bool isInt32 = (tk == TypeKind::Int || tk == TypeKind::UInt) && tr->widthOrDim == 32u;
    if (cid < kBuiltinConstCount) {
        if (tk != TypeKind::Bool && !isInt32) {
            outFailReason = "non-32-bit integer width is not supported in compute workgroup size";
            return false;
        }
        outWord = kBuiltinConstLit32[cid];
        memo[cid] = outWord;
        return true;
    }
    const auto ck = ConstKind(cr->kind);
    uint32_t res = 0u;
    if (ck == ConstKind::Null) {
        if (tk != TypeKind::Bool && !isInt32) {
            outFailReason = "non-32-bit integer width is not supported in compute workgroup size";
            return false;
        }
        res = 0u;
    } else if (ck == ConstKind::Bool || ck == ConstKind::SpecBool) {
        res = (cr->payloadIdx != 0u) ? 1u : 0u;
    } else if (ck == ConstKind::Scalar32 || ck == ConstKind::SpecScalar) {
        if (!isInt32) {
            outFailReason = "non-32-bit integer width is not supported in compute workgroup size";
            return false;
        }
        if (cr->payloadIdx >= mb.constLit32.size()) {
            outFailReason = "constant literal index out of range";
            return false;
        }
        res = mb.constLit32[cr->payloadIdx];
    } else if (ck == ConstKind::SpecOp && cr->arity >= 1u) {
        if (tk != TypeKind::Bool && !isInt32) {
            outFailReason = "non-32-bit integer width is not supported in compute workgroup size";
            return false;
        }
        const auto sop = spv::Op(cr->specIdOrOp);
        if (sop == spv::Op::OpSConvert) {
            outFailReason = "OpSConvert is not supported in compute workgroup size";
            return false;
        }
        if (sop == spv::Op::OpUConvert) {
            outFailReason = "OpUConvert is not supported in compute workgroup size";
            return false;
        }
        if (sop == spv::Op::OpFConvert) {
            outFailReason = "OpFConvert is not supported in compute workgroup size";
            return false;
        }
        uint16_t aCid = 0u;
        if (!mb.tryGetConstChild(cid, 0u, aCid)) {
            outFailReason = "missing OpSpecConstantOp operand 0";
            return false;
        }
        uint32_t a = 0u;
        if (!evalConstDefaultWord(mb, aCid, depth + 1u, memo, a, outFailReason)) {
            return false;
        }
        if (sop == spv::Op::OpSelect && cr->arity == 3u) {
            uint16_t branchCid = 0u;
            if (!mb.tryGetConstChild(cid, (a != 0u) ? 1u : 2u, branchCid)) {
                outFailReason = "missing OpSpecConstantOp OpSelect branch operand";
                return false;
            }
            if (!evalConstDefaultWord(mb, branchCid, depth + 1u, memo, res, outFailReason)) {
                return false;
            }
        } else {
            uint32_t b = 0u;
            if (cr->arity >= 2u) {
                uint16_t bCid = 0u;
                if (!mb.tryGetConstChild(cid, 1u, bCid)) {
                    outFailReason = "missing OpSpecConstantOp operand 1";
                    return false;
                }
                if (!evalConstDefaultWord(mb, bCid, depth + 1u, memo, b, outFailReason)) {
                    return false;
                }
            }
            const int32_t sa = static_cast<int32_t>(a);
            const int32_t sb = static_cast<int32_t>(b);
            const int32_t kI32Min = std::numeric_limits<int32_t>::min();
            switch (sop) {
                case spv::Op::OpSNegate:
                    res = 0u - a;
                    break;
                case spv::Op::OpIAdd:
                    res = a + b;
                    break;
                case spv::Op::OpISub:
                    res = a - b;
                    break;
                case spv::Op::OpIMul:
                    res = a * b;
                    break;
                case spv::Op::OpUDiv:
                    if (b == 0u) {
                        outFailReason = "unsigned division by zero in default value";
                        return false;
                    }
                    res = a / b;
                    break;
                case spv::Op::OpSDiv:
                    if (sb == 0) {
                        outFailReason = "signed division by zero in default value";
                        return false;
                    }
                    res = (sa == kI32Min && sb == -1) ? a : static_cast<uint32_t>(sa / sb);
                    break;
                case spv::Op::OpUMod:
                    if (b == 0u) {
                        outFailReason = "unsigned modulo by zero in default value";
                        return false;
                    }
                    res = a % b;
                    break;
                case spv::Op::OpSRem:
                    if (sb == 0) {
                        outFailReason = "signed remainder by zero in default value";
                        return false;
                    }
                    res = (sa == kI32Min && sb == -1) ? 0u : static_cast<uint32_t>(sa % sb);
                    break;
                case spv::Op::OpSMod: {
                    if (sb == 0) {
                        outFailReason = "signed modulo by zero in default value";
                        return false;
                    }
                    int32_t r = (sa == kI32Min && sb == -1) ? 0 : (sa % sb);
                    if (r != 0 && (sa >= 0) != (sb >= 0)) {
                        r = static_cast<int32_t>(static_cast<uint32_t>(r) + b);
                    }
                    res = static_cast<uint32_t>(r);
                    break;
                }
                case spv::Op::OpLogicalEqual:
                case spv::Op::OpIEqual:
                    res = (a == b) ? 1u : 0u;
                    break;
                case spv::Op::OpLogicalNotEqual:
                case spv::Op::OpINotEqual:
                    res = (a != b) ? 1u : 0u;
                    break;
                case spv::Op::OpLogicalOr:
                    res = (a != 0u || b != 0u) ? 1u : 0u;
                    break;
                case spv::Op::OpLogicalAnd:
                    res = (a != 0u && b != 0u) ? 1u : 0u;
                    break;
                case spv::Op::OpLogicalNot:
                    res = (a == 0u) ? 1u : 0u;
                    break;
                case spv::Op::OpUGreaterThan:
                    res = (a > b) ? 1u : 0u;
                    break;
                case spv::Op::OpSGreaterThan:
                    res = (sa > sb) ? 1u : 0u;
                    break;
                case spv::Op::OpUGreaterThanEqual:
                    res = (a >= b) ? 1u : 0u;
                    break;
                case spv::Op::OpSGreaterThanEqual:
                    res = (sa >= sb) ? 1u : 0u;
                    break;
                case spv::Op::OpULessThan:
                    res = (a < b) ? 1u : 0u;
                    break;
                case spv::Op::OpSLessThan:
                    res = (sa < sb) ? 1u : 0u;
                    break;
                case spv::Op::OpULessThanEqual:
                    res = (a <= b) ? 1u : 0u;
                    break;
                case spv::Op::OpSLessThanEqual:
                    res = (sa <= sb) ? 1u : 0u;
                    break;
                case spv::Op::OpShiftRightLogical:
                    res = a >> (b & 31u);
                    break;
                case spv::Op::OpShiftRightArithmetic:
                    res = static_cast<uint32_t>(sa >> (b & 31u));
                    break;
                case spv::Op::OpShiftLeftLogical:
                    res = a << (b & 31u);
                    break;
                case spv::Op::OpBitwiseOr:
                    res = a | b;
                    break;
                case spv::Op::OpBitwiseXor:
                    res = a ^ b;
                    break;
                case spv::Op::OpBitwiseAnd:
                    res = a & b;
                    break;
                case spv::Op::OpNot:
                    res = ~a;
                    break;
                default:
                    outFailReason = "unsupported OpSpecConstantOp sub-opcode";
                    return false;
            }
        }
    } else {
        outFailReason = "unsupported constant kind in default-value evaluation";
        return false;
    }
    memo[cid] = res;
    outWord = res;
    return true;
}

bool typeContainsCullDistanceMember(DefUseManager* defUse, const PreparedEntry& pe,
        uint32_t spvTyId, std::unordered_map<uint32_t, bool>& memo, uint32_t depth = 0u);

bool buildEntryPools(const InputEntry& entry, const EncodeOptions& opts,
        const AbiSymbolTable& abiSyms, PreparedEntry& pe, ModuleBuilder& mb,
        std::string& outError) {
    IRContext* ctx = pe.ctx.get();
    DefUseManager* defUse = ctx->get_def_use_mgr();
    const std::string& prefix = pe.prefix;
    const uint8_t stage = uint8_t(entry.stage);

    ModuleBuilder valMb;
    std::unordered_map<uint32_t, uint16_t> valTypeMap;
    std::unordered_map<uint32_t, uint16_t> valConstMap;
    uint32_t valFeatureFlags = 0u;

    ModuleBuilder* curMb = &valMb;
    std::unordered_map<uint32_t, uint16_t>* curTypeMap = &valTypeMap;
    std::unordered_map<uint32_t, uint16_t>* curConstMap = &valConstMap;
    uint32_t* curFeatureFlags = &valFeatureFlags;

    std::unordered_set<uint32_t> visitingTypes;
    std::unordered_set<uint32_t> visitingConsts;
    std::unordered_map<uint32_t, uint32_t> typeHeight;
    std::unordered_map<uint32_t, uint32_t> constHeight;
    std::unordered_map<uint32_t, bool> cullTypeMemo;
    std::unordered_map<uint16_t, bool> nullValidMemo;
    auto isTypeNullValid = [&](auto& self, uint16_t tid, uint32_t d,
            std::unordered_set<uint16_t>& vis) -> bool {
        if (d > kMaxTypeNesting + 4u || !vis.insert(tid).second) {
            return false;
        }
        if (auto mit = nullValidMemo.find(tid); mit != nullValidMemo.end()) {
            vis.erase(tid);
            return mit->second;
        }
        const TypeRecord* tr = curMb->tryGetType(tid);
        bool valid = false;
        if (tr) {
            const uint32_t km = uint32_t(1u) << tr->kind;
            if ((km & kNullValidKindMask) != 0u) {
                const auto tk = TypeKind(tr->kind);
                if (tk == TypeKind::Array) {
                    valid = self(self, tr->subTypeId, d + 1u, vis);
                } else if (tk == TypeKind::Struct) {
                    valid = true;
                    for (uint32_t f = 0u; f < tr->rowsOrFmt; ++f) {
                        if (size_t(tr->subTypeId) + size_t(f) >= curMb->fields.size() ||
                                !self(self,
                                        curMb->fields[uint32_t(tr->subTypeId) + f].fieldTypeId,
                                        d + 1u, vis)) {
                            valid = false;
                            break;
                        }
                    }
                } else {
                    valid = true;
                }
            }
        }
        vis.erase(tid);
        nullValidMemo[tid] = valid;
        return valid;
    };
    std::function<bool(uint32_t, uint32_t, uint16_t&)> mapType;
    std::function<bool(uint32_t, uint32_t, uint16_t&)> mapConst;

    mapType = [&](uint32_t spvTyId, uint32_t depth, uint16_t& outTid) -> bool {
        auto it = curTypeMap->find(spvTyId);
        if (it != curTypeMap->end()) {
            outTid = it->second;
            return true;
        }
        // Allow headroom for trailing built-in scalar/vector/matrix hops inside depth-32 structs.
        if (depth > kMaxTypeNesting + 4u) {
            outError = formatEntryOpId(prefix, spv::Op::OpTypeStruct, spvTyId,
                    "type nesting depth exceeds limit (32)");
            return false;
        }
        if (!visitingTypes.insert(spvTyId).second) {
            outError = formatEntryOpId(prefix, spv::Op::OpTypeStruct, spvTyId,
                    "cyclic SPIR-V type definition detected");
            return false;
        }
        Instruction* def = defUse->GetDef(spvTyId);
        if (!def) {
            visitingTypes.erase(spvTyId);
            outError = formatEntryOpId(prefix, spv::Op::OpNop, spvTyId,
                    "undefined SPIR-V type ID");
            return false;
        }

        TypeRecord tr{};
        std::vector<StructFieldRecord> sfields;
        const spv::Op op = def->opcode();
        uint32_t maxChildHeight = 0u;
        auto noteChildTypeHeight = [&](uint32_t childSpvTyId) {
            auto hit = typeHeight.find(childSpvTyId);
            if (hit != typeHeight.end() && hit->second > maxChildHeight) {
                maxChildHeight = hit->second;
            }
        };
        bool ok = true;

        switch (op) {
            case spv::Op::OpTypeVoid:
                tr.kind = uint8_t(TypeKind::Void);
                break;
            case spv::Op::OpTypeBool:
                tr.kind = uint8_t(TypeKind::Bool);
                tr.widthOrDim = 1u;
                break;
            case spv::Op::OpTypeInt: {
                if (def->NumInOperands() != 2u || !hasSingleWordOperand(*def, 0u) ||
                        !hasSingleWordOperand(*def, 1u)) {
                    outError = formatEntryOpId(prefix, op, spvTyId, "malformed OpTypeInt");
                    ok = false;
                    break;
                }
                const uint32_t width = def->GetSingleWordInOperand(0u);
                const uint32_t sign = def->GetSingleWordInOperand(1u);
                if ((width != 16u && width != 32u) || (sign != 0u && sign != 1u)) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "unsupported integer width (" + std::to_string(width) +
                            "); only 16-bit and 32-bit are supported");
                    ok = false;
                    break;
                }
                tr.kind = uint8_t(sign ? TypeKind::Int : TypeKind::UInt);
                tr.widthOrDim = uint8_t(width);
                break;
            }
            case spv::Op::OpTypeFloat: {
                if (def->NumInOperands() != 1u || !hasSingleWordOperand(*def, 0u)) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "unsupported or malformed OpTypeFloat");
                    ok = false;
                    break;
                }
                const uint32_t width = def->GetSingleWordInOperand(0u);
                if (width != 16u && width != 32u) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "unsupported float width (" + std::to_string(width) +
                            "); only 16-bit and 32-bit are supported");
                    ok = false;
                    break;
                }
                tr.kind = uint8_t(TypeKind::Float);
                tr.widthOrDim = uint8_t(width);
                break;
            }
            case spv::Op::OpTypeVector: {
                if (def->NumInOperands() != 2u || !hasSingleWordOperand(*def, 0u) ||
                        !hasSingleWordOperand(*def, 1u)) {
                    outError = formatEntryOpId(prefix, op, spvTyId, "malformed OpTypeVector");
                    ok = false;
                    break;
                }
                const uint32_t count = def->GetSingleWordInOperand(1u);
                if (count < 2u || count > 4u) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "unsupported vector length (" + std::to_string(count) +
                            "); expected 2..4");
                    ok = false;
                    break;
                }
                const uint32_t elemSpv = def->GetSingleWordInOperand(0u);
                uint16_t elemTid = 0u;
                if (!mapType(elemSpv, depth + 1u, elemTid)) {
                    ok = false;
                    break;
                }
                noteChildTypeHeight(elemSpv);
                const TypeRecord* elemTr = curMb->tryGetType(elemTid);
                if (!elemTr || ((1u << elemTr->kind) & kScalarElemKindMask) == 0u) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "vector element must be a scalar bool/int/uint/float");
                    ok = false;
                    break;
                }
                tr.kind = uint8_t(TypeKind::Vector);
                tr.subTypeId = elemTid;
                tr.widthOrDim = uint8_t(count);
                break;
            }
            case spv::Op::OpTypeMatrix: {
                if (def->NumInOperands() != 2u || !hasSingleWordOperand(*def, 0u) ||
                        !hasSingleWordOperand(*def, 1u)) {
                    outError = formatEntryOpId(prefix, op, spvTyId, "malformed OpTypeMatrix");
                    ok = false;
                    break;
                }
                const uint32_t cols = def->GetSingleWordInOperand(1u);
                if (cols < 2u || cols > 4u) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "unsupported matrix column count (" + std::to_string(cols) + ")");
                    ok = false;
                    break;
                }
                const uint32_t colSpv = def->GetSingleWordInOperand(0u);
                uint16_t colTid = 0u;
                if (!mapType(colSpv, depth + 1u, colTid)) {
                    ok = false;
                    break;
                }
                noteChildTypeHeight(colSpv);
                const TypeRecord* colTr = curMb->tryGetType(colTid);
                const TypeRecord* colElemTr = colTr ? curMb->tryGetType(colTr->subTypeId) : nullptr;
                if (!colTr || TypeKind(colTr->kind) != TypeKind::Vector ||
                        colTr->widthOrDim < 2u || colTr->widthOrDim > 4u ||
                        !colElemTr || TypeKind(colElemTr->kind) != TypeKind::Float) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "matrix column type must be a float vector of length 2..4");
                    ok = false;
                    break;
                }
                tr.kind = uint8_t(TypeKind::Matrix);
                tr.subTypeId = colTid;
                tr.widthOrDim = uint8_t(cols);
                tr.rowsOrFmt = colTr->widthOrDim;
                break;
            }
            case spv::Op::OpTypeArray: {
                if (def->NumInOperands() != 2u || !hasSingleWordOperand(*def, 0u) ||
                        !hasSingleWordOperand(*def, 1u)) {
                    outError = formatEntryOpId(prefix, op, spvTyId, "malformed OpTypeArray");
                    ok = false;
                    break;
                }
                const uint32_t elemSpv = def->GetSingleWordInOperand(0u);
                uint16_t elemTid = 0u;
                if (!mapType(elemSpv, depth + 1u, elemTid)) {
                    ok = false;
                    break;
                }
                noteChildTypeHeight(elemSpv);
                const TypeRecord* elemTr = curMb->tryGetType(elemTid);
                if (!elemTr || TypeKind(elemTr->kind) == TypeKind::Void) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "array element type cannot be void");
                    ok = false;
                    break;
                }
                uint16_t lenCid = 0u;
                if (!mapConst(def->GetSingleWordInOperand(1u), 0u, lenCid)) {
                    ok = false;
                    break;
                }
                const ConstRecord* lcr = curMb->tryGetConst(lenCid);
                const TypeRecord* lenTy = lcr ? curMb->tryGetType(lcr->typeId) : nullptr;
                if (!lcr || !lenTy || (TypeKind(lenTy->kind) != TypeKind::Int &&
                        TypeKind(lenTy->kind) != TypeKind::UInt)) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "array length constant must have integer type");
                    ok = false;
                    break;
                }
                const auto lck = ConstKind(lcr->kind);
                const bool isSignedLen = (TypeKind(lenTy->kind) == TypeKind::Int);
                if (lck == ConstKind::Scalar32) {
                    const uint32_t rawLen = (lenCid < kBuiltinConstCount)
                            ? kBuiltinConstLit32[lenCid] : curMb->constLit32[lcr->payloadIdx];
                    bool isInvalidLen = false;
                    if (lenTy->widthOrDim == 16u) {
                        isInvalidLen = isSignedLen
                                ? (int16_t(rawLen & 0xFFFFu) < 1 || int32_t(rawLen) < 1)
                                : ((rawLen & 0xFFFFu) < 1u || rawLen < 1u);
                    } else {
                        isInvalidLen = isSignedLen ? (int32_t(rawLen) < 1) : (rawLen < 1u);
                    }
                    if (isInvalidLen) {
                        outError = formatEntryOpId(prefix, op, spvTyId,
                                "array length must be >= 1");
                        ok = false;
                        break;
                    }
                } else if (lck == ConstKind::SpecScalar || lck == ConstKind::SpecOp) {
                    if (lenTy->widthOrDim == 32u) {
                        std::unordered_map<uint16_t, uint32_t> evalMemo;
                        uint32_t defaultWord = 0u;
                        const char* failReason = nullptr;
                        if (!evalConstDefaultWord(*curMb, lenCid, 0u, evalMemo, defaultWord,
                                failReason)) {
                            outError = formatEntryOpId(prefix, op, spvTyId,
                                    std::string("invalid array length specialization constant: ") +
                                    (failReason ? failReason : "cannot evaluate default value"));
                            ok = false;
                            break;
                        }
                        if (defaultWord == 0u || (isSignedLen && int32_t(defaultWord) <= 0)) {
                            outError = formatEntryOpId(prefix, op, spvTyId,
                                    "array length specialization constant default must be >= 1");
                            ok = false;
                            break;
                        }
                    } else if (lenTy->widthOrDim == 16u && lck == ConstKind::SpecScalar) {
                        if (lcr->payloadIdx >= curMb->constLit32.size()) {
                            outError = formatEntryOpId(prefix, op, spvTyId,
                                    "array length specialization constant literal out of range");
                            ok = false;
                            break;
                        }
                        const uint32_t rawWord = curMb->constLit32[lcr->payloadIdx];
                        const bool isInvalidLen = isSignedLen
                                ? (int16_t(rawWord & 0xFFFFu) < 1 || int32_t(rawWord) < 1)
                                : ((rawWord & 0xFFFFu) < 1u || rawWord < 1u);
                        if (isInvalidLen) {
                            outError = formatEntryOpId(prefix, op, spvTyId,
                                    "array length specialization constant default must be >= 1");
                            ok = false;
                            break;
                        }
                    } else {
                        outError = formatEntryOpId(prefix, op, spvTyId,
                                "unsupported 16-bit OpSpecConstantOp array length");
                        ok = false;
                        break;
                    }
                    tr.flags |= TF_SPEC_CONST_SIZED;
                } else {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "unsupported array length constant kind");
                    ok = false;
                    break;
                }

                tr.kind = uint8_t(TypeKind::Array);
                tr.subTypeId = elemTid;
                tr.countOrNameId = lenCid;
                auto asIt = pe.arrayStrideMap.find(spvTyId);
                if (asIt != pe.arrayStrideMap.end()) {
                    const uint32_t stride = asIt->second;
                    if ((stride & 3u) == 0u && stride <= kMaxInlineArrayStride) {
                        tr.setInlineArrayStride(stride);
                    } else {
                        uint16_t litIdx = 0u;
                        if (!curMb->internLit32(stride, litIdx, outError)) {
                            ok = false;
                            break;
                        }
                        tr.setEscapedArrayStride(litIdx);
                    }
                } else {
                    *curFeatureFlags |= FEAT_USES_UNSAFE_ARRAY;
                }
                break;
            }
            case spv::Op::OpTypeRuntimeArray: {
                if (def->NumInOperands() != 1u || !hasSingleWordOperand(*def, 0u)) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "malformed OpTypeRuntimeArray");
                    ok = false;
                    break;
                }
                const uint32_t elemSpv = def->GetSingleWordInOperand(0u);
                uint16_t elemTid = 0u;
                if (!mapType(elemSpv, depth + 1u, elemTid)) {
                    ok = false;
                    break;
                }
                noteChildTypeHeight(elemSpv);
                const TypeRecord* elemTr = curMb->tryGetType(elemTid);
                if (!elemTr || TypeKind(elemTr->kind) == TypeKind::Void) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "runtime array element type cannot be void");
                    ok = false;
                    break;
                }
                tr.kind = uint8_t(TypeKind::RuntimeArray);
                tr.subTypeId = elemTid;
                tr.flags |= TF_STD430;
                auto asIt = pe.arrayStrideMap.find(spvTyId);
                if (asIt != pe.arrayStrideMap.end()) {
                    const uint32_t stride = asIt->second;
                    // RuntimeArray stores inline byte stride 1..65535 directly in countOrNameId.
                    if (stride <= 0xFFFFu) {
                        tr.countOrNameId = uint16_t(stride);
                    } else {
                        tr.countOrNameId = 0u;
                        uint16_t litIdx = 0u;
                        if (!curMb->internLit32(stride, litIdx, outError)) {
                            ok = false;
                            break;
                        }
                        tr.setEscapedArrayStride(litIdx);
                    }
                }
                break;
            }
            case spv::Op::OpTypeStruct: {
                if (def->NumInOperands() > 255u) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "struct member count (" + std::to_string(def->NumInOperands()) +
                            ") exceeds uint8_t limit (255)");
                    ok = false;
                    break;
                }
                const uint8_t mcnt = uint8_t(def->NumInOperands());
                tr.kind = uint8_t(TypeKind::Struct);
                tr.rowsOrFmt = mcnt;
                if (pe.blockStructSet.count(spvTyId) != 0u) {
                    tr.flags |= TF_IS_BLOCK;
                }
                auto nmIt = pe.structAbiNames.find(spvTyId);
                if (nmIt != pe.structAbiNames.end() && !nmIt->second.empty()) {
                    uint16_t strId = 0u;
                    if (!curMb->internString(nmIt->second, strId, outError)) {
                        ok = false;
                        break;
                    }
                    tr.countOrNameId = strId;
                }
                sfields.resize(mcnt);
                bool hasHighp = false;
                auto fieldHasHighp = [&](uint16_t ftyId, bool relaxedMember) -> bool {
                    uint16_t cur = ftyId;
                    for (uint32_t step = 0u; step < kMaxTypeNesting; ++step) {
                        const TypeRecord* curTr = curMb->tryGetType(cur);
                        if (!curTr) {
                            return false;
                        }
                        if (TypeKind(curTr->kind) != TypeKind::Array &&
                                TypeKind(curTr->kind) != TypeKind::RuntimeArray) {
                            break;
                        }
                        cur = curTr->subTypeId;
                    }
                    const TypeRecord* ft = curMb->tryGetType(cur);
                    if (!ft) {
                        return false;
                    }
                    if (TypeKind(ft->kind) == TypeKind::Struct) {
                        return (ft->flags & TF_HAS_HIGHP_MEMBER) != 0u;
                    }
                    if (TypeKind(ft->kind) == TypeKind::Matrix) {
                        const TypeRecord* col = curMb->tryGetType(ft->subTypeId);
                        if (!col) {
                            return false;
                        }
                        cur = col->subTypeId;
                    } else if (TypeKind(ft->kind) == TypeKind::Vector) {
                        cur = ft->subTypeId;
                    }
                    const TypeRecord* skTr = curMb->tryGetType(cur);
                    if (!skTr) {
                        return false;
                    }
                    const auto sk = TypeKind(skTr->kind);
                    if (sk == TypeKind::Float || sk == TypeKind::Int || sk == TypeKind::UInt) {
                        return !relaxedMember;
                    }
                    return false;
                };
                for (uint8_t m = 0u; m < mcnt; ++m) {
                    if (!hasSingleWordOperand(*def, m)) {
                        outError = formatEntryOpId(prefix, op, spvTyId,
                                "malformed struct member type operand");
                        ok = false;
                        break;
                    }
                    const uint32_t fSpv = def->GetSingleWordInOperand(m);
                    uint16_t fTid = 0u;
                    if (!mapType(fSpv, depth + 1u, fTid)) {
                        ok = false;
                        break;
                    }
                    noteChildTypeHeight(fSpv);
                    const TypeRecord* fTr = curMb->tryGetType(fTid);
                    if (!fTr || TypeKind(fTr->kind) == TypeKind::Void) {
                        outError = formatEntryOpId(prefix, op, spvTyId,
                                "struct member cannot have void type");
                        ok = false;
                        break;
                    }
                    StructFieldRecord fr{};
                    fr.fieldTypeId = fTid;
                    auto mdit = pe.memDecs.find({ spvTyId, uint32_t(m) });
                    if (mdit != pe.memDecs.end()) {
                        fr.byteOffset = mdit->second.offset;
                        fr.stride = mdit->second.matStride;
                        fr.flags = mdit->second.flags;
                    } else {
                        fr.byteOffset = 0xFFFFu;
                    }
                    if (spvTyId == pe.pushConstStructSpvId) {
                        const std::string pcFieldName = resolvePushConstantFieldName(
                                pe.abiNames, abiSyms, stage, uint32_t(m));
                        uint16_t pcStrId = 0u;
                        if (!curMb->internString(pcFieldName, pcStrId, outError)) {
                            ok = false;
                            break;
                        }
                        fr.stride = pcStrId;
                    }
                    if (fr.byteOffset == 0xFFFFu && TypeKind(fTr->kind) == TypeKind::Array) {
                        *curFeatureFlags |= FEAT_USES_UNSAFE_ARRAY;
                    }
                    if (fieldHasHighp(fTid, (fr.flags & FF_RELAXED_PREC) != 0u)) {
                        hasHighp = true;
                    }
                    sfields[m] = fr;
                }
                if (hasHighp) {
                    tr.flags |= TF_HAS_HIGHP_MEMBER;
                }
                break;
            }
            case spv::Op::OpTypeImage: {
                if (def->NumInOperands() != 7u) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "OpTypeImage must have exactly 7 operands "
                            "(optional AccessQualifier is not supported)");
                    ok = false;
                    break;
                }
                for (uint32_t k = 0u; k < 7u; ++k) {
                    if (!hasSingleWordOperand(*def, k)) {
                        outError = formatEntryOpId(prefix, op, spvTyId, "malformed OpTypeImage");
                        ok = false;
                        break;
                    }
                }
                if (!ok) {
                    break;
                }
                uint16_t sampTy = 0u;
                if (!mapType(def->GetSingleWordInOperand(0u), depth + 1u, sampTy)) {
                    ok = false;
                    break;
                }
                const TypeRecord* sTr = curMb->tryGetType(sampTy);
                const auto sk = sTr ? TypeKind(sTr->kind) : TypeKind::Void;
                if (!sTr || (sk != TypeKind::Float && sk != TypeKind::Int &&
                        sk != TypeKind::UInt) || sTr->widthOrDim != 32u) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "OpTypeImage sampled type must be 32-bit float, int, or uint");
                    ok = false;
                    break;
                }
                const uint32_t dim = def->GetSingleWordInOperand(1u);
                const uint32_t depthFlag = def->GetSingleWordInOperand(2u);
                const uint32_t arrayed = def->GetSingleWordInOperand(3u);
                const uint32_t ms = def->GetSingleWordInOperand(4u);
                const uint32_t sampledFlag = def->GetSingleWordInOperand(5u);
                const uint32_t imgFmt = def->GetSingleWordInOperand(6u);
                if (dim > uint32_t(spv::Dim::SubpassData) ||
                        (depthFlag != 0u && depthFlag != 1u) ||
                        (arrayed != 0u && arrayed != 1u) ||
                        (ms != 0u && ms != 1u) ||
                        (sampledFlag != 1u && sampledFlag != 2u)) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "unsupported OpTypeImage dim/depth/arrayed/ms/sampled qualifier");
                    ok = false;
                    break;
                }
                if (depthFlag == 1u && sk != TypeKind::Float) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "depth OpTypeImage must have float sampled type");
                    ok = false;
                    break;
                }
                tr.kind = uint8_t(TypeKind::Image);
                tr.widthOrDim = uint8_t(dim);
                tr.rowsOrFmt = (sk == TypeKind::Int) ? 1u : (sk == TypeKind::UInt) ? 2u : 0u;
                if (depthFlag == 1u) tr.flags |= TF_IMAGE_DEPTH;
                if (arrayed == 1u) tr.flags |= TF_IMAGE_ARRAYED;
                if (ms == 1u) tr.flags |= TF_IMAGE_MS;
                if (spv::Dim(dim) == spv::Dim::SubpassData) {
                    if (sampledFlag != 2u || imgFmt != 0u) {
                        outError = formatEntryOpId(prefix, op, spvTyId,
                                "SubpassData OpTypeImage requires sampled=2 and format=Unknown");
                        ok = false;
                        break;
                    }
                    if (ms != 0u || depthFlag != 0u || arrayed != 0u) {
                        outError = formatEntryOpId(prefix, op, spvTyId,
                                "SubpassData OpTypeImage does not support multisampled "
                                "(subpassInputMS), depth, or arrayed attachments in irVersion = 1");
                        ok = false;
                        break;
                    }
                    tr.flags |= TF_IMAGE_SUBPASS;
                    tr.subTypeId = 0u;
                } else if (sampledFlag == 2u) {
                    if (imgFmt > uint32_t(spv::ImageFormat::R64i)) {
                        outError = formatEntryOpId(prefix, op, spvTyId,
                                "unsupported storage OpTypeImage format (" +
                                std::to_string(imgFmt) + ")");
                        ok = false;
                        break;
                    }
                    tr.flags |= TF_IMAGE_STORAGE;
                    tr.subTypeId = uint16_t(imgFmt);
                } else {
                    if (imgFmt != 0u) {
                        outError = formatEntryOpId(prefix, op, spvTyId,
                                "sampled OpTypeImage must use ImageFormat Unknown(0)");
                        ok = false;
                        break;
                    }
                    tr.subTypeId = 0u;
                }
                break;
            }
            case spv::Op::OpTypeSampler:
                tr.kind = uint8_t(TypeKind::Sampler);
                break;
            case spv::Op::OpTypeSampledImage: {
                if (def->NumInOperands() != 1u || !hasSingleWordOperand(*def, 0u)) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "malformed OpTypeSampledImage");
                    ok = false;
                    break;
                }
                const uint32_t imgSpv = def->GetSingleWordInOperand(0u);
                uint16_t imgTid = 0u;
                if (!mapType(imgSpv, depth + 1u, imgTid)) {
                    ok = false;
                    break;
                }
                noteChildTypeHeight(imgSpv);
                const TypeRecord* imgTr = curMb->tryGetType(imgTid);
                if (!imgTr || TypeKind(imgTr->kind) != TypeKind::Image) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "OpTypeSampledImage operand must be OpTypeImage");
                    ok = false;
                    break;
                }
                tr.kind = uint8_t(TypeKind::SampledImage);
                tr.subTypeId = imgTid;
                break;
            }
            case spv::Op::OpTypePointer: {
                if (def->NumInOperands() != 2u || !hasSingleWordOperand(*def, 0u) ||
                        !hasSingleWordOperand(*def, 1u)) {
                    outError = formatEntryOpId(prefix, op, spvTyId, "malformed OpTypePointer");
                    ok = false;
                    break;
                }
                const uint32_t sc = def->GetSingleWordInOperand(0u);
                const bool scOk = sc <= 12u &&
                        (((uint32_t(1u) << sc) & kValidGlobalStorageClassMask) != 0u ||
                                sc == uint32_t(spv::StorageClass::Function));
                if (!scOk) {
                    outError = formatEntryOpId(prefix, op, spvTyId,
                            "unsupported pointer StorageClass (" + std::to_string(sc) + ")");
                    ok = false;
                    break;
                }
                const uint32_t ptSpv = def->GetSingleWordInOperand(1u);
                uint16_t ptTid = 0u;
                if (!mapType(ptSpv, depth + 1u, ptTid)) {
                    ok = false;
                    break;
                }
                noteChildTypeHeight(ptSpv);
                tr.kind = uint8_t(TypeKind::Pointer);
                tr.widthOrDim = uint8_t(sc);
                tr.subTypeId = ptTid;
                break;
            }
            default:
                outError = formatEntryOpId(prefix, op, spvTyId,
                        "unsupported SPIR-V type opcode");
                ok = false;
                break;
        }

        visitingTypes.erase(spvTyId);
        if (!ok) {
            return false;
        }
        uint16_t tid = 0u;
        if (!curMb->internType(tr, sfields.empty() ? nullptr : sfields.data(),
                uint8_t(sfields.size()), tid, outError)) {
            return false;
        }
        // Match UirPackageView::parse() height formula: built-ins are height 0, stored types are
        // 1 + max(child height). Enforced unconditionally even on bottom-up cached DAGs.
        const uint32_t myHeight = (tid < kBuiltinTypeCount) ? 0u : (1u + maxChildHeight);
        if (myHeight > kMaxTypeNesting) {
            outError = formatEntryOpId(prefix, op, spvTyId,
                    "type nesting depth (" + std::to_string(myHeight) + ") exceeds limit (32)");
            return false;
        }
        (*curTypeMap)[spvTyId] = tid;
        typeHeight[spvTyId] = myHeight;
        outTid = tid;
        return true;
    };

    mapConst = [&](uint32_t spvCId, uint32_t depth, uint16_t& outCid) -> bool {
        auto it = curConstMap->find(spvCId);
        if (it != curConstMap->end()) {
            outCid = it->second;
            return true;
        }
        if (depth > kMaxConstDepth) {
            outError = formatEntryOpId(prefix, spv::Op::OpConstantComposite, spvCId,
                    "constant nesting depth exceeds limit (32)");
            return false;
        }
        if (!visitingConsts.insert(spvCId).second) {
            outError = formatEntryOpId(prefix, spv::Op::OpConstantComposite, spvCId,
                    "cyclic SPIR-V constant definition detected");
            return false;
        }
        Instruction* def = defUse->GetDef(spvCId);
        if (!def) {
            visitingConsts.erase(spvCId);
            outError = formatEntryOpId(prefix, spv::Op::OpNop, spvCId,
                    "undefined SPIR-V constant ID");
            return false;
        }

        ConstRecord cr{};
        uint16_t resTid = 0u;
        if (!mapType(def->type_id(), 0u, resTid)) {
            visitingConsts.erase(spvCId);
            return false;
        }
        const TypeRecord* resTr = curMb->tryGetType(resTid);
        if (!resTr) {
            visitingConsts.erase(spvCId);
            outError = formatEntryOpId(prefix, def->opcode(), spvCId,
                    "missing mapped constant result type");
            return false;
        }
        const TypeKind resKind = TypeKind(resTr->kind);
        const uint32_t tkm = uint32_t(1u) << resTr->kind;
        cr.typeId = resTid;

        uint32_t rawWord = 0u;
        std::vector<uint16_t> kids;
        const spv::Op op = def->opcode();
        uint32_t myConstHeight = 0u;
        bool ok = true;

        switch (op) {
            case spv::Op::OpConstantTrue:
            case spv::Op::OpConstantFalse:
                if (resKind != TypeKind::Bool) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "boolean constant must have OpTypeBool type");
                    ok = false;
                    break;
                }
                cr.kind = uint8_t(ConstKind::Bool);
                cr.payloadIdx = (op == spv::Op::OpConstantTrue) ? 1u : 0u;
                break;
            case spv::Op::OpConstant:
                if ((tkm & kNumScalarKindMask) == 0u) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "OpConstant must have numeric scalar type");
                    ok = false;
                    break;
                }
                if (def->NumInOperands() != 1u || !hasSingleWordOperand(*def, 0u)) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "OpConstant must have a single 32-bit literal word");
                    ok = false;
                    break;
                }
                cr.kind = uint8_t(ConstKind::Scalar32);
                rawWord = def->GetSingleWordInOperand(0u);
                break;
            case spv::Op::OpConstantNull:
            case spv::Op::OpUndef: {
                std::unordered_set<uint16_t> nullVis;
                if (!isTypeNullValid(isTypeNullValid, resTid, 0u, nullVis)) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "OpConstantNull/OpUndef is not supported for opaque/pointer/"
                            "runtime-array/void types");
                    ok = false;
                    break;
                }
                // Collapse built-in 32-bit/bool scalar null/undef constants to built-in
                // constants (CONST_FALSE/CONST_I0/CONST_U0/CONST_F0) instead of Null records.
                if (resTid == TYPE_BOOL) {
                    cr.kind = uint8_t(ConstKind::Bool);
                    cr.payloadIdx = 0u;
                } else if (resTid == TYPE_INT || resTid == TYPE_UINT || resTid == TYPE_FLOAT) {
                    cr.kind = uint8_t(ConstKind::Scalar32);
                    rawWord = 0u;
                } else {
                    cr.kind = uint8_t(ConstKind::Null);
                }
                break;
            }
            case spv::Op::OpConstantComposite:
            case spv::Op::OpSpecConstantComposite: {
                if ((tkm & kCompositeKindMask) == 0u) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "composite constant must have vector/matrix/array/struct type");
                    ok = false;
                    break;
                }
                if (typeContainsCullDistanceMember(defUse, pe, def->type_id(), cullTypeMemo)) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "composite constant of gl_PerVertex containing BuiltIn CullDistance "
                            "is not supported");
                    ok = false;
                    break;
                }
                const uint32_t rawN = def->NumInOperands();
                if (rawN > 0xFFFFu) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "composite constant arity (" + std::to_string(rawN) +
                            ") exceeds uint16_t");
                    ok = false;
                    break;
                }
                const uint16_t n = uint16_t(rawN);
                cr.kind = uint8_t(ConstKind::Composite);
                if (n < 255u) {
                    cr.arity = uint8_t(n);
                } else {
                    cr.arity = 255u;
                    cr.specIdOrOp = n;
                }
                kids.resize(n);
                uint32_t maxChildConstHeight = 0u;
                for (uint16_t k = 0u; k < n; ++k) {
                    if (!hasSingleWordOperand(*def, k)) {
                        outError = formatEntryOpId(prefix, op, spvCId,
                                "malformed composite constant operand");
                        ok = false;
                        break;
                    }
                    const uint32_t childSpv = def->GetSingleWordInOperand(k);
                    if (!mapConst(childSpv, depth + 1u, kids[k])) {
                        ok = false;
                        break;
                    }
                    auto hit = constHeight.find(childSpv);
                    if (hit != constHeight.end() && hit->second > maxChildConstHeight) {
                        maxChildConstHeight = hit->second;
                    }
                }
                myConstHeight = 1u + maxChildConstHeight;
                if (ok && resKind == TypeKind::Array) {
                    *curFeatureFlags |= FEAT_USES_UNSAFE_ARRAY;
                }
                break;
            }
            case spv::Op::OpSpecConstantTrue:
            case spv::Op::OpSpecConstantFalse: {
                auto sit = pe.specIdMap.find(spvCId);
                if (sit == pe.specIdMap.end()) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "OpSpecConstantTrue/False is missing SpecId decoration");
                    ok = false;
                    break;
                }
                if (resKind != TypeKind::Bool) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "OpSpecConstantTrue/False must have OpTypeBool type");
                    ok = false;
                    break;
                }
                cr.kind = uint8_t(ConstKind::SpecBool);
                cr.specIdOrOp = uint16_t(sit->second);
                cr.payloadIdx = (op == spv::Op::OpSpecConstantTrue) ? 1u : 0u;
                break;
            }
            case spv::Op::OpSpecConstant: {
                auto sit = pe.specIdMap.find(spvCId);
                if (sit == pe.specIdMap.end()) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "OpSpecConstant is missing SpecId decoration");
                    ok = false;
                    break;
                }
                if ((tkm & kNumScalarKindMask) == 0u || def->NumInOperands() != 1u ||
                        !hasSingleWordOperand(*def, 0u)) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "OpSpecConstant must be a 1-word numeric scalar");
                    ok = false;
                    break;
                }
                cr.kind = uint8_t(ConstKind::SpecScalar);
                cr.specIdOrOp = uint16_t(sit->second);
                rawWord = def->GetSingleWordInOperand(0u);
                break;
            }
            case spv::Op::OpSpecConstantOp: {
                if (def->NumInOperands() < 2u || !hasSingleWordOperand(*def, 0u)) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "malformed OpSpecConstantOp operands");
                    ok = false;
                    break;
                }
                const uint32_t rawOp = def->GetSingleWordInOperand(0u);
                const uint32_t rawArity = def->NumInOperands() - 1u;
                if (rawOp > 0xFFFFu || rawArity > 0xFFu) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "OpSpecConstantOp opcode (" + std::to_string(rawOp) +
                            ") or arity (" + std::to_string(rawArity) + ") exceeds wire bounds");
                    ok = false;
                    break;
                }
                if ((tkm & kScalarElemKindMask) == 0u) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "OpSpecConstantOp result must be a scalar type");
                    ok = false;
                    break;
                }
                const uint16_t op16 = uint16_t(rawOp);
                const uint8_t arity8 = uint8_t(rawArity);
                if (!filair::isSupportedSpecOp(op16, arity8)) {
                    outError = formatEntryOpId(prefix, op, spvCId,
                            "unsupported OpSpecConstantOp sub-opcode " +
                            formatSpvOp(spv::Op(op16)) + " with arity " +
                            std::to_string(arity8));
                    ok = false;
                    break;
                }
                cr.kind = uint8_t(ConstKind::SpecOp);
                cr.specIdOrOp = op16;
                cr.arity = arity8;
                kids.resize(arity8);
                uint32_t maxChildConstHeight = 0u;
                for (uint8_t k = 0u; k < arity8; ++k) {
                    if (!hasSingleWordOperand(*def, 1u + uint32_t(k))) {
                        outError = formatEntryOpId(prefix, op, spvCId,
                                "malformed OpSpecConstantOp child operand");
                        ok = false;
                        break;
                    }
                    const uint32_t childSpv = def->GetSingleWordInOperand(1u + uint32_t(k));
                    if (!mapConst(childSpv, depth + 1u, kids[k])) {
                        ok = false;
                        break;
                    }
                    auto hit = constHeight.find(childSpv);
                    if (hit != constHeight.end() && hit->second > maxChildConstHeight) {
                        maxChildConstHeight = hit->second;
                    }
                }
                myConstHeight = 1u + maxChildConstHeight;
                break;
            }
            default:
                outError = formatEntryOpId(prefix, op, spvCId,
                        "unsupported SPIR-V constant opcode");
                ok = false;
                break;
        }

        visitingConsts.erase(spvCId);
        if (!ok) {
            return false;
        }
        if (myConstHeight > kMaxConstDepth) {
            outError = formatEntryOpId(prefix, op, spvCId,
                    "constant nesting depth (" + std::to_string(myConstHeight) +
                    ") exceeds limit (32)");
            return false;
        }
        uint16_t cid = 0u;
        if (!curMb->internConst(cr, rawWord, kids.empty() ? nullptr : kids.data(),
                uint16_t(kids.size()), cid, outError)) {
            return false;
        }
        (*curConstMap)[spvCId] = cid;
        constHeight[spvCId] = myConstHeight;
        outCid = cid;
        return true;
    };

    // Validate ALL module-scope types/constants and entry-function OpUndef instructions upfront
    // into a scratch ModuleBuilder so malformed unused declarations still fail loudly without
    // polluting the output SEC_TYPES / SEC_CONSTS pools.
    for (const Instruction& tv : ctx->module()->types_values()) {
        const spv::Op op = tv.opcode();
        if (op == spv::Op::OpTypeFunction || op == spv::Op::OpVariable || tv.result_id() == 0u) {
            continue;
        }
        uint16_t ignored = 0u;
        if (isWhitelistedTypeOpcode(op)) {
            if (!mapType(tv.result_id(), 0u, ignored)) {
                return false;
            }
        } else {
            if (!mapConst(tv.result_id(), 0u, ignored)) {
                return false;
            }
        }
    }

    if (pe.reachableFuncs.empty() || pe.reachableFuncs.back() != pe.entryFnId) {
        outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, pe.entryFnId,
                "internal error: reachableFuncs missing or does not end with entry point");
        return false;
    }
    for (uint32_t fid : pe.reachableFuncs) {
        Function* rfn = ctx->GetFunction(fid);
        if (!rfn || rfn->cbegin() == rfn->cend()) {
            outError = formatEntryOpId(prefix,
                    (fid == pe.entryFnId) ? spv::Op::OpEntryPoint : spv::Op::OpFunction, fid,
                    "reachable function missing or declaration-only during pool build");
            return false;
        }
        for (const BasicBlock& bb : *rfn) {
            for (const Instruction& ins : bb) {
                if (ins.opcode() == spv::Op::OpUndef) {
                    uint16_t ignored = 0u;
                    if (!mapConst(ins.result_id(), 0u, ignored)) {
                        return false;
                    }
                }
            }
        }
    }

    // Switch to the real ModuleBuilder and intern only types/constants reachable from live
    // globals, live entry instructions/locals, and ComputeEntryMeta (skipping dead intermediate
    // OpAccessChain OpTypePointers and unreferenced non-block OpTypeStructs).
    curMb = &mb;
    curTypeMap = &pe.spvToTypeId;
    curConstMap = &pe.spvToConstId;
    curFeatureFlags = &pe.featureFlags;
    visitingTypes.clear();
    visitingConsts.clear();
    typeHeight.clear();
    constHeight.clear();
    nullValidMemo.clear();

    // Validate, collect, and deterministically sort module-scope globals before interning.
    struct PendingGlob {
        uint32_t vid;
        GlobalRecord gr;
        std::string abiName;
    };
    std::vector<PendingGlob> pendingGlobs;
    for (const Instruction& tv : ctx->module()->types_values()) {
        if (tv.opcode() != spv::Op::OpVariable) {
            continue;
        }
        const uint32_t vid = tv.result_id();
        if (tv.NumInOperands() > 1u) {
            outError = formatEntryOpId(prefix, spv::Op::OpVariable, vid,
                    "module-scope OpVariable initializers are not supported in irVersion = 1");
            return false;
        }
        if (!hasSingleWordOperand(tv, 0u)) {
            outError = formatEntryOpId(prefix, spv::Op::OpVariable, vid,
                    "malformed global OpVariable storage class");
            return false;
        }
        const uint32_t scRaw = tv.GetSingleWordInOperand(0u);
        if (scRaw > 12u || ((uint32_t(1u) << scRaw) & kValidGlobalStorageClassMask) == 0u) {
            outError = formatEntryOpId(prefix, spv::Op::OpVariable, vid,
                    "unsupported global StorageClass (" + std::to_string(scRaw) + ")");
            return false;
        }

        uint16_t ptrTid = 0u;
        if (!mapType(tv.type_id(), 0u, ptrTid)) {
            return false;
        }
        const TypeRecord* ptrTr = mb.tryGetType(ptrTid);
        if (!ptrTr || TypeKind(ptrTr->kind) != TypeKind::Pointer ||
                ptrTr->widthOrDim != uint8_t(scRaw)) {
            outError = formatEntryOpId(prefix, spv::Op::OpVariable, vid,
                    "global OpVariable pointer type mismatches its StorageClass");
            return false;
        }

        const bool hasBi = pe.builtInMap.find(vid) != pe.builtInMap.end();
        const bool hasLoc = pe.locMap.find(vid) != pe.locMap.end();
        const bool hasSet = pe.setMap.find(vid) != pe.setMap.end();
        const bool hasBnd = pe.bndMap.find(vid) != pe.bndMap.end();
        const bool hasIa = pe.inputAttMap.find(vid) != pe.inputAttMap.end();

        if (hasSet != hasBnd) {
            outError = formatEntryOpId(prefix, spv::Op::OpVariable, vid,
                    "global OpVariable must specify both DescriptorSet and Binding");
            return false;
        }
        if (hasIa && (!hasSet || !hasBnd)) {
            outError = formatEntryOpId(prefix, spv::Op::OpVariable, vid,
                    "InputAttachmentIndex requires both DescriptorSet and Binding");
            return false;
        }
        const int kindGroupCount = (hasBi ? 1 : 0) + (hasLoc ? 1 : 0) + (hasSet ? 1 : 0);
        if (kindGroupCount > 1) {
            outError = formatEntryOpId(prefix, spv::Op::OpVariable, vid,
                    "mutually exclusive BuiltIn/Location/DescriptorSet decorations on global");
            return false;
        }

        GlobalRecord gr{};
        gr.storageClass = uint8_t(scRaw);
        gr.ptrTypeId = ptrTid;
        gr.valueTypeId = ptrTr->subTypeId;
        const bool isRelaxed = pe.relaxedSet.count(vid) != 0u;
        gr.precClass = isRelaxed ? uint8_t(PrecisionClass::RelaxedKeep32OnMsl)
                : uint8_t(PrecisionClass::High32);
        if (isRelaxed) gr.flags |= GF_RELAXED;
        if (pe.flatSet.count(vid) != 0u) gr.flags |= GF_FLAT;
        if (pe.centroidSet.count(vid) != 0u) gr.flags |= GF_CENTROID;
        if (pe.invariantSet.count(vid) != 0u) gr.flags |= GF_INVARIANT;
        if (pe.nonWritableSet.count(vid) != 0u) gr.flags |= GF_READONLY;
        if (pe.nonReadableSet.count(vid) != 0u) gr.flags |= GF_WRITEONLY;
        if (pe.coherentSet.count(vid) != 0u) gr.flags |= GF_COHERENT;
        if (pe.volatileSet.count(vid) != 0u) gr.flags |= GF_VOLATILE;
        if (pe.restrictSet.count(vid) != 0u) gr.flags |= GF_RESTRICT;

        std::string nm;
        const auto sc = spv::StorageClass(scRaw);
        if (hasBi) {
            gr.flags |= GF_HAS_BUILTIN;
            gr.setBuiltIn(uint16_t(pe.builtInMap.find(vid)->second));
        } else if (hasLoc) {
            const uint32_t loc = pe.locMap.find(vid)->second;
            gr.flags |= GF_HAS_LOC;
            gr.bindingOrLoc = uint8_t(loc);
            const auto ioKey = std::make_tuple(stage, scRaw, loc);
            if (auto ioIt = pe.abiNames.ioNames.find(ioKey); ioIt != pe.abiNames.ioNames.end()) {
                nm = ioIt->second;
            } else if (auto ioFb = abiSyms.ioNames.find(ioKey); ioFb != abiSyms.ioNames.end()) {
                nm = ioFb->second;
            }
        } else if (hasSet) {
            const uint32_t setVal = pe.setMap.find(vid)->second;
            const uint32_t bndVal = pe.bndMap.find(vid)->second;
            if (opts.emitMetalSideband && setVal >= kMaxMslDescriptorSets &&
                    (sc == spv::StorageClass::Uniform || sc == spv::StorageClass::StorageBuffer ||
                            sc == spv::StorageClass::UniformConstant)) {
                outError = formatEntryOpId(prefix, spv::Op::OpVariable, vid,
                        "resource DescriptorSet " + std::to_string(setVal) +
                        " exceeds Metal limit (3)");
                return false;
            }
            gr.flags |= GF_HAS_SET_BND;
            uint8_t sByte = uint8_t(setVal & 0x0Fu);
            uint32_t iaVal = 0u;
            if (hasIa) {
                iaVal = pe.inputAttMap.find(vid)->second;
                gr.flags |= GF_HAS_INPUT_ATT;
                sByte |= uint8_t((iaVal & 0x0Fu) << 4u);
            }
            gr.setOrBuiltIn = sByte;
            gr.bindingOrLoc = uint8_t(bndVal);
            if (sc == spv::StorageClass::UniformConstant && !hasIa &&
                    abiSyms.externalSamplerDescs.count({ setVal, bndVal }) != 0u) {
                gr.flags |= GF_EXTERNAL_2D;
            }
            if (hasIa) {
                if (auto iaIt = abiSyms.subpassInfoNames.find(iaVal);
                        iaIt != abiSyms.subpassInfoNames.end()) {
                    nm = iaIt->second;
                } else if (auto eIaIt = pe.abiNames.inputAttNames.find(iaVal);
                        eIaIt != pe.abiNames.inputAttNames.end()) {
                    nm = eIaIt->second;
                } else if (auto sIaIt = abiSyms.descNames.find({ 0x100u, iaVal });
                        sIaIt != abiSyms.descNames.end()) {
                    nm = sIaIt->second.first;
                }
            } else {
                nm = resolveDescriptorAbiName(pe.abiNames, abiSyms, sc, setVal, bndVal).first;
            }
        } else if (sc == spv::StorageClass::PushConstant) {
            nm = !pe.abiNames.pushConstVarName.empty()
                    ? pe.abiNames.pushConstVarName
                    : (!abiSyms.pushConstVarName.empty()
                            ? abiSyms.pushConstVarName
                            : std::string(PUSH_CONSTANT_STRUCT_VAR_NAME));
        }
        if (!nm.empty()) {
            uint16_t strId = 0u;
            if (!mb.internString(nm, strId, outError)) {
                return false;
            }
            gr.abiNameStrId = strId;
        }
        pendingGlobs.push_back({ vid, gr, std::move(nm) });
    }

    std::sort(pendingGlobs.begin(), pendingGlobs.end(),
            [](const PendingGlob& a, const PendingGlob& b) {
                if (a.gr.storageClass != b.gr.storageClass) {
                    return a.gr.storageClass < b.gr.storageClass;
                }
                if (a.gr.setOrBuiltIn != b.gr.setOrBuiltIn) {
                    return a.gr.setOrBuiltIn < b.gr.setOrBuiltIn;
                }
                if (a.gr.bindingOrLoc != b.gr.bindingOrLoc) {
                    return a.gr.bindingOrLoc < b.gr.bindingOrLoc;
                }
                if (a.abiName != b.abiName) {
                    return a.abiName < b.abiName;
                }
                if (a.gr.valueTypeId != b.gr.valueTypeId) {
                    return a.gr.valueTypeId < b.gr.valueTypeId;
                }
                if (a.gr.ptrTypeId != b.gr.ptrTypeId) {
                    return a.gr.ptrTypeId < b.gr.ptrTypeId;
                }
                if (a.gr.precClass != b.gr.precClass) {
                    return a.gr.precClass < b.gr.precClass;
                }
                if (a.gr.flags != b.gr.flags) {
                    return a.gr.flags < b.gr.flags;
                }
                return a.vid < b.vid;
            });

    std::unordered_map<std::string, uint32_t> anonOrdinalByRec;
    std::unordered_set<uint16_t> entryAnonGlobalIds;
    for (const PendingGlob& pg : pendingGlobs) {
        uint16_t gid = 0u;
        if (isAnonymousGlobalStorageClass(spv::StorageClass(pg.gr.storageClass))) {
            static_assert(std::has_unique_object_representations_v<GlobalRecord>,
                    "GlobalRecord must have no implicit padding bytes");
            const std::string recKey(reinterpret_cast<const char*>(&pg.gr), sizeof(pg.gr));
            const uint32_t anonOrdinal = anonOrdinalByRec[recKey]++;
            if (!mb.internGlobal(pg.gr, gid, outError, anonOrdinal)) {
                return false;
            }
            if (!entryAnonGlobalIds.insert(gid).second) {
                outError = formatEntryOpId(prefix, spv::Op::OpVariable, pg.vid,
                        "internal error: distinct anonymous global aliased to GlobalId " +
                        std::to_string(gid));
                return false;
            }
        } else {
            if (!mb.internGlobal(pg.gr, gid, outError)) {
                return false;
            }
        }
        pe.spvToGlobalId[pg.vid] = gid;
    }

    // Intern value types, parameter/return types (non-entry), local variable pointee types, and
    // constants reachable across all functions in pe.reachableFuncs.
    for (uint32_t fid : pe.reachableFuncs) {
        Function* rfn = ctx->GetFunction(fid);
        if (!rfn || rfn->cbegin() == rfn->cend()) {
            outError = formatEntryOpId(prefix,
                    (fid == pe.entryFnId) ? spv::Op::OpEntryPoint : spv::Op::OpFunction, fid,
                    "reachable function missing or declaration-only during pool build");
            return false;
        }
        if (fid == pe.entryFnId) {
            // Skip mapType(rfn->type_id()) on entry to preserve exact -O single-function parity.
            Instruction* retDef = defUse->GetDef(rfn->type_id());
            if (!retDef || retDef->opcode() != spv::Op::OpTypeVoid) {
                outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, fid,
                        "entry point function must return void");
                return false;
            }
            uint32_t epParams = 0u;
            rfn->ForEachParam([&](const Instruction*) { ++epParams; },
                    /*run_on_debug_line_insts=*/false);
            if (epParams != 0u) {
                outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, fid,
                        "entry point function must have 0 parameters");
                return false;
            }
        } else {
            uint16_t retTid = 0u;
            if (!mapType(rfn->type_id(), 0u, retTid)) {
                return false;
            }
            const TypeRecord* retTr = mb.tryGetType(retTid);
            if (!retTr || (retTid != TYPE_VOID &&
                    ((1u << uint32_t(retTr->kind)) & kNonValueOrVoidTypeKindMask) != 0u)) {
                outError = formatEntryOpId(prefix, spv::Op::OpFunction, fid,
                        "callee function has unsupported non-value return type");
                return false;
            }
            uint32_t pCount = 0u;
            bool paramOk = true;
            rfn->ForEachParam([&](const Instruction* param) {
                if (!paramOk) {
                    return;
                }
                const uint32_t pIdx = pCount++;
                if (pCount > kMaxFuncParams) {
                    outError = formatEntryOpId(prefix, spv::Op::OpFunction, fid,
                            "callee function parameter count exceeds limit (255)");
                    paramOk = false;
                    return;
                }
                const uint32_t pid = param ? param->result_id() : 0u;
                if (pid == 0u) {
                    outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, 0u,
                            "callee function parameter has result ID 0");
                    paramOk = false;
                    return;
                }
                Instruction* pTyDef = defUse->GetDef(param->type_id());
                if (!pTyDef) {
                    outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                            "callee function parameter has missing type definition");
                    paramOk = false;
                    return;
                }
                if (pTyDef->opcode() == spv::Op::OpTypePointer) {
                    if (pTyDef->NumInOperands() != 2u || !hasSingleWordOperand(*pTyDef, 0u) ||
                            !hasSingleWordOperand(*pTyDef, 1u)) {
                        outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                                "malformed OpTypePointer on function parameter");
                        paramOk = false;
                        return;
                    }
                    const auto sc = spv::StorageClass(pTyDef->GetSingleWordInOperand(0u));
                    if (sc != spv::StorageClass::Function &&
                            sc != spv::StorageClass::UniformConstant) {
                        outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                                "unsupported pointer parameter storage class (" +
                                std::to_string(uint32_t(sc)) +
                                "); only Function and UniformConstant are supported");
                        paramOk = false;
                        return;
                    }
                    uint16_t ptrTid = 0u;
                    if (!mapType(param->type_id(), 0u, ptrTid)) {
                        paramOk = false;
                        return;
                    }
                    const TypeRecord* ptrTr = mb.tryGetType(ptrTid);
                    const TypeRecord* vtr = ptrTr ? mb.tryGetType(ptrTr->subTypeId) : nullptr;
                    if (!ptrTr || !vtr) {
                        outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                                "missing mapped pointee type on function parameter");
                        paramOk = false;
                        return;
                    }
                    if (sc == spv::StorageClass::Function) {
                        if (((1u << uint32_t(vtr->kind)) & kNonValueOrVoidTypeKindMask) != 0u) {
                            outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                                    "Function-pointer parameter cannot point to void or opaque "
                                    "type");
                            paramOk = false;
                            return;
                        }
                    } else {
                        const bool isExt = (pe.externalSamplerParams.count({ rfn, pIdx }) != 0u);
                        std::string reason;
                        if (!validateUcParamPointeeType(mb, ptrTr->subTypeId, isExt, reason)) {
                            outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                                    reason);
                            paramOk = false;
                            return;
                        }
                    }
                } else {
                    uint16_t valTid = 0u;
                    if (!mapType(param->type_id(), 0u, valTid)) {
                        paramOk = false;
                        return;
                    }
                    const TypeRecord* vtr = mb.tryGetType(valTid);
                    if (!vtr ||
                            ((1u << uint32_t(vtr->kind)) & kNonValueOrVoidTypeKindMask) != 0u) {
                        outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                                "by-value function parameter cannot have void or opaque type");
                        paramOk = false;
                        return;
                    }
                }
            }, /*run_on_debug_line_insts=*/false);
            if (!paramOk) {
                return false;
            }
        }

        for (const BasicBlock& bb : *rfn) {
            for (const Instruction& ins : bb) {
                const spv::Op op = ins.opcode();
                if (op == spv::Op::OpNop || op == spv::Op::OpLifetimeStart ||
                        op == spv::Op::OpLifetimeStop || op == spv::Op::OpLine ||
                        op == spv::Op::OpNoLine || op == spv::Op::OpUndef) {
                    continue;
                }
                if (op == spv::Op::OpVariable) {
                    Instruction* pDef = defUse->GetDef(ins.type_id());
                    if (pDef && pDef->opcode() == spv::Op::OpTypePointer &&
                            hasSingleWordOperand(*pDef, 1u)) {
                        uint16_t ignored = 0u;
                        if (!mapType(pDef->GetSingleWordInOperand(1u), 0u, ignored)) {
                            return false;
                        }
                    }
                    continue;
                }
                if (op != spv::Op::OpAccessChain && op != spv::Op::OpInBoundsAccessChain &&
                        ins.type_id() != 0u) {
                    Instruction* tyDef = defUse->GetDef(ins.type_id());
                    if (tyDef && tyDef->opcode() != spv::Op::OpTypePointer) {
                        uint16_t ignored = 0u;
                        if (!mapType(ins.type_id(), 0u, ignored)) {
                            return false;
                        }
                    }
                }
                bool constOk = true;
                ins.ForEachInId([&](const uint32_t* idp) {
                    if (!constOk) {
                        return;
                    }
                    const uint32_t refId = *idp;
                    Instruction* refDef = defUse->GetDef(refId);
                    if (refDef && isWhitelistedConstOpcode(refDef->opcode())) {
                        uint16_t ignored = 0u;
                        if (!mapConst(refId, 0u, ignored)) {
                            constOk = false;
                        }
                    }
                });
                if (!constOk) {
                    return false;
                }
            }
        }
    }

    // Resolve ComputeEntryMeta for compute entries (WorkgroupSize overrides LocalSize).
    if (stage == uint8_t(filament::backend::ShaderStage::COMPUTE)) {
        ComputeEntryMeta cm{};
        auto populateDimFromConstId = [&](uint32_t dimIdx, uint32_t spvCId, spv::Op srcOp) -> bool {
            if (valConstMap.find(spvCId) != valConstMap.end()) {
                uint16_t ignored = 0u;
                if (!mapConst(spvCId, 0u, ignored)) {
                    return false;
                }
            }
            auto cit = pe.spvToConstId.find(spvCId);
            if (cit == pe.spvToConstId.end()) {
                outError = formatEntryOpId(prefix, srcOp, spvCId,
                        "compute workgroup size dimension references unknown constant");
                return false;
            }
            const uint16_t cid = cit->second;
            const ConstRecord* cr = mb.tryGetConst(cid);
            const TypeRecord* tr = cr ? mb.tryGetType(cr->typeId) : nullptr;
            if (!cr || !tr || (TypeKind(tr->kind) != TypeKind::Int &&
                    TypeKind(tr->kind) != TypeKind::UInt) || tr->widthOrDim != 32u) {
                outError = formatEntryOpId(prefix, srcOp, spvCId,
                        "compute workgroup size dimension must be a 32-bit integer constant");
                return false;
            }
            const auto ck = ConstKind(cr->kind);
            if (ck == ConstKind::Scalar32) {
                const uint32_t val = (cid < kBuiltinConstCount)
                        ? kBuiltinConstLit32[cid] : mb.constLit32[cr->payloadIdx];
                if (val == 0u || (TypeKind(tr->kind) == TypeKind::Int && int32_t(val) <= 0)) {
                    outError = formatEntryOpId(prefix, srcOp, spvCId,
                            "compute workgroup size concrete dimension must be > 0");
                    return false;
                }
                cm.localSizeOrConstId[dimIdx] = val;
            } else if (ck == ConstKind::SpecScalar || ck == ConstKind::SpecOp) {
                std::unordered_set<uint16_t> validatedConsts;
                std::unordered_map<uint16_t, uint32_t> evalMemo;
                uint32_t defaultWord = 0u;
                const char* failReason = nullptr;
                if (!validateComputeConstExprTypes(mb, cid, 0u, validatedConsts, failReason) ||
                        !evalConstDefaultWord(mb, cid, 0u, evalMemo, defaultWord, failReason)) {
                    outError = formatEntryOpId(prefix, srcOp, spvCId,
                            std::string("invalid compute workgroup size specialization "
                                    "constant: ") +
                            (failReason ? failReason : "cannot evaluate default value"));
                    return false;
                }
                if (defaultWord == 0u || (TypeKind(tr->kind) == TypeKind::Int &&
                        static_cast<int32_t>(defaultWord) <= 0)) {
                    outError = formatEntryOpId(prefix, srcOp, spvCId,
                            "compute workgroup size specialization constant default must be > 0");
                    return false;
                }
                cm.localSizeOrConstId[dimIdx] = uint32_t(cid);
                cm.isSpecConstMask |= uint8_t(1u << dimIdx);
            } else {
                outError = formatEntryOpId(prefix, srcOp, spvCId,
                        "compute workgroup size dimension cannot be null or non-scalar");
                return false;
            }
            return true;
        };

        if (pe.hasLocalSizeId) {
            for (uint32_t d = 0u; d < 3u; ++d) {
                if (!populateDimFromConstId(d, pe.localSizeIdSpv[d],
                        spv::Op::OpExecutionModeId)) {
                    return false;
                }
            }
        } else if (pe.workgroupSizeConstSpvId != 0u) {
            Instruction* wgDef = defUse->GetDef(pe.workgroupSizeConstSpvId);
            if (!wgDef || wgDef->NumInOperands() != 3u) {
                outError = formatEntryOpId(prefix, spv::Op::OpDecorate,
                        pe.workgroupSizeConstSpvId,
                        "BuiltIn WorkgroupSize composite must have exactly 3 components");
                return false;
            }
            if (valTypeMap.find(wgDef->type_id()) != valTypeMap.end()) {
                uint16_t ignored = 0u;
                if (!mapType(wgDef->type_id(), 0u, ignored)) {
                    return false;
                }
            }
            auto wgTyIt = pe.spvToTypeId.find(wgDef->type_id());
            const TypeRecord* wgTy = (wgTyIt != pe.spvToTypeId.end())
                    ? mb.tryGetType(wgTyIt->second) : nullptr;
            const TypeRecord* wgElem = wgTy ? mb.tryGetType(wgTy->subTypeId) : nullptr;
            if (!wgTy || TypeKind(wgTy->kind) != TypeKind::Vector || wgTy->widthOrDim != 3u ||
                    !wgElem || (TypeKind(wgElem->kind) != TypeKind::UInt &&
                            TypeKind(wgElem->kind) != TypeKind::Int) ||
                    wgElem->widthOrDim != 32u) {
                outError = formatEntryOpId(prefix, spv::Op::OpDecorate,
                        pe.workgroupSizeConstSpvId,
                        "BuiltIn WorkgroupSize must have uvec3 or ivec3 type");
                return false;
            }
            for (uint32_t d = 0u; d < 3u; ++d) {
                if (!hasSingleWordOperand(*wgDef, d) ||
                        !populateDimFromConstId(d, wgDef->GetSingleWordInOperand(d),
                                spv::Op::OpDecorate)) {
                    return false;
                }
            }
        } else if (pe.hasLocalSize) {
            cm.localSizeOrConstId[0] = pe.localSize[0];
            cm.localSizeOrConstId[1] = pe.localSize[1];
            cm.localSizeOrConstId[2] = pe.localSize[2];
        } else {
            outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, pe.entryFnId,
                    "compute entry is missing LocalSize, LocalSizeId, or BuiltIn WorkgroupSize");
            return false;
        }

        if (mb.computeMetas.size() >= 0xFFFFu) {
            outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, pe.entryFnId,
                    "ComputeEntryMeta count exceeds limit (65534)");
            return false;
        }
        pe.computeMetaIdx = uint16_t(mb.computeMetas.size());
        mb.computeMetas.push_back(cm);
    } else {
        pe.computeMetaIdx = 0xFFFFu;
    }
    return true;
}

// ============================================================================
// Phase 3: Stage D Upfront Validation, Sentinel Lowering, & CFG Emission
// ============================================================================

struct BlockStreamBuf {
    std::vector<uint8_t> ops;
    std::vector<uint8_t> tags;
    std::vector<uint8_t> opnds;
};

struct ResolvedSentinelCall {
    uint16_t uboGlobId = 0u;
    uint32_t fieldIdx = 0u;
    uint32_t posSpvId = 0u;
    bool posIsLocalVar = false;
};

uint32_t expectedTexExtraCount(uint32_t imgMask) noexcept {
    uint32_t expected = 0u;
    for (uint32_t bit = 1u; bit <= 0x80u; bit <<= 1u) {
        if ((imgMask & bit) != 0u) {
            expected += (bit == uint32_t(spv::ImageOperandsMask::Grad)) ? 2u : 1u;
        }
    }
    return expected;
}

bool isTexOpOpcode(spv::Op op) noexcept {
    const uint32_t raw = uint32_t(op);
    return raw >= uint32_t(spv::Op::OpImageSampleImplicitLod) &&
            raw <= uint32_t(spv::Op::OpImageRead);
}

bool isTexOpWithDref(spv::Op op) noexcept {
    return op == spv::Op::OpImageSampleDrefImplicitLod ||
            op == spv::Op::OpImageSampleDrefExplicitLod ||
            op == spv::Op::OpImageSampleProjDrefImplicitLod ||
            op == spv::Op::OpImageSampleProjDrefExplicitLod ||
            op == spv::Op::OpImageDrefGather;
}

inline bool texOpHasDrefOrGather(uint32_t spvOp) noexcept {
    const auto op = spv::Op(spvOp);
    return isTexOpWithDref(op) || op == spv::Op::OpImageGather;
}

bool isImageQueryOpcode(spv::Op op) noexcept {
    const uint32_t raw = uint32_t(op);
    return raw >= uint32_t(spv::Op::OpImageQuerySizeLod) &&
            raw <= uint32_t(spv::Op::OpImageQuerySamples);
}

uint32_t flattenAccessChainChecked(DefUseManager* defUse, uint32_t ptrId,
        std::vector<uint32_t>* outIndices, bool& outOverflow) {
    outOverflow = false;
    std::vector<Instruction*> chainSteps;
    uint32_t cur = ptrId;
    for (uint32_t depth = 0u; depth < kMaxPointerUnwrapDepth; ++depth) {
        Instruction* d = defUse->GetDef(cur);
        if (!d) {
            break;
        }
        const spv::Op op = d->opcode();
        if (op == spv::Op::OpCopyObject) {
            if (!hasSingleWordOperand(*d, 0u)) {
                outOverflow = true;
                return 0u;
            }
            const uint32_t next = d->GetSingleWordInOperand(0u);
            if (next == cur) {
                outOverflow = true;
                return 0u;
            }
            cur = next;
        } else if (op == spv::Op::OpAccessChain || op == spv::Op::OpInBoundsAccessChain) {
            if (!hasSingleWordOperand(*d, 0u)) {
                outOverflow = true;
                return 0u;
            }
            chainSteps.push_back(d);
            const uint32_t next = d->GetSingleWordInOperand(0u);
            if (next == cur) {
                outOverflow = true;
                return 0u;
            }
            cur = next;
        } else {
            if (outIndices) {
                outIndices->clear();
                for (size_t s = chainSteps.size(); s > 0u; --s) {
                    Instruction* step = chainSteps[s - 1u];
                    for (uint32_t k = 1u; k < step->NumInOperands(); ++k) {
                        if (!hasSingleWordOperand(*step, k)) {
                            outOverflow = true;
                            return 0u;
                        }
                        outIndices->push_back(step->GetSingleWordInOperand(k));
                    }
                }
            }
            return cur;
        }
    }
    outOverflow = true;
    return 0u;
}

bool extractNonSpecConstIntIndex(DefUseManager* defUse, uint32_t idxSpvId,
        uint32_t& outIdx) noexcept {
    Instruction* def = defUse->GetDef(idxSpvId);
    if (!def) {
        return false;
    }
    Instruction* tyDef = defUse->GetDef(def->type_id());
    if (!tyDef || tyDef->opcode() != spv::Op::OpTypeInt ||
            !hasSingleWordOperand(*tyDef, 0u) || !hasSingleWordOperand(*tyDef, 1u)) {
        return false;
    }
    const uint32_t width = tyDef->GetSingleWordInOperand(0u);
    const bool isSigned = tyDef->GetSingleWordInOperand(1u) != 0u;
    if (width != 16u && width != 32u) {
        return false;
    }
    if (def->opcode() == spv::Op::OpConstantNull) {
        outIdx = 0u;
        return true;
    }
    if (def->opcode() == spv::Op::OpConstant && def->NumInOperands() == 1u &&
            hasSingleWordOperand(*def, 0u)) {
        const uint32_t raw = def->GetSingleWordInOperand(0u);
        if (isSigned) {
            const int32_t sv = (width == 16u) ? int32_t(int16_t(raw & 0xFFFFu)) : int32_t(raw);
            if (sv < 0) {
                return false;
            }
            outIdx = uint32_t(sv);
            return true;
        }
        outIdx = (width == 16u) ? (raw & 0xFFFFu) : raw;
        return true;
    }
    return false;
}

struct ResolvedImageOperand {
    bool isParam = false;
    bool sawOpImage = false;
    uint16_t idx = 0u;         // GlobalId if !isParam; paramIdx (0..254) if isParam.
    uint16_t valueTypeId = 0u; // GlobalRecord::valueTypeId or param valueTypeId.
};

// spvUcParamMap maps UniformConstant OpFunctionParameter spvId -> { paramIdx, valueTypeId }.
bool resolveImageOperand(DefUseManager* defUse, const PreparedEntry& pe, const ModuleBuilder& mb,
        const std::unordered_map<uint32_t, std::pair<uint16_t, uint16_t>>& spvUcParamMap,
        uint32_t imgOrSiSpvId, ResolvedImageOperand& out) noexcept {
    out = {};
    bool overflow = false;
    uint32_t cur = unwrapCopyObject(defUse, imgOrSiSpvId, overflow);
    if (overflow) {
        return false;
    }
    Instruction* d0 = defUse->GetDef(cur);
    if (!d0) {
        return false;
    }
    bool sawOpImage = false;
    if (d0->opcode() == spv::Op::OpImage) {
        if (!hasSingleWordOperand(*d0, 0u)) {
            return false;
        }
        sawOpImage = true;
        cur = unwrapCopyObject(defUse, d0->GetSingleWordInOperand(0u), overflow);
        if (overflow) {
            return false;
        }
        d0 = defUse->GetDef(cur);
    }
    if (!d0 || d0->opcode() != spv::Op::OpLoad || !hasSingleWordOperand(*d0, 0u)) {
        return false;
    }
    const uint32_t ptrSpv = unwrapCopyObject(defUse, d0->GetSingleWordInOperand(0u), overflow);
    if (overflow) {
        return false;
    }
    if (auto git = pe.spvToGlobalId.find(ptrSpv); git != pe.spvToGlobalId.end()) {
        const GlobalRecord* gr = mb.tryGetGlobal(git->second);
        if (!gr) {
            return false;
        }
        out = { false, sawOpImage, git->second, gr->valueTypeId };
        return true;
    }
    if (auto pit = spvUcParamMap.find(ptrSpv); pit != spvUcParamMap.end()) {
        out = { true, sawOpImage, pit->second.first, pit->second.second };
        return true;
    }
    return false;
}

bool typeContainsCullDistanceMemberImpl(DefUseManager* defUse, const PreparedEntry& pe,
        uint32_t spvTyId, std::unordered_map<uint32_t, bool>& memo, uint32_t depth,
        bool& hitDepthCutoff) {
    if (pe.cullDistanceMembers.empty() || spvTyId == 0u) {
        return false;
    }
    if (auto mit = memo.find(spvTyId); mit != memo.end()) {
        return mit->second;
    }
    if (depth > kMaxTypeNesting) {
        hitDepthCutoff = true;
        return true;
    }
    bool found = false;
    bool subHitCutoff = false;
    auto it = pe.cullDistanceMembers.lower_bound({ spvTyId, 0u });
    if (it != pe.cullDistanceMembers.end() && it->first == spvTyId) {
        found = true;
    } else if (Instruction* tyDef = defUse->GetDef(spvTyId)) {
        const spv::Op top = tyDef->opcode();
        if (top == spv::Op::OpTypeArray || top == spv::Op::OpTypeRuntimeArray) {
            found = hasSingleWordOperand(*tyDef, 0u) &&
                    typeContainsCullDistanceMemberImpl(defUse, pe,
                            tyDef->GetSingleWordInOperand(0u), memo, depth + 1u, subHitCutoff);
        } else if (top == spv::Op::OpTypeStruct) {
            for (uint32_t m = 0u; m < tyDef->NumInOperands(); ++m) {
                if (hasSingleWordOperand(*tyDef, m) &&
                        typeContainsCullDistanceMemberImpl(defUse, pe,
                                tyDef->GetSingleWordInOperand(m), memo, depth + 1u,
                                subHitCutoff)) {
                    found = true;
                    break;
                }
            }
        }
    }
    if (subHitCutoff) {
        hitDepthCutoff = true;
    } else {
        memo.emplace(spvTyId, found);
    }
    return found;
}

bool typeContainsCullDistanceMember(DefUseManager* defUse, const PreparedEntry& pe,
        uint32_t spvTyId, std::unordered_map<uint32_t, bool>& memo, uint32_t depth) {
    bool hitDepthCutoff = false;
    return typeContainsCullDistanceMemberImpl(defUse, pe, spvTyId, memo, depth, hitDepthCutoff);
}

bool typeContainsBlockStructImpl(DefUseManager* defUse, const PreparedEntry& pe,
        uint32_t spvTyId, std::unordered_map<uint32_t, bool>& memo, uint32_t depth,
        bool& hitDepthCutoff) {
    if (pe.blockStructSet.empty() || spvTyId == 0u) {
        return false;
    }
    if (depth >= 64u) {
        hitDepthCutoff = true;
        return true;
    }
    if (pe.blockStructSet.count(spvTyId) != 0u) {
        return true;
    }
    if (auto mit = memo.find(spvTyId); mit != memo.end()) {
        return mit->second;
    }
    // Insert tentative true before recursing so malformed cyclic types fail closed, and erase
    // on depth cutoff so truncated probes are not cached.
    memo.emplace(spvTyId, true);
    bool found = false;
    bool subHitCutoff = false;
    if (Instruction* def = defUse->GetDef(spvTyId)) {
        const spv::Op top = def->opcode();
        if (top == spv::Op::OpTypeArray || top == spv::Op::OpTypeRuntimeArray) {
            found = hasSingleWordOperand(*def, 0u) &&
                    typeContainsBlockStructImpl(defUse, pe, def->GetSingleWordInOperand(0u),
                            memo, depth + 1u, subHitCutoff);
        } else if (top == spv::Op::OpTypeStruct) {
            for (uint32_t m = 0u; m < def->NumInOperands(); ++m) {
                if (hasSingleWordOperand(*def, m) &&
                        typeContainsBlockStructImpl(defUse, pe, def->GetSingleWordInOperand(m),
                                memo, depth + 1u, subHitCutoff)) {
                    found = true;
                    break;
                }
            }
        }
    }
    if (subHitCutoff) {
        hitDepthCutoff = true;
        memo.erase(spvTyId);
    } else {
        memo[spvTyId] = found;
    }
    return found;
}

bool typeContainsBlockStruct(DefUseManager* defUse, const PreparedEntry& pe, uint32_t spvTyId) {
    if (pe.blockStructSet.empty() || spvTyId == 0u) {
        return false;
    }
    std::unordered_map<uint32_t, bool> memo;
    bool hitDepthCutoff = false;
    return typeContainsBlockStructImpl(defUse, pe, spvTyId, memo, 0u, hitDepthCutoff);
}

bool checkAccessDoesNotTouchCullDistance(DefUseManager* defUse, const PreparedEntry& pe,
        uint32_t baseTySpv, const uint32_t* indices, uint32_t count, bool indicesAreSpvIds,
        const Instruction& ownerInst, std::string& outError) {
    if (pe.cullDistanceMembers.empty()) {
        return true;
    }
    uint32_t curTySpv = baseTySpv;
    for (uint32_t i = 0u; i < count; ++i) {
        Instruction* tyDef = defUse->GetDef(curTySpv);
        if (!tyDef) {
            return true;
        }
        const spv::Op top = tyDef->opcode();
        if (top == spv::Op::OpTypeStruct) {
            uint32_t fIdx = 0u;
            if (indicesAreSpvIds) {
                if (!extractNonSpecConstIntIndex(defUse, indices[i], fIdx)) {
                    outError = formatEntryOpId(pe.prefix, ownerInst.opcode(), ownerInst.result_id(),
                            "non-constant struct member access index");
                    return false;
                }
            } else {
                fIdx = indices[i];
            }
            if (pe.cullDistanceMembers.count({ curTySpv, fIdx }) != 0u) {
                outError = formatEntryOpId(pe.prefix, ownerInst.opcode(), ownerInst.result_id(),
                        "access to gl_PerVertex BuiltIn CullDistance member is not supported");
                return false;
            }
            if (fIdx >= tyDef->NumInOperands() || !hasSingleWordOperand(*tyDef, fIdx)) {
                return true;
            }
            curTySpv = tyDef->GetSingleWordInOperand(fIdx);
        } else if (top == spv::Op::OpTypeArray || top == spv::Op::OpTypeRuntimeArray ||
                top == spv::Op::OpTypeMatrix || top == spv::Op::OpTypeVector) {
            if (!hasSingleWordOperand(*tyDef, 0u)) {
                return true;
            }
            curTySpv = tyDef->GetSingleWordInOperand(0u);
        } else {
            break;
        }
    }
    return true;
}

bool encodeEntryBody(const InputEntry& entry, uint8_t mslProfileIdx, const EncodeOptions& opts,
        bool isOptimized, PreparedEntry& pe, ModuleBuilder& mb, EncodeStats& outStats,
        std::vector<uint16_t>& outEntrySpecConsts, std::string& outError) {
    IRContext* ctx = pe.ctx.get();
    DefUseManager* defUse = ctx->get_def_use_mgr();
    const DualPrecisionInfo& precInfo = pe.precInfo;
    const auto& spvToTypeId = pe.spvToTypeId;
    const auto& spvToConstId = pe.spvToConstId;
    const auto& spvToGlobalId = pe.spvToGlobalId;
    const std::string& prefix = pe.prefix;
    const uint8_t stage = uint8_t(entry.stage);
    uint32_t featureFlags = pe.featureFlags;

    auto lookupType = [&](uint32_t spvTyId, spv::Op ctxOp, uint32_t ctxId,
            uint16_t& outTid) -> bool {
        auto it = spvToTypeId.find(spvTyId);
        if (it == spvToTypeId.end()) {
            outError = formatEntryOpId(prefix, ctxOp, ctxId,
                    "references unmapped SPIR-V type ID %" + std::to_string(spvTyId));
            return false;
        }
        outTid = it->second;
        return true;
    };

    if (pe.reachableFuncs.empty() || pe.reachableFuncs.back() != pe.entryFnId) {
        outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, pe.entryFnId,
                "internal error: reachableFuncs missing or does not end with entry point");
        return false;
    }

    // Collect OpEntryPoint interface variables (all must exist in spvToGlobalId).
    std::set<uint16_t> entryIfaceSeed;
    {
        const Instruction& ep = *ctx->module()->entry_points().begin();
        for (uint32_t k = 3u; k < ep.NumInOperands(); ++k) {
            if (!hasSingleWordOperand(ep, k)) {
                outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, pe.entryFnId,
                        "malformed OpEntryPoint interface operand");
                return false;
            }
            const uint32_t ifaceSpv = ep.GetSingleWordInOperand(k);
            auto git = spvToGlobalId.find(ifaceSpv);
            if (git == spvToGlobalId.end()) {
                outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, ifaceSpv,
                        "OpEntryPoint references unknown interface global ID");
                return false;
            }
            entryIfaceSeed.insert(git->second);
        }
    }

    struct EncodedParamInfo {
        uint32_t spvTypeId = 0u;    // OpFunctionParameter type_id().
        uint32_t spvValTypeId = 0u; // Pointee type_id (or spvTypeId for LVF_PARAM_VAL).
        uint16_t valueTypeId = 0u;  // UIR TypeId.
        uint8_t flags = 0u;         // Finalized: LVF_PARAM_VAL / IN / INOUT / UC / UC_EXT.
        PrecisionClass prec = PrecisionClass::High32;
    };
    struct EncodedFuncInfo {
        uint16_t uirFnId = 0u;
        uint32_t retSpvTypeId = 0u;
        uint16_t retTypeId = TYPE_VOID;
        PrecisionClass retPrec = PrecisionClass::High32;
        uint8_t paramCount = 0u;
        uint8_t ptrParamCount = 0u;
        uint8_t valParamCount = 0u;
        std::vector<EncodedParamInfo> params;
        std::vector<uint16_t> transGlobals; // Sorted, deduplicated GlobalIds.
    };
    struct PreParsedParam {
        uint32_t spvId = 0u;
        uint32_t spvTypeId = 0u;
        uint32_t spvValTypeId = 0u;
        uint16_t valueTypeId = 0u;
        uint16_t ptrTypeId = 0u;
        uint8_t flags = 0u;
        PrecisionClass prec = PrecisionClass::High32;
    };

    std::unordered_map<uint32_t, bool> cullTypeMemo;
    std::unordered_set<uint16_t> entryUsedConstIds;
    std::unordered_set<uint16_t> entryUsedTypeIds;
    std::unordered_map<uint32_t, EncodedFuncInfo> encodedFuncs;

    auto encodeFunctionBody = [&](uint32_t curSpvFnId, bool isEntry) -> bool {
        Function* fnPtr = ctx->GetFunction(curSpvFnId);
        if (!fnPtr || fnPtr->IsDeclaration() || fnPtr->cbegin() == fnPtr->cend()) {
            outError = formatEntryOpId(prefix,
                    isEntry ? spv::Op::OpEntryPoint : spv::Op::OpFunction, curSpvFnId,
                    isEntry ? "entry point function missing or empty"
                            : "callee function missing or empty");
            return false;
        }
        Function& fn = *fnPtr;

        // 0. Pre-parse and validate function signature and parameters.
        const uint32_t fnRetSpvTypeId = fn.type_id();
        uint16_t fnRetTypeId = TYPE_VOID;
        PrecisionClass fnRetPrec = PrecisionClass::High32;
        if (isEntry) {
            // Verify OpTypeVoid directly without calling lookupType() (Phase 2 skips mapping
            // entryFn->type_id() to preserve exact -O single-function parity).
            Instruction* retDef = defUse->GetDef(fnRetSpvTypeId);
            if (!retDef || retDef->opcode() != spv::Op::OpTypeVoid) {
                outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, curSpvFnId,
                        "entry point function must return void");
                return false;
            }
        } else {
            if (!lookupType(fnRetSpvTypeId, spv::Op::OpFunction, curSpvFnId, fnRetTypeId)) {
                return false;
            }
            const TypeRecord* retTr = mb.tryGetType(fnRetTypeId);
            if (!retTr || (fnRetTypeId != TYPE_VOID &&
                    ((1u << uint32_t(retTr->kind)) & kNonValueOrVoidTypeKindMask) != 0u)) {
                outError = formatEntryOpId(prefix, spv::Op::OpFunction, curSpvFnId,
                        "callee function has unsupported non-value return type");
                return false;
            }
            if (typeContainsCullDistanceMember(defUse, pe, fnRetSpvTypeId, cullTypeMemo)) {
                outError = formatEntryOpId(prefix, spv::Op::OpFunction, curSpvFnId,
                        "callee return type contains unsupported BuiltIn CullDistance member");
                return false;
            }
            if (typeContainsBlockStruct(defUse, pe, fnRetSpvTypeId)) {
                outError = formatEntryOpId(prefix, spv::Op::OpFunction, curSpvFnId,
                        "callee return type cannot be a Block-decorated struct");
                return false;
            }
            fnRetPrec = (fnRetTypeId == TYPE_VOID)
                    ? PrecisionClass::High32
                    : (isFloat16Based(ctx, fnRetSpvTypeId)
                            ? PrecisionClass::Explicit16
                            : ((pe.relaxedSet.count(curSpvFnId) != 0u)
                                    ? PrecisionClass::RelaxedKeep32OnMsl
                                    : PrecisionClass::High32));
            if (fnRetTypeId != TYPE_VOID && TypeKind(retTr->kind) == TypeKind::Array) {
                featureFlags |= FEAT_USES_UNSAFE_ARRAY;
            }
        }

        std::vector<PreParsedParam> parsedParams;
        std::unordered_map<uint32_t, uint16_t> spvValParamToLocalIdx;
        std::unordered_map<uint32_t, uint16_t> spvFuncPtrParamToIdx;
        std::unordered_map<uint32_t, std::pair<uint16_t, uint16_t>> spvUcParamMap;
        uint8_t fnPtrParamCount = 0u;
        uint8_t fnValParamCount = 0u;
        bool paramOk = true;
        fn.ForEachParam([&](const Instruction* param) {
            if (!paramOk) {
                return;
            }
            if (isEntry) {
                outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, curSpvFnId,
                        "entry point function must have 0 parameters");
                paramOk = false;
                return;
            }
            if (parsedParams.size() >= kMaxFuncParams) {
                outError = formatEntryOpId(prefix, spv::Op::OpFunction, curSpvFnId,
                        "callee function parameter count exceeds limit (255)");
                paramOk = false;
                return;
            }
            const uint32_t pid = param ? param->result_id() : 0u;
            if (pid == 0u || spvValParamToLocalIdx.count(pid) != 0u ||
                    spvFuncPtrParamToIdx.count(pid) != 0u || spvUcParamMap.count(pid) != 0u) {
                outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                        "invalid or duplicate function parameter ID");
                paramOk = false;
                return;
            }
            const uint16_t pIdx = uint16_t(parsedParams.size());
            const uint32_t pSpvTy = param->type_id();
            Instruction* pTyDef = defUse->GetDef(pSpvTy);
            if (!pTyDef) {
                outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                        "function parameter references missing type definition");
                paramOk = false;
                return;
            }
            PreParsedParam pp{};
            pp.spvId = pid;
            pp.spvTypeId = pSpvTy;
            if (pTyDef->opcode() == spv::Op::OpTypePointer) {
                if (pTyDef->NumInOperands() != 2u || !hasSingleWordOperand(*pTyDef, 0u) ||
                        !hasSingleWordOperand(*pTyDef, 1u)) {
                    outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                            "malformed OpTypePointer on function parameter");
                    paramOk = false;
                    return;
                }
                const auto sc = spv::StorageClass(pTyDef->GetSingleWordInOperand(0u));
                const uint32_t ptSpv = pTyDef->GetSingleWordInOperand(1u);
                if (sc == spv::StorageClass::Function) {
                    if (!lookupType(pSpvTy, spv::Op::OpFunctionParameter, pid, pp.ptrTypeId) ||
                            !lookupType(ptSpv, spv::Op::OpFunctionParameter, pid, pp.valueTypeId)) {
                        paramOk = false;
                        return;
                    }
                    const TypeRecord* vtr = mb.tryGetType(pp.valueTypeId);
                    if (!vtr ||
                            ((1u << uint32_t(vtr->kind)) & kNonValueOrVoidTypeKindMask) != 0u) {
                        outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                                "Function-pointer parameter cannot point to void or opaque type");
                        paramOk = false;
                        return;
                    }
                    if (typeContainsCullDistanceMember(defUse, pe, ptSpv, cullTypeMemo)) {
                        outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                                "Function-pointer parameter contains unsupported BuiltIn "
                                "CullDistance member");
                        paramOk = false;
                        return;
                    }
                    if (typeContainsBlockStruct(defUse, pe, ptSpv)) {
                        outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                                "Function-pointer parameter cannot point to a Block-decorated "
                                "struct");
                        paramOk = false;
                        return;
                    }
                    pp.spvValTypeId = ptSpv;
                    pp.prec = isFloat16Based(ctx, ptSpv)
                            ? PrecisionClass::Explicit16
                            : ((pe.relaxedSet.count(pid) != 0u)
                                    ? PrecisionClass::RelaxedKeep32OnMsl
                                    : PrecisionClass::High32);
                    pp.flags = uint8_t(LVF_PARAM_IN);
                    spvFuncPtrParamToIdx[pid] = pIdx;
                    ++fnPtrParamCount;
                } else if (sc == spv::StorageClass::UniformConstant) {
                    if (!lookupType(pSpvTy, spv::Op::OpFunctionParameter, pid, pp.ptrTypeId) ||
                            !lookupType(ptSpv, spv::Op::OpFunctionParameter, pid, pp.valueTypeId)) {
                        paramOk = false;
                        return;
                    }
                    const bool isExt =
                            (pe.externalSamplerParams.count({ &fn, uint32_t(pIdx) }) != 0u);
                    std::string reason;
                    if (!validateUcParamPointeeType(mb, pp.valueTypeId, isExt, reason)) {
                        outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                                reason);
                        paramOk = false;
                        return;
                    }
                    pp.spvValTypeId = ptSpv;
                    pp.prec = (pe.relaxedSet.count(pid) != 0u)
                            ? PrecisionClass::RelaxedKeep32OnMsl : PrecisionClass::High32;
                    pp.flags = uint8_t(isExt ? LVF_PARAM_UC_EXT : LVF_PARAM_UC);
                    spvUcParamMap[pid] = { pIdx, pp.valueTypeId };
                    ++fnPtrParamCount;
                } else {
                    outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                            "unsupported pointer parameter storage class (" +
                            std::to_string(uint32_t(sc)) +
                            "); only Function and UniformConstant are supported");
                    paramOk = false;
                    return;
                }
            } else {
                if (!lookupType(pSpvTy, spv::Op::OpFunctionParameter, pid, pp.valueTypeId)) {
                    paramOk = false;
                    return;
                }
                const TypeRecord* vtr = mb.tryGetType(pp.valueTypeId);
                if (!vtr || ((1u << uint32_t(vtr->kind)) & kNonValueOrVoidTypeKindMask) != 0u) {
                    outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                            "by-value function parameter cannot have void or opaque type");
                    paramOk = false;
                    return;
                }
                if (typeContainsCullDistanceMember(defUse, pe, pSpvTy, cullTypeMemo)) {
                    outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                            "by-value function parameter contains unsupported BuiltIn "
                            "CullDistance member");
                    paramOk = false;
                    return;
                }
                if (typeContainsBlockStruct(defUse, pe, pSpvTy)) {
                    outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, pid,
                            "by-value function parameter cannot be a Block-decorated struct");
                    paramOk = false;
                    return;
                }
                pp.spvValTypeId = pSpvTy;
                pp.ptrTypeId = 0u;
                pp.prec = isFloat16Based(ctx, pSpvTy)
                        ? PrecisionClass::Explicit16 : precInfo.precOf(pid);
                pp.flags = uint8_t(LVF_PARAM_VAL);
                spvValParamToLocalIdx[pid] = pIdx;
                ++fnValParamCount;
            }
            parsedParams.push_back(pp);
        }, /*run_on_debug_line_insts=*/false);
        if (!paramOk) {
            return false;
        }

        const Instruction& fnDefInst = fn.DefInst();
        if (fnDefInst.NumInOperands() < 2u || !hasSingleWordOperand(fnDefInst, 1u)) {
            outError = formatEntryOpId(prefix, spv::Op::OpFunction, curSpvFnId,
                    "malformed OpFunction header");
            return false;
        }
        const Instruction* fnTyDef = defUse->GetDef(fnDefInst.GetSingleWordInOperand(1u));
        if (!fnTyDef || fnTyDef->opcode() != spv::Op::OpTypeFunction ||
                fnTyDef->NumInOperands() != 1u + parsedParams.size() ||
                !hasSingleWordOperand(*fnTyDef, 0u) ||
                fnTyDef->GetSingleWordInOperand(0u) != fnRetSpvTypeId) {
            outError = formatEntryOpId(prefix, spv::Op::OpFunction, curSpvFnId,
                    "OpFunction header mismatches OpTypeFunction signature");
            return false;
        }
        for (size_t p = 0u; p < parsedParams.size(); ++p) {
            if (!hasSingleWordOperand(*fnTyDef, uint32_t(1u + p)) ||
                    fnTyDef->GetSingleWordInOperand(uint32_t(1u + p)) !=
                            parsedParams[p].spvTypeId) {
                outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter,
                        parsedParams[p].spvId,
                        "OpFunctionParameter type mismatches OpTypeFunction operand");
                return false;
            }
        }
        const uint8_t fnParamCount = uint8_t(parsedParams.size());
        std::set<uint16_t> directGlobals;
        if (isEntry) {
            directGlobals = entryIfaceSeed;
        }

        // 1. Upfront strict instruction whitelist across EVERY instruction in fn (including
        //    rid == 0, useCount == 0, and instructions after kill-helper calls).
        for (const BasicBlock& bb : fn) {
        for (const Instruction& ins : bb) {
            const spv::Op op = ins.opcode();
            const uint32_t rid = ins.result_id();

            const char* reservedIrOp = nullptr;
            if (isReservedComputeOp(op, reservedIrOp)) {
                outError = formatEntryOpId(prefix, op, rid,
                        std::string("irVersion = 1 compute opcode ") + reservedIrOp +
                        " is not implemented");
                return false;
            }

            switch (op) {
                case spv::Op::OpNop:
                case spv::Op::OpLifetimeStart:
                case spv::Op::OpLifetimeStop:
                case spv::Op::OpLine:
                case spv::Op::OpNoLine:
                    break;
                case spv::Op::OpVariable:
                    if (ins.NumInOperands() > 1u) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "function-scope OpVariable initializers are not supported");
                        return false;
                    }
                    if (!hasSingleWordOperand(ins, 0u) ||
                            spv::StorageClass(ins.GetSingleWordInOperand(0u)) !=
                                    spv::StorageClass::Function) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "function-scope OpVariable must use Function StorageClass");
                        return false;
                    }
                    break;
                case spv::Op::OpPhi:
                    if (ins.NumInOperands() < 2u || (ins.NumInOperands() % 2u) != 0u) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpPhi operands");
                        return false;
                    }
                    if (typeContainsCullDistanceMember(defUse, pe, ins.type_id(), cullTypeMemo)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "whole-struct OpPhi of gl_PerVertex containing BuiltIn "
                                "CullDistance is not supported");
                        return false;
                    }
                    break;
                case spv::Op::OpLoad: {
                    if (ins.NumInOperands() < 1u || !hasSingleWordOperand(ins, 0u)) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpLoad operands");
                        return false;
                    }
                    std::string detail;
                    if (!validateMemoryAccessOperands(ins, 1u, detail)) {
                        outError = formatEntryOpId(prefix, op, rid, detail);
                        return false;
                    }
                    if (typeContainsCullDistanceMember(defUse, pe, ins.type_id(), cullTypeMemo)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "whole-struct OpLoad of gl_PerVertex containing BuiltIn "
                                "CullDistance is not supported");
                        return false;
                    }
                    break;
                }
                case spv::Op::OpStore: {
                    if (ins.NumInOperands() < 2u || !hasSingleWordOperand(ins, 0u) ||
                            !hasSingleWordOperand(ins, 1u)) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpStore operands");
                        return false;
                    }
                    std::string detail;
                    if (!validateMemoryAccessOperands(ins, 2u, detail)) {
                        outError = formatEntryOpId(prefix, op, rid, detail);
                        return false;
                    }
                    if (!pe.cullDistanceMembers.empty()) {
                        const uint32_t dstPtrId = ins.GetSingleWordInOperand(0u);
                        Instruction* valDef = defUse->GetDef(ins.GetSingleWordInOperand(1u));
                        Instruction* ptrInst = defUse->GetDef(dstPtrId);
                        Instruction* ptrTy = ptrInst ? defUse->GetDef(ptrInst->type_id()) : nullptr;
                        const uint32_t pointeeTy = (ptrTy &&
                                ptrTy->opcode() == spv::Op::OpTypePointer &&
                                hasSingleWordOperand(*ptrTy, 1u))
                                ? ptrTy->GetSingleWordInOperand(1u) : 0u;
                        if ((valDef && typeContainsCullDistanceMember(
                                    defUse, pe, valDef->type_id(), cullTypeMemo)) ||
                                typeContainsCullDistanceMember(
                                        defUse, pe, pointeeTy, cullTypeMemo)) {
                            outError = formatEntryOpId(prefix, op, dstPtrId,
                                    "whole-struct OpStore to gl_PerVertex containing BuiltIn "
                                    "CullDistance is not supported");
                            return false;
                        }
                    }
                    break;
                }
                case spv::Op::OpAccessChain:
                case spv::Op::OpInBoundsAccessChain: {
                    if (ins.NumInOperands() < 1u || !hasSingleWordOperand(ins, 0u)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "malformed access chain operands");
                        return false;
                    }
                    std::vector<uint32_t> idxs;
                    idxs.reserve(ins.NumInOperands() - 1u);
                    for (uint32_t k = 1u; k < ins.NumInOperands(); ++k) {
                        if (!hasSingleWordOperand(ins, k)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "malformed access chain index operand");
                            return false;
                        }
                        idxs.push_back(ins.GetSingleWordInOperand(k));
                    }
                    Instruction* baseDef = defUse->GetDef(ins.GetSingleWordInOperand(0u));
                    Instruction* basePtrTy = baseDef ? defUse->GetDef(baseDef->type_id()) : nullptr;
                    if (basePtrTy && basePtrTy->opcode() == spv::Op::OpTypePointer &&
                            hasSingleWordOperand(*basePtrTy, 1u)) {
                        if (!checkAccessDoesNotTouchCullDistance(defUse, pe,
                                basePtrTy->GetSingleWordInOperand(1u), idxs.data(),
                                uint32_t(idxs.size()), true, ins, outError)) {
                            return false;
                        }
                    }
                    break;
                }
                case spv::Op::OpImage:
                    if (ins.NumInOperands() != 1u || !hasSingleWordOperand(ins, 0u)) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpImage operands");
                        return false;
                    }
                    break;
                case spv::Op::OpUndef: {
                    if (spvToConstId.find(rid) == spvToConstId.end()) {
                        // buildEntryPools validates all entry OpUndefs upfront into valMb, then
                        // interns only those referenced by a non-skipped instruction in entryFn.
                        bool hasActiveUser = false;
                        defUse->WhileEachUser(&ins, [&](Instruction* u) {
                            if (isMetaInstruction(u)) {
                                return true;
                            }
                            const BasicBlock* ubb = ctx->get_instr_block(u);
                            if (!ubb || ubb->GetParent() != &fn) {
                                return true;
                            }
                            const spv::Op uOp = u->opcode();
                            if (uOp == spv::Op::OpNop || uOp == spv::Op::OpLifetimeStart ||
                                    uOp == spv::Op::OpLifetimeStop || uOp == spv::Op::OpLine ||
                                    uOp == spv::Op::OpNoLine || uOp == spv::Op::OpUndef ||
                                    uOp == spv::Op::OpVariable) {
                                return true;
                            }
                            hasActiveUser = true;
                            return false;
                        });
                        if (hasActiveUser) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "unmapped OpUndef instruction");
                            return false;
                        }
                    }
                    break;
                }
                case spv::Op::OpSelectionMerge:
                    if (ins.NumInOperands() != 2u || !hasSingleWordOperand(ins, 0u) ||
                            !hasSingleWordOperand(ins, 1u)) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpSelectionMerge");
                        return false;
                    }
                    break;
                case spv::Op::OpLoopMerge:
                    if (ins.NumInOperands() < 2u || !hasSingleWordOperand(ins, 0u) ||
                            !hasSingleWordOperand(ins, 1u)) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpLoopMerge");
                        return false;
                    }
                    break;
                case spv::Op::OpBranch:
                    if (ins.NumInOperands() != 1u || !hasSingleWordOperand(ins, 0u)) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpBranch");
                        return false;
                    }
                    break;
                case spv::Op::OpBranchConditional:
                    if (ins.NumInOperands() < 3u || !hasSingleWordOperand(ins, 0u) ||
                            !hasSingleWordOperand(ins, 1u) || !hasSingleWordOperand(ins, 2u)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "malformed OpBranchConditional");
                        return false;
                    }
                    break;
                case spv::Op::OpSwitch: {
                    if (ins.NumInOperands() < 2u || ((ins.NumInOperands() - 2u) % 2u) != 0u ||
                            !hasSingleWordOperand(ins, 0u) || !hasSingleWordOperand(ins, 1u)) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpSwitch operands");
                        return false;
                    }
                    for (uint32_t k = 2u; k < ins.NumInOperands(); ++k) {
                        if (!hasSingleWordOperand(ins, k)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "OpSwitch case literal exceeds 32 bits");
                            return false;
                        }
                    }
                    break;
                }
                case spv::Op::OpReturn:
                    if (fnRetTypeId != TYPE_VOID) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpReturn is only valid in void functions");
                        return false;
                    }
                    break;
                case spv::Op::OpUnreachable:
                    break;
                case spv::Op::OpReturnValue: {
                    if (isEntry || fnRetTypeId == TYPE_VOID) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpReturnValue is only valid in non-entry non-void functions");
                        return false;
                    }
                    if (ins.NumInOperands() != 1u || !hasSingleWordOperand(ins, 0u)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "malformed OpReturnValue operands");
                        return false;
                    }
                    const uint32_t rvId = ins.GetSingleWordInOperand(0u);
                    Instruction* rvDef = defUse->GetDef(rvId);
                    if (!rvDef || rvDef->type_id() == 0u) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpReturnValue references undefined operand %" +
                                std::to_string(rvId));
                        return false;
                    }
                    if (rvDef->opcode() == spv::Op::OpFunctionParameter &&
                            spvValParamToLocalIdx.count(rvId) == 0u) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpReturnValue operand is not a by-value parameter of this "
                                "function");
                        return false;
                    }
                    uint16_t rvTid = 0u;
                    if (!lookupType(rvDef->type_id(), op, rid, rvTid)) {
                        return false;
                    }
                    if (rvDef->type_id() != fnRetSpvTypeId || rvTid != fnRetTypeId) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpReturnValue operand type mismatches function return type");
                        return false;
                    }
                    break;
                }
                case spv::Op::OpKill:
                case spv::Op::OpTerminateInvocation:
                    if (stage != uint8_t(filament::backend::ShaderStage::FRAGMENT)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "discard/terminate invocation is only valid in fragment shaders");
                        return false;
                    }
                    break;
                case spv::Op::OpFunctionCall: {
                    if (ins.NumInOperands() < 1u || !hasSingleWordOperand(ins, 0u)) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpFunctionCall");
                        return false;
                    }
                    const uint32_t calleeId = ins.GetSingleWordInOperand(0u);
                    if (pe.sentinelFuncId != 0u && calleeId == pe.sentinelFuncId) {
                        if (ins.NumInOperands() != 3u || !hasSingleWordOperand(ins, 1u) ||
                                !hasSingleWordOperand(ins, 2u)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "filament_uirClipSpaceFixup call must have exactly 2 args");
                            return false;
                        }
                        uint16_t retTid = 0u;
                        if (!lookupType(ins.type_id(), op, rid, retTid)) {
                            return false;
                        }
                        if (retTid != TYPE_VEC4) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "filament_uirClipSpaceFixup call must return vec4");
                            return false;
                        }
                    } else if (pe.killHelperFuncIds.count(calleeId) != 0u) {
                        if (stage != uint8_t(filament::backend::ShaderStage::FRAGMENT)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "trivial OpKill/OpTerminateInvocation helper call is only "
                                    "valid in fragment shaders");
                            return false;
                        }
                        uint16_t retTid = 0u;
                        if (!lookupType(ins.type_id(), op, rid, retTid)) {
                            return false;
                        }
                        if (ins.NumInOperands() != 1u || retTid != TYPE_VOID) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "trivial kill helper call must be void() with 0 args");
                            return false;
                        }
                        bool hasRealUser = false;
                        defUse->WhileEachUser(&ins, [&](Instruction* u) {
                            if (!isMetaInstruction(u)) {
                                hasRealUser = true;
                                return false;
                            }
                            return true;
                        });
                        if (hasRealUser) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "void kill helper call result cannot have uses");
                            return false;
                        }
                    } else if (auto efit = encodedFuncs.find(calleeId);
                            efit != encodedFuncs.end()) {
                        const EncodedFuncInfo& callee = efit->second;
                        if (rid == 0u ||
                                ins.NumInOperands() != 1u + uint32_t(callee.paramCount)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "OpFunctionCall missing result ID or argument count mismatch "
                                    "for callee %" + std::to_string(calleeId));
                            return false;
                        }
                        uint16_t retTid = 0u;
                        if (!lookupType(ins.type_id(), op, rid, retTid)) {
                            return false;
                        }
                        if (ins.type_id() != callee.retSpvTypeId || retTid != callee.retTypeId) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "OpFunctionCall return type mismatches callee %" +
                                    std::to_string(calleeId));
                            return false;
                        }
                        if (callee.retTypeId == TYPE_VOID) {
                            bool hasRealUser = false;
                            defUse->WhileEachUser(&ins, [&](Instruction* u) {
                                if (!isMetaInstruction(u)) {
                                    hasRealUser = true;
                                    return false;
                                }
                                return true;
                            });
                            if (hasRealUser) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "void OpFunctionCall result cannot have uses");
                                return false;
                            }
                        }
                        std::vector<std::pair<uint32_t, bool>> seenFuncPtrArgs;
                        for (uint32_t p = 0u; p < callee.paramCount; ++p) {
                            if (!hasSingleWordOperand(ins, 1u + p)) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "malformed OpFunctionCall argument " + std::to_string(p));
                                return false;
                            }
                            const EncodedParamInfo& cp = callee.params[p];
                            const uint32_t rawArgId = ins.GetSingleWordInOperand(1u + p);
                            Instruction* rawArgDef = defUse->GetDef(rawArgId);
                            if (!rawArgDef || rawArgDef->type_id() == 0u) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "OpFunctionCall argument " + std::to_string(p) +
                                        " references undefined ID %" + std::to_string(rawArgId));
                                return false;
                            }
                            if (rawArgDef->type_id() != cp.spvTypeId) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "OpFunctionCall argument " + std::to_string(p) +
                                        " type mismatches callee parameter");
                                return false;
                            }
                            if (cp.flags == uint8_t(LVF_PARAM_VAL)) {
                                if (rawArgDef->opcode() == spv::Op::OpFunctionParameter &&
                                        spvValParamToLocalIdx.count(rawArgId) == 0u) {
                                    outError = formatEntryOpId(prefix, op, rid,
                                            "OpFunctionCall value argument " + std::to_string(p) +
                                            " is not a by-value parameter of this function");
                                    return false;
                                }
                                uint16_t argTid = 0u;
                                if (!lookupType(rawArgDef->type_id(), op, rid, argTid)) {
                                    return false;
                                }
                                if (argTid != cp.valueTypeId) {
                                    outError = formatEntryOpId(prefix, op, rid,
                                            "OpFunctionCall value argument " + std::to_string(p) +
                                            " UIR type mismatches callee parameter");
                                    return false;
                                }
                            } else if (cp.flags >= uint8_t(LVF_PARAM_IN) &&
                                    cp.flags <= uint8_t(LVF_PARAM_INOUT)) {
                                bool ov = false;
                                const uint32_t argRootId = unwrapCopyObject(defUse, rawArgId, ov);
                                if (ov) {
                                    outError = formatEntryOpId(prefix, op, rid,
                                            "cyclic OpCopyObject on OpFunctionCall "
                                            "Function-pointer argument " + std::to_string(p));
                                    return false;
                                }
                                Instruction* argDef = defUse->GetDef(argRootId);
                                if (!argDef) {
                                    outError = formatEntryOpId(prefix, op, rid,
                                            "OpFunctionCall Function-pointer argument " +
                                            std::to_string(p) + " root is undefined");
                                    return false;
                                }
                                if (argDef->opcode() == spv::Op::OpAccessChain ||
                                        argDef->opcode() == spv::Op::OpInBoundsAccessChain) {
                                    outError = formatEntryOpId(prefix, op, rid,
                                            "OpFunctionCall Function-pointer argument cannot be "
                                            "an interior OpAccessChain");
                                    return false;
                                }
                                uint16_t argValTid = 0u;
                                PrecisionClass callerArgPrec = PrecisionClass::High32;
                                if (argDef->opcode() == spv::Op::OpVariable) {
                                    if (!hasSingleWordOperand(*argDef, 0u) ||
                                            spv::StorageClass(argDef->GetSingleWordInOperand(0u)) !=
                                                    spv::StorageClass::Function) {
                                        outError = formatEntryOpId(prefix, op, rid,
                                                "OpFunctionCall Function-pointer argument " +
                                                std::to_string(p) +
                                                " must have Function storage class");
                                        return false;
                                    }
                                    BasicBlock* argBb = ctx->get_instr_block(argDef);
                                    if (!argBb || argBb->GetParent() != &fn) {
                                        outError = formatEntryOpId(prefix, op, rid,
                                                "OpFunctionCall Function-pointer OpVariable "
                                                "argument does not belong to calling function");
                                        return false;
                                    }
                                    Instruction* argPtrTy = defUse->GetDef(argDef->type_id());
                                    if (!argPtrTy || argPtrTy->opcode() != spv::Op::OpTypePointer ||
                                            argPtrTy->NumInOperands() != 2u ||
                                            !hasSingleWordOperand(*argPtrTy, 1u) ||
                                            argDef->type_id() != cp.spvTypeId) {
                                        outError = formatEntryOpId(prefix, op, rid,
                                                "OpFunctionCall Function-pointer argument has "
                                                "mismatched pointer type");
                                        return false;
                                    }
                                    const uint32_t argValSpvTy =
                                            argPtrTy->GetSingleWordInOperand(1u);
                                    if (!lookupType(argValSpvTy, op, rid, argValTid)) {
                                        return false;
                                    }
                                    callerArgPrec = isFloat16Based(ctx, argValSpvTy)
                                            ? PrecisionClass::Explicit16
                                            : ((pe.relaxedSet.count(argRootId) != 0u)
                                                    ? PrecisionClass::RelaxedKeep32OnMsl
                                                    : PrecisionClass::High32);
                                } else if (argDef->opcode() == spv::Op::OpFunctionParameter) {
                                    auto fpit = spvFuncPtrParamToIdx.find(argRootId);
                                    if (fpit == spvFuncPtrParamToIdx.end()) {
                                        outError = formatEntryOpId(prefix, op, rid,
                                                "OpFunctionCall Function-pointer parameter "
                                                "argument does not belong to calling function");
                                        return false;
                                    }
                                    const PreParsedParam& cpp = parsedParams[fpit->second];
                                    argValTid = cpp.valueTypeId;
                                    callerArgPrec = cpp.prec;
                                } else {
                                    outError = formatEntryOpId(prefix, op, rid,
                                            "OpFunctionCall Function-pointer argument " +
                                            std::to_string(p) +
                                            " must be a direct Function-scope OpVariable or "
                                            "forwarded Function-pointer OpFunctionParameter");
                                    return false;
                                }
                                if (argValTid != cp.valueTypeId) {
                                    outError = formatEntryOpId(prefix, op, rid,
                                            "OpFunctionCall Function-pointer argument " +
                                            std::to_string(p) + " pointee type mismatch");
                                    return false;
                                }
                                if (isHalfPrec(callerArgPrec) != isHalfPrec(cp.prec)) {
                                    outError = formatEntryOpId(prefix, op, rid,
                                            "OpFunctionCall Function-pointer argument " +
                                            std::to_string(p) + " half-precision mismatch");
                                    return false;
                                }
                                const bool isWritable = (cp.flags != uint8_t(LVF_PARAM_IN));
                                bool foundAlias = false;
                                for (const auto& seen : seenFuncPtrArgs) {
                                    if (seen.first == argRootId) {
                                        if (seen.second || isWritable) {
                                            outError = formatEntryOpId(prefix, op, rid,
                                                    "aliasing Function-pointer arguments on "
                                                    "OpFunctionCall when a parameter is writable");
                                            return false;
                                        }
                                        foundAlias = true;
                                        break;
                                    }
                                }
                                if (!foundAlias) {
                                    seenFuncPtrArgs.emplace_back(argRootId, isWritable);
                                }
                            } else {
                                const bool wantExt = (cp.flags == uint8_t(LVF_PARAM_UC_EXT));
                                bool ov = false;
                                const uint32_t argRootId = unwrapCopyObject(defUse, rawArgId, ov);
                                if (ov) {
                                    outError = formatEntryOpId(prefix, op, rid,
                                            "cyclic OpCopyObject on OpFunctionCall "
                                            "UniformConstant argument " + std::to_string(p));
                                    return false;
                                }
                                if (auto git = spvToGlobalId.find(argRootId);
                                        git != spvToGlobalId.end()) {
                                    const GlobalRecord* gr = mb.tryGetGlobal(git->second);
                                    if (!gr || spv::StorageClass(gr->storageClass) !=
                                                    spv::StorageClass::UniformConstant ||
                                            gr->valueTypeId != cp.valueTypeId ||
                                            ((gr->flags & GF_EXTERNAL_2D) != 0u) != wantExt ||
                                            (gr->flags & GF_HAS_INPUT_ATT) != 0u) {
                                        outError = formatEntryOpId(prefix, op, rid,
                                                "OpFunctionCall UniformConstant global argument " +
                                                std::to_string(p) +
                                                " is incompatible with callee parameter");
                                        return false;
                                    }
                                    std::string reason;
                                    if (!validateUcParamPointeeType(
                                            mb, gr->valueTypeId, wantExt, reason)) {
                                        outError = formatEntryOpId(prefix, op, rid, reason);
                                        return false;
                                    }
                                } else if (auto ucit = spvUcParamMap.find(argRootId);
                                        ucit != spvUcParamMap.end()) {
                                    if (parsedParams[ucit->second.first].flags != cp.flags ||
                                            ucit->second.second != cp.valueTypeId) {
                                        outError = formatEntryOpId(prefix, op, rid,
                                                "OpFunctionCall forwarded UniformConstant "
                                                "parameter argument " + std::to_string(p) +
                                                " mismatches callee parameter");
                                        return false;
                                    }
                                } else {
                                    outError = formatEntryOpId(prefix, op, rid,
                                            "UniformConstant call argument must be a module-scope "
                                            "UniformConstant OpVariable or forwarded "
                                            "UniformConstant OpFunctionParameter");
                                    return false;
                                }
                            }
                        }
                    } else {
                        const Function* calleeFn = ctx->GetFunction(calleeId);
                        std::string calleeName = "<unnamed>";
                        if (calleeFn) {
                            auto nit = pe.preStripFuncNames.find(calleeFn);
                            if (nit != pe.preStripFuncNames.end() && !nit->second.empty()) {
                                calleeName = nit->second;
                            }
                        }
                        std::string reason = "un-inlined helper function";
                        if (!calleeFn) {
                            reason = "unknown callee function";
                        } else if (calleeFn->cbegin() == calleeFn->cend()) {
                            reason = "declaration-only function";
                        } else if ((calleeFn->control_mask() &
                                uint32_t(spv::FunctionControlMask::DontInline)) != 0u) {
                            reason = "DontInline function";
                        } else if (calleeId == pe.entryFnId) {
                            reason = "recursive call to entry point";
                        } else {
                            auto cbbIt = calleeFn->cbegin();
                            ++cbbIt;
                            if (cbbIt != calleeFn->cend()) {
                                reason = "multi-block un-inlined function";
                            }
                        }
                        outError = formatEntryOpId(prefix, op, rid,
                                "unsupported surviving OpFunctionCall to callee %" +
                                std::to_string(calleeId) + " ('" + calleeName + "', " +
                                reason + "); multi-function calls are not supported in "
                                "irVersion = 1");
                        return false;
                    }
                    break;
                }
                case spv::Op::OpCompositeConstruct: {
                    if (ins.NumInOperands() > 0xFFFFu) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpCompositeConstruct arity exceeds uint16_t");
                        return false;
                    }
                    uint16_t resTid = 0u;
                    if (!lookupType(ins.type_id(), op, rid, resTid)) {
                        return false;
                    }
                    const TypeRecord* resTr = mb.tryGetType(resTid);
                    if (ins.NumInOperands() == 0u &&
                            (!resTr || TypeKind(resTr->kind) != TypeKind::Struct)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "zero-arity OpCompositeConstruct is only valid for empty structs");
                        return false;
                    }
                    if (typeContainsCullDistanceMember(defUse, pe, ins.type_id(), cullTypeMemo)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "whole-struct OpCompositeConstruct of gl_PerVertex containing "
                                "BuiltIn CullDistance is not supported");
                        return false;
                    }
                    break;
                }
                case spv::Op::OpCompositeExtract: {
                    if (ins.NumInOperands() < 2u || !hasSingleWordOperand(ins, 0u)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "malformed OpCompositeExtract");
                        return false;
                    }
                    const uint32_t numLit = ins.NumInOperands() - 1u;
                    if (numLit > kMaxExtractInsertIndices) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpCompositeExtract index count (" + std::to_string(numLit) +
                                ") exceeds limit (8)");
                        return false;
                    }
                    uint32_t lits[kMaxExtractInsertIndices];
                    for (uint32_t k = 0u; k < numLit; ++k) {
                        if (!hasSingleWordOperand(ins, 1u + k)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "malformed OpCompositeExtract literal index");
                            return false;
                        }
                        lits[k] = ins.GetSingleWordInOperand(1u + k);
                    }
                    Instruction* cDef = defUse->GetDef(ins.GetSingleWordInOperand(0u));
                    if (cDef && !checkAccessDoesNotTouchCullDistance(defUse, pe, cDef->type_id(),
                            lits, numLit, false, ins, outError)) {
                        return false;
                    }
                    if (cDef && typeContainsCullDistanceMember(
                            defUse, pe, cDef->type_id(), cullTypeMemo)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "whole-struct OpCompositeExtract of gl_PerVertex containing "
                                "BuiltIn CullDistance is not supported");
                        return false;
                    }
                    break;
                }
                case spv::Op::OpCompositeInsert: {
                    if (ins.NumInOperands() < 3u || !hasSingleWordOperand(ins, 0u) ||
                            !hasSingleWordOperand(ins, 1u)) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpCompositeInsert");
                        return false;
                    }
                    const uint32_t numLit = ins.NumInOperands() - 2u;
                    if (numLit > kMaxExtractInsertIndices) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpCompositeInsert index count (" + std::to_string(numLit) +
                                ") exceeds limit (8)");
                        return false;
                    }
                    uint32_t lits[kMaxExtractInsertIndices];
                    for (uint32_t k = 0u; k < numLit; ++k) {
                        if (!hasSingleWordOperand(ins, 2u + k)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "malformed OpCompositeInsert literal index");
                            return false;
                        }
                        lits[k] = ins.GetSingleWordInOperand(2u + k);
                    }
                    if (!checkAccessDoesNotTouchCullDistance(defUse, pe, ins.type_id(),
                            lits, numLit, false, ins, outError)) {
                        return false;
                    }
                    if (typeContainsCullDistanceMember(defUse, pe, ins.type_id(), cullTypeMemo)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "whole-struct OpCompositeInsert of gl_PerVertex containing "
                                "BuiltIn CullDistance is not supported");
                        return false;
                    }
                    break;
                }
                case spv::Op::OpVectorShuffle: {
                    if (ins.NumInOperands() < 3u || ins.NumInOperands() > 6u ||
                            !hasSingleWordOperand(ins, 0u) || !hasSingleWordOperand(ins, 1u)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpVectorShuffle must have 1..4 mask lanes");
                        return false;
                    }
                    Instruction* d1 = defUse->GetDef(ins.GetSingleWordInOperand(0u));
                    Instruction* d2 = defUse->GetDef(ins.GetSingleWordInOperand(1u));
                    if (!d1 || !d2) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpVectorShuffle references undefined operand");
                        return false;
                    }
                    uint16_t v1Ty = 0u;
                    uint16_t v2Ty = 0u;
                    if (!lookupType(d1->type_id(), op, rid, v1Ty) ||
                            !lookupType(d2->type_id(), op, rid, v2Ty)) {
                        return false;
                    }
                    const TypeRecord* t1 = mb.tryGetType(v1Ty);
                    const TypeRecord* t2 = mb.tryGetType(v2Ty);
                    if (!t1 || !t2 || TypeKind(t1->kind) != TypeKind::Vector ||
                            TypeKind(t2->kind) != TypeKind::Vector ||
                            t1->subTypeId != t2->subTypeId ||
                            t1->widthOrDim < 2u || t1->widthOrDim > 4u ||
                            t2->widthOrDim < 2u || t2->widthOrDim > 4u) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpVectorShuffle operands must be matching vectors of len 2..4");
                        return false;
                    }
                    const uint32_t totalDim = uint32_t(t1->widthOrDim) + uint32_t(t2->widthOrDim);
                    const uint32_t len = ins.NumInOperands() - 2u;
                    for (uint32_t k = 0u; k < len; ++k) {
                        if (!hasSingleWordOperand(ins, 2u + k)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "malformed OpVectorShuffle lane index");
                            return false;
                        }
                        const uint32_t m = ins.GetSingleWordInOperand(2u + k);
                        if (m != 0xFFFFFFFFu && m >= totalDim) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "OpVectorShuffle lane index " + std::to_string(m) +
                                    " out of range [0, " + std::to_string(totalDim) + ")");
                            return false;
                        }
                    }
                    break;
                }
                case spv::Op::OpVectorExtractDynamic:
                    if (ins.NumInOperands() != 2u) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "malformed OpVectorExtractDynamic");
                        return false;
                    }
                    break;
                case spv::Op::OpVectorInsertDynamic:
                    if (ins.NumInOperands() != 3u) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "malformed OpVectorInsertDynamic");
                        return false;
                    }
                    break;
                case spv::Op::OpSelect:
                    if (ins.NumInOperands() != 3u) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpSelect");
                        return false;
                    }
                    if (typeContainsCullDistanceMember(defUse, pe, ins.type_id(), cullTypeMemo)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "whole-struct OpSelect of gl_PerVertex containing BuiltIn "
                                "CullDistance is not supported");
                        return false;
                    }
                    break;
                case spv::Op::OpExtInst: {
                    if (ins.NumInOperands() < 2u || !hasSingleWordOperand(ins, 0u) ||
                            !hasSingleWordOperand(ins, 1u)) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpExtInst");
                        return false;
                    }
                    const uint32_t importId = ins.GetSingleWordInOperand(0u);
                    if (!precInfo.isGlsl450Import(importId)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpExtInst references non-GLSL.std.450 import ID %" +
                                std::to_string(importId));
                        return false;
                    }
                    const uint32_t extOp = ins.GetSingleWordInOperand(1u);
                    const uint32_t arity = ins.NumInOperands() - 2u;
                    const int eIdx = glsl450ToUirExtOp(extOp);
                    if (eIdx < 0 || arity != kExtOpTable[eIdx].arity) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "unsupported GLSL.std.450 instruction (" +
                                std::to_string(extOp) + ") with arity " +
                                std::to_string(arity));
                        return false;
                    }
                    break;
                }
                case spv::Op::OpCopyObject:
                    if (ins.NumInOperands() != 1u || !hasSingleWordOperand(ins, 0u)) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpCopyObject");
                        return false;
                    }
                    if (typeContainsCullDistanceMember(defUse, pe, ins.type_id(), cullTypeMemo)) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "whole-struct OpCopyObject of gl_PerVertex containing BuiltIn "
                                "CullDistance is not supported");
                        return false;
                    }
                    break;
                default: {
                    if (isTexOpOpcode(op)) {
                        const bool hasDrefOrGather =
                                isTexOpWithDref(op) || op == spv::Op::OpImageGather;
                        const uint32_t optStart = hasDrefOrGather ? 3u : 2u;
                        if (ins.NumInOperands() < optStart || !hasSingleWordOperand(ins, 0u)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "malformed texture/image instruction operands");
                            return false;
                        }
                        ResolvedImageOperand ro{};
                        if (!resolveImageOperand(defUse, pe, mb, spvUcParamMap,
                                ins.GetSingleWordInOperand(0u), ro)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "image/sampler operand must load directly from a global "
                                    "variable or UniformConstant parameter (separate "
                                    "OpSampledImage is not supported)");
                            return false;
                        }
                        if (ro.isParam) {
                            if (op == spv::Op::OpImageRead) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "OpImageRead is not supported on a UniformConstant "
                                        "parameter");
                                return false;
                            }
                            const TypeRecord* sTy = mb.tryGetType(ro.valueTypeId);
                            if (!sTy || (TypeKind(sTy->kind) != TypeKind::SampledImage &&
                                    TypeKind(sTy->kind) != TypeKind::Image)) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "texture/image instruction requires a SampledImage or "
                                        "Image UniformConstant parameter");
                                return false;
                            }
                            if (ro.sawOpImage && TypeKind(sTy->kind) != TypeKind::SampledImage) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "OpImage operand must load from a SampledImage "
                                        "UniformConstant parameter");
                                return false;
                            }
                            if (op != spv::Op::OpImageFetch &&
                                    TypeKind(sTy->kind) != TypeKind::SampledImage) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "bare Image UniformConstant parameter is only supported "
                                        "with OpImageFetch");
                                return false;
                            }
                        }
                        const uint32_t imgMask = (ins.NumInOperands() > optStart)
                                ? (hasSingleWordOperand(ins, optStart)
                                        ? ins.GetSingleWordInOperand(optStart) : 0xFFFFFFFFu)
                                : 0u;
                        const uint32_t extraCnt = (ins.NumInOperands() > optStart)
                                ? (ins.NumInOperands() - optStart - 1u) : 0u;
                        if ((imgMask & ~0xFFu) != 0u || extraCnt > 8u ||
                                extraCnt != expectedTexExtraCount(imgMask)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "unsupported ImageOperandsMask (" + std::to_string(imgMask) +
                                    ") or extra operand count (" + std::to_string(extraCnt) + ")");
                            return false;
                        }
                        const uint32_t rawOp = uint32_t(op);
                        if (rawOp <= uint32_t(spv::Op::OpImageSampleProjDrefExplicitLod) &&
                                (rawOp & 1u) == 0u &&
                                (imgMask & (uint32_t(spv::ImageOperandsMask::Lod) |
                                        uint32_t(spv::ImageOperandsMask::Grad))) == 0u) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "explicit-LOD image sample requires Lod or Grad operand");
                            return false;
                        }
                        break;
                    }
                    if (isImageQueryOpcode(op)) {
                        const bool wantArg = (op == spv::Op::OpImageQuerySizeLod ||
                                op == spv::Op::OpImageQueryLod);
                        const uint32_t wantCount = wantArg ? 2u : 1u;
                        if (ins.NumInOperands() != wantCount || !hasSingleWordOperand(ins, 0u)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "unexpected operand count on image query instruction");
                            return false;
                        }
                        ResolvedImageOperand ro{};
                        if (!resolveImageOperand(defUse, pe, mb, spvUcParamMap,
                                ins.GetSingleWordInOperand(0u), ro)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "image query operand must load directly from a global or "
                                    "UniformConstant parameter");
                            return false;
                        }
                        const TypeRecord* sTy = mb.tryGetType(ro.valueTypeId);
                        if (!sTy) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "missing global/parameter type for image query");
                            return false;
                        }
                        if (ro.isParam && ro.sawOpImage &&
                                TypeKind(sTy->kind) != TypeKind::SampledImage) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "OpImage operand on image query must load from a "
                                    "SampledImage UniformConstant parameter");
                            return false;
                        }
                        if (op == spv::Op::OpImageQueryLod &&
                                TypeKind(sTy->kind) != TypeKind::SampledImage) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "OpImageQueryLod requires a SampledImage global or parameter");
                            return false;
                        }
                        const uint16_t rawImgTy = (TypeKind(sTy->kind) == TypeKind::SampledImage)
                                ? sTy->subTypeId : ro.valueTypeId;
                        const TypeRecord* imgTr = mb.tryGetType(rawImgTy);
                        if (!imgTr || TypeKind(imgTr->kind) != TypeKind::Image) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "image query target is not an Image type");
                            return false;
                        }
                        break;
                    }
                    const uint32_t arity = ins.NumInOperands();
                    if (rid != 0u && arity == 1u && spvToUirUnaryOp(uint32_t(op)) >= 0) {
                        break;
                    }
                    if (rid != 0u && arity == 2u && spvToUirBinaryOp(uint32_t(op)) >= 0) {
                        break;
                    }
                    outError = formatEntryOpId(prefix, op, rid,
                            "unsupported SPIR-V instruction in function body");
                    return false;
                }
            }
        }
    }

    // 2. Resolve and validate all filament_uirClipSpaceFixup calls, and mark safely elidable
    //    single-use Function param temp OpVariables and their OpStores for bundle-size parity.
    std::unordered_map<const Instruction*, ResolvedSentinelCall> sentinelCalls;
    std::unordered_set<uint32_t> elidedLocalVars;
    std::unordered_set<const Instruction*> elidedStores;
    std::unordered_map<const Instruction*, const Instruction*> elidedPosStoreToCall;

    if (pe.sentinelFuncId != 0u) {
        auto validateUboField = [&](uint32_t baseSpv, uint32_t fieldIdx, const Instruction& call,
                uint16_t& outUboGlobId) -> bool {
            auto git = spvToGlobalId.find(baseSpv);
            if (git == spvToGlobalId.end()) {
                outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                        "filament_uirClipSpaceFixup clipControl does not trace to a global UBO");
                return false;
            }
            const GlobalRecord* gr = mb.tryGetGlobal(git->second);
            if (!gr || spv::StorageClass(gr->storageClass) != spv::StorageClass::Uniform) {
                outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                        "filament_uirClipSpaceFixup clipControl must reference a Uniform UBO");
                return false;
            }
            const TypeRecord* st = mb.tryGetType(gr->valueTypeId);
            if (!st || TypeKind(st->kind) != TypeKind::Struct ||
                    (st->flags & TF_IS_BLOCK) == 0u) {
                outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                        "filament_uirClipSpaceFixup UBO must be a Block struct");
                return false;
            }
            if (fieldIdx >= st->rowsOrFmt ||
                    size_t(st->subTypeId) + size_t(fieldIdx) >= mb.fields.size()) {
                outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                        "filament_uirClipSpaceFixup field index " + std::to_string(fieldIdx) +
                        " out of bounds");
                return false;
            }
            const uint16_t fTy = mb.fields[uint32_t(st->subTypeId) + fieldIdx].fieldTypeId;
            if (fTy != TYPE_VEC2 && fTy != TYPE_VEC3 && fTy != TYPE_VEC4) {
                outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                        "filament_uirClipSpaceFixup field must have type vec2, vec3, or vec4");
                return false;
            }
            outUboGlobId = git->second;
            return true;
        };

        auto traceClipControlPtr = [&](uint32_t ptrSpv, const Instruction& call,
                uint16_t& outUboGlobId, uint32_t& outFieldIdx) -> bool {
            bool overflow = false;
            std::vector<uint32_t> flatIdxs;
            const uint32_t baseSpv = flattenAccessChainChecked(defUse, ptrSpv, &flatIdxs, overflow);
            if (overflow || flatIdxs.size() != 1u) {
                outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                        "filament_uirClipSpaceFixup clipControl must index a single top-level "
                        "UBO struct field");
                return false;
            }
            uint32_t fieldIdx = 0u;
            if (!extractNonSpecConstIntIndex(defUse, flatIdxs[0], fieldIdx)) {
                outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                        "filament_uirClipSpaceFixup clipControl field index must be a "
                        "non-specialization integer constant");
                return false;
            }
            if (!validateUboField(baseSpv, fieldIdx, call, outUboGlobId)) {
                return false;
            }
            outFieldIdx = fieldIdx;
            return true;
        };

        auto traceClipControlVal = [&](uint32_t valSpv, const Instruction& call,
                uint16_t& outUboGlobId, uint32_t& outFieldIdx) -> bool {
            bool overflow = false;
            const uint32_t unwrapped = unwrapCopyObject(defUse, valSpv, overflow);
            if (overflow) {
                outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                        "cyclic OpCopyObject on filament_uirClipSpaceFixup clipControl");
                return false;
            }
            Instruction* valDef = defUse->GetDef(unwrapped);
            if (!valDef) {
                outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                        "undefined clipControl operand on filament_uirClipSpaceFixup");
                return false;
            }
            if (valDef->opcode() == spv::Op::OpLoad) {
                return traceClipControlPtr(valDef->GetSingleWordInOperand(0u), call,
                        outUboGlobId, outFieldIdx);
            }
            if (valDef->opcode() == spv::Op::OpCompositeExtract &&
                    valDef->NumInOperands() == 2u) {
                const uint32_t srcUnw = unwrapCopyObject(
                        defUse, valDef->GetSingleWordInOperand(0u), overflow);
                Instruction* loadDef = overflow ? nullptr : defUse->GetDef(srcUnw);
                if (!loadDef || loadDef->opcode() != spv::Op::OpLoad) {
                    outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                            "filament_uirClipSpaceFixup OpCompositeExtract must extract from a "
                            "whole-UBO OpLoad");
                    return false;
                }
                std::vector<uint32_t> flatIdxs;
                const uint32_t baseSpv = flattenAccessChainChecked(
                        defUse, loadDef->GetSingleWordInOperand(0u), &flatIdxs, overflow);
                if (overflow || !flatIdxs.empty()) {
                    outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                            "filament_uirClipSpaceFixup whole-UBO OpLoad cannot have chain "
                            "indices");
                    return false;
                }
                const uint32_t fieldIdx = valDef->GetSingleWordInOperand(1u);
                if (!validateUboField(baseSpv, fieldIdx, call, outUboGlobId)) {
                    return false;
                }
                outFieldIdx = fieldIdx;
                return true;
            }
            outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                    "filament_uirClipSpaceFixup clipControl must come from a UBO field load");
            return false;
        };

        auto isSingleStoreCallParamTemp = [&](uint32_t varId, const Instruction* storeInst,
                const Instruction* callInst) -> bool {
            Instruction* varDef = defUse->GetDef(varId);
            if (!varDef || !storeInst) {
                return false;
            }
            bool ok = true;
            uint32_t storeUses = 0u;
            uint32_t callUses = 0u;
            defUse->WhileEachUser(varDef, [&](Instruction* u) {
                if (isMetaInstruction(u)) {
                    return true;
                }
                if (u == storeInst) {
                    if (u->GetSingleWordInOperand(0u) != varId ||
                            u->GetSingleWordInOperand(1u) == varId) {
                        ok = false;
                        return false;
                    }
                    ++storeUses;
                    return true;
                }
                if (u == callInst) {
                    ++callUses;
                    return true;
                }
                ok = false;
                return false;
            });
            return ok && storeUses == 1u && callUses == 1u;
        };

        for (const BasicBlock& bb : fn) {
            std::vector<const Instruction*> bbInsts;
            for (const Instruction& ins : bb) {
                bbInsts.push_back(&ins);
            }
            for (size_t idx = 0u; idx < bbInsts.size(); ++idx) {
                const Instruction& call = *bbInsts[idx];
                if (call.opcode() != spv::Op::OpFunctionCall ||
                        call.GetSingleWordInOperand(0u) != pe.sentinelFuncId) {
                    continue;
                }
                const uint32_t rawPosArg = call.GetSingleWordInOperand(1u);
                const uint32_t rawClipArg = call.GetSingleWordInOperand(2u);
                bool overflow = false;
                const uint32_t posArg = unwrapCopyObject(defUse, rawPosArg, overflow);
                if (overflow) {
                    outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                            "cyclic OpCopyObject on filament_uirClipSpaceFixup pos argument");
                    return false;
                }
                const uint32_t clipArg = unwrapCopyObject(defUse, rawClipArg, overflow);
                if (overflow) {
                    outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                            "cyclic OpCopyObject on filament_uirClipSpaceFixup clipControl arg");
                    return false;
                }

                Instruction* clipDef = defUse->GetDef(clipArg);
                Instruction* posDef = defUse->GetDef(posArg);
                if (!clipDef || !posDef) {
                    outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                            "undefined operand on filament_uirClipSpaceFixup call");
                    return false;
                }
                Instruction* clipTyDef = defUse->GetDef(clipDef->type_id());
                Instruction* posTyDef = defUse->GetDef(posDef->type_id());
                if (!clipTyDef || !posTyDef) {
                    outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                            "missing operand type on filament_uirClipSpaceFixup call");
                    return false;
                }
                const bool clipIsPtr = (clipTyDef->opcode() == spv::Op::OpTypePointer &&
                        hasSingleWordOperand(*clipTyDef, 0u));
                const uint32_t clipPtrSc = clipIsPtr
                        ? clipTyDef->GetSingleWordInOperand(0u) : UINT32_MAX;
                bool posIsVec4 = false;
                bool posIsFuncPtrToVec4 = false;
                if (posTyDef->opcode() == spv::Op::OpTypePointer &&
                        hasSingleWordOperand(*posTyDef, 0u) &&
                        hasSingleWordOperand(*posTyDef, 1u)) {
                    if (posDef->opcode() == spv::Op::OpVariable &&
                            spv::StorageClass(posTyDef->GetSingleWordInOperand(0u)) ==
                                    spv::StorageClass::Function) {
                        uint16_t ptTid = 0u;
                        if (!lookupType(posTyDef->GetSingleWordInOperand(1u), call.opcode(),
                                call.result_id(), ptTid)) {
                            return false;
                        }
                        posIsFuncPtrToVec4 = (ptTid == TYPE_VEC4);
                    }
                } else {
                    uint16_t posTid = 0u;
                    if (!lookupType(posDef->type_id(), call.opcode(), call.result_id(), posTid)) {
                        return false;
                    }
                    posIsVec4 = (posTid == TYPE_VEC4);
                }

                ResolvedSentinelCall rsc{};
                const Instruction* elidableCcStore = nullptr;
                if (clipIsPtr && clipPtrSc == uint32_t(spv::StorageClass::Function)) {
                    if (clipDef->opcode() != spv::Op::OpVariable) {
                        outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                                "filament_uirClipSpaceFixup Function-pointer clipControl must be "
                                "an OpVariable");
                        return false;
                    }
                    const Instruction* foundStore = nullptr;
                    for (size_t back = idx; back > 0u; --back) {
                        const Instruction* prev = bbInsts[back - 1u];
                        if (prev->opcode() == spv::Op::OpStore) {
                            const uint32_t rawDst = prev->GetSingleWordInOperand(0u);
                            bool ov = false;
                            const uint32_t dstUnw = unwrapCopyObject(defUse, rawDst, ov);
                            if (!ov && dstUnw == clipArg) {
                                foundStore = prev;
                                break;
                            }
                            const uint32_t dstRoot =
                                    flattenAccessChainChecked(defUse, rawDst, nullptr, ov);
                            if (ov || dstRoot == clipArg) {
                                outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                                        "ambiguous partial write to filament_uirClipSpaceFixup "
                                        "clipControl temp variable");
                                return false;
                            }
                        } else if (prev->opcode() == spv::Op::OpFunctionCall) {
                            for (uint32_t a = 1u; a < prev->NumInOperands(); ++a) {
                                bool ov = false;
                                const uint32_t aRoot = flattenAccessChainChecked(
                                        defUse, prev->GetSingleWordInOperand(a), nullptr, ov);
                                if (ov || aRoot == clipArg) {
                                    outError = formatEntryOpId(prefix, call.opcode(),
                                            call.result_id(),
                                            "intervening call aliases filament_uirClipSpaceFixup "
                                            "clipControl temp variable");
                                    return false;
                                }
                            }
                        }
                    }
                    if (!foundStore) {
                        outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                                "could not trace OpStore initializing filament_uirClipSpaceFixup "
                                "clipControl temp variable in the same basic block");
                        return false;
                    }
                    if (!traceClipControlVal(foundStore->GetSingleWordInOperand(1u), call,
                            rsc.uboGlobId, rsc.fieldIdx)) {
                        return false;
                    }
                    if (rawClipArg == clipArg && posArg != clipArg &&
                            isSingleStoreCallParamTemp(clipArg, foundStore, &call)) {
                        elidableCcStore = foundStore;
                        elidedLocalVars.insert(clipArg);
                        elidedStores.insert(foundStore);
                    }
                } else if (clipIsPtr && clipPtrSc == uint32_t(spv::StorageClass::Uniform)) {
                    if (!traceClipControlPtr(clipArg, call, rsc.uboGlobId, rsc.fieldIdx)) {
                        return false;
                    }
                } else {
                    if (!traceClipControlVal(clipArg, call, rsc.uboGlobId, rsc.fieldIdx)) {
                        return false;
                    }
                }

                if (posIsVec4) {
                    rsc.posIsLocalVar = false;
                    rsc.posSpvId = posArg;
                } else if (posIsFuncPtrToVec4) {
                    const Instruction* foundPosStore = nullptr;
                    bool cleanBetween = true;
                    for (size_t back = idx; back > 0u; --back) {
                        const Instruction* prev = bbInsts[back - 1u];
                        if (prev->opcode() == spv::Op::OpStore) {
                            if (prev == elidableCcStore) {
                                continue;
                            }
                            bool ov = false;
                            const uint32_t dstUnw = unwrapCopyObject(
                                    defUse, prev->GetSingleWordInOperand(0u), ov);
                            if (!ov && dstUnw == posArg) {
                                foundPosStore = prev;
                                break;
                            }
                            cleanBetween = false;
                        } else if (prev->opcode() == spv::Op::OpFunctionCall) {
                            cleanBetween = false;
                        }
                    }
                    if (cleanBetween && foundPosStore && rawPosArg == posArg &&
                            posArg != clipArg &&
                            isSingleStoreCallParamTemp(posArg, foundPosStore, &call)) {
                        elidedLocalVars.insert(posArg);
                        elidedStores.insert(foundPosStore);
                        elidedPosStoreToCall[foundPosStore] = &call;
                        rsc.posIsLocalVar = false;
                        rsc.posSpvId = foundPosStore->GetSingleWordInOperand(1u);
                    } else {
                        rsc.posIsLocalVar = true;
                        rsc.posSpvId = posArg;
                    }
                } else {
                    outError = formatEntryOpId(prefix, call.opcode(), call.result_id(),
                            "filament_uirClipSpaceFixup pos argument must be vec4 or "
                            "Function pointer to vec4");
                    return false;
                }

                sentinelCalls.emplace(&call, rsc);
            }
        }
    }

    // 3. Allocate locals, collect phi edge stores, use counts, written vars, and feature flags.
    std::vector<LocalVarDecl> fnLocals;
    std::unordered_map<uint32_t, uint16_t> spvVarToLocalIdx;
    std::unordered_map<uint32_t, uint16_t> phiResToLocalIdx;
    struct PhiEdgeStore {
        uint16_t localIdx;
        uint32_t valSpvId;
        bool dstHalf;
    };
    std::unordered_map<uint32_t, std::vector<PhiEdgeStore>> predPhiStores;

    // Pre-populate parameter slots [0..fnParamCount) directly (do not go through allocLocal,
    // because LVF_PARAM_VAL uses ptrTypeId == 0 and LVF_PARAM_UC* uses UniformConstant ptrTypeId).
    fnLocals.reserve(parsedParams.size());
    for (size_t p = 0u; p < parsedParams.size(); ++p) {
        const PreParsedParam& pp = parsedParams[p];
        LocalVarDecl lvd{};
        lvd.valueTypeId = pp.valueTypeId;
        lvd.ptrTypeId = pp.ptrTypeId;
        lvd.precClass = uint8_t(pp.prec);
        lvd.flags = pp.flags; // LVF_PARAM_IN upgraded to LVF_PARAM_INOUT below if written.
        fnLocals.push_back(lvd);
        if (pp.flags == uint8_t(LVF_PARAM_IN)) {
            spvVarToLocalIdx[pp.spvId] = uint16_t(p);
        }
        if (pp.flags >= uint8_t(LVF_PARAM_VAL) && pp.flags <= uint8_t(LVF_PARAM_INOUT)) {
            const TypeRecord* vtr = mb.tryGetType(pp.valueTypeId);
            if (vtr && TypeKind(vtr->kind) == TypeKind::Array) {
                featureFlags |= FEAT_USES_UNSAFE_ARRAY;
            }
        }
    }

    auto recordCallMutableLocalArgs = [&](const Instruction& callIns,
            std::set<uint32_t>& outWritten) -> bool {
        const uint32_t cid = callIns.GetSingleWordInOperand(0u);
        if (sentinelCalls.count(&callIns) != 0u || pe.killHelperFuncIds.count(cid) != 0u) {
            return true;
        }
        auto efit = encodedFuncs.find(cid);
        if (efit == encodedFuncs.end()) {
            return true;
        }
        const EncodedFuncInfo& callee = efit->second;
        for (uint32_t p = 0u; p < callee.paramCount; ++p) {
            const uint8_t pf = callee.params[p].flags;
            if (pf == uint8_t(LVF_PARAM_OUT) || pf == uint8_t(LVF_PARAM_INOUT)) {
                bool ov = false;
                const uint32_t argRoot = unwrapCopyObject(
                        defUse, callIns.GetSingleWordInOperand(1u + p), ov);
                if (ov) {
                    outError = formatEntryOpId(prefix, callIns.opcode(), callIns.result_id(),
                            "cyclic OpCopyObject on OpFunctionCall mutable argument");
                    return false;
                }
                outWritten.insert(argRoot);
            }
        }
        return true;
    };

    auto allocLocal = [&](uint32_t spvValTypeId, PrecisionClass pc, spv::Op ctxOp, uint32_t ctxId,
            uint16_t& outIdx) -> bool {
        uint16_t valTy = 0u;
        if (!lookupType(spvValTypeId, ctxOp, ctxId, valTy)) {
            return false;
        }
        const TypeRecord* vtr = mb.tryGetType(valTy);
        if (!vtr || TypeKind(vtr->kind) == TypeKind::Void) {
            outError = formatEntryOpId(prefix, ctxOp, ctxId,
                    "cannot allocate local variable of void or missing type");
            return false;
        }
        // Snapshot kind before mb.internType() can reallocate mb.matTypes.
        const TypeKind valKind = TypeKind(vtr->kind);
        TypeRecord ptrRec{};
        ptrRec.kind = uint8_t(TypeKind::Pointer);
        ptrRec.widthOrDim = uint8_t(spv::StorageClass::Function);
        ptrRec.subTypeId = valTy;
        uint16_t ptrTy = 0u;
        if (!mb.internType(ptrRec, nullptr, 0u, ptrTy, outError)) {
            return false;
        }
        if (fnLocals.size() >= 0xFFFFu) {
            outError = formatEntryOpId(prefix, ctxOp, ctxId,
                    "function local variable count exceeds uint16_t limit (65535)");
            return false;
        }
        const uint16_t idx = uint16_t(fnLocals.size());
        LocalVarDecl lvd{};
        lvd.valueTypeId = valTy;
        lvd.ptrTypeId = ptrTy;
        lvd.precClass = uint8_t(pc);
        fnLocals.push_back(lvd);
        if (valKind == TypeKind::Array) {
            featureFlags |= FEAT_USES_UNSAFE_ARRAY;
        }
        outIdx = idx;
        return true;
    };

    auto allocBoolLocal = [&](spv::Op ctxOp, uint32_t ctxId, uint16_t& outIdx) -> bool {
        TypeRecord ptrRec{};
        ptrRec.kind = uint8_t(TypeKind::Pointer);
        ptrRec.widthOrDim = uint8_t(spv::StorageClass::Function);
        ptrRec.subTypeId = TYPE_BOOL;
        uint16_t ptrTy = 0u;
        if (!mb.internType(ptrRec, nullptr, 0u, ptrTy, outError)) {
            return false;
        }
        if (fnLocals.size() >= 0xFFFFu) {
            outError = formatEntryOpId(prefix, ctxOp, ctxId,
                    "function local variable count exceeds uint16_t limit (65535)");
            return false;
        }
        const uint16_t idx = uint16_t(fnLocals.size());
        LocalVarDecl lvd{};
        lvd.valueTypeId = TYPE_BOOL;
        lvd.ptrTypeId = ptrTy;
        lvd.precClass = uint8_t(PrecisionClass::High32);
        fnLocals.push_back(lvd);
        outIdx = idx;
        return true;
    };

    std::unordered_map<uint32_t, uint32_t> useCount;
    std::unordered_map<uint32_t, uint32_t> defBlockOf;
    std::unordered_map<uint32_t, Instruction*> instById;
    std::set<uint32_t> writtenVarsInFunc;

    for (BasicBlock& bb : fn) {
        for (Instruction& ins : bb) {
            const uint32_t rid = ins.result_id();
            if (rid != 0u) {
                defBlockOf[rid] = bb.id();
                instById[rid] = &ins;
            }
            const spv::Op op = ins.opcode();

            if (elidedStores.count(&ins) != 0u) {
                continue;
            }

            if (op == spv::Op::OpStore) {
                bool ov = false;
                const uint32_t rootId = flattenAccessChainChecked(
                        defUse, ins.GetSingleWordInOperand(0u), nullptr, ov);
                if (ov) {
                    outError = formatEntryOpId(prefix, op, rid,
                            "cyclic or over-deep access chain on OpStore");
                    return false;
                }
                writtenVarsInFunc.insert(rootId);
            } else if (op == spv::Op::OpFunctionCall) {
                if (!recordCallMutableLocalArgs(ins, writtenVarsInFunc)) {
                    return false;
                }
            }
            if ((op == spv::Op::OpAccessChain || op == spv::Op::OpInBoundsAccessChain) &&
                    ins.NumInOperands() >= 2u) {
                const uint32_t baseSpv = ins.GetSingleWordInOperand(0u);
                auto git = spvToGlobalId.find(baseSpv);
                if (git != spvToGlobalId.end()) {
                    const GlobalRecord* bgr = mb.tryGetGlobal(git->second);
                    const TypeRecord* btr = bgr ? mb.tryGetType(bgr->valueTypeId) : nullptr;
                    uint32_t fIdx = 0u;
                    if (btr && TypeKind(btr->kind) == TypeKind::Struct &&
                            extractNonSpecConstIntIndex(defUse, ins.GetSingleWordInOperand(1u),
                                    fIdx) &&
                            fIdx < btr->rowsOrFmt &&
                            size_t(btr->subTypeId) + size_t(fIdx) < mb.fields.size() &&
                            (mb.fields[uint32_t(btr->subTypeId) + fIdx].flags &
                                    FF_BUILTIN_CLIP) != 0u) {
                        featureFlags |= FEAT_USES_CLIP_DISTANCE;
                    }
                }
            }

            if (op == spv::Op::OpDPdx || op == spv::Op::OpDPdy || op == spv::Op::OpFwidth ||
                    op == spv::Op::OpDPdxFine || op == spv::Op::OpDPdyFine ||
                    op == spv::Op::OpFwidthFine || op == spv::Op::OpDPdxCoarse ||
                    op == spv::Op::OpDPdyCoarse || op == spv::Op::OpFwidthCoarse) {
                featureFlags |= FEAT_USES_DERIVATIVES;
            } else if (op == spv::Op::OpBitCount) {
                featureFlags |= FEAT_USES_BITCOUNT;
            } else if (op == spv::Op::OpSMod) {
                featureFlags |= FEAT_USES_SMOD;
            } else if (isTexOpWithDref(op)) {
                featureFlags |= FEAT_USES_DEPTH_CAST;
                if (op == spv::Op::OpImageDrefGather) {
                    featureFlags |= FEAT_USES_TEX_GATHER;
                }
            } else if (op == spv::Op::OpImageGather) {
                featureFlags |= FEAT_USES_TEX_GATHER;
            } else if (op == spv::Op::OpImageRead) {
                ResolvedImageOperand ro{};
                if (resolveImageOperand(defUse, pe, mb, spvUcParamMap,
                        ins.GetSingleWordInOperand(0u), ro) && !ro.isParam) {
                    const TypeRecord* sTy = mb.tryGetType(ro.valueTypeId);
                    const TypeRecord* rawImgTr = (sTy &&
                            TypeKind(sTy->kind) == TypeKind::SampledImage)
                            ? mb.tryGetType(sTy->subTypeId) : sTy;
                    if (rawImgTr) {
                        if ((rawImgTr->flags & TF_IMAGE_SUBPASS) != 0u) {
                            featureFlags |= FEAT_USES_SUBPASS;
                        } else if ((rawImgTr->flags & TF_IMAGE_STORAGE) != 0u) {
                            featureFlags |= FEAT_USES_STORAGE_IMAGE;
                        }
                    }
                }
            } else if (isImageQueryOpcode(op)) {
                featureFlags |= FEAT_USES_IMAGE_QUERY;
            } else if (op == spv::Op::OpExtInst &&
                    precInfo.isGlsl450Import(ins.GetSingleWordInOperand(0u))) {
                const uint32_t eop = ins.GetSingleWordInOperand(1u);
                if (eop == GLSLstd450PackHalf2x16 || eop == GLSLstd450UnpackHalf2x16) {
                    featureFlags |= FEAT_USES_PACK_HALF2X16;
                } else if (eop == GLSLstd450PackSnorm4x8 || eop == GLSLstd450PackUnorm4x8 ||
                        eop == GLSLstd450UnpackSnorm4x8 || eop == GLSLstd450UnpackUnorm4x8) {
                    featureFlags |= FEAT_USES_PACK_4X8;
                } else if (eop == GLSLstd450MatrixInverse) {
                    featureFlags |= FEAT_USES_MAT_INV;
                }
            }

            if (op == spv::Op::OpVariable) {
                if (elidedLocalVars.count(rid) != 0u) {
                    continue;
                }
                Instruction* pDef = defUse->GetDef(ins.type_id());
                if (!pDef || pDef->opcode() != spv::Op::OpTypePointer ||
                        !hasSingleWordOperand(*pDef, 1u)) {
                    outError = formatEntryOpId(prefix, op, rid,
                            "local OpVariable does not have an OpTypePointer type");
                    return false;
                }
                const uint32_t vTySpv = pDef->GetSingleWordInOperand(1u);
                const PrecisionClass pc = isFloat16Based(ctx, vTySpv)
                        ? PrecisionClass::Explicit16
                        : ((pe.relaxedSet.count(rid) != 0u)
                                ? PrecisionClass::RelaxedKeep32OnMsl : PrecisionClass::High32);
                uint16_t lidx = 0u;
                if (!allocLocal(vTySpv, pc, op, rid, lidx)) {
                    return false;
                }
                spvVarToLocalIdx[rid] = lidx;
            } else if (op == spv::Op::OpPhi) {
                const PrecisionClass pc = precInfo.precOf(rid);
                uint16_t lidx = 0u;
                if (!allocLocal(ins.type_id(), pc, op, rid, lidx)) {
                    return false;
                }
                phiResToLocalIdx[rid] = lidx;
                for (uint32_t k = 0u; k < ins.NumInOperands(); k += 2u) {
                    if (!hasSingleWordOperand(ins, k) || !hasSingleWordOperand(ins, k + 1u)) {
                        outError = formatEntryOpId(prefix, op, rid, "malformed OpPhi pair");
                        return false;
                    }
                    const uint32_t valId = ins.GetSingleWordInOperand(k);
                    const uint32_t predId = ins.GetSingleWordInOperand(k + 1u);
                    useCount[valId]++;
                    predPhiStores[predId].push_back({ lidx, valId, isHalfPrec(pc) });
                }
            } else if (op == spv::Op::OpFunctionCall && sentinelCalls.count(&ins) != 0u) {
                const ResolvedSentinelCall& rsc = sentinelCalls.find(&ins)->second;
                if (!rsc.posIsLocalVar) {
                    useCount[rsc.posSpvId]++;
                }
            } else {
                ins.ForEachInId([&](uint32_t* idp) {
                    const uint32_t refId = *idp;
                    useCount[refId]++;
                    auto git = spvToGlobalId.find(refId);
                    if (git != spvToGlobalId.end()) {
                        directGlobals.insert(git->second);
                    }
                });
            }
        }
    }

    // Finalize Function-pointer parameter mutability: always upgrade written params to
    // LVF_PARAM_INOUT (never LVF_PARAM_OUT) so partial struct/array or conditional writes preserve
    // caller-initialized untouched elements/paths.
    for (uint32_t p = 0u; p < fnParamCount; ++p) {
        if (fnLocals[p].flags == uint8_t(LVF_PARAM_IN) &&
                writtenVarsInFunc.count(parsedParams[p].spvId) != 0u) {
            fnLocals[p].flags = uint8_t(LVF_PARAM_INOUT);
        }
    }

    auto getUseCount = [&](uint32_t id) noexcept -> uint32_t {
        auto it = useCount.find(id);
        return (it != useCount.end()) ? it->second : 0u;
    };

    std::unordered_map<uint32_t, BasicBlock*> bbMap;
    for (BasicBlock& bb : fn) {
        bbMap[bb.id()] = &bb;
    }

    // 4. Fixed-point dry-run + final structured CFG & expression pass (with cast hoisting).
    std::unordered_map<uint32_t, uint16_t> promotedSsaToLocal;
    std::unordered_map<uint32_t, uint16_t> loopContFlagLocal;
    std::map<std::pair<uint32_t, bool>, uint32_t> castUseCounts;
    std::map<std::pair<uint32_t, bool>, uint16_t> hoistedCastLocal;
    std::vector<uint32_t> firstTouchRank;
    uint32_t nextTouchRank = 0u;
    std::vector<uint16_t> localRemap;

    auto runStructuredPass = [&](int passMode, uint32_t& outRootBlkId) -> bool {
        const bool dryRun = (passMode < 2);
        if (passMode == 1) {
            firstTouchRank.assign(fnLocals.size(), UINT32_MAX);
            nextTouchRank = 0u;
        }
        auto emitLocalIdx = [&](uint16_t oldIdx) -> uint16_t {
            if (passMode == 1) {
                if (oldIdx >= firstTouchRank.size()) {
                    firstTouchRank.resize(size_t(oldIdx) + 1u, UINT32_MAX);
                }
                if (firstTouchRank[oldIdx] == UINT32_MAX) {
                    firstTouchRank[oldIdx] = nextTouchRank++;
                }
                return oldIdx;
            }
            if (passMode == 2 && oldIdx < localRemap.size()) {
                return localRemap[oldIdx];
            }
            return oldIdx;
        };
        std::vector<uint32_t> activeLetStack;
        std::unordered_set<uint32_t> emittedAsLetInPass;
        std::vector<bool> loopHasContStack;
        std::vector<uint32_t> forbiddenOuterBreaks;
        uint32_t activeSwitchCases = 0u;
        uint32_t passBlockVisits = 0u;
        uint32_t passStmtVisits = 0u;
        std::unordered_map<uint32_t, uint32_t> foldedExprDepth;

        auto isPointerOrOpaqueType = [&](uint32_t spvTyId) noexcept -> bool {
            const Instruction* tdef = defUse->GetDef(spvTyId);
            if (!tdef) {
                return false;
            }
            const spv::Op top = tdef->opcode();
            return top == spv::Op::OpTypePointer || top == spv::Op::OpTypeSampledImage ||
                    top == spv::Op::OpTypeImage || top == spv::Op::OpTypeSampler;
        };

        auto isZeroCostMultiUseLeaf = [&](Instruction* ins) -> bool {
            const uint32_t rid = ins->result_id();
            if (rid == 0u || promotedSsaToLocal.count(rid) != 0u) {
                return false;
            }
            if (hoistedCastLocal.count({ rid, true }) != 0u ||
                    hoistedCastLocal.count({ rid, false }) != 0u) {
                return false;
            }
            const spv::Op op = ins->opcode();
            if (isDerivativeOrImplicitLodOp(uint32_t(op)) || op == spv::Op::OpPhi ||
                    op == spv::Op::OpVariable || op == spv::Op::OpFunctionCall) {
                return false;
            }
            auto tit = spvToTypeId.find(ins->type_id());
            const TypeRecord* rtr = (tit != spvToTypeId.end()) ? mb.tryGetType(tit->second)
                    : nullptr;
            if (!rtr) {
                return false;
            }
            const auto rtk = TypeKind(rtr->kind);
            const bool isScalarOrVec = (rtk == TypeKind::Bool || rtk == TypeKind::Int ||
                    rtk == TypeKind::UInt || rtk == TypeKind::Float || rtk == TypeKind::Vector);
            if (!isScalarOrVec) {
                return false;
            }
            const uint32_t uc = getUseCount(rid);

            if (op == spv::Op::OpLoad) {
                bool ov = false;
                const uint32_t ptrId = unwrapCopyObject(
                        defUse, ins->GetSingleWordInOperand(0u), ov);
                if (ov) {
                    return false;
                }
                if (spvVarToLocalIdx.find(ptrId) != spvVarToLocalIdx.end()) {
                    return writtenVarsInFunc.count(ptrId) == 0u && uc <= 4u;
                }
                auto git = spvToGlobalId.find(ptrId);
                if (git != spvToGlobalId.end()) {
                    const GlobalRecord* gr = mb.tryGetGlobal(git->second);
                    if (!gr) {
                        return false;
                    }
                    const auto sc = spv::StorageClass(gr->storageClass);
                    if (sc == spv::StorageClass::Input || sc == spv::StorageClass::Uniform ||
                            sc == spv::StorageClass::PushConstant) {
                        return uc <= 6u;
                    }
                    return false;
                }
                std::vector<uint32_t> flatIdxs;
                const uint32_t baseId = flattenAccessChainChecked(defUse, ptrId, &flatIdxs, ov);
                if (ov || flatIdxs.size() > 2u) {
                    return false;
                }
                auto bgit = spvToGlobalId.find(baseId);
                if (bgit != spvToGlobalId.end()) {
                    const GlobalRecord* gr = mb.tryGetGlobal(bgit->second);
                    if (!gr) {
                        return false;
                    }
                    const auto sc = spv::StorageClass(gr->storageClass);
                    if (sc == spv::StorageClass::Uniform ||
                            sc == spv::StorageClass::PushConstant) {
                        bool allConstIdx = true;
                        for (uint32_t idxId : flatIdxs) {
                            if (spvToConstId.find(idxId) == spvToConstId.end()) {
                                allConstIdx = false;
                                break;
                            }
                        }
                        if (allConstIdx && uc <= 3u) {
                            return true;
                        }
                    }
                }
                return false;
            }

            if (op == spv::Op::OpCompositeExtract && ins->NumInOperands() == 2u &&
                    rtk != TypeKind::Vector) {
                const uint32_t compId = ins->GetSingleWordInOperand(0u);
                Instruction* compDef = defUse->GetDef(compId);
                if (!compDef || isStructBased(ctx, compDef->type_id())) {
                    return false;
                }
                // Avoid duplicating ExprWidthCast emitted when extracting RelaxedHalf16 from Array.
                auto ctit = spvToTypeId.find(compDef->type_id());
                const TypeRecord* compTr = (ctit != spvToTypeId.end())
                        ? mb.tryGetType(ctit->second) : nullptr;
                if (compTr && TypeKind(compTr->kind) == TypeKind::Array &&
                        precInfo.precOf(rid) == PrecisionClass::RelaxedHalf16 &&
                        isFloat32Based(ctx, ins->type_id())) {
                    return false;
                }
                if (getUseCount(compId) >= 2u &&
                        compDef->opcode() != spv::Op::OpCompositeExtract &&
                        compDef->opcode() != spv::Op::OpVectorShuffle &&
                        compDef->opcode() != spv::Op::OpLoad) {
                    return uc <= 4u;
                }
                return false;
            }
            return false;
        };

        auto isSameBbMultiUseLocalLoad = [&](Instruction* def, uint32_t bbId,
                const std::set<uint32_t>* precomputedWrittenInBb) -> bool {
            const uint32_t rid = def->result_id();
            if (def->opcode() != spv::Op::OpLoad || getUseCount(rid) <= 1u ||
                    getUseCount(rid) > 4u || emittedAsLetInPass.count(rid) != 0u ||
                    promotedSsaToLocal.count(rid) != 0u ||
                    hoistedCastLocal.count({ rid, true }) != 0u ||
                    hoistedCastLocal.count({ rid, false }) != 0u) {
                return false;
            }
            bool ov = false;
            const uint32_t ptrId = unwrapCopyObject(defUse, def->GetSingleWordInOperand(0u), ov);
            if (ov || spvVarToLocalIdx.find(ptrId) == spvVarToLocalIdx.end()) {
                return false;
            }
            if (precomputedWrittenInBb) {
                if (precomputedWrittenInBb->count(ptrId) != 0u) {
                    return false;
                }
            } else {
                auto bbit = bbMap.find(bbId);
                if (bbit == bbMap.end()) {
                    return false;
                }
                for (const Instruction& bi : *bbit->second) {
                    if (bi.opcode() == spv::Op::OpStore && elidedStores.count(&bi) == 0u) {
                        bool sov = false;
                        const uint32_t root = flattenAccessChainChecked(
                                defUse, bi.GetSingleWordInOperand(0u), nullptr, sov);
                        if (sov || root == ptrId) {
                            return false;
                        }
                    } else if (bi.opcode() == spv::Op::OpFunctionCall &&
                            sentinelCalls.count(&bi) == 0u) {
                        const uint32_t cid = bi.GetSingleWordInOperand(0u);
                        if (pe.killHelperFuncIds.count(cid) != 0u) {
                            continue;
                        }
                        auto efit = encodedFuncs.find(cid);
                        if (efit == encodedFuncs.end()) {
                            return false;
                        }
                        const EncodedFuncInfo& callee = efit->second;
                        for (uint32_t p = 0u; p < callee.paramCount; ++p) {
                            const uint8_t pf = callee.params[p].flags;
                            if (pf == uint8_t(LVF_PARAM_OUT) || pf == uint8_t(LVF_PARAM_INOUT)) {
                                bool sov = false;
                                const uint32_t root = unwrapCopyObject(
                                        defUse, bi.GetSingleWordInOperand(1u + p), sov);
                                if (sov || root == ptrId) {
                                    return false;
                                }
                            }
                        }
                    }
                }
            }
            bool allSameBb = true;
            defUse->ForEachUser(def, [&](Instruction* u) {
                if (isMetaInstruction(u)) {
                    return;
                }
                const Instruction* effectiveUser = u;
                if (elidedStores.count(u) != 0u) {
                    auto eit = elidedPosStoreToCall.find(u);
                    if (eit == elidedPosStoreToCall.end()) {
                        return;
                    }
                    effectiveUser = eit->second;
                }
                BasicBlock* ubb = ctx->get_instr_block(const_cast<Instruction*>(effectiveUser));
                const spv::Op uop = effectiveUser->opcode();
                if (!ubb || ubb->id() != bbId || uop == spv::Op::OpPhi ||
                        uop == spv::Op::OpAccessChain ||
                        uop == spv::Op::OpInBoundsAccessChain) {
                    allSameBb = false;
                }
            });
            return allSameBb;
        };

        auto estimateFoldedDepth = [&](Instruction* ins) -> uint32_t {
            uint32_t maxChild = 0u;
            const spv::Op op = ins->opcode();
            if (op == spv::Op::OpFunctionCall) {
                auto sit = sentinelCalls.find(ins);
                if (sit != sentinelCalls.end() && !sit->second.posIsLocalVar) {
                    auto dit = foldedExprDepth.find(sit->second.posSpvId);
                    if (dit != foldedExprDepth.end()) {
                        maxChild = dit->second;
                    }
                }
                return maxChild + 1u;
            }
            ins->ForEachInId([&](uint32_t* idp) {
                auto dit = foldedExprDepth.find(*idp);
                if (dit != foldedExprDepth.end() && dit->second > maxChild) {
                    maxChild = dit->second;
                }
            });
            // Reserve headroom for potential ExprWidthCast wrapper.
            return maxChild + 2u;
        };

        auto canFoldInlineInBb = [&](Instruction* ins, uint32_t bbId,
                const std::set<uint32_t>& writtenVarsInBb, bool bbHasNonTrivialCall) -> bool {
            const uint32_t rid = ins->result_id();
            if (rid == 0u || promotedSsaToLocal.count(rid) != 0u) {
                return false;
            }
            if (hoistedCastLocal.count({ rid, true }) != 0u ||
                    hoistedCastLocal.count({ rid, false }) != 0u) {
                return false;
            }
            const spv::Op op = ins->opcode();
            if (op == spv::Op::OpPhi || op == spv::Op::OpVariable ||
                    op == spv::Op::OpAccessChain || op == spv::Op::OpInBoundsAccessChain ||
                    op == spv::Op::OpImage || isDerivativeOrImplicitLodOp(uint32_t(op))) {
                return false;
            }
            if (estimateFoldedDepth(ins) > kMaxFoldExprDepth) {
                return false;
            }
            const uint32_t uc = getUseCount(rid);
            if (uc > 1u) {
                if (isZeroCostMultiUseLeaf(ins)) {
                    return true;
                }
                return isSameBbMultiUseLocalLoad(ins, bbId, &writtenVarsInBb);
            }
            if (uc != 1u) {
                return false;
            }
            if (op == spv::Op::OpFunctionCall) {
                auto sit = sentinelCalls.find(ins);
                if (sit == sentinelCalls.end()) {
                    return false;
                }
                // Do not fold a sentinel call referencing an un-elided local var written in bb.
                if (sit->second.posIsLocalVar &&
                        writtenVarsInBb.count(sit->second.posSpvId) != 0u) {
                    return false;
                }
            }
            if (op == spv::Op::OpLoad) {
                bool ov = false;
                const uint32_t rootId = flattenAccessChainChecked(
                        defUse, ins->GetSingleWordInOperand(0u), nullptr, ov);
                if (ov) {
                    return false;
                }
                if (spvVarToLocalIdx.find(rootId) != spvVarToLocalIdx.end()) {
                    if (writtenVarsInBb.count(rootId) != 0u) {
                        return false;
                    }
                } else if (auto git = spvToGlobalId.find(rootId); git != spvToGlobalId.end()) {
                    if (writtenVarsInBb.count(rootId) != 0u) {
                        return false;
                    }
                    if (bbHasNonTrivialCall) {
                        const GlobalRecord* gr = mb.tryGetGlobal(git->second);
                        if (!gr) {
                            return false;
                        }
                        const auto sc = spv::StorageClass(gr->storageClass);
                        if (sc != spv::StorageClass::Input &&
                                sc != spv::StorageClass::Uniform &&
                                sc != spv::StorageClass::PushConstant &&
                                sc != spv::StorageClass::UniformConstant) {
                            return false;
                        }
                    }
                }
            }
            const Instruction* singleUser = nullptr;
            uint32_t userCnt = 0u;
            defUse->ForEachUser(ins, [&](Instruction* u) {
                if (isMetaInstruction(u)) {
                    return;
                }
                const Instruction* effectiveUser = u;
                if (elidedStores.count(u) != 0u) {
                    auto eit = elidedPosStoreToCall.find(u);
                    if (eit == elidedPosStoreToCall.end()) {
                        return;
                    }
                    effectiveUser = eit->second;
                }
                singleUser = effectiveUser;
                ++userCnt;
            });
            if (userCnt != 1u || !singleUser) {
                return false;
            }
            if (singleUser->opcode() == spv::Op::OpAccessChain ||
                    singleUser->opcode() == spv::Op::OpInBoundsAccessChain) {
                return false;
            }
            if (op == spv::Op::OpCompositeInsert &&
                    singleUser->opcode() == spv::Op::OpCompositeInsert) {
                return false;
            }
            if (singleUser->opcode() == spv::Op::OpPhi) {
                uint32_t matchPred = 0u;
                uint32_t matchCnt = 0u;
                for (uint32_t k = 0u; k < singleUser->NumInOperands(); k += 2u) {
                    if (singleUser->GetSingleWordInOperand(k) == rid) {
                        matchPred = singleUser->GetSingleWordInOperand(k + 1u);
                        ++matchCnt;
                    }
                }
                return matchCnt == 1u && matchPred == bbId;
            }
            BasicBlock* userBb = ctx->get_instr_block(const_cast<Instruction*>(singleUser));
            return userBb && userBb->id() == bbId;
        };

        auto effectivePrecOf = [&](uint32_t id, const Instruction* def) noexcept -> PrecisionClass {
            if (def && def->opcode() == spv::Op::OpFunctionCall &&
                    sentinelCalls.count(def) == 0u) {
                const uint32_t cid = def->GetSingleWordInOperand(0u);
                if (auto efit = encodedFuncs.find(cid); efit != encodedFuncs.end()) {
                    return efit->second.retPrec;
                }
            }
            return precInfo.precOf(id);
        };

        std::function<bool(uint32_t, int, BlockStreamBuf&, uint32_t)> emitValueExpr;
        std::function<bool(Instruction*, BlockStreamBuf&, uint32_t)> emitInlineInstExpr;

        emitValueExpr = [&](uint32_t valId, int wantHalfMode, BlockStreamBuf& buf,
                uint32_t exprDepth) -> bool {
            if (exprDepth >= kMaxEmitExprDepth) {
                outError = formatEntryOpId(prefix, spv::Op::OpNop, valId,
                        "expression nesting depth exceeds limit (256)");
                return false;
            }
            auto cit = spvToConstId.find(valId);
            if (cit != spvToConstId.end()) {
                const uint16_t cid = cit->second;
                Instruction* cDef = defUse->GetDef(valId);
                if (!cDef) {
                    outError = formatEntryOpId(prefix, spv::Op::OpConstant, valId,
                            "constant ID missing definition during emission");
                    return false;
                }
                if (!dryRun) {
                    entryUsedConstIds.insert(cid);
                }
                const bool isFlt = isFloat32Based(ctx, cDef->type_id());
                const uint32_t isHalfBit =
                        (isFlt && wantHalfMode == 1 && !precInfo.isUnsafeHalfConst(valId))
                        ? 1u : 0u;
                buf.ops.push_back(uint8_t(IrOp::ExprConst));
                writeUleb(buf.opnds, (uint32_t(cid) << 1u) | isHalfBit);
                return true;
            }

            if (auto vpit = spvValParamToLocalIdx.find(valId);
                    vpit != spvValParamToLocalIdx.end()) {
                const uint16_t pIdx = vpit->second;
                const LocalVarDecl& plvd = fnLocals[pIdx];
                const uint16_t valTyId = plvd.valueTypeId;
                if (!dryRun) {
                    entryUsedTypeIds.insert(valTyId);
                }
                const PrecisionClass nativePc = PrecisionClass(plvd.precClass);
                const bool nativeIsHalf = isHalfPrec(nativePc);
                const bool isFlt = isFloat32Based(ctx, parsedParams[pIdx].spvValTypeId);
                if (isFlt && wantHalfMode >= 0 && (wantHalfMode == 1) != nativeIsHalf) {
                    if (exprDepth + 1u >= kMaxEmitExprDepth) {
                        outError = formatEntryOpId(prefix, spv::Op::OpFunctionParameter, valId,
                                "expression nesting depth exceeds limit (256)");
                        return false;
                    }
                    const PrecisionClass dstPc = (wantHalfMode == 1)
                            ? PrecisionClass::RelaxedHalf16 : PrecisionClass::High32;
                    // Intentionally do NOT increment castUseCounts: emitHoistedCastStoresForDef
                    // never runs for OpFunctionParameter slots.
                    if (!dryRun) {
                        outStats.totalWidthCasts = saturatingAddU32(outStats.totalWidthCasts, 1u);
                    }
                    buf.ops.push_back(uint8_t(IrOp::ExprWidthCast));
                    writeUleb(buf.tags, (uint32_t(valTyId) << 2u) | uint32_t(dstPc));
                }
                buf.ops.push_back(uint8_t(IrOp::ExprLoadLocal));
                // pIdx < fnParamCount is pinned across localRemap.
                writeUleb(buf.opnds, (uint32_t(pIdx) << 2u) | uint32_t(nativePc));
                return true;
            }

            auto iit = instById.find(valId);
            if (iit == instById.end() || !iit->second) {
                outError = formatEntryOpId(prefix, spv::Op::OpNop, valId,
                        "value ID is neither a mapped constant nor an instruction in function");
                return false;
            }
            Instruction* def = iit->second;
            uint16_t valTyId = 0u;
            if (!lookupType(def->type_id(), def->opcode(), valId, valTyId)) {
                return false;
            }
            if (!dryRun) {
                entryUsedTypeIds.insert(valTyId);
            }
            const PrecisionClass nativePc = effectivePrecOf(valId, def);
            const bool nativeIsHalf = isHalfPrec(nativePc);
            const bool isFlt = isFloat32Based(ctx, def->type_id());

            if (isFlt && wantHalfMode >= 0 && (wantHalfMode == 1) != nativeIsHalf) {
                const bool dstIsHalf = (wantHalfMode == 1);
                const PrecisionClass dstPc = dstIsHalf
                        ? PrecisionClass::RelaxedHalf16 : PrecisionClass::High32;
                if (passMode == 0) {
                    castUseCounts[{ valId, dstIsHalf }]++;
                }
                auto hIt = hoistedCastLocal.find({ valId, dstIsHalf });
                if (hIt != hoistedCastLocal.end()) {
                    buf.ops.push_back(uint8_t(IrOp::ExprLoadLocal));
                    writeUleb(buf.opnds,
                            (uint32_t(emitLocalIdx(hIt->second)) << 2u) | uint32_t(dstPc));
                    return true;
                }
                if (!dryRun) {
                    outStats.totalWidthCasts = saturatingAddU32(outStats.totalWidthCasts, 1u);
                }
                buf.ops.push_back(uint8_t(IrOp::ExprWidthCast));
                writeUleb(buf.tags, (uint32_t(valTyId) << 2u) | uint32_t(dstPc));
                return emitValueExpr(valId, -1, buf, exprDepth + 1u);
            }

            auto pit = promotedSsaToLocal.find(valId);
            if (pit != promotedSsaToLocal.end()) {
                buf.ops.push_back(uint8_t(IrOp::ExprLoadLocal));
                writeUleb(buf.opnds,
                        (uint32_t(emitLocalIdx(pit->second)) << 2u) | uint32_t(nativePc));
                return true;
            }

            for (size_t i = activeLetStack.size(); i > 0u; --i) {
                if (activeLetStack[i - 1u] == valId) {
                    const uint32_t dist = uint32_t(activeLetStack.size() - i);
                    buf.ops.push_back(uint8_t(IrOp::ExprLocalLet));
                    writeUleb(buf.opnds, dist);
                    return true;
                }
            }

            const uint32_t uc = getUseCount(valId);
            if (uc > 1u && isZeroCostMultiUseLeaf(def) && emittedAsLetInPass.count(valId) == 0u) {
                if (!dryRun) {
                    outStats.totalFoldedSingleUseExprs =
                            saturatingAddU32(outStats.totalFoldedSingleUseExprs, 1u);
                }
                return emitInlineInstExpr(def, buf, exprDepth + 1u);
            }

            if (uc > 1u) {
                auto dbit = defBlockOf.find(valId);
                if (dbit != defBlockOf.end() &&
                        isSameBbMultiUseLocalLoad(def, dbit->second, nullptr)) {
                    if (!dryRun) {
                        outStats.totalFoldedSingleUseExprs =
                                saturatingAddU32(outStats.totalFoldedSingleUseExprs, 1u);
                    }
                    return emitInlineInstExpr(def, buf, exprDepth + 1u);
                }
            }

            if (uc > 1u || def->opcode() == spv::Op::OpPhi ||
                    emittedAsLetInPass.count(valId) != 0u ||
                    hoistedCastLocal.count({ valId, true }) != 0u ||
                    hoistedCastLocal.count({ valId, false }) != 0u ||
                    isDerivativeOrImplicitLodOp(uint32_t(def->opcode())) ||
                    (def->opcode() == spv::Op::OpFunctionCall &&
                            sentinelCalls.count(def) == 0u)) {
                if (dryRun) {
                    uint16_t lidx = 0u;
                    if (!allocLocal(def->type_id(), nativePc, def->opcode(), valId, lidx)) {
                        return false;
                    }
                    promotedSsaToLocal[valId] = lidx;
                    buf.ops.push_back(uint8_t(IrOp::ExprLoadLocal));
                    writeUleb(buf.opnds,
                            (uint32_t(emitLocalIdx(lidx)) << 2u) | uint32_t(nativePc));
                    return true;
                }
                outError = formatEntryOpId(prefix, def->opcode(), valId,
                        "SSA value escaped lexical StmtLet scope after dry-run passes");
                return false;
            }

            if (!dryRun) {
                outStats.totalFoldedSingleUseExprs =
                        saturatingAddU32(outStats.totalFoldedSingleUseExprs, 1u);
            }
            return emitInlineInstExpr(def, buf, exprDepth + 1u);
        };

        auto emitCallOp = [&](const Instruction* ins, IrOp callOp, BlockStreamBuf& buf,
                uint32_t exprDepth) -> bool {
            const uint32_t calleeId = ins->GetSingleWordInOperand(0u);
            auto efit = encodedFuncs.find(calleeId);
            if (efit == encodedFuncs.end()) {
                outError = formatEntryOpId(prefix, ins->opcode(), ins->result_id(),
                        "unmapped callee in call emission");
                return false;
            }
            const EncodedFuncInfo& callee = efit->second;
            buf.ops.push_back(uint8_t(callOp)); // Tag-free: do not write to buf.tags.
            writeUleb(buf.opnds, callee.uirFnId);
            writeUleb(buf.opnds, callee.ptrParamCount);
            writeUleb(buf.opnds, callee.valParamCount);
            // 1. All pointer arguments upfront in ascending parameter order.
            for (uint32_t p = 0u; p < callee.paramCount; ++p) {
                const EncodedParamInfo& cp = callee.params[p];
                if (cp.flags == uint8_t(LVF_PARAM_VAL)) {
                    continue;
                }
                bool ov = false;
                const uint32_t argRoot = unwrapCopyObject(
                        defUse, ins->GetSingleWordInOperand(1u + p), ov);
                if (ov) {
                    outError = formatEntryOpId(prefix, ins->opcode(), ins->result_id(),
                            "cyclic OpCopyObject on OpFunctionCall pointer argument");
                    return false;
                }
                if (cp.flags >= uint8_t(LVF_PARAM_IN) && cp.flags <= uint8_t(LVF_PARAM_INOUT)) {
                    auto lit = spvVarToLocalIdx.find(argRoot);
                    if (lit == spvVarToLocalIdx.end()) {
                        outError = formatEntryOpId(prefix, ins->opcode(), ins->result_id(),
                                "missing local slot for OpFunctionCall Function-pointer argument");
                        return false;
                    }
                    // Route through emitLocalIdx() for firstTouchRank & localRemap parity.
                    writeUleb(buf.opnds, emitLocalIdx(lit->second));
                } else {
                    // LVF_PARAM_UC / LVF_PARAM_UC_EXT: (id << 1) | isParam.
                    if (auto ucit = spvUcParamMap.find(argRoot); ucit != spvUcParamMap.end()) {
                        writeUleb(buf.opnds, (uint32_t(ucit->second.first) << 1u) | 1u);
                    } else if (auto git = spvToGlobalId.find(argRoot);
                            git != spvToGlobalId.end()) {
                        if (!dryRun) {
                            directGlobals.insert(git->second);
                        }
                        writeUleb(buf.opnds, (uint32_t(git->second) << 1u) | 0u);
                    } else {
                        outError = formatEntryOpId(prefix, ins->opcode(), ins->result_id(),
                                "missing global/param for OpFunctionCall UniformConstant argument");
                        return false;
                    }
                }
            }
            // 2. All value arguments in ascending parameter order.
            const uint32_t childDepth = (callOp == IrOp::ExprCall) ? (exprDepth + 1u) : 0u;
            for (uint32_t p = 0u; p < callee.paramCount; ++p) {
                const EncodedParamInfo& cp = callee.params[p];
                if (cp.flags != uint8_t(LVF_PARAM_VAL)) {
                    continue;
                }
                const int argWantHalf = isHalfPrec(cp.prec) ? 1 : 0;
                if (!emitValueExpr(ins->GetSingleWordInOperand(1u + p), argWantHalf, buf,
                        childDepth)) {
                    return false;
                }
            }
            return true;
        };

        emitInlineInstExpr = [&](Instruction* ins, BlockStreamBuf& buf,
                uint32_t exprDepth) -> bool {
            if (exprDepth >= kMaxEmitExprDepth) {
                outError = formatEntryOpId(prefix, ins->opcode(), ins->result_id(),
                        "expression nesting depth exceeds limit (256)");
                return false;
            }
            const spv::Op op = ins->opcode();
            const uint32_t rid = ins->result_id();
            uint16_t tyId = 0u;
            if (!lookupType(ins->type_id(), op, rid, tyId)) {
                return false;
            }
            const TypeRecord* tyRec = mb.tryGetType(tyId);
            if (!tyRec) {
                outError = formatEntryOpId(prefix, op, rid, "missing mapped result type");
                return false;
            }
            if (!dryRun) {
                entryUsedTypeIds.insert(tyId);
            }
            const PrecisionClass pc = precInfo.precOf(rid);
            const uint32_t tag = (uint32_t(tyId) << 2u) | uint32_t(pc);
            int childWantHalf = isHalfPrec(pc) ? 1
                    : (isFloat32Based(ctx, ins->type_id()) ? 0 : -1);

            const TypeRecord* subTy = (TypeKind(tyRec->kind) == TypeKind::Vector)
                    ? mb.tryGetType(tyRec->subTypeId) : nullptr;
            if (TypeKind(tyRec->kind) == TypeKind::Bool ||
                    (subTy && TypeKind(subTy->kind) == TypeKind::Bool)) {
                childWantHalf = 0;
                if (precInfo.closedRelaxed.count(rid) != 0u) {
                    childWantHalf = 1;
                } else if (isFloatComparisonOp(op) && ins->NumInOperands() == 2u) {
                    const uint32_t a0 = ins->GetSingleWordInOperand(0u);
                    const uint32_t a1 = ins->GetSingleWordInOperand(1u);
                    const bool h0 = isHalfPrec(effectivePrecOf(a0, defUse->GetDef(a0)));
                    const bool h1 = isHalfPrec(effectivePrecOf(a1, defUse->GetDef(a1)));
                    const bool c0 = spvToConstId.find(a0) != spvToConstId.end() &&
                            !precInfo.isUnsafeHalfConst(a0);
                    const bool c1 = spvToConstId.find(a1) != spvToConstId.end() &&
                            !precInfo.isUnsafeHalfConst(a1);
                    if ((h0 || h1) && (h0 || c0) && (h1 || c1)) {
                        childWantHalf = 1;
                    }
                }
            }
            if (op == spv::Op::OpDot && isHalfPrec(pc)) {
                childWantHalf = 1;
            }

            switch (op) {
                case spv::Op::OpFunctionCall: {
                    auto sit = sentinelCalls.find(ins);
                    if (sit == sentinelCalls.end()) {
                        return emitCallOp(ins, IrOp::ExprCall, buf, exprDepth);
                    }
                    const ResolvedSentinelCall& rsc = sit->second;
                    if (!dryRun) {
                        directGlobals.insert(rsc.uboGlobId);
                    }
                    buf.ops.push_back(uint8_t(IrOp::ExprClipSpaceFixup));
                    writeUleb(buf.opnds, uint32_t(rsc.uboGlobId) + 1u);
                    writeUleb(buf.opnds, rsc.fieldIdx);
                    if (rsc.posIsLocalVar) {
                        auto lit = spvVarToLocalIdx.find(rsc.posSpvId);
                        if (lit == spvVarToLocalIdx.end()) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "missing local variable for filament_uirClipSpaceFixup pos");
                            return false;
                        }
                        buf.ops.push_back(uint8_t(IrOp::ExprLoadLocal));
                        writeUleb(buf.opnds, (uint32_t(emitLocalIdx(lit->second)) << 2u) |
                                uint32_t(fnLocals[lit->second].precClass));
                        return true;
                    }
                    return emitValueExpr(rsc.posSpvId, 0, buf, exprDepth + 1u);
                }
                case spv::Op::OpLoad: {
                    bool ov = false;
                    const uint32_t ptrId = unwrapCopyObject(
                            defUse, ins->GetSingleWordInOperand(0u), ov);
                    if (ov) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "cyclic OpCopyObject on OpLoad pointer");
                        return false;
                    }
                    auto lit = spvVarToLocalIdx.find(ptrId);
                    if (lit != spvVarToLocalIdx.end()) {
                        if (fnLocals[lit->second].valueTypeId != tyId) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "OpLoad type mismatches local variable type");
                            return false;
                        }
                        buf.ops.push_back(uint8_t(IrOp::ExprLoadLocal));
                        writeUleb(buf.opnds,
                                (uint32_t(emitLocalIdx(lit->second)) << 2u) | uint32_t(pc));
                        return true;
                    }
                    auto git = spvToGlobalId.find(ptrId);
                    if (git != spvToGlobalId.end()) {
                        const GlobalRecord* gr = mb.tryGetGlobal(git->second);
                        if (!gr || gr->valueTypeId != tyId) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "OpLoad type mismatches global variable type");
                            return false;
                        }
                        buf.ops.push_back(uint8_t(IrOp::ExprLoadGlobal));
                        writeUleb(buf.opnds, (uint32_t(git->second) << 2u) | uint32_t(pc));
                        return true;
                    }
                    std::vector<uint32_t> flatIdxs;
                    const uint32_t baseId = flattenAccessChainChecked(defUse, ptrId, &flatIdxs, ov);
                    if (ov || flatIdxs.empty() || flatIdxs.size() > kMaxAccessChainIndices) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpLoad access chain index count out of range [1, 128]");
                        return false;
                    }
                    auto blit = spvVarToLocalIdx.find(baseId);
                    auto bgit = spvToGlobalId.find(baseId);
                    const bool isLocal = (blit != spvVarToLocalIdx.end());
                    if (!isLocal && bgit == spvToGlobalId.end()) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpLoad access chain base %" + std::to_string(baseId) +
                                " is neither a local nor a global variable");
                        return false;
                    }
                    buf.ops.push_back(uint8_t(
                            isLocal ? IrOp::ExprLoadChainLocal : IrOp::ExprLoadChainGlobal));
                    writeUleb(buf.opnds, isLocal ? emitLocalIdx(blit->second) : bgit->second);
                    writeUleb(buf.opnds, (uint32_t(flatIdxs.size()) << 2u) | uint32_t(pc));
                    for (uint32_t idxId : flatIdxs) {
                        if (!emitValueExpr(idxId, 0, buf, exprDepth + 1u)) {
                            return false;
                        }
                    }
                    return true;
                }
                case spv::Op::OpCompositeConstruct: {
                    const uint32_t arity = ins->NumInOperands();
                    buf.ops.push_back(uint8_t(IrOp::ExprConstruct));
                    writeUleb(buf.tags, tag);
                    writeUleb(buf.opnds, arity);
                    const bool isStructOrArr = TypeKind(tyRec->kind) == TypeKind::Struct ||
                            TypeKind(tyRec->kind) == TypeKind::Array;
                    for (uint32_t i = 0u; i < arity; ++i) {
                        if (!emitValueExpr(ins->GetSingleWordInOperand(i),
                                isStructOrArr ? 0 : childWantHalf, buf, exprDepth + 1u)) {
                            return false;
                        }
                    }
                    return true;
                }
                case spv::Op::OpCompositeExtract: {
                    const uint32_t compId = ins->GetSingleWordInOperand(0u);
                    Instruction* compDef = defUse->GetDef(compId);
                    if (!compDef) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpCompositeExtract references undefined composite");
                        return false;
                    }
                    uint16_t compTyId = 0u;
                    if (!lookupType(compDef->type_id(), op, rid, compTyId)) {
                        return false;
                    }
                    const TypeRecord* compTr = mb.tryGetType(compTyId);
                    const bool fromArray = compTr && TypeKind(compTr->kind) == TypeKind::Array;
                    const bool fromStruct = isStructBased(ctx, compDef->type_id());
                    // Value-typed OpTypeArray<float> stays High32 (spvUnsafeArray<float, N>);
                    // wrap RelaxedHalf16 extraction in ExprWidthCast so MSL sees half while GLSL
                    // and SPIR-V preserve mediump/RelaxedPrecision via RelaxedKeep32OnMsl.
                    const bool wrapArrayHalf = fromArray && !fromStruct &&
                            pc == PrecisionClass::RelaxedHalf16 &&
                            isFloat32Based(ctx, ins->type_id());
                    if (wrapArrayHalf) {
                        if (!dryRun) {
                            outStats.totalWidthCasts =
                                    saturatingAddU32(outStats.totalWidthCasts, 1u);
                        }
                        buf.ops.push_back(uint8_t(IrOp::ExprWidthCast));
                        writeUleb(buf.tags, tag);
                    }
                    const PrecisionClass extractPc =
                            wrapArrayHalf ? PrecisionClass::RelaxedKeep32OnMsl : pc;
                    const uint32_t numLit = ins->NumInOperands() - 1u;
                    buf.ops.push_back(uint8_t(IrOp::ExprExtract));
                    writeUleb(buf.opnds, (numLit << 2u) | uint32_t(extractPc));
                    for (uint32_t i = 0u; i < numLit; ++i) {
                        writeUleb(buf.opnds, ins->GetSingleWordInOperand(1u + i));
                    }
                    return emitValueExpr(compId, (fromStruct || fromArray) ? 0 : childWantHalf,
                            buf, exprDepth + 1u);
                }
                case spv::Op::OpCompositeInsert: {
                    const uint32_t valId = ins->GetSingleWordInOperand(0u);
                    const uint32_t compId = ins->GetSingleWordInOperand(1u);
                    const bool isStructOrArr = isStructBased(ctx, ins->type_id()) ||
                            TypeKind(tyRec->kind) == TypeKind::Array;
                    const uint32_t numLit = ins->NumInOperands() - 2u;
                    buf.ops.push_back(uint8_t(IrOp::ExprInsert));
                    writeUleb(buf.tags, tag);
                    writeUleb(buf.opnds, numLit);
                    for (uint32_t i = 0u; i < numLit; ++i) {
                        writeUleb(buf.opnds, ins->GetSingleWordInOperand(2u + i));
                    }
                    if (!emitValueExpr(valId, isStructOrArr ? 0 : childWantHalf, buf,
                            exprDepth + 1u)) {
                        return false;
                    }
                    return emitValueExpr(compId, isStructOrArr ? 0 : childWantHalf, buf,
                            exprDepth + 1u);
                }
                case spv::Op::OpVectorShuffle: {
                    const uint32_t v1 = ins->GetSingleWordInOperand(0u);
                    const uint32_t v2 = ins->GetSingleWordInOperand(1u);
                    const uint32_t len = ins->NumInOperands() - 2u;
                    Instruction* d1 = defUse->GetDef(v1);
                    if (!d1) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpVectorShuffle missing operand 0 definition");
                        return false;
                    }
                    uint16_t v1Ty = 0u;
                    if (!lookupType(d1->type_id(), op, rid, v1Ty)) {
                        return false;
                    }
                    const TypeRecord* t1 = mb.tryGetType(v1Ty);
                    const uint8_t v1Dim = t1->widthOrDim;
                    const uint16_t v1Elem = t1->subTypeId;
                    if (makeVectorType(v1Elem, uint8_t(len)) != tyId) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpVectorShuffle result type cannot be deduced by ExprSwizzle "
                                "(e.g. non-builtin 16-bit vector element type)");
                        return false;
                    }
                    bool anyUndef = false;
                    bool anyFromV2 = false;
                    for (uint32_t i = 0u; i < len; ++i) {
                        const uint32_t m = ins->GetSingleWordInOperand(2u + i);
                        if (m == 0xFFFFFFFFu) {
                            anyUndef = true;
                        } else if (m >= v1Dim) {
                            anyFromV2 = true;
                        }
                    }
                    // 0xFFFFFFFFu is forbidden in 1-vector packed form; emit 2-vector form.
                    const bool usesV2 = anyUndef || (v1 != v2 && anyFromV2);
                    buf.ops.push_back(uint8_t(IrOp::ExprSwizzle));
                    writeUleb(buf.opnds, len | (uint32_t(pc) << 3u) | (usesV2 ? 0u : 0x20u));
                    if (!usesV2) {
                        uint32_t packed = 0u;
                        for (uint32_t i = 0u; i < len; ++i) {
                            uint32_t lane = ins->GetSingleWordInOperand(2u + i);
                            if (v1 == v2 && lane >= v1Dim) {
                                lane -= v1Dim;
                            }
                            if (lane >= 4u) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "packed swizzle lane out of range [0, 3]");
                                return false;
                            }
                            packed |= (lane << (i * 2u));
                        }
                        writeUleb(buf.opnds, packed);
                        return emitValueExpr(v1, childWantHalf, buf, exprDepth + 1u);
                    }
                    for (uint32_t i = 0u; i < len; ++i) {
                        writeUleb(buf.opnds, ins->GetSingleWordInOperand(2u + i));
                    }
                    if (!emitValueExpr(v1, childWantHalf, buf, exprDepth + 1u)) {
                        return false;
                    }
                    return emitValueExpr(v2, childWantHalf, buf, exprDepth + 1u);
                }
                case spv::Op::OpVectorExtractDynamic: {
                    Instruction* vDef = defUse->GetDef(ins->GetSingleWordInOperand(0u));
                    if (!vDef) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpVectorExtractDynamic missing vector definition");
                        return false;
                    }
                    uint16_t vTy = 0u;
                    if (!lookupType(vDef->type_id(), op, rid, vTy)) {
                        return false;
                    }
                    const TypeRecord* vTr = mb.tryGetType(vTy);
                    if (!vTr || TypeKind(vTr->kind) != TypeKind::Vector ||
                            vTr->subTypeId != tyId) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpVectorExtractDynamic result type mismatch");
                        return false;
                    }
                    buf.ops.push_back(uint8_t(IrOp::ExprVecDynExtract));
                    writeUleb(buf.opnds, uint32_t(pc));
                    if (!emitValueExpr(ins->GetSingleWordInOperand(0u), childWantHalf, buf,
                            exprDepth + 1u)) {
                        return false;
                    }
                    return emitValueExpr(ins->GetSingleWordInOperand(1u), 0, buf, exprDepth + 1u);
                }
                case spv::Op::OpVectorInsertDynamic: {
                    Instruction* vDef = defUse->GetDef(ins->GetSingleWordInOperand(0u));
                    if (!vDef) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpVectorInsertDynamic missing vector definition");
                        return false;
                    }
                    uint16_t vTy = 0u;
                    if (!lookupType(vDef->type_id(), op, rid, vTy)) {
                        return false;
                    }
                    if (vTy != tyId) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "OpVectorInsertDynamic result type mismatch");
                        return false;
                    }
                    buf.ops.push_back(uint8_t(IrOp::ExprVecDynInsert));
                    writeUleb(buf.opnds, uint32_t(pc));
                    if (!emitValueExpr(ins->GetSingleWordInOperand(0u), childWantHalf, buf,
                            exprDepth + 1u)) {
                        return false;
                    }
                    if (!emitValueExpr(ins->GetSingleWordInOperand(1u), childWantHalf, buf,
                            exprDepth + 1u)) {
                        return false;
                    }
                    return emitValueExpr(ins->GetSingleWordInOperand(2u), 0, buf, exprDepth + 1u);
                }
                case spv::Op::OpSelect:
                    buf.ops.push_back(uint8_t(IrOp::ExprSelect));
                    writeUleb(buf.tags, tag);
                    if (!emitValueExpr(ins->GetSingleWordInOperand(0u), -1, buf, exprDepth + 1u)) {
                        return false;
                    }
                    if (!emitValueExpr(ins->GetSingleWordInOperand(1u), childWantHalf, buf,
                            exprDepth + 1u)) {
                        return false;
                    }
                    return emitValueExpr(ins->GetSingleWordInOperand(2u), childWantHalf, buf,
                            exprDepth + 1u);
                case spv::Op::OpExtInst: {
                    const uint32_t extOp = ins->GetSingleWordInOperand(1u);
                    const uint32_t arity = ins->NumInOperands() - 2u;
                    const int eIdx = glsl450ToUirExtOp(extOp);
                    if (eIdx < 0 || arity != kExtOpTable[eIdx].arity) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "unsupported GLSL.std.450 instruction");
                        return false;
                    }
                    const int argHalf = isHalfArithOp(ins, precInfo) ? childWantHalf : 0;
                    buf.ops.push_back(uint8_t(IrOp::ExprExtInst));
                    if (opNeedsExplicitTag(IrOp::ExprExtInst, uint32_t(eIdx))) {
                        writeUleb(buf.tags, tag);
                    } else {
                        Instruction* a0Def = defUse->GetDef(ins->GetSingleWordInOperand(2u));
                        if (!a0Def) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "OpExtInst missing arg0 definition");
                            return false;
                        }
                        uint16_t a0Ty = 0u;
                        if (!lookupType(a0Def->type_id(), op, rid, a0Ty)) {
                            return false;
                        }
                        uint16_t infTy = a0Ty;
                        switch (ExtRetRule(kExtOpTable[eIdx].retRule)) {
                            case ER_FLOAT: infTy = TYPE_FLOAT; break;
                            case ER_UINT:  infTy = TYPE_UINT; break;
                            case ER_VEC2:  infTy = TYPE_VEC2; break;
                            case ER_VEC4:  infTy = TYPE_VEC4; break;
                            default: break;
                        }
                        if (infTy != tyId) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "ExprExtInst deducible return type mismatch");
                            return false;
                        }
                    }
                    writeUleb(buf.opnds, (uint32_t(eIdx) << 2u) | uint32_t(pc));
                    for (uint32_t i = 0u; i < arity; ++i) {
                        if (!emitValueExpr(ins->GetSingleWordInOperand(2u + i), argHalf, buf,
                                exprDepth + 1u)) {
                            return false;
                        }
                    }
                    return true;
                }
                default: {
                    if (isTexOpOpcode(op)) {
                        ResolvedImageOperand ro{};
                        if (!resolveImageOperand(defUse, pe, mb, spvUcParamMap,
                                ins->GetSingleWordInOperand(0u), ro)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "failed to resolve global/parameter image/sampler operand");
                            return false;
                        }
                        const TypeRecord* sTy = mb.tryGetType(ro.valueTypeId);
                        if (!sTy) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "missing global/parameter type for ExprTexOp");
                            return false;
                        }
                        if (!ro.isParam && !dryRun) {
                            directGlobals.insert(ro.idx);
                        }
                        const uint16_t rawImgTy = (TypeKind(sTy->kind) == TypeKind::SampledImage)
                                ? sTy->subTypeId : ro.valueTypeId;
                        const bool hasDrefOrGather =
                                isTexOpWithDref(op) || op == spv::Op::OpImageGather;
                        const uint32_t optStart = hasDrefOrGather ? 3u : 2u;
                        const uint32_t imgMask = (ins->NumInOperands() > optStart)
                                ? ins->GetSingleWordInOperand(optStart) : 0u;
                        const uint32_t extraCnt = (ins->NumInOperands() > optStart)
                                ? (ins->NumInOperands() - optStart - 1u) : 0u;

                        buf.ops.push_back(uint8_t(IrOp::ExprTexOp));
                        writeUleb(buf.tags, tag);
                        writeUleb(buf.opnds, uint32_t(op));
                        writeUleb(buf.opnds, imgMask);
                        writeUleb(buf.opnds, ro.isParam
                                ? (filair::kSamplerParamFlag | uint32_t(ro.idx))
                                : uint32_t(ro.idx));
                        writeUleb(buf.opnds, rawImgTy);
                        writeUleb(buf.opnds, extraCnt);

                        if (!emitValueExpr(ins->GetSingleWordInOperand(1u), 0, buf,
                                exprDepth + 1u)) {
                            return false;
                        }
                        if (hasDrefOrGather && !emitValueExpr(ins->GetSingleWordInOperand(2u), 0,
                                buf, exprDepth + 1u)) {
                            return false;
                        }
                        for (uint32_t i = 0u; i < extraCnt; ++i) {
                            if (!emitValueExpr(ins->GetSingleWordInOperand(optStart + 1u + i), 0,
                                    buf, exprDepth + 1u)) {
                                return false;
                            }
                        }
                        return true;
                    }
                    if (isImageQueryOpcode(op)) {
                        ResolvedImageOperand ro{};
                        if (!resolveImageOperand(defUse, pe, mb, spvUcParamMap,
                                ins->GetSingleWordInOperand(0u), ro)) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "failed to resolve global/parameter image/sampler for image "
                                    "query");
                            return false;
                        }
                        const TypeRecord* sTy = mb.tryGetType(ro.valueTypeId);
                        if (!sTy) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "missing global/parameter type for ExprImageQuery");
                            return false;
                        }
                        if (!ro.isParam && !dryRun) {
                            directGlobals.insert(ro.idx);
                        }
                        const uint16_t rawImgTy = (TypeKind(sTy->kind) == TypeKind::SampledImage)
                                ? sTy->subTypeId : ro.valueTypeId;
                        const uint32_t hasLod = (op == spv::Op::OpImageQuerySizeLod ||
                                op == spv::Op::OpImageQueryLod) ? 1u : 0u;

                        buf.ops.push_back(uint8_t(IrOp::ExprImageQuery));
                        writeUleb(buf.tags, tag);
                        writeUleb(buf.opnds, uint32_t(op));
                        writeUleb(buf.opnds, ro.isParam
                                ? (filair::kSamplerParamFlag | uint32_t(ro.idx))
                                : uint32_t(ro.idx));
                        writeUleb(buf.opnds, rawImgTy);
                        writeUleb(buf.opnds, hasLod);
                        if (hasLod != 0u) {
                            return emitValueExpr(ins->GetSingleWordInOperand(1u), 0, buf,
                                    exprDepth + 1u);
                        }
                        return true;
                    }

                    const uint32_t arity = ins->NumInOperands();
                    const int opndHalf = isHalfArithOp(ins, precInfo) ? childWantHalf : 0;
                    if (arity == 1u) {
                        const int uIdx = spvToUirUnaryOp(uint32_t(op));
                        if (uIdx < 0) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "unsupported SPIR-V unary opcode");
                            return false;
                        }
                        buf.ops.push_back(uint8_t(IrOp::ExprSpvUnary));
                        if (opNeedsExplicitTag(IrOp::ExprSpvUnary, uint32_t(uIdx))) {
                            writeUleb(buf.tags, tag);
                        } else {
                            Instruction* aDef = defUse->GetDef(ins->GetSingleWordInOperand(0u));
                            if (!aDef) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "unary op missing operand definition");
                                return false;
                            }
                            uint16_t aTy = 0u;
                            if (!lookupType(aDef->type_id(), op, rid, aTy)) {
                                return false;
                            }
                            uint16_t infTy = aTy;
                            if (uIdx == UOP_ANY || uIdx == UOP_ALL) {
                                infTy = TYPE_BOOL;
                            } else if (uIdx == UOP_IS_NAN || uIdx == UOP_IS_INF) {
                                const TypeRecord* atr = mb.tryGetType(aTy);
                                infTy = (atr && TypeKind(atr->kind) == TypeKind::Vector &&
                                        atr->widthOrDim >= 2u && atr->widthOrDim <= 4u)
                                        ? uint16_t(TYPE_BOOL + atr->widthOrDim - 1u) : TYPE_BOOL;
                            } else if (uIdx == UOP_TRANSPOSE) {
                                const TypeRecord* atr = mb.tryGetType(aTy);
                                infTy = atr ? makeTransposedMatType(*atr) : uint16_t(TYPE_VOID);
                            }
                            if (infTy == TYPE_VOID || infTy != tyId) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "ExprSpvUnary deducible return type mismatch");
                                return false;
                            }
                        }
                        writeUleb(buf.opnds, (uint32_t(uIdx) << 2u) | uint32_t(pc));
                        return emitValueExpr(ins->GetSingleWordInOperand(0u), opndHalf, buf,
                                exprDepth + 1u);
                    }
                    if (arity == 2u) {
                        const int bIdx = spvToUirBinaryOp(uint32_t(op));
                        if (bIdx < 0) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "unsupported SPIR-V binary opcode");
                            return false;
                        }
                        buf.ops.push_back(uint8_t(IrOp::ExprSpvBinary));
                        if (opNeedsExplicitTag(IrOp::ExprSpvBinary, uint32_t(bIdx))) {
                            writeUleb(buf.tags, tag);
                        } else {
                            Instruction* aDef = defUse->GetDef(ins->GetSingleWordInOperand(0u));
                            if (!aDef) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "binary op missing operand 0 definition");
                                return false;
                            }
                            uint16_t aTy = 0u;
                            if (!lookupType(aDef->type_id(), op, rid, aTy)) {
                                return false;
                            }
                            const TypeRecord* atr = mb.tryGetType(aTy);
                            uint16_t infTy = aTy;
                            if ((kBinaryOpTable[bIdx].flags & BOF_CMP) != 0u) {
                                infTy = (atr && TypeKind(atr->kind) == TypeKind::Vector &&
                                        atr->widthOrDim >= 2u && atr->widthOrDim <= 4u)
                                        ? uint16_t(TYPE_BOOL + atr->widthOrDim - 1u) : TYPE_BOOL;
                            } else if (bIdx == BOP_DOT || bIdx == BOP_MAT_TIMES_V) {
                                infTy = atr ? atr->subTypeId : uint16_t(TYPE_VOID);
                            }
                            if (infTy == TYPE_VOID || infTy != tyId) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "ExprSpvBinary deducible return type mismatch");
                                return false;
                            }
                        }
                        writeUleb(buf.opnds, (uint32_t(bIdx) << 2u) | uint32_t(pc));
                        if (!emitValueExpr(ins->GetSingleWordInOperand(0u), opndHalf, buf,
                                exprDepth + 1u)) {
                            return false;
                        }
                        return emitValueExpr(ins->GetSingleWordInOperand(1u), opndHalf, buf,
                                exprDepth + 1u);
                    }
                    outError = formatEntryOpId(prefix, op, rid,
                            "unsupported SPIR-V expression opcode/arity");
                    return false;
                }
            }
        };

        auto emitHoistedCastStoresForDef = [&](uint32_t rid, uint16_t valTyId,
                BlockStreamBuf& buf) -> bool {
            for (int dh = 0; dh <= 1; ++dh) {
                auto hIt = hoistedCastLocal.find({ rid, dh != 0 });
                if (hIt != hoistedCastLocal.end()) {
                    const PrecisionClass dstPc = (dh != 0)
                            ? PrecisionClass::RelaxedHalf16 : PrecisionClass::High32;
                    if (!dryRun) {
                        outStats.totalWidthCasts = saturatingAddU32(outStats.totalWidthCasts, 1u);
                    }
                    if (++passStmtVisits > kMaxStmtVisits) {
                        outError = formatEntryOpId(prefix, spv::Op::OpStore, rid,
                                "statement count exceeds emitter limit (262144)");
                        return false;
                    }
                    buf.ops.push_back(uint8_t(IrOp::StmtStoreLocal));
                    writeUleb(buf.opnds, emitLocalIdx(hIt->second));
                    buf.ops.push_back(uint8_t(IrOp::ExprWidthCast));
                    writeUleb(buf.tags, (uint32_t(valTyId) << 2u) | uint32_t(dstPc));
                    if (!emitValueExpr(rid, -1, buf, 1u)) {
                        return false;
                    }
                }
            }
            return true;
        };

        auto emitBbInstructions = [&](BasicBlock* bb, BlockStreamBuf& buf, bool inContRegion,
                bool& outTerminatedByDiscard) -> bool {
            outTerminatedByDiscard = false;
            std::set<uint32_t> writtenVarsInBb;
            bool bbHasNonTrivialCall = false;
            for (const Instruction& ins : *bb) {
                const spv::Op iop = ins.opcode();
                if (iop == spv::Op::OpStore && elidedStores.count(&ins) == 0u) {
                    bool ov = false;
                    const uint32_t rootId = flattenAccessChainChecked(
                            defUse, ins.GetSingleWordInOperand(0u), nullptr, ov);
                    if (ov) {
                        outError = formatEntryOpId(prefix, spv::Op::OpStore, 0u,
                                "cyclic access chain on OpStore");
                        return false;
                    }
                    writtenVarsInBb.insert(rootId);
                } else if (iop == spv::Op::OpFunctionCall && sentinelCalls.count(&ins) == 0u) {
                    const uint32_t cid = ins.GetSingleWordInOperand(0u);
                    if (pe.killHelperFuncIds.count(cid) == 0u) {
                        bbHasNonTrivialCall = true;
                        if (!recordCallMutableLocalArgs(ins, writtenVarsInBb)) {
                            return false;
                        }
                    }
                }
            }

            for (Instruction& ins : *bb) {
                const spv::Op op = ins.opcode();
                const uint32_t rid = ins.result_id();

                if (op == spv::Op::OpVariable || op == spv::Op::OpAccessChain ||
                        op == spv::Op::OpInBoundsAccessChain || op == spv::Op::OpImage ||
                        op == spv::Op::OpSelectionMerge || op == spv::Op::OpLoopMerge ||
                        op == spv::Op::OpBranch || op == spv::Op::OpBranchConditional ||
                        op == spv::Op::OpSwitch || op == spv::Op::OpReturn ||
                        op == spv::Op::OpReturnValue ||
                        op == spv::Op::OpKill || op == spv::Op::OpTerminateInvocation ||
                        op == spv::Op::OpUnreachable || op == spv::Op::OpUndef ||
                        op == spv::Op::OpNop || op == spv::Op::OpLifetimeStart ||
                        op == spv::Op::OpLifetimeStop || op == spv::Op::OpLine ||
                        op == spv::Op::OpNoLine) {
                    continue;
                }
                if ((op == spv::Op::OpLoad || op == spv::Op::OpCopyObject) &&
                        isPointerOrOpaqueType(ins.type_id())) {
                    continue;
                }
                if (op == spv::Op::OpFunctionCall) {
                    const uint32_t calleeId = ins.GetSingleWordInOperand(0u);
                    if (pe.killHelperFuncIds.count(calleeId) != 0u) {
                        if (++passStmtVisits > kMaxStmtVisits) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "statement count exceeds emitter limit (262144)");
                            return false;
                        }
                        buf.ops.push_back(uint8_t(IrOp::StmtDiscard));
                        outTerminatedByDiscard = true;
                        return true;
                    }
                    if (sentinelCalls.count(&ins) == 0u) {
                        auto efit = encodedFuncs.find(calleeId);
                        if (efit != encodedFuncs.end() &&
                                (efit->second.retTypeId == TYPE_VOID || getUseCount(rid) == 0u)) {
                            if (++passStmtVisits > kMaxStmtVisits) {
                                outError = formatEntryOpId(prefix, op, rid,
                                        "statement count exceeds emitter limit (262144)");
                                return false;
                            }
                            if (!emitCallOp(&ins, IrOp::StmtCall, buf, 0u)) {
                                return false;
                            }
                            continue;
                        }
                    }
                }
                if (op == spv::Op::OpPhi) {
                    uint16_t tyId = 0u;
                    if (!lookupType(ins.type_id(), op, rid, tyId)) {
                        return false;
                    }
                    const PrecisionClass pc = precInfo.precOf(rid);
                    auto phIt = phiResToLocalIdx.find(rid);
                    if (phIt == phiResToLocalIdx.end()) {
                        outError = formatEntryOpId(prefix, op, rid, "missing OpPhi local slot");
                        return false;
                    }
                    const uint16_t lidx = phIt->second;
                    if (inContRegion && dryRun &&
                            promotedSsaToLocal.find(rid) == promotedSsaToLocal.end()) {
                        uint16_t plidx = 0u;
                        if (!allocLocal(ins.type_id(), pc, op, rid, plidx)) {
                            return false;
                        }
                        promotedSsaToLocal[rid] = plidx;
                    }
                    if (++passStmtVisits > kMaxStmtVisits) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "statement count exceeds emitter limit (262144)");
                        return false;
                    }
                    auto prIt = promotedSsaToLocal.find(rid);
                    if (prIt != promotedSsaToLocal.end()) {
                        buf.ops.push_back(uint8_t(IrOp::StmtStoreLocal));
                        writeUleb(buf.opnds, emitLocalIdx(prIt->second));
                        buf.ops.push_back(uint8_t(IrOp::ExprLoadLocal));
                        writeUleb(buf.opnds,
                                (uint32_t(emitLocalIdx(lidx)) << 2u) | uint32_t(pc));
                    } else {
                        if (!dryRun) {
                            outStats.totalLetBindings =
                                    saturatingAddU32(outStats.totalLetBindings, 1u);
                        }
                        buf.ops.push_back(uint8_t(IrOp::StmtLet));
                        buf.ops.push_back(uint8_t(IrOp::ExprLoadLocal));
                        writeUleb(buf.opnds,
                                (uint32_t(emitLocalIdx(lidx)) << 2u) | uint32_t(pc));
                        activeLetStack.push_back(rid);
                        emittedAsLetInPass.insert(rid);
                    }
                    foldedExprDepth[rid] = 1u;
                    if (!emitHoistedCastStoresForDef(rid, tyId, buf)) {
                        return false;
                    }
                    continue;
                }
                if (op == spv::Op::OpStore) {
                    if (elidedStores.count(&ins) != 0u) {
                        continue;
                    }
                    if (++passStmtVisits > kMaxStmtVisits) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "statement count exceeds emitter limit (262144)");
                        return false;
                    }
                    bool ov = false;
                    const uint32_t ptrId = unwrapCopyObject(
                            defUse, ins.GetSingleWordInOperand(0u), ov);
                    if (ov) {
                        outError = formatEntryOpId(prefix, op, rid,
                                "cyclic OpCopyObject on OpStore pointer");
                        return false;
                    }
                    const uint32_t valId = ins.GetSingleWordInOperand(1u);
                    auto lit = spvVarToLocalIdx.find(ptrId);
                    if (lit != spvVarToLocalIdx.end()) {
                        const uint16_t lidx = lit->second;
                        const int wantH = isHalfPrec(PrecisionClass(fnLocals[lidx].precClass))
                                ? 1 : 0;
                        buf.ops.push_back(uint8_t(IrOp::StmtStoreLocal));
                        writeUleb(buf.opnds, emitLocalIdx(lidx));
                        if (!emitValueExpr(valId, wantH, buf, 0u)) {
                            return false;
                        }
                    } else if (auto git = spvToGlobalId.find(ptrId); git != spvToGlobalId.end()) {
                        if (!dryRun) {
                            directGlobals.insert(git->second);
                        }
                        buf.ops.push_back(uint8_t(IrOp::StmtStoreGlobal));
                        writeUleb(buf.opnds, git->second);
                        if (!emitValueExpr(valId, 0, buf, 0u)) {
                            return false;
                        }
                    } else {
                        std::vector<uint32_t> flatIdxs;
                        const uint32_t baseId =
                                flattenAccessChainChecked(defUse, ptrId, &flatIdxs, ov);
                        if (ov || flatIdxs.empty() || flatIdxs.size() > kMaxAccessChainIndices) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "OpStore access chain index count out of range [1, 128]");
                            return false;
                        }
                        auto blit = spvVarToLocalIdx.find(baseId);
                        auto bgit = spvToGlobalId.find(baseId);
                        const bool isLocal = (blit != spvVarToLocalIdx.end());
                        if (!isLocal && bgit == spvToGlobalId.end()) {
                            outError = formatEntryOpId(prefix, op, rid,
                                    "OpStore access chain base %" + std::to_string(baseId) +
                                    " is neither a local nor a global variable");
                            return false;
                        }
                        if (!isLocal && !dryRun) {
                            directGlobals.insert(bgit->second);
                        }
                        buf.ops.push_back(uint8_t(
                                isLocal ? IrOp::StmtStoreChainLocal : IrOp::StmtStoreChainGlobal));
                        writeUleb(buf.opnds, isLocal ? emitLocalIdx(blit->second) : bgit->second);
                        writeUleb(buf.opnds, uint32_t(flatIdxs.size()));
                        for (uint32_t idxId : flatIdxs) {
                            if (!emitValueExpr(idxId, 0, buf, 0u)) {
                                return false;
                            }
                        }
                        if (!emitValueExpr(valId, 0, buf, 0u)) {
                            return false;
                        }
                    }
                    continue;
                }

                // Every remaining opcode was already verified pure value-producing upfront.
                if (rid == 0u || getUseCount(rid) == 0u) {
                    continue;
                }
                if (canFoldInlineInBb(&ins, bb->id(), writtenVarsInBb, bbHasNonTrivialCall)) {
                    foldedExprDepth[rid] = estimateFoldedDepth(&ins);
                    continue;
                }

                uint16_t tyId = 0u;
                if (!lookupType(ins.type_id(), op, rid, tyId)) {
                    return false;
                }
                const PrecisionClass pc = effectivePrecOf(rid, &ins);
                if (inContRegion && dryRun &&
                        promotedSsaToLocal.find(rid) == promotedSsaToLocal.end()) {
                    uint16_t plidx = 0u;
                    if (!allocLocal(ins.type_id(), pc, op, rid, plidx)) {
                        return false;
                    }
                    promotedSsaToLocal[rid] = plidx;
                }
                if (++passStmtVisits > kMaxStmtVisits) {
                    outError = formatEntryOpId(prefix, op, rid,
                            "statement count exceeds emitter limit (262144)");
                    return false;
                }
                auto prIt = promotedSsaToLocal.find(rid);
                if (prIt != promotedSsaToLocal.end()) {
                    buf.ops.push_back(uint8_t(IrOp::StmtStoreLocal));
                    writeUleb(buf.opnds, emitLocalIdx(prIt->second));
                    if (!emitInlineInstExpr(&ins, buf, 0u)) {
                        return false;
                    }
                } else {
                    if (!dryRun) {
                        outStats.totalLetBindings =
                                saturatingAddU32(outStats.totalLetBindings, 1u);
                    }
                    buf.ops.push_back(uint8_t(IrOp::StmtLet));
                    if (!emitInlineInstExpr(&ins, buf, 0u)) {
                        return false;
                    }
                    activeLetStack.push_back(rid);
                    emittedAsLetInPass.insert(rid);
                }
                foldedExprDepth[rid] = 1u;
                if (!emitHoistedCastStoresForDef(rid, tyId, buf)) {
                    return false;
                }
            }

            auto pit = predPhiStores.find(bb->id());
            if (pit != predPhiStores.end()) {
                for (const PhiEdgeStore& ps : pit->second) {
                    if (++passStmtVisits > kMaxStmtVisits) {
                        outError = formatEntryOpId(prefix, spv::Op::OpPhi, bb->id(),
                                "statement count exceeds emitter limit (262144)");
                        return false;
                    }
                    buf.ops.push_back(uint8_t(IrOp::StmtStoreLocal));
                    writeUleb(buf.opnds, emitLocalIdx(ps.localIdx));
                    if (!emitValueExpr(ps.valSpvId, ps.dstHalf ? 1 : 0, buf, 0u)) {
                        return false;
                    }
                }
            }
            return true;
        };

        auto internIfFinal = [&](const BlockStreamBuf& b, uint32_t& outId) -> bool {
            if (dryRun) {
                outId = 0u;
                return true;
            }
            return mb.internBlock(b.ops, b.tags, b.opnds, outId, outError);
        };

        auto isForbiddenOuterBreak = [&](uint32_t targetId) noexcept -> bool {
            for (uint32_t fid : forbiddenOuterBreaks) {
                if (fid == targetId) {
                    return true;
                }
            }
            return false;
        };

        auto continueConstructNeedsHoist = [&](uint32_t lCont, uint32_t lHdr,
                uint32_t lMerge) -> bool {
            std::vector<uint32_t> worklist;
            std::unordered_set<uint32_t> visited;
            worklist.push_back(lCont);
            visited.insert(lCont);
            while (!worklist.empty()) {
                const uint32_t bid = worklist.back();
                worklist.pop_back();
                auto bit = bbMap.find(bid);
                if (bit == bbMap.end() || !bit->second) {
                    continue;
                }
                const BasicBlock* cbb = bit->second;
                for (const Instruction& ins : *cbb) {
                    const spv::Op iop = ins.opcode();
                    if (iop == spv::Op::OpFunctionCall && ins.NumInOperands() >= 1u &&
                            hasSingleWordOperand(ins, 0u) &&
                            pe.killHelperFuncIds.count(ins.GetSingleWordInOperand(0u)) != 0u) {
                        return true;
                    }
                    if (iop == spv::Op::OpKill || iop == spv::Op::OpTerminateInvocation ||
                            iop == spv::Op::OpReturn || iop == spv::Op::OpReturnValue) {
                        return true;
                    }
                }
                const Instruction* cterm = cbb->terminator();
                if (!cterm) {
                    continue;
                }
                auto checkSucc = [&](uint32_t succ) -> bool {
                    if (succ == lMerge) {
                        return true;
                    }
                    if (succ != 0u && succ != lHdr && visited.insert(succ).second) {
                        worklist.push_back(succ);
                    }
                    return false;
                };
                const spv::Op top = cterm->opcode();
                if (top == spv::Op::OpBranch) {
                    if (cterm->NumInOperands() >= 1u && hasSingleWordOperand(*cterm, 0u) &&
                            checkSucc(cterm->GetSingleWordInOperand(0u))) {
                        return true;
                    }
                } else if (top == spv::Op::OpBranchConditional) {
                    if (cterm->NumInOperands() >= 3u && hasSingleWordOperand(*cterm, 1u) &&
                            hasSingleWordOperand(*cterm, 2u)) {
                        if (checkSucc(cterm->GetSingleWordInOperand(1u)) ||
                                checkSucc(cterm->GetSingleWordInOperand(2u))) {
                            return true;
                        }
                    }
                } else if (top == spv::Op::OpSwitch) {
                    if (cterm->NumInOperands() >= 2u && hasSingleWordOperand(*cterm, 1u) &&
                            checkSucc(cterm->GetSingleWordInOperand(1u))) {
                        return true;
                    }
                    for (uint32_t oi = 3u; oi < cterm->NumInOperands(); oi += 2u) {
                        if (hasSingleWordOperand(*cterm, oi) &&
                                checkSucc(cterm->GetSingleWordInOperand(oi))) {
                            return true;
                        }
                    }
                }
            }
            return false;
        };

        std::function<bool(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, bool,
                BlockStreamBuf*, uint32_t, uint32_t&)> buildRegion;
        buildRegion = [&](uint32_t curId, uint32_t stopId, uint32_t loopHdrId,
                uint32_t loopBreakId, uint32_t loopContId, bool inContRegion,
                BlockStreamBuf* appendInto, uint32_t blockDepth, uint32_t& outBlkId) -> bool {
            outBlkId = 0u;
            if (!appendInto) {
                if (blockDepth >= kMaxBlockDepth) {
                    outError = formatEntryOpId(prefix, spv::Op::OpLabel, curId,
                            "structured block nesting depth exceeds limit (64)");
                    return false;
                }
                if (++passBlockVisits > kMaxBlockVisits) {
                    outError = formatEntryOpId(prefix, spv::Op::OpLabel, curId,
                            "structured block visit count exceeds limit (65536)");
                    return false;
                }
            }

            BlockStreamBuf localBuf;
            BlockStreamBuf& buf = appendInto ? *appendInto : localBuf;
            const size_t savedLetDepth = activeLetStack.size();
            std::unordered_set<uint32_t> visitedInRegion;

            while (curId != 0u && curId != stopId) {
                if (curId == loopBreakId) {
                    if (++passStmtVisits > kMaxStmtVisits) {
                        outError = formatEntryOpId(prefix, spv::Op::OpBranch, curId,
                                "statement count exceeds emitter limit (262144)");
                        return false;
                    }
                    buf.ops.push_back(uint8_t(IrOp::StmtBreak));
                    break;
                }
                if (curId == loopContId) {
                    if (++passStmtVisits > kMaxStmtVisits) {
                        outError = formatEntryOpId(prefix, spv::Op::OpBranch, curId,
                                "statement count exceeds emitter limit (262144)");
                        return false;
                    }
                    buf.ops.push_back(uint8_t(IrOp::StmtContinue));
                    if (!loopHasContStack.empty()) {
                        loopHasContStack.back() = true;
                    }
                    break;
                }
                if (isForbiddenOuterBreak(curId)) {
                    outError = formatEntryOpId(prefix, spv::Op::OpBranch, curId,
                            "switch case branches directly to an enclosing loop break target");
                    return false;
                }
                if (!visitedInRegion.insert(curId).second) {
                    outError = formatEntryOpId(prefix, spv::Op::OpLabel, curId,
                            "unstructured control-flow cycle detected without OpLoopMerge");
                    return false;
                }

                auto bbit = bbMap.find(curId);
                if (bbit == bbMap.end() || !bbit->second) {
                    outError = formatEntryOpId(prefix, spv::Op::OpLabel, curId,
                            "branch target basic block not found");
                    return false;
                }
                BasicBlock* bb = bbit->second;
                Instruction* merge = bb->GetMergeInst();
                Instruction* term = bb->terminator();
                if (!term) {
                    outError = formatEntryOpId(prefix, spv::Op::OpLabel, curId,
                            "basic block is missing terminator instruction");
                    return false;
                }

                if (merge && merge->opcode() == spv::Op::OpLoopMerge) {
                    const uint32_t lMerge = merge->GetSingleWordInOperand(0u);
                    const uint32_t lCont = merge->GetSingleWordInOperand(1u);
                    const bool hoistCont = (lCont != curId) &&
                            continueConstructNeedsHoist(lCont, curId, lMerge);
                    uint16_t hoistFlagIdx = 0u;
                    if (hoistCont) {
                        auto flIt = loopContFlagLocal.find(curId);
                        if (flIt != loopContFlagLocal.end()) {
                            hoistFlagIdx = flIt->second;
                        } else {
                            if (!allocBoolLocal(spv::Op::OpLoopMerge, curId, hoistFlagIdx)) {
                                return false;
                            }
                            loopContFlagLocal[curId] = hoistFlagIdx;
                        }
                        if (++passStmtVisits > kMaxStmtVisits) {
                            outError = formatEntryOpId(prefix, spv::Op::OpLoopMerge, curId,
                                    "statement count exceeds emitter limit (262144)");
                            return false;
                        }
                        buf.ops.push_back(uint8_t(IrOp::StmtStoreLocal));
                        writeUleb(buf.opnds, emitLocalIdx(hoistFlagIdx));
                        buf.ops.push_back(uint8_t(IrOp::ExprConst));
                        writeUleb(buf.opnds, uint32_t(CONST_FALSE) << 1u);
                    }

                    BlockStreamBuf bodyBuf;
                    const size_t bodyLetSave = activeLetStack.size();
                    loopHasContStack.push_back(false);

                    bool discInHdr = false;
                    if (!emitBbInstructions(bb, bodyBuf, false, discInHdr)) {
                        return false;
                    }

                    uint32_t bodyNext = 0u;
                    if (!discInHdr) {
                        if (term->opcode() == spv::Op::OpBranch) {
                            bodyNext = term->GetSingleWordInOperand(0u);
                        } else if (term->opcode() == spv::Op::OpBranchConditional) {
                            const uint32_t condId = term->GetSingleWordInOperand(0u);
                            const uint32_t tId = term->GetSingleWordInOperand(1u);
                            const uint32_t fId = term->GetSingleWordInOperand(2u);
                            if (tId == fId) {
                                bodyNext = tId;
                            } else if (fId == lMerge) {
                                BlockStreamBuf brkBuf;
                                brkBuf.ops.push_back(uint8_t(IrOp::StmtBreak));
                                uint32_t brkBlk = 0u;
                                if (!internIfFinal(brkBuf, brkBlk)) {
                                    return false;
                                }
                                bodyBuf.ops.push_back(uint8_t(IrOp::StmtIfElse));
                                writeUleb(bodyBuf.opnds, brkBlk + 1u);
                                writeUleb(bodyBuf.opnds, 0u);
                                bodyBuf.ops.push_back(uint8_t(IrOp::ExprSpvUnary));
                                writeUleb(bodyBuf.opnds, (uint32_t(UOP_LOGICAL_NOT) << 2u) |
                                        uint32_t(PrecisionClass::High32));
                                if (!emitValueExpr(condId, -1, bodyBuf, 1u)) {
                                    return false;
                                }
                                bodyNext = tId;
                            } else if (tId == lMerge) {
                                BlockStreamBuf brkBuf;
                                brkBuf.ops.push_back(uint8_t(IrOp::StmtBreak));
                                uint32_t brkBlk = 0u;
                                if (!internIfFinal(brkBuf, brkBlk)) {
                                    return false;
                                }
                                bodyBuf.ops.push_back(uint8_t(IrOp::StmtIfElse));
                                writeUleb(bodyBuf.opnds, brkBlk + 1u);
                                writeUleb(bodyBuf.opnds, 0u);
                                if (!emitValueExpr(condId, -1, bodyBuf, 0u)) {
                                    return false;
                                }
                                bodyNext = fId;
                            } else {
                                outError = formatEntryOpId(prefix, term->opcode(), curId,
                                        "loop header OpBranchConditional must exit to loop merge");
                                return false;
                            }
                        } else {
                            outError = formatEntryOpId(prefix, term->opcode(), curId,
                                    "unsupported loop header terminator");
                            return false;
                        }

                        if (bodyNext == lMerge) {
                            bodyBuf.ops.push_back(uint8_t(IrOp::StmtBreak));
                        } else if (bodyNext != 0u && bodyNext != lCont) {
                            uint32_t ignored = 0u;
                            if (!buildRegion(bodyNext, lCont, curId, lMerge, lCont, false,
                                    &bodyBuf, blockDepth + 1u, ignored)) {
                                return false;
                            }
                        }
                    }

                    activeLetStack.resize(bodyLetSave);
                    const bool bodyHasCont = loopHasContStack.back();
                    loopHasContStack.pop_back();

                    uint32_t contBlkPlus1 = 0u;
                    uint32_t loopFlags = 0u;
                    if (hoistCont) {
                        if (blockDepth + 2u >= kMaxBlockDepth) {
                            outError = formatEntryOpId(prefix, spv::Op::OpLoopMerge, lCont,
                                    "structured block nesting depth exceeds limit (64)");
                            return false;
                        }
                        if (++passBlockVisits > kMaxBlockVisits) {
                            outError = formatEntryOpId(prefix, spv::Op::OpLoopMerge, lCont,
                                    "structured block visit count exceeds limit (65536)");
                            return false;
                        }
                        if (++passStmtVisits > kMaxStmtVisits) {
                            outError = formatEntryOpId(prefix, spv::Op::OpLoopMerge, lCont,
                                    "statement count exceeds emitter limit (262144)");
                            return false;
                        }
                        // Build hoisted continue after header/body so cross-block SSA defs
                        // from header/body are already in emittedAsLetInPass and get promoted
                        // to locals, then prepend `if (flag) { flag = false; <lCont>; }`.
                        BlockStreamBuf hoistContBuf;
                        hoistContBuf.ops.push_back(uint8_t(IrOp::StmtStoreLocal));
                        writeUleb(hoistContBuf.opnds, emitLocalIdx(hoistFlagIdx));
                        hoistContBuf.ops.push_back(uint8_t(IrOp::ExprConst));
                        writeUleb(hoistContBuf.opnds, uint32_t(CONST_FALSE) << 1u);
                        const size_t hoistLetSave = activeLetStack.size();
                        uint32_t ignoredCont = 0u;
                        if (!buildRegion(lCont, curId, curId, lMerge, 0u, false, &hoistContBuf,
                                blockDepth + 2u, ignoredCont)) {
                            return false;
                        }
                        activeLetStack.resize(hoistLetSave);
                        uint32_t hoistContBlk = 0u;
                        if (!internIfFinal(hoistContBuf, hoistContBlk)) {
                            return false;
                        }

                        if (++passStmtVisits > kMaxStmtVisits) {
                            outError = formatEntryOpId(prefix, spv::Op::OpLoopMerge, curId,
                                    "statement count exceeds emitter limit (262144)");
                            return false;
                        }
                        BlockStreamBuf prefixBodyBuf;
                        prefixBodyBuf.ops.push_back(uint8_t(IrOp::StmtIfElse));
                        writeUleb(prefixBodyBuf.opnds, hoistContBlk + 1u);
                        writeUleb(prefixBodyBuf.opnds, 0u);
                        prefixBodyBuf.ops.push_back(uint8_t(IrOp::ExprLoadLocal));
                        writeUleb(prefixBodyBuf.opnds,
                                (uint32_t(emitLocalIdx(hoistFlagIdx)) << 2u) |
                                uint32_t(PrecisionClass::High32));
                        prefixBodyBuf.ops.insert(prefixBodyBuf.ops.end(),
                                bodyBuf.ops.begin(), bodyBuf.ops.end());
                        prefixBodyBuf.tags.insert(prefixBodyBuf.tags.end(),
                                bodyBuf.tags.begin(), bodyBuf.tags.end());
                        prefixBodyBuf.opnds.insert(prefixBodyBuf.opnds.end(),
                                bodyBuf.opnds.begin(), bodyBuf.opnds.end());
                        bodyBuf = std::move(prefixBodyBuf);

                        if (++passBlockVisits > kMaxBlockVisits) {
                            outError = formatEntryOpId(prefix, spv::Op::OpLoopMerge, lCont,
                                    "structured block visit count exceeds limit (65536)");
                            return false;
                        }
                        if (++passStmtVisits > kMaxStmtVisits) {
                            outError = formatEntryOpId(prefix, spv::Op::OpLoopMerge, lCont,
                                    "statement count exceeds emitter limit (262144)");
                            return false;
                        }
                        BlockStreamBuf trampContBuf;
                        trampContBuf.ops.push_back(uint8_t(IrOp::StmtStoreLocal));
                        writeUleb(trampContBuf.opnds, emitLocalIdx(hoistFlagIdx));
                        trampContBuf.ops.push_back(uint8_t(IrOp::ExprConst));
                        writeUleb(trampContBuf.opnds, uint32_t(CONST_TRUE) << 1u);
                        uint32_t cBlk = 0u;
                        if (!internIfFinal(trampContBuf, cBlk)) {
                            return false;
                        }
                        contBlkPlus1 = dryRun ? 1u : (cBlk + 1u);
                        loopFlags |= kLoopFlagPureStores;
                    } else if (lCont != curId) {
                        uint32_t cBlk = 0u;
                        if (!buildRegion(lCont, curId, curId, 0u, 0u, true, nullptr,
                                blockDepth + 1u, cBlk)) {
                            return false;
                        }
                        if (!dryRun) {
                            if (cBlk >= mb.blocks.size()) {
                                outError = formatEntryOpId(prefix, spv::Op::OpLoopMerge, lCont,
                                        "internal error: continue block index out of range");
                                return false;
                            }
                            const RawBlockRecord& crb = mb.blocks[cBlk];
                            if (crb.opCount > 0u) {
                                contBlkPlus1 = cBlk + 1u;
                                bool pureStores = true;
                                for (uint16_t k = 0u; k < crb.opCount; ++k) {
                                    const uint8_t bop = mb.opcodes[crb.opStart + k];
                                    if (bop == 0u || (bop >= 5u && bop <= 13u) || bop >= 34u) {
                                        pureStores = false;
                                        break;
                                    }
                                }
                                if (pureStores) {
                                    loopFlags |= kLoopFlagPureStores;
                                }
                            }
                        } else {
                            contBlkPlus1 = 1u;
                        }
                    }
                    if (bodyHasCont) {
                        loopFlags |= kLoopFlagBodyHasContinue;
                    }

                    uint32_t bodyBlkId = 0u;
                    if (!internIfFinal(bodyBuf, bodyBlkId)) {
                        return false;
                    }
                    if (++passStmtVisits > kMaxStmtVisits) {
                        outError = formatEntryOpId(prefix, spv::Op::OpLoopMerge, curId,
                                "statement count exceeds emitter limit (262144)");
                        return false;
                    }
                    buf.ops.push_back(uint8_t(IrOp::StmtLoop));
                    writeUleb(buf.opnds, bodyBlkId);
                    writeUleb(buf.opnds, contBlkPlus1);
                    writeUleb(buf.opnds, loopFlags);

                    curId = lMerge;
                    continue;
                }

                bool terminatedByDiscard = false;
                if (!emitBbInstructions(bb, buf, inContRegion, terminatedByDiscard)) {
                    return false;
                }
                if (terminatedByDiscard) {
                    curId = 0u;
                    break;
                }

                if (merge && merge->opcode() == spv::Op::OpSelectionMerge &&
                        term->opcode() == spv::Op::OpBranchConditional) {
                    const uint32_t selMerge = merge->GetSingleWordInOperand(0u);
                    const uint32_t condId = term->GetSingleWordInOperand(0u);
                    const uint32_t tId = term->GetSingleWordInOperand(1u);
                    const uint32_t fId = term->GetSingleWordInOperand(2u);

                    if (tId == fId) {
                        curId = tId;
                        continue;
                    }
                    if (++passStmtVisits > kMaxStmtVisits) {
                        outError = formatEntryOpId(prefix, term->opcode(), curId,
                                "statement count exceeds emitter limit (262144)");
                        return false;
                    }
                    if (tId == selMerge) {
                        uint32_t fBlk = 0u;
                        if (!buildRegion(fId, selMerge, loopHdrId, loopBreakId, loopContId,
                                inContRegion, nullptr, blockDepth + 1u, fBlk)) {
                            return false;
                        }
                        buf.ops.push_back(uint8_t(IrOp::StmtIfElse));
                        writeUleb(buf.opnds, fBlk + 1u);
                        writeUleb(buf.opnds, 0u);
                        buf.ops.push_back(uint8_t(IrOp::ExprSpvUnary));
                        writeUleb(buf.opnds, (uint32_t(UOP_LOGICAL_NOT) << 2u) |
                                uint32_t(PrecisionClass::High32));
                        if (!emitValueExpr(condId, -1, buf, 1u)) {
                            return false;
                        }
                    } else if (fId == selMerge) {
                        uint32_t tBlk = 0u;
                        if (!buildRegion(tId, selMerge, loopHdrId, loopBreakId, loopContId,
                                inContRegion, nullptr, blockDepth + 1u, tBlk)) {
                            return false;
                        }
                        buf.ops.push_back(uint8_t(IrOp::StmtIfElse));
                        writeUleb(buf.opnds, tBlk + 1u);
                        writeUleb(buf.opnds, 0u);
                        if (!emitValueExpr(condId, -1, buf, 0u)) {
                            return false;
                        }
                    } else {
                        uint32_t tBlk = 0u;
                        uint32_t fBlk = 0u;
                        if (!buildRegion(tId, selMerge, loopHdrId, loopBreakId, loopContId,
                                inContRegion, nullptr, blockDepth + 1u, tBlk) ||
                                !buildRegion(fId, selMerge, loopHdrId, loopBreakId, loopContId,
                                        inContRegion, nullptr, blockDepth + 1u, fBlk)) {
                            return false;
                        }
                        buf.ops.push_back(uint8_t(IrOp::StmtIfElse));
                        writeUleb(buf.opnds, tBlk + 1u);
                        writeUleb(buf.opnds, fBlk + 1u);
                        if (!emitValueExpr(condId, -1, buf, 0u)) {
                            return false;
                        }
                    }
                    curId = selMerge;
                    continue;
                }

                if (merge && merge->opcode() == spv::Op::OpSelectionMerge &&
                        term->opcode() == spv::Op::OpSwitch) {
                    const uint32_t selMerge = merge->GetSingleWordInOperand(0u);
                    const uint32_t selId = term->GetSingleWordInOperand(0u);
                    const uint32_t defTarget = term->GetSingleWordInOperand(1u);
                    const uint32_t numCases = (term->NumInOperands() - 2u) / 2u;

                    if (numCases > kMaxSwitchCasesPerSwitch) {
                        outError = formatEntryOpId(prefix, spv::Op::OpSwitch, curId,
                                "OpSwitch case count (" + std::to_string(numCases) +
                                ") exceeds limit (32766)");
                        return false;
                    }
                    if (numCases > kMaxCumulativeSwitchCases - activeSwitchCases) {
                        outError = formatEntryOpId(prefix, spv::Op::OpSwitch, curId,
                                "cumulative nested OpSwitch case count exceeds limit (65536)");
                        return false;
                    }

                    Instruction* selDef = defUse->GetDef(selId);
                    if (!selDef) {
                        outError = formatEntryOpId(prefix, spv::Op::OpSwitch, selId,
                                "OpSwitch selector is undefined");
                        return false;
                    }
                    uint16_t selTid = 0u;
                    if (!lookupType(selDef->type_id(), spv::Op::OpSwitch, selId, selTid)) {
                        return false;
                    }
                    const TypeRecord* selTr = mb.tryGetType(selTid);
                    if (!selTr || (TypeKind(selTr->kind) != TypeKind::Int &&
                            TypeKind(selTr->kind) != TypeKind::UInt) ||
                            (selTr->widthOrDim != 16u && selTr->widthOrDim != 32u)) {
                        outError = formatEntryOpId(prefix, spv::Op::OpSwitch, selId,
                                "OpSwitch selector must be a 16-bit or 32-bit integer");
                        return false;
                    }
                    const bool isSigned16Sel = (TypeKind(selTr->kind) == TypeKind::Int &&
                            selTr->widthOrDim == 16u);

                    struct SwitchCase {
                        int32_t lit;
                        uint32_t targetId;
                        uint32_t blkPlus1;
                    };
                    std::vector<SwitchCase> cases(numCases);
                    std::unordered_set<uint32_t> seenCaseLits;
                    seenCaseLits.reserve(numCases);
                    for (uint32_t ci = 0u; ci < numCases; ++ci) {
                        const uint32_t rawLit = term->GetSingleWordInOperand(2u + ci * 2u);
                        const int32_t litVal = isSigned16Sel
                                ? int32_t(int16_t(rawLit & 0xFFFFu)) : int32_t(rawLit);
                        if (!seenCaseLits.insert(uint32_t(litVal)).second) {
                            outError = formatEntryOpId(prefix, spv::Op::OpSwitch, curId,
                                    "duplicate OpSwitch case literal " + std::to_string(litVal));
                            return false;
                        }
                        cases[ci].lit = litVal;
                        cases[ci].targetId = term->GetSingleWordInOperand(2u + ci * 2u + 1u);
                        cases[ci].blkPlus1 = 0u;
                    }

                    const bool pushedOuterBreak = (loopBreakId != 0u && loopBreakId != selMerge);
                    if (pushedOuterBreak) {
                        forbiddenOuterBreaks.push_back(loopBreakId);
                    }
                    activeSwitchCases += numCases;

                    struct CachedTarget {
                        uint32_t blkId;
                        bool hasContinue;
                    };
                    std::unordered_map<uint32_t, CachedTarget> targetCache;
                    auto buildSwitchTarget = [&](uint32_t targetId, uint32_t& outPlus1) -> bool {
                        if (targetId == selMerge) {
                            outPlus1 = 0u;
                            return true;
                        }
                        auto tcit = targetCache.find(targetId);
                        if (tcit != targetCache.end()) {
                            if (!loopHasContStack.empty() && tcit->second.hasContinue) {
                                loopHasContStack.back() = true;
                            }
                            outPlus1 = tcit->second.blkId + 1u;
                            return true;
                        }
                        bool prevCont = false;
                        if (!loopHasContStack.empty()) {
                            prevCont = loopHasContStack.back();
                            loopHasContStack.back() = false;
                        }
                        uint32_t blkId = 0u;
                        const bool ok = buildRegion(targetId, selMerge, loopHdrId, selMerge,
                                loopContId, inContRegion, nullptr, blockDepth + 1u, blkId);
                        bool targetCont = false;
                        if (!loopHasContStack.empty()) {
                            targetCont = loopHasContStack.back();
                            loopHasContStack.back() = prevCont || targetCont;
                        }
                        if (!ok) {
                            return false;
                        }
                        targetCache.emplace(targetId, CachedTarget{ blkId, targetCont });
                        outPlus1 = blkId + 1u;
                        return true;
                    };

                    uint32_t defBlkPlus1 = 0u;
                    bool swOk = buildSwitchTarget(defTarget, defBlkPlus1);
                    for (uint32_t ci = 0u; swOk && ci < numCases; ++ci) {
                        swOk = buildSwitchTarget(cases[ci].targetId, cases[ci].blkPlus1);
                    }
                    activeSwitchCases -= numCases;
                    if (pushedOuterBreak) {
                        forbiddenOuterBreaks.pop_back();
                    }
                    if (!swOk) {
                        return false;
                    }

                    if (++passStmtVisits > kMaxStmtVisits) {
                        outError = formatEntryOpId(prefix, spv::Op::OpSwitch, curId,
                                "statement count exceeds emitter limit (262144)");
                        return false;
                    }
                    buf.ops.push_back(uint8_t(IrOp::StmtSwitch));
                    writeUleb(buf.opnds, defBlkPlus1);
                    writeUleb(buf.opnds, numCases);
                    for (uint32_t ci = 0u; ci < numCases; ++ci) {
                        writeSleb(buf.opnds, cases[ci].lit);
                        writeUleb(buf.opnds, cases[ci].blkPlus1);
                    }
                    if (!emitValueExpr(selId, 0, buf, 0u)) {
                        return false;
                    }
                    curId = selMerge;
                    continue;
                }

                switch (term->opcode()) {
                    case spv::Op::OpBranch:
                        curId = term->GetSingleWordInOperand(0u);
                        break;
                    case spv::Op::OpBranchConditional: {
                        const uint32_t condId = term->GetSingleWordInOperand(0u);
                        const uint32_t tId = term->GetSingleWordInOperand(1u);
                        const uint32_t fId = term->GetSingleWordInOperand(2u);
                        if (tId == fId) {
                            curId = tId;
                        } else if (fId == loopBreakId && loopBreakId != 0u) {
                            BlockStreamBuf brkBuf;
                            brkBuf.ops.push_back(uint8_t(IrOp::StmtBreak));
                            uint32_t brkBlk = 0u;
                            if (!internIfFinal(brkBuf, brkBlk)) {
                                return false;
                            }
                            buf.ops.push_back(uint8_t(IrOp::StmtIfElse));
                            writeUleb(buf.opnds, brkBlk + 1u);
                            writeUleb(buf.opnds, 0u);
                            buf.ops.push_back(uint8_t(IrOp::ExprSpvUnary));
                            writeUleb(buf.opnds, (uint32_t(UOP_LOGICAL_NOT) << 2u) |
                                    uint32_t(PrecisionClass::High32));
                            if (!emitValueExpr(condId, -1, buf, 1u)) {
                                return false;
                            }
                            curId = (tId == loopHdrId) ? 0u : tId;
                        } else if (tId == loopBreakId && loopBreakId != 0u) {
                            BlockStreamBuf brkBuf;
                            brkBuf.ops.push_back(uint8_t(IrOp::StmtBreak));
                            uint32_t brkBlk = 0u;
                            if (!internIfFinal(brkBuf, brkBlk)) {
                                return false;
                            }
                            buf.ops.push_back(uint8_t(IrOp::StmtIfElse));
                            writeUleb(buf.opnds, brkBlk + 1u);
                            writeUleb(buf.opnds, 0u);
                            if (!emitValueExpr(condId, -1, buf, 0u)) {
                                return false;
                            }
                            curId = (fId == loopHdrId) ? 0u : fId;
                        } else if (fId == loopContId && loopContId != 0u) {
                            BlockStreamBuf cntBuf;
                            cntBuf.ops.push_back(uint8_t(IrOp::StmtContinue));
                            uint32_t cntBlk = 0u;
                            if (!internIfFinal(cntBuf, cntBlk)) {
                                return false;
                            }
                            if (!loopHasContStack.empty()) {
                                loopHasContStack.back() = true;
                            }
                            buf.ops.push_back(uint8_t(IrOp::StmtIfElse));
                            writeUleb(buf.opnds, cntBlk + 1u);
                            writeUleb(buf.opnds, 0u);
                            buf.ops.push_back(uint8_t(IrOp::ExprSpvUnary));
                            writeUleb(buf.opnds, (uint32_t(UOP_LOGICAL_NOT) << 2u) |
                                    uint32_t(PrecisionClass::High32));
                            if (!emitValueExpr(condId, -1, buf, 1u)) {
                                return false;
                            }
                            curId = (tId == loopHdrId) ? 0u : tId;
                        } else if (tId == loopContId && loopContId != 0u) {
                            BlockStreamBuf cntBuf;
                            cntBuf.ops.push_back(uint8_t(IrOp::StmtContinue));
                            uint32_t cntBlk = 0u;
                            if (!internIfFinal(cntBuf, cntBlk)) {
                                return false;
                            }
                            if (!loopHasContStack.empty()) {
                                loopHasContStack.back() = true;
                            }
                            buf.ops.push_back(uint8_t(IrOp::StmtIfElse));
                            writeUleb(buf.opnds, cntBlk + 1u);
                            writeUleb(buf.opnds, 0u);
                            if (!emitValueExpr(condId, -1, buf, 0u)) {
                                return false;
                            }
                            curId = (fId == loopHdrId) ? 0u : fId;
                        } else {
                            outError = formatEntryOpId(prefix, term->opcode(), curId,
                                    "unstructured OpBranchConditional without OpSelectionMerge");
                            return false;
                        }
                        break;
                    }
                    case spv::Op::OpReturn:
                        if (stopId != 0u) {
                            buf.ops.push_back(uint8_t(IrOp::StmtReturn));
                        }
                        curId = 0u;
                        break;
                    case spv::Op::OpReturnValue: {
                        if (++passStmtVisits > kMaxStmtVisits) {
                            outError = formatEntryOpId(prefix, term->opcode(), curId,
                                    "statement count exceeds emitter limit (262144)");
                            return false;
                        }
                        buf.ops.push_back(uint8_t(IrOp::StmtReturnVal));
                        const int retWantHalf = isHalfPrec(fnRetPrec) ? 1 : 0;
                        if (!emitValueExpr(term->GetSingleWordInOperand(0u), retWantHalf, buf,
                                0u)) {
                            return false;
                        }
                        curId = 0u;
                        break;
                    }
                    case spv::Op::OpKill:
                    case spv::Op::OpTerminateInvocation:
                        buf.ops.push_back(uint8_t(IrOp::StmtDiscard));
                        curId = 0u;
                        break;
                    case spv::Op::OpUnreachable:
                        curId = 0u;
                        break;
                    default:
                        outError = formatEntryOpId(prefix, term->opcode(), curId,
                                "unsupported SPIR-V block terminator");
                        return false;
                }
            }

            if (!appendInto) {
                activeLetStack.resize(savedLetDepth);
            }
            if (dryRun || appendInto) {
                outBlkId = 0u;
                return true;
            }
            return mb.internBlock(buf.ops, buf.tags, buf.opnds, outBlkId, outError);
        };

        return buildRegion(fn.begin()->id(), 0u, 0u, 0u, 0u, false, nullptr, 0u, outRootBlkId);
    };

    uint32_t ignoredRoot = 0u;
    if (!runStructuredPass(0, ignoredRoot)) {
        return false;
    }
    for (const auto& [ck, cnt] : castUseCounts) {
        if (cnt >= 3u) {
            auto iit = instById.find(ck.first);
            if (iit != instById.end() && iit->second) {
                const PrecisionClass dstPc = ck.second
                        ? PrecisionClass::RelaxedHalf16 : PrecisionClass::High32;
                uint16_t lidx = 0u;
                if (!allocLocal(iit->second->type_id(), dstPc, iit->second->opcode(),
                        ck.first, lidx)) {
                    return false;
                }
                hoistedCastLocal[ck] = lidx;
            }
        }
    }
    bool converged = false;
    for (uint32_t dryIter = 0u; dryIter < kMaxDryRunPasses; ++dryIter) {
        const size_t prevPromoted = promotedSsaToLocal.size();
        if (!runStructuredPass(1, ignoredRoot)) {
            return false;
        }
        if (promotedSsaToLocal.size() == prevPromoted) {
            converged = true;
            break;
        }
    }
    if (!converged) {
        outError = formatEntryOpId(prefix, spv::Op::OpFunction, curSpvFnId,
                "SSA-to-local promotion failed to converge across dry-run passes");
        return false;
    }
    if (fnLocals.size() > 0xFFFFu) {
        outError = formatEntryOpId(prefix, spv::Op::OpFunction, curSpvFnId,
                "local variable count exceeds uint16_t");
        return false;
    }
    if (isOptimized && fnLocals.size() > size_t(fnParamCount) + 1u) {
        // Pure 1-to-1 bijective alpha-renaming of body locals [fnParamCount..N) by canonical
        // first-use order (parameter slots [0..fnParamCount) stay pinned in signature order;
        // -g keeps debug allocation order).
        std::vector<uint16_t> order(fnLocals.size());
        for (size_t i = 0u; i < fnLocals.size(); ++i) {
            order[i] = uint16_t(i);
        }
        std::stable_sort(order.begin() + ptrdiff_t(fnParamCount), order.end(),
                [&](uint16_t a, uint16_t b) {
                    const uint32_t ra =
                            (a < firstTouchRank.size()) ? firstTouchRank[a] : UINT32_MAX;
                    const uint32_t rb =
                            (b < firstTouchRank.size()) ? firstTouchRank[b] : UINT32_MAX;
                    return ra < rb;
                });
        localRemap.resize(fnLocals.size());
        for (size_t newIdx = 0u; newIdx < order.size(); ++newIdx) {
            localRemap[order[newIdx]] = uint16_t(newIdx);
        }
    }
    uint32_t rootBlockId = 0u;
    if (!runStructuredPass(2, rootBlockId)) {
        return false;
    }
    if (!localRemap.empty()) {
        std::vector<LocalVarDecl> reordered(fnLocals.size());
        for (size_t oldIdx = 0u; oldIdx < fnLocals.size(); ++oldIdx) {
            reordered[localRemap[oldIdx]] = fnLocals[oldIdx];
        }
        fnLocals = std::move(reordered);
    }

    // 5. Compute transitive global set, deduplicate FuncRecord, and emit deterministic contentHash.
    std::set<uint16_t> transSet = directGlobals;
    for (const BasicBlock& bb : fn) {
        for (const Instruction& ins : bb) {
            if (ins.opcode() != spv::Op::OpFunctionCall || sentinelCalls.count(&ins) != 0u) {
                continue;
            }
            const uint32_t cid = ins.GetSingleWordInOperand(0u);
            if (pe.killHelperFuncIds.count(cid) != 0u) {
                continue;
            }
            auto efit = encodedFuncs.find(cid);
            if (efit == encodedFuncs.end()) {
                outError = formatEntryOpId(prefix, spv::Op::OpFunctionCall, cid,
                        "internal error: missing encoded callee for transitive global union");
                return false;
            }
            for (uint16_t gid : efit->second.transGlobals) {
                transSet.insert(gid);
            }
        }
    }
    if (transSet.size() > 0xFFFFu) {
        outError = formatEntryOpId(prefix, spv::Op::OpFunction, curSpvFnId,
                "function transitive interface global count exceeds uint16_t (65535)");
        return false;
    }
    std::vector<uint16_t> fnTransGlobals(transSet.begin(), transSet.end());

    // Record return & local/parameter value types into entryUsedTypeIds before fnLocals leaves
    // scope (even on funcDedupMap cache hit) so transitive spec-const array lengths are retained.
    if (fnRetTypeId != TYPE_VOID) {
        entryUsedTypeIds.insert(fnRetTypeId);
    }
    for (const LocalVarDecl& lv : fnLocals) {
        entryUsedTypeIds.insert(lv.valueTypeId);
    }

    // Pack FUNC_NOINLINE and retPrec into fnFlags BEFORE constructing fnKey and fnHash.
    FuncRecord tmpFrec{};
    tmpFrec.funcFlags = isEntry ? uint8_t(FUNC_ENTRY) : uint8_t(FUNC_NONE);
    if (!isEntry) {
        if ((fn.control_mask() & uint32_t(spv::FunctionControlMask::DontInline)) != 0u) {
            tmpFrec.funcFlags |= uint8_t(FUNC_NOINLINE);
        }
        tmpFrec.setRetPrec(fnRetPrec);
    }
    const uint8_t fnFlags = tmpFrec.funcFlags;

    static_assert(std::has_unique_object_representations_v<LocalVarDecl>,
            "LocalVarDecl must have no implicit padding bytes");
    const uint16_t lvCnt = uint16_t(fnLocals.size());
    const uint16_t tgCnt = uint16_t(fnTransGlobals.size());
    std::string fnKey;
    fnKey.reserve(10u + size_t(lvCnt) * sizeof(LocalVarDecl) +
            (isEntry ? 0u : (2u + size_t(tgCnt) * sizeof(uint16_t))));
    fnKey.append(reinterpret_cast<const char*>(&fnRetTypeId), 2u);
    fnKey.append(reinterpret_cast<const char*>(&fnParamCount), 1u);
    fnKey.append(reinterpret_cast<const char*>(&fnFlags), 1u);
    fnKey.append(reinterpret_cast<const char*>(&rootBlockId), 4u);
    fnKey.append(reinterpret_cast<const char*>(&lvCnt), 2u);
    if (lvCnt > 0u) {
        fnKey.append(reinterpret_cast<const char*>(fnLocals.data()),
                size_t(lvCnt) * sizeof(LocalVarDecl));
    }
    if (!isEntry) {
        fnKey.append(reinterpret_cast<const char*>(&tgCnt), 2u);
        if (tgCnt > 0u) {
            fnKey.append(reinterpret_cast<const char*>(fnTransGlobals.data()),
                    size_t(tgCnt) * sizeof(uint16_t));
        }
    }

    uint16_t funcId = 0u;
    auto fit = mb.funcDedupMap.find(fnKey);
    if (fit != mb.funcDedupMap.end()) {
        funcId = fit->second;
    } else {
        if (mb.funcs.size() >= 0xFFFFu) {
            outError = formatEntryOpId(prefix, spv::Op::OpFunction, curSpvFnId,
                    "SEC_FUNCS unique function count exceeds uint16_t (65535)");
            return false;
        }
        if (lvCnt > 0u && (mb.localVars.size() > kMaxTotalLocalVars ||
                size_t(lvCnt) > kMaxTotalLocalVars - mb.localVars.size())) {
            outError = formatEntryOpId(prefix, spv::Op::OpFunction, curSpvFnId,
                    "SEC_FUNCS LocalVarDecl pool exceeds maximum capacity");
            return false;
        }
        if (uint32_t(fnParamCount) > kMaxTotalFuncParamRefs - mb.totalFuncParamRefs) {
            outError = formatEntryOpId(prefix, spv::Op::OpFunction, curSpvFnId,
                    "SEC_FUNCS total function parameter count exceeds limit (131072)");
            return false;
        }

        FuncExtMeta extMeta{};
        bool appendIfaceSlice = false;
        std::string sliceKey;
        if (!isEntry && tgCnt > 0u) {
            sliceKey.assign(reinterpret_cast<const char*>(fnTransGlobals.data()),
                    size_t(tgCnt) * sizeof(uint16_t));
            auto sit = mb.ifaceSliceDedupMap.find(sliceKey);
            if (sit != mb.ifaceSliceDedupMap.end()) {
                extMeta.ifaceStart = sit->second;
                extMeta.ifaceCount = tgCnt;
            } else {
                const uint64_t maxU32Val = uint64_t(std::numeric_limits<uint32_t>::max());
                if (uint64_t(mb.ifaceGlobalPool.size()) + uint64_t(tgCnt) > maxU32Val) {
                    outError = formatEntryOpId(prefix, spv::Op::OpFunction, curSpvFnId,
                            "SEC_GLOBALS interface global pool exceeds uint32_t");
                    return false;
                }
                extMeta.ifaceStart = uint32_t(mb.ifaceGlobalPool.size());
                extMeta.ifaceCount = tgCnt;
                appendIfaceSlice = true;
            }
        }

        const uint32_t lvStart32 = (lvCnt > 0u) ? uint32_t(mb.localVars.size()) : 0u;
        extMeta.localVarStartHi = uint16_t(lvStart32 >> 16u);

        uint32_t fnHash = kFnv1aOffset;
        fnHash = fnv1aU16(fnHash, fnRetTypeId);
        fnHash = fnv1aU8(fnHash, fnParamCount);
        fnHash = fnv1aU8(fnHash, fnFlags);
        fnHash = fnv1aU32(fnHash, rootBlockId);
        fnHash = fnv1aU16(fnHash, lvCnt);
        for (const LocalVarDecl& lv : fnLocals) {
            fnHash = fnv1aU16(fnHash, lv.valueTypeId);
            fnHash = fnv1aU16(fnHash, lv.ptrTypeId);
            fnHash = fnv1aU8(fnHash, lv.precClass);
            fnHash = fnv1aU8(fnHash, lv.flags);
            fnHash = fnv1aU8(fnHash, 0u);
            fnHash = fnv1aU8(fnHash, 0u);
        }
        if (!isEntry) {
            fnHash = fnv1aU16(fnHash, tgCnt);
            for (uint16_t gid : fnTransGlobals) {
                fnHash = fnv1aU16(fnHash, gid);
            }
        }

        FuncRecord frec{};
        frec.retTypeId = fnRetTypeId;
        frec.paramCount = fnParamCount;
        frec.funcFlags = fnFlags;
        frec.localVarStart = uint16_t(lvStart32 & 0xFFFFu);
        frec.localVarCount = lvCnt;
        frec.rootBlockId = rootBlockId;
        frec.contentHash32 = fnHash;

        if (appendIfaceSlice) {
            mb.ifaceGlobalPool.insert(mb.ifaceGlobalPool.end(),
                    fnTransGlobals.begin(), fnTransGlobals.end());
            mb.ifaceSliceDedupMap.emplace(std::move(sliceKey), extMeta.ifaceStart);
        }
        mb.localVars.insert(mb.localVars.end(), fnLocals.begin(), fnLocals.end());
        funcId = uint16_t(mb.funcs.size());
        mb.funcs.push_back(frec);
        mb.funcExtMeta.push_back(extMeta);
        mb.totalFuncParamRefs += uint32_t(fnParamCount);
        mb.funcDedupMap.emplace(std::move(fnKey), funcId);

        if (!isEntry || lvStart32 > 0xFFFFu || fnParamCount > 0u ||
                (fnFlags & ~uint8_t(FUNC_ENTRY)) != 0u) {
            mb.needsFuncExt = true;
        }
    }

    EncodedFuncInfo efi;
    efi.uirFnId = funcId;
    efi.retSpvTypeId = fnRetSpvTypeId;
    efi.retTypeId = fnRetTypeId;
    efi.retPrec = fnRetPrec;
    efi.paramCount = fnParamCount;
    efi.ptrParamCount = fnPtrParamCount;
    efi.valParamCount = fnValParamCount;
    efi.params.reserve(fnParamCount);
    for (uint32_t p = 0u; p < fnParamCount; ++p) {
        const PreParsedParam& pp = parsedParams[p];
        EncodedParamInfo epi{};
        epi.spvTypeId = pp.spvTypeId;
        epi.spvValTypeId = pp.spvValTypeId;
        epi.valueTypeId = pp.valueTypeId;
        epi.flags = fnLocals[p].flags;
        epi.prec = pp.prec;
        efi.params.push_back(epi);
    }
    efi.transGlobals = std::move(fnTransGlobals);
    encodedFuncs.emplace(curSpvFnId, std::move(efi));
    return true;
    };

    for (uint32_t fid : pe.reachableFuncs) {
        if (!encodeFunctionBody(fid, fid == pe.entryFnId)) {
            return false;
        }
    }

    // 6. Finalize EntryRecord interface globals, feature flags, and transitive spec-const slice.
    const EncodedFuncInfo& entryInfo = encodedFuncs.at(pe.entryFnId);
    const uint16_t funcId = entryInfo.uirFnId;
    const std::vector<uint16_t>& activeGlobalSet = entryInfo.transGlobals;
    if (activeGlobalSet.size() > 0xFFFFu) {
        outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, pe.entryFnId,
                "active interface global count exceeds uint16_t (65535)");
        return false;
    }
    const size_t maxU32 = size_t(std::numeric_limits<uint32_t>::max());
    if (activeGlobalSet.size() > maxU32 - mb.ifaceGlobalPool.size()) {
        outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, pe.entryFnId,
                "SEC_GLOBALS interface global pool exceeds uint32_t");
        return false;
    }

    const uint32_t ifaceStart = uint32_t(mb.ifaceGlobalPool.size());
    uint32_t inOutIfaceCount = 0u;
    for (uint16_t gid : activeGlobalSet) {
        mb.ifaceGlobalPool.push_back(gid);
        const GlobalRecord* gr = mb.tryGetGlobal(gid);
        if (!gr) {
            continue;
        }
        const auto sc = spv::StorageClass(gr->storageClass);
        if (sc == spv::StorageClass::Input || sc == spv::StorageClass::Output) {
            ++inOutIfaceCount;
        } else if (sc == spv::StorageClass::Workgroup) {
            featureFlags |= FEAT_COMPUTE_SHARED_MEM;
        }
        if ((gr->flags & GF_HAS_BUILTIN) != 0u) {
            const auto bi = spv::BuiltIn(gr->builtIn());
            if (bi == spv::BuiltIn::ClipDistance) {
                featureFlags |= FEAT_USES_CLIP_DISTANCE;
            } else if (bi == spv::BuiltIn::FragDepth) {
                featureFlags |= FEAT_USES_FRAG_DEPTH;
            } else if (bi == spv::BuiltIn::ViewIndex) {
                featureFlags |= FEAT_USES_MULTIVIEW;
            }
        }
        if ((gr->flags & GF_HAS_INPUT_ATT) != 0u) {
            featureFlags |= FEAT_USES_SUBPASS;
        }
        const TypeRecord* vt = mb.tryGetType(gr->valueTypeId);
        if (vt) {
            if (TypeKind(vt->kind) == TypeKind::Image) {
                if ((vt->flags & TF_IMAGE_SUBPASS) != 0u) {
                    featureFlags |= FEAT_USES_SUBPASS;
                }
                if ((vt->flags & TF_IMAGE_STORAGE) != 0u) {
                    featureFlags |= FEAT_USES_STORAGE_IMAGE;
                }
            } else if (sc == spv::StorageClass::Private &&
                    TypeKind(vt->kind) == TypeKind::Array) {
                featureFlags |= FEAT_USES_UNSAFE_ARRAY;
            }
        }
    }
    if (inOutIfaceCount > 0xFFFFu - 5u) {
        outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, pe.entryFnId,
                "Input/Output interface variable count exceeds SPIR-V OpEntryPoint limit");
        return false;
    }

    // Collect all SpecBool/SpecScalar ConstIds transitively reachable from all 5 roots:
    //   1. entryUsedConstIds
    //   2. activeGlobalSet value types
    //   3. fnLocals value types
    //   4. entryUsedTypeIds
    //   5. ComputeEntryMeta spec-const workgroup size dims (when stage == COMPUTE)
    outEntrySpecConsts.clear();
    {
        std::unordered_set<uint16_t> visitedTypes;
        std::unordered_set<uint16_t> visitedConsts;
        std::set<uint16_t> specConstSet;

        std::function<void(uint16_t)> markTypeRec;
        std::function<void(uint16_t)> markConstRec = [&](uint16_t cid) {
            if (!visitedConsts.insert(cid).second) {
                return;
            }
            const ConstRecord* cr = mb.tryGetConst(cid);
            if (!cr) {
                return;
            }
            markTypeRec(cr->typeId);
            const auto ck = ConstKind(cr->kind);
            if (ck == ConstKind::SpecBool || ck == ConstKind::SpecScalar) {
                specConstSet.insert(cid);
            } else if (ck == ConstKind::Composite) {
                const uint16_t n = (cr->arity == 255u) ? cr->specIdOrOp : uint16_t(cr->arity);
                for (uint16_t k = 0u; k < n; ++k) {
                    uint16_t child = 0u;
                    if (mb.tryGetConstChild(cid, k, child)) {
                        markConstRec(child);
                    }
                }
            } else if (ck == ConstKind::SpecOp) {
                for (uint16_t k = 0u; k < cr->arity; ++k) {
                    uint16_t child = 0u;
                    if (mb.tryGetConstChild(cid, k, child)) {
                        markConstRec(child);
                    }
                }
            }
        };

        markTypeRec = [&](uint16_t tid) {
            if (!visitedTypes.insert(tid).second) {
                return;
            }
            const TypeRecord* tr = mb.tryGetType(tid);
            if (!tr) {
                return;
            }
            const auto tk = TypeKind(tr->kind);
            if (tk == TypeKind::Vector || tk == TypeKind::Matrix || tk == TypeKind::Pointer ||
                    tk == TypeKind::SampledImage || tk == TypeKind::RuntimeArray) {
                markTypeRec(tr->subTypeId);
            } else if (tk == TypeKind::Array) {
                markTypeRec(tr->subTypeId);
                markConstRec(tr->countOrNameId);
            } else if (tk == TypeKind::Struct) {
                for (uint32_t f = 0u; f < tr->rowsOrFmt; ++f) {
                    if (size_t(tr->subTypeId) + size_t(f) < mb.fields.size()) {
                        markTypeRec(mb.fields[uint32_t(tr->subTypeId) + f].fieldTypeId);
                    }
                }
            }
        };

        for (uint16_t cid : entryUsedConstIds) {
            markConstRec(cid);
        }
        for (uint16_t gid : activeGlobalSet) {
            if (const GlobalRecord* gr = mb.tryGetGlobal(gid)) {
                markTypeRec(gr->valueTypeId);
            }
        }
        for (uint16_t tid : entryUsedTypeIds) {
            markTypeRec(tid);
        }
        if (stage == uint8_t(filament::backend::ShaderStage::COMPUTE) &&
                pe.computeMetaIdx < mb.computeMetas.size()) {
            const ComputeEntryMeta& cm = mb.computeMetas[pe.computeMetaIdx];
            for (uint32_t d = 0u; d < 3u; ++d) {
                if ((cm.isSpecConstMask & (1u << d)) != 0u) {
                    markConstRec(uint16_t(cm.localSizeOrConstId[d]));
                }
            }
        }

        if (specConstSet.size() > 0xFFFFu) {
            outError = formatEntryOpId(prefix, spv::Op::OpEntryPoint, pe.entryFnId,
                    "referenced specialization constant count exceeds uint16_t (65535)");
            return false;
        }
        outEntrySpecConsts.assign(specConstSet.begin(), specConstSet.end());
    }

    EntryRecord erec{};
    erec.shaderModel = uint8_t(entry.model);
    erec.stage = stage;
    erec.variant = uint8_t(entry.variant.key);
    erec.supportedApiMask = uint8_t((opts.targetApiMask & 0x0Fu) |
            (opts.emitMetalSideband ? uint8_t((mslProfileIdx & 0x0Fu) << 4u) : 0u));
    erec.rootFuncId = funcId;
    erec.ifaceCount = uint16_t(activeGlobalSet.size());
    erec.ifaceStart = ifaceStart;
    erec.featureFlags = featureFlags;
    // specConstStart / specConstCount are populated in Phase 4 strictly after all Composite and
    // SpecOp children have been appended to mb.constChildren.
    erec.specConstStart = 0u;
    erec.specConstCount = uint16_t(outEntrySpecConsts.size());
    erec.reserved0 = 0u;
    erec.auxMetaIdx = pe.computeMetaIdx;
    erec.reserved1 = 0u;

    // Deterministic 32-bit FNV-1a entry digest over canonical sorted fields.
    uint32_t entryHash = kFnv1aOffset;
    entryHash = fnv1aU8(entryHash, erec.shaderModel);
    entryHash = fnv1aU8(entryHash, erec.stage);
    entryHash = fnv1aU8(entryHash, erec.variant);
    entryHash = fnv1aU8(entryHash, erec.supportedApiMask);
    entryHash = fnv1aU32(entryHash, erec.featureFlags);
    entryHash = fnv1aU16(entryHash, erec.ifaceCount);
    for (uint16_t gid : activeGlobalSet) {
        entryHash = fnv1aU16(entryHash, gid);
    }
    entryHash = fnv1aU16(entryHash, erec.specConstCount);
    for (uint16_t cid : outEntrySpecConsts) {
        entryHash = fnv1aU16(entryHash, cid);
    }
    if (stage == uint8_t(filament::backend::ShaderStage::COMPUTE) &&
            pe.computeMetaIdx < mb.computeMetas.size()) {
        const ComputeEntryMeta& cm = mb.computeMetas[pe.computeMetaIdx];
        entryHash = fnv1aU32(entryHash, cm.localSizeOrConstId[0]);
        entryHash = fnv1aU32(entryHash, cm.localSizeOrConstId[1]);
        entryHash = fnv1aU32(entryHash, cm.localSizeOrConstId[2]);
        entryHash = fnv1aU8(entryHash, cm.isSpecConstMask);
        entryHash = fnv1aU8(entryHash, 0u);
        entryHash = fnv1aU8(entryHash, 0u);
        entryHash = fnv1aU8(entryHash, 0u);
    }
    entryHash = fnv1aU32(entryHash, mb.funcs[funcId].contentHash32);
    erec.contentHash32 = entryHash;

    mb.entries[pe.entryIdx] = erec;
    return true;
}

// ============================================================================
// Phase 4: Round-Trip Verification, Wire Serialization, & Public Entry Point
// ============================================================================

bool verifyEncodedPackageStreams(const UirPackageView& pkg,
        const std::vector<ComputeEntryMeta>& computeMetas, std::string& outError) {
    const UirHeader* hdr = pkg.header();
    if (!hdr) {
        outError = "UirEncoder: round-trip verify failed: null UirHeader";
        return false;
    }
    const uint32_t blockCount = pkg.blockCount();
    const uint32_t funcCount = pkg.uniqueFuncCount();

    // Exact SEC_FUNCS byte-length and per-function metadata sweep (covers invariants that
    // metadata-only UirPackageView::parse() deliberately leaves to callers/offline checks).
    {
        const uint64_t expectedFuncSecBytes = pkg.hasFuncExt()
                ? (4ull +
                        uint64_t(funcCount) * (sizeof(FuncRecord) + sizeof(FuncExtMeta)) +
                        uint64_t(pkg.localVarCount()) * sizeof(LocalVarDecl))
                : (uint64_t(funcCount) * sizeof(FuncRecord) +
                        uint64_t(pkg.localVarCount()) * sizeof(LocalVarDecl));
        if (expectedFuncSecBytes != uint64_t(hdr->sections[SEC_FUNCS].countOrByteLen)) {
            outError = "UirEncoder: round-trip verify failed: SEC_FUNCS byte length mismatch";
            return false;
        }
        for (uint32_t fid = 0u; fid < funcCount; ++fid) {
            const uint16_t fid16 = uint16_t(fid);
            const FuncRecord& fr = pkg.func(fid16);
            if ((fr.funcFlags & FUNC_EXTERNAL_IMPORT) != 0u) {
                outError = "UirEncoder: round-trip verify failed: unexpected FUNC_EXTERNAL_IMPORT "
                        "function " + std::to_string(fid);
                return false;
            }
            const uint32_t lvStart = pkg.funcLocalVarStart(fid16);
            for (uint32_t lv = 0u; lv < fr.localVarCount; ++lv) {
                const LocalVarDecl& lvd = pkg.localVar(lvStart + lv);
                if (lvd.precClass > uint8_t(PrecisionClass::Explicit16) ||
                        lvd.pad[0] != 0u || lvd.pad[1] != 0u) {
                    outError = "UirEncoder: round-trip verify failed: invalid LocalVarDecl "
                            "precClass or padding in function " + std::to_string(fid);
                    return false;
                }
                if (lv >= fr.paramCount && lvd.flags != uint8_t(LVF_LOCAL)) {
                    outError = "UirEncoder: round-trip verify failed: non-parameter local slot "
                            "has non-LVF_LOCAL flags in function " + std::to_string(fid);
                    return false;
                }
            }
            if (pkg.hasFuncExt()) {
                const FuncExtMeta* fext = pkg.funcExt(fid16);
                if (!fext) {
                    outError = "UirEncoder: round-trip verify failed: missing FuncExtMeta for "
                            "function " + std::to_string(fid);
                    return false;
                }
                if ((fr.funcFlags & FUNC_ENTRY) != 0u) {
                    if (fext->ifaceStart != 0u || fext->ifaceCount != 0u) {
                        outError = "UirEncoder: round-trip verify failed: FUNC_ENTRY function " +
                                std::to_string(fid) + " has non-empty FuncExtMeta iface slice";
                        return false;
                    }
                } else {
                    uint16_t prevGid = 0u;
                    for (uint32_t i = 0u; i < fext->ifaceCount; ++i) {
                        const uint16_t gid = pkg.ifaceGlobalId(fext->ifaceStart + i);
                        if (i > 0u && gid <= prevGid) {
                            outError = "UirEncoder: round-trip verify failed: non-entry function " +
                                    std::to_string(fid) +
                                    " FuncExtMeta iface slice is not strictly ascending";
                            return false;
                        }
                        prevGid = gid;
                    }
                }
            }
        }
    }

    std::vector<uint32_t> evalWords(pkg.constCount(), 0u);
    std::vector<uint8_t> isSpec(pkg.constCount(), 0u);
    RehydrateOptions ropts{};
    ropts.specMode = SpecConstMode::NATIVE;
    pkg.evaluateConstants(ropts, true, evalWords.data(), isSpec.data(), false);

    // Defense-in-depth: verify ConstKind::Null records recursively contain only nullable types,
    // SubpassData images omit MS/depth/arrayed flags, and fixed arrays default to length >= 1.
    {
        const uint32_t typeCnt = pkg.typeCount();
        std::vector<int8_t> nullValid(typeCnt, -1);
        auto isPkgTypeNullValid = [&](auto& self, uint16_t tid, uint32_t d,
                std::unordered_set<uint16_t>& vis) -> bool {
            if (d > kMaxTypeNesting + 4u || tid >= typeCnt || !pkg.isTypePresent(tid) ||
                    !vis.insert(tid).second) {
                return false;
            }
            if (nullValid[tid] >= 0) {
                vis.erase(tid);
                return nullValid[tid] != 0;
            }
            const TypeRecord& tr = pkg.type(tid);
            bool valid = false;
            if (((uint32_t(1u) << tr.kind) & kNullValidKindMask) != 0u) {
                const auto tk = TypeKind(tr.kind);
                if (tk == TypeKind::Array) {
                    valid = self(self, tr.subTypeId, d + 1u, vis);
                } else if (tk == TypeKind::Struct) {
                    valid = true;
                    for (uint32_t f = 0u; f < tr.rowsOrFmt; ++f) {
                        if (!self(self, pkg.field(uint32_t(tr.subTypeId) + f).fieldTypeId,
                                d + 1u, vis)) {
                            valid = false;
                            break;
                        }
                    }
                } else {
                    valid = true;
                }
            }
            vis.erase(tid);
            nullValid[tid] = valid ? 1 : 0;
            return valid;
        };
        for (uint32_t cid = kBuiltinConstCount; cid < pkg.constCount(); ++cid) {
            const ConstRecord& cr = pkg.constant(uint16_t(cid));
            if (ConstKind(cr.kind) == ConstKind::Null) {
                std::unordered_set<uint16_t> vis;
                if (!isPkgTypeNullValid(isPkgTypeNullValid, cr.typeId, 0u, vis)) {
                    outError = "UirEncoder: round-trip verify failed: ConstKind::Null has "
                            "non-nullable type or composite member";
                    return false;
                }
            }
        }
        for (uint32_t tid = 0u; tid < typeCnt; ++tid) {
            const uint16_t id = uint16_t(tid);
            if (!pkg.isTypePresent(id)) {
                continue;
            }
            const TypeRecord& tr = pkg.type(id);
            if (TypeKind(tr.kind) == TypeKind::Image &&
                    ((tr.flags & TF_IMAGE_SUBPASS) != 0u ||
                            spv::Dim(tr.widthOrDim) == spv::Dim::SubpassData) &&
                    (tr.flags & (TF_IMAGE_MS | TF_IMAGE_DEPTH | TF_IMAGE_ARRAYED)) != 0u) {
                outError = "UirEncoder: round-trip verify failed: SubpassData TypeKind::Image "
                        "cannot set MS, depth, or arrayed flags";
                return false;
            }
            if (TypeKind(tr.kind) != TypeKind::Array) {
                continue;
            }
            if (!pkg.isConstPresent(tr.countOrNameId)) {
                outError = "UirEncoder: round-trip verify failed: TypeKind::Array length "
                        "constant missing";
                return false;
            }
            const ConstRecord& lcr = pkg.constant(tr.countOrNameId);
            if (!pkg.isTypePresent(lcr.typeId)) {
                outError = "UirEncoder: round-trip verify failed: TypeKind::Array length "
                        "type missing";
                return false;
            }
            const TypeRecord& lty = pkg.type(lcr.typeId);
            const auto ltk = TypeKind(lty.kind);
            const uint32_t lv = evalWords[tr.countOrNameId];
            bool badLen = (ltk != TypeKind::Int && ltk != TypeKind::UInt);
            if (!badLen && ltk == TypeKind::Int) {
                badLen = (int32_t(lv) < 1) ||
                        (lty.widthOrDim == 16u && int16_t(lv & 0xFFFFu) < 1);
            } else if (!badLen) {
                badLen = (lv < 1u) || (lty.widthOrDim == 16u && (lv & 0xFFFFu) < 1u);
            }
            if (badLen) {
                outError = "UirEncoder: round-trip verify failed: TypeKind::Array length "
                        "default must be >= 1";
                return false;
            }
        }
    }

    // Validate EntryRecord ordering, reserved fields, spec-const slices, sideband index, and
    // compute metadata.
    bool hasPrevKey = false;
    uint32_t prevKey = 0u;
    for (uint32_t e = 0u; e < pkg.entryCount(); ++e) {
        const EntryRecord& er = pkg.entry(e);
        const std::string prefix = formatEntryPrefix(er.shaderModel, er.variant, er.stage);
        if (er.shaderModel != uint8_t(filament::backend::ShaderModel::MOBILE) &&
                er.shaderModel != uint8_t(filament::backend::ShaderModel::DESKTOP)) {
            outError = "UirEncoder: round-trip verify failed on " + prefix +
                    ": invalid shaderModel";
            return false;
        }
        if (er.stage > 2u) {
            outError = "UirEncoder: round-trip verify failed on " + prefix + ": invalid stage";
            return false;
        }
        const uint32_t key = (uint32_t(er.shaderModel) << 16u) |
                (uint32_t(er.variant) << 8u) | uint32_t(er.stage);
        if (hasPrevKey && key <= prevKey) {
            outError = "UirEncoder: round-trip verify failed on " + prefix +
                    ": EntryRecord table is not strictly ascending";
            return false;
        }
        hasPrevKey = true;
        prevKey = key;

        if (er.reserved0 != 0u || er.reserved1 != 0u) {
            outError = "UirEncoder: round-trip verify failed on " + prefix +
                    ": reserved0/reserved1 must be 0";
            return false;
        }
        const uint32_t profIdx = uint32_t(er.supportedApiMask >> 4u);
        if (pkg.mslProfileCount() > 0u) {
            if (profIdx >= pkg.mslProfileCount()) {
                outError = "UirEncoder: round-trip verify failed on " + prefix +
                        ": MSL sideband profile index out of range";
                return false;
            }
        } else if (profIdx != 0u) {
            outError = "UirEncoder: round-trip verify failed on " + prefix +
                    ": non-zero MSL profile nibble without MAT_UIRS";
            return false;
        }
        if (er.stage == 2u) {
            uint32_t dims[3] = { 0u, 0u, 0u };
            if (er.auxMetaIdx == 0xFFFFu || er.auxMetaIdx >= computeMetas.size() ||
                    !pkg.getComputeGroupSize(e, ropts, dims) ||
                    dims[0] == 0u || dims[1] == 0u || dims[2] == 0u) {
                outError = "UirEncoder: round-trip verify failed on " + prefix +
                        ": invalid or zero ComputeEntryMeta workgroup size";
                return false;
            }
            const ComputeEntryMeta& cm = computeMetas[er.auxMetaIdx];
            for (uint32_t d = 0u; d < 3u; ++d) {
                if ((cm.isSpecConstMask & (1u << d)) != 0u) {
                    const uint16_t cid = uint16_t(cm.localSizeOrConstId[d]);
                    if (pkg.isConstPresent(cid)) {
                        const uint16_t tid = pkg.constant(cid).typeId;
                        if (pkg.isTypePresent(tid) &&
                                TypeKind(pkg.type(tid).kind) == TypeKind::Int &&
                                static_cast<int32_t>(dims[d]) <= 0) {
                            outError = "UirEncoder: round-trip verify failed on " + prefix +
                                    ": signed ComputeEntryMeta workgroup size default must be > 0";
                            return false;
                        }
                    }
                }
            }
        } else if (er.auxMetaIdx != 0xFFFFu) {
            outError = "UirEncoder: round-trip verify failed on " + prefix +
                    ": non-compute entry must have auxMetaIdx == 0xFFFF";
            return false;
        }

        uint16_t prevCid = 0u;
        for (uint32_t i = 0u; i < er.specConstCount; ++i) {
            const uint16_t cid = pkg.entrySpecConstId(er, i);
            if (cid == kInvalidConstId) {
                outError = "UirEncoder: round-trip verify failed on " + prefix +
                        ": invalid entrySpecConstId at index " + std::to_string(i);
                return false;
            }
            if (i > 0u && cid <= prevCid) {
                outError = "UirEncoder: round-trip verify failed on " + prefix +
                        ": entry spec-const slice is not strictly ascending";
                return false;
            }
            prevCid = cid;
        }
    }

    struct CallDfsFrame {
        uint16_t funcId = 0u;
        uint32_t edgeBase = 0u;
        uint32_t edgeCursor = 0u;
    };
    struct ExprCheckItem {
        uint16_t expectedTypeId = TYPE_VOID;
        bool checkType = false;
    };

    std::vector<uint32_t> letTypePrecs;
    std::vector<uint8_t> funcState(funcCount, 0u);
    std::vector<uint8_t> subtreeHeight(funcCount, 0u);
    std::vector<uint16_t> calleeEdges;
    std::vector<CallDfsFrame> dfsFrames;
    std::vector<ExprCheckItem> exprStack;
    std::vector<uint8_t> entryIfaceMask(pkg.globalCount(), 0u);
    std::vector<uint8_t> callerAllowedGlobals(pkg.globalCount(), 0u);

    for (uint32_t e = 0u; e < pkg.entryCount(); ++e) {
        const EntryRecord& er = pkg.entry(e);
        const std::string prefix = formatEntryPrefix(er.shaderModel, er.variant, er.stage);
        const uint16_t entryRootFid = er.rootFuncId;
        const FuncRecord& rootFn = pkg.func(entryRootFid);
        if ((rootFn.funcFlags & FUNC_ENTRY) == 0u ||
                (rootFn.funcFlags & FUNC_EXTERNAL_IMPORT) != 0u ||
                rootFn.retTypeId != TYPE_VOID || rootFn.paramCount != 0u) {
            outError = "UirEncoder: round-trip verify failed on " + prefix +
                    ": entry root function header violates FUNC_ENTRY invariants";
            return false;
        }

        std::fill(funcState.begin(), funcState.end(), uint8_t(0u));
        std::fill(subtreeHeight.begin(), subtreeHeight.end(), uint8_t(0u));
        calleeEdges.clear();
        dfsFrames.clear();
        uint32_t finishedNonEntry = 0u;
        uint32_t blockVisits = 0u;
        uint32_t stmtVisits = 0u;
        uint32_t exprOpVisits = 0u;
        uint32_t activeSwitchCases = 0u;
        uint32_t workUsed = 0u;
        size_t bytesScanned = 0u;

        for (uint32_t i = 0u; i < er.ifaceCount; ++i) {
            entryIfaceMask[pkg.ifaceGlobalId(er.ifaceStart + i)] = 1u;
        }

        auto foldChildHeight = [&](uint16_t parentId, uint32_t parentDepth,
                uint16_t childId) -> bool {
            const uint8_t ch = subtreeHeight[childId];
            if (ch >= kMaxCallDepth - parentDepth) {
                outError = "UirEncoder: round-trip verify failed on " + prefix +
                        ": call graph depth exceeds " + std::to_string(kMaxCallDepth);
                return false;
            }
            const uint8_t cand = uint8_t(ch + 1u);
            if (cand > subtreeHeight[parentId]) {
                subtreeHeight[parentId] = cand;
            }
            return true;
        };

        // Unpruned per-function bytecode verification: walks all branches/cases so the package
        // is verified valid under every runtime specialization-constant configuration.
        auto scanFunction = [&](uint16_t curFid, uint32_t curDepth, uint32_t edgeBase) -> bool {
            const FuncRecord& fn = pkg.func(curFid);
            const uint32_t fnLvStart = pkg.funcLocalVarStart(curFid);
            const bool isEntry = (curFid == entryRootFid);
            const FuncExtMeta* fext = nullptr;
            if (!isEntry) {
                if (!pkg.hasFuncExt()) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": non-entry callee encountered without HDR_HAS_FUNC_EXT";
                    return false;
                }
                fext = pkg.funcExt(curFid);
                if (!fext) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": missing FuncExtMeta on callee " + std::to_string(curFid);
                    return false;
                }
                for (uint32_t i = 0u; i < fext->ifaceCount; ++i) {
                    const uint16_t gid = pkg.ifaceGlobalId(fext->ifaceStart + i);
                    if (entryIfaceMask[gid] == 0u) {
                        outError = "UirEncoder: round-trip verify failed on " + prefix +
                                ": callee " + std::to_string(curFid) + " references global " +
                                std::to_string(gid) + " outside entry ifaceGlobals";
                        return false;
                    }
                    callerAllowedGlobals[gid] = 1u;
                }
            }

            letTypePrecs.clear();

            auto inferAt = [&](const uint8_t* opP, const uint8_t* opEnd,
                    const uint8_t* tagP, const uint8_t* tagEnd,
                    const uint8_t* opndP, const uint8_t* opndEnd,
                    uint32_t blkId, ExprTypePrec& outEtp) -> bool {
                // Reset `failed` before every call because inferExprTypeAndPrec's outFailed is
                // sticky (only set on failure, never cleared on success).
                bool failed = false;
                InferBudget budget{};
                budget.workUsed = &workUsed;
                budget.workLimit = kMaxInferWork;
                budget.bytesScanned = &bytesScanned;
                budget.bytesLimit = kMaxInferBytes;
                budget.startDepth = 0u;
                budget.isSpecConst = isSpec.data();

                outEtp = inferExprTypeAndPrec(
                        pkg, fn, letTypePrecs.data(), letTypePrecs.size(), evalWords.data(),
                        opP, opEnd, tagP, tagEnd, opndP, opndEnd, &failed, &budget, fnLvStart);
                if (failed || !pkg.isTypePresent(outEtp.typeId)) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            " func " + std::to_string(curFid) +
                            " block " + std::to_string(blkId) +
                            ": inferExprTypeAndPrec rejected expression";
                    return false;
                }
                return true;
            };

            auto validateSamplerRef = [&](uint32_t rawRef, uint16_t imgTyId,
                    const TypeRecord& imgTr, bool isTexOp, uint32_t spvOp) -> bool {
                if (TypeKind(imgTr.kind) != TypeKind::Image) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": sampler/image operand imgTy is not TypeKind::Image";
                    return false;
                }
                if (rawRef < kSamplerParamFlag) {
                    if (rawRef >= pkg.globalCount() || !pkg.isGlobalPresent(uint16_t(rawRef))) {
                        outError = "UirEncoder: round-trip verify failed on " + prefix +
                                ": sampler/image GlobalId out of range";
                        return false;
                    }
                    const GlobalRecord& gr = pkg.global(uint16_t(rawRef));
                    if (spv::StorageClass(gr.storageClass) != spv::StorageClass::UniformConstant) {
                        outError = "UirEncoder: round-trip verify failed on " + prefix +
                                ": sampler/image global is not UniformConstant";
                        return false;
                    }
                    const TypeRecord& vtr = pkg.type(gr.valueTypeId);
                    if (TypeKind(vtr.kind) != TypeKind::SampledImage &&
                            TypeKind(vtr.kind) != TypeKind::Image) {
                        outError = "UirEncoder: round-trip verify failed on " + prefix +
                                ": sampler/image global must be SampledImage or Image";
                        return false;
                    }
                    if (!isEntry && callerAllowedGlobals[rawRef] == 0u) {
                        outError = "UirEncoder: round-trip verify failed on " + prefix +
                                ": callee " + std::to_string(curFid) +
                                " accesses sampler/image global " + std::to_string(rawRef) +
                                " outside FuncExtMeta";
                        return false;
                    }
                    return true;
                }

                if (!pkg.hasFuncExt() || (rawRef & 0xFFFFFF00u) != kSamplerParamFlag) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": invalid sampler parameter reference";
                    return false;
                }
                const uint32_t pIdx = rawRef & 0xFFu;
                if (pIdx >= fn.paramCount || uint64_t(fnLvStart) + pIdx >= pkg.localVarCount()) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": sampler parameter index out of range";
                    return false;
                }
                const LocalVarDecl& lvd = pkg.localVar(fnLvStart + pIdx);
                if (lvd.flags != uint8_t(LVF_PARAM_UC) && lvd.flags != uint8_t(LVF_PARAM_UC_EXT)) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": sampler parameter slot is not LVF_PARAM_UC*";
                    return false;
                }
                const TypeRecord& vtr = pkg.type(lvd.valueTypeId);
                if (TypeKind(vtr.kind) != TypeKind::SampledImage &&
                        TypeKind(vtr.kind) != TypeKind::Image) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": sampler parameter must be SampledImage or Image";
                    return false;
                }
                if ((imgTr.flags & (TF_IMAGE_SUBPASS | TF_IMAGE_STORAGE)) != 0u ||
                        spv::Dim(imgTr.widthOrDim) == spv::Dim::SubpassData) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": SubpassData/storage image forbidden on sampler parameter";
                    return false;
                }
                const uint16_t expectedImgTy = (TypeKind(vtr.kind) == TypeKind::SampledImage)
                        ? vtr.subTypeId : lvd.valueTypeId;
                if (imgTyId != expectedImgTy) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": sampler parameter imgTy mismatch";
                    return false;
                }
                if (isTexOp) {
                    if (spv::Op(spvOp) == spv::Op::OpImageRead ||
                            (TypeKind(vtr.kind) == TypeKind::Image &&
                                    spv::Op(spvOp) != spv::Op::OpImageFetch)) {
                        outError = "UirEncoder: round-trip verify failed on " + prefix +
                                ": unsupported texture opcode on sampler/image parameter";
                        return false;
                    }
                } else if (spv::Op(spvOp) == spv::Op::OpImageQueryLod &&
                        TypeKind(vtr.kind) != TypeKind::SampledImage) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": OpImageQueryLod requires SampledImage parameter";
                    return false;
                }
                return true;
            };

            auto validateCallHeader = [&](bool isExpr, const uint8_t*& opndP,
                    const uint8_t* opndEnd, uint32_t& outValCnt,
                    uint16_t (&outExpectedValTypes)[kMaxFuncParams]) -> bool {
                bool lebFail = false;
                const uint32_t rawCalleeId = readUlebChecked(opndP, opndEnd, lebFail);
                const uint32_t ptrCnt = readUlebChecked(opndP, opndEnd, lebFail);
                const uint32_t valCnt = readUlebChecked(opndP, opndEnd, lebFail);
                if (lebFail || !pkg.hasFuncExt() || rawCalleeId >= funcCount ||
                        ptrCnt > kMaxFuncParams || valCnt > kMaxFuncParams) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": malformed call header or missing HDR_HAS_FUNC_EXT";
                    return false;
                }
                const uint16_t cid = uint16_t(rawCalleeId);
                const FuncRecord& callee = pkg.func(cid);
                const uint32_t calleeLvStart = pkg.funcLocalVarStart(cid);
                if ((callee.funcFlags & (FUNC_ENTRY | FUNC_EXTERNAL_IMPORT)) != 0u ||
                        cid == entryRootFid) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": call targets entry or external import function";
                    return false;
                }
                if (isExpr && callee.retTypeId == TYPE_VOID) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": ExprCall targets void callee";
                    return false;
                }
                if (ptrCnt + valCnt != uint32_t(callee.paramCount) ||
                        callee.paramCount > callee.localVarCount ||
                        uint64_t(calleeLvStart) + callee.localVarCount > pkg.localVarCount()) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": call argument count or callee localVar slice invalid";
                    return false;
                }
                uint32_t ptrArgs[kMaxFuncParams];
                for (uint32_t i = 0u; i < ptrCnt; ++i) {
                    ptrArgs[i] = readUlebChecked(opndP, opndEnd, lebFail);
                    if (lebFail) {
                        outError = "UirEncoder: round-trip verify failed on " + prefix +
                                ": truncated call ptrArg stream";
                        return false;
                    }
                }
                uint32_t ptrSeen = 0u;
                uint32_t valSeen = 0u;
                std::vector<std::pair<uint32_t, bool>> seenFuncPtrLocals;
                for (uint32_t p = 0u; p < callee.paramCount; ++p) {
                    const LocalVarDecl& cp = pkg.localVar(calleeLvStart + p);
                    const uint8_t pf = cp.flags;
                    if (pf == uint8_t(LVF_PARAM_VAL)) {
                        if (valSeen >= valCnt) {
                            outError = "UirEncoder: round-trip verify failed on " + prefix +
                                    ": call value parameter count mismatch";
                            return false;
                        }
                        outExpectedValTypes[valSeen++] = cp.valueTypeId;
                    } else if (pf >= uint8_t(LVF_PARAM_IN) && pf <= uint8_t(LVF_PARAM_INOUT)) {
                        if (ptrSeen >= ptrCnt) {
                            outError = "UirEncoder: round-trip verify failed on " + prefix +
                                    ": call pointer parameter count mismatch";
                            return false;
                        }
                        const uint32_t raw = ptrArgs[ptrSeen++];
                        if (raw >= fn.localVarCount) {
                            outError = "UirEncoder: round-trip verify failed on " + prefix +
                                    ": call Function-pointer local index out of range";
                            return false;
                        }
                        const LocalVarDecl& callerLv = pkg.localVar(fnLvStart + raw);
                        const bool needWrite = (pf != uint8_t(LVF_PARAM_IN));
                        if (!isChainLoadableLocalFlag(callerLv.flags) ||
                                (needWrite && !isWritableLocalFlag(callerLv.flags)) ||
                                callerLv.valueTypeId != cp.valueTypeId ||
                                (callerLv.precClass | cp.precClass) >
                                        uint8_t(PrecisionClass::Explicit16) ||
                                isHalfPrec(PrecisionClass(callerLv.precClass)) !=
                                        isHalfPrec(PrecisionClass(cp.precClass))) {
                            outError = "UirEncoder: round-trip verify failed on " + prefix +
                                    ": call Function-pointer argument incompatible with callee";
                            return false;
                        }
                        bool foundLocal = false;
                        for (const auto& seen : seenFuncPtrLocals) {
                            if (seen.first == raw) {
                                if (seen.second || needWrite) {
                                    outError = "UirEncoder: round-trip verify failed on " +
                                            prefix + ": aliasing Function-pointer arguments on "
                                            "call when a parameter is writable";
                                    return false;
                                }
                                foundLocal = true;
                                break;
                            }
                        }
                        if (!foundLocal) {
                            seenFuncPtrLocals.emplace_back(raw, needWrite);
                        }
                    } else if (pf == uint8_t(LVF_PARAM_UC) || pf == uint8_t(LVF_PARAM_UC_EXT)) {
                        if (ptrSeen >= ptrCnt) {
                            outError = "UirEncoder: round-trip verify failed on " + prefix +
                                    ": call UniformConstant parameter count mismatch";
                            return false;
                        }
                        const uint32_t raw = ptrArgs[ptrSeen++];
                        const bool isExt = (pf == uint8_t(LVF_PARAM_UC_EXT));
                        if (TypeKind(pkg.type(cp.valueTypeId).kind) == TypeKind::Sampler) {
                            outError = "UirEncoder: round-trip verify failed on " + prefix +
                                    (isExt ? ": bare Sampler passed to LVF_PARAM_UC_EXT"
                                           : ": bare Sampler passed as UniformConstant parameter");
                            return false;
                        }
                        const bool isParam = (raw & 1u) != 0u;
                        const uint32_t id = raw >> 1u;
                        if (!isParam) {
                            if (id >= pkg.globalCount() || !pkg.isGlobalPresent(uint16_t(id))) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": call UniformConstant global ID out of range";
                                return false;
                            }
                            if (!isEntry && callerAllowedGlobals[id] == 0u) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": callee passes UC global outside its FuncExtMeta";
                                return false;
                            }
                            const GlobalRecord& gr = pkg.global(uint16_t(id));
                            if (spv::StorageClass(gr.storageClass) !=
                                            spv::StorageClass::UniformConstant ||
                                    gr.valueTypeId != cp.valueTypeId ||
                                    ((gr.flags & GF_EXTERNAL_2D) != 0u) != isExt ||
                                    (gr.flags & GF_HAS_INPUT_ATT) != 0u) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": call UniformConstant global argument mismatch";
                                return false;
                            }
                            const TypeRecord& vtr = pkg.type(gr.valueTypeId);
                            const auto vk = TypeKind(vtr.kind);
                            if (vk == TypeKind::SampledImage || vk == TypeKind::Image) {
                                const uint16_t imgId = (vk == TypeKind::SampledImage)
                                        ? vtr.subTypeId : gr.valueTypeId;
                                if (imgId >= pkg.typeCount() || !pkg.isTypePresent(imgId)) {
                                    outError = "UirEncoder: round-trip verify failed on " +
                                            prefix + ": invalid image type in UC global arg";
                                    return false;
                                }
                                const TypeRecord& imgTr = pkg.type(imgId);
                                if (TypeKind(imgTr.kind) != TypeKind::Image ||
                                        (imgTr.flags & (TF_IMAGE_SUBPASS | TF_IMAGE_STORAGE)) !=
                                                0u ||
                                        spv::Dim(imgTr.widthOrDim) == spv::Dim::SubpassData) {
                                    outError = "UirEncoder: round-trip verify failed on " +
                                            prefix + ": SubpassData/storage image passed as UC arg";
                                    return false;
                                }
                                if (!isSupportedUcImageShape(imgTr)) {
                                    outError = "UirEncoder: round-trip verify failed on " +
                                            prefix + ": unsupported image dimension or flags "
                                            "passed as UC arg";
                                    return false;
                                }
                            } else {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": non-sampler/image UC global arg";
                                return false;
                            }
                        } else {
                            if (id >= fn.paramCount) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": forwarded UC parameter index out of range";
                                return false;
                            }
                            const LocalVarDecl& callerLv = pkg.localVar(fnLvStart + id);
                            if (callerLv.flags != pf || callerLv.valueTypeId != cp.valueTypeId) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": forwarded UC parameter mismatch";
                                return false;
                            }
                        }
                    } else {
                        outError = "UirEncoder: round-trip verify failed on " + prefix +
                                ": invalid callee parameter flags";
                        return false;
                    }
                }
                if (ptrSeen != ptrCnt || valSeen != valCnt) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": call parameter partition mismatch";
                    return false;
                }
                const FuncExtMeta* cext = pkg.funcExt(cid);
                if (!cext) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": missing FuncExtMeta on called function " + std::to_string(cid);
                    return false;
                }
                for (uint32_t i = 0u; i < cext->ifaceCount; ++i) {
                    const uint16_t cgid = pkg.ifaceGlobalId(cext->ifaceStart + i);
                    if (entryIfaceMask[cgid] == 0u ||
                            (!isEntry && callerAllowedGlobals[cgid] == 0u)) {
                        outError = "UirEncoder: round-trip verify failed on " + prefix +
                                ": callee " + std::to_string(cid) + " global " +
                                std::to_string(cgid) + " is not a subset of caller/entry globals";
                        return false;
                    }
                }

                const uint8_t st = funcState[cid];
                if (st == 1u) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": recursive call cycle involving function " + std::to_string(cid);
                    return false;
                }
                if (st == 2u) {
                    if (!foldChildHeight(curFid, curDepth, cid)) {
                        return false;
                    }
                } else if (st == 0u) {
                    if (uint64_t(finishedNonEntry) + uint64_t(curDepth) +
                            uint64_t(calleeEdges.size() - edgeBase) >= kMaxReachableFuncs) {
                        outError = "UirEncoder: round-trip verify failed on " + prefix +
                                ": reachable non-entry function count exceeds " +
                                std::to_string(kMaxReachableFuncs);
                        return false;
                    }
                    funcState[cid] = 3u;
                    calleeEdges.push_back(cid);
                }

                outValCnt = valCnt;
                return true;
            };

            auto validateExprSubtree = [&](const uint8_t*& opP, const uint8_t* opEnd,
                    const uint8_t*& tagP, const uint8_t* tagEnd,
                    const uint8_t*& opndP, const uint8_t* opndEnd, uint32_t blkId) -> bool {
                exprStack.clear();
                exprStack.push_back({ TYPE_VOID, false });
                while (!exprStack.empty()) {
                    const ExprCheckItem item = exprStack.back();
                    exprStack.pop_back();
                    if (opP >= opEnd || ++exprOpVisits > kMaxVerifyExprOps) {
                        outError = "UirEncoder: round-trip verify failed on " + prefix +
                                " block " + std::to_string(blkId) +
                                ": expression stream truncated or op budget exceeded";
                        return false;
                    }
                    if (item.checkType) {
                        ExprTypePrec valEtp{};
                        if (!inferAt(opP, opEnd, tagP, tagEnd, opndP, opndEnd, blkId, valEtp)) {
                            return false;
                        }
                        if (valEtp.typeId != item.expectedTypeId) {
                            outError = "UirEncoder: round-trip verify failed on " + prefix +
                                    " block " + std::to_string(blkId) +
                                    ": ExprCall value argument type mismatch";
                            return false;
                        }
                    }
                    const auto op = IrOp(*opP++);
                    bool lebFail = false;
                    uint64_t add = 0u;
                    auto checkTag = [&]() -> bool {
                        const uint32_t t = readUlebChecked(tagP, tagEnd, lebFail);
                        const uint32_t ty = t >> 2u;
                        return !lebFail && ty < pkg.typeCount() && pkg.isTypePresent(uint16_t(ty));
                    };

                    switch (op) {
                        case IrOp::ExprLocalLet: {
                            const uint32_t dist = readUlebChecked(opndP, opndEnd, lebFail);
                            if (lebFail || dist >= letTypePrecs.size()) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": ExprLocalLet distance out of range";
                                return false;
                            }
                            break;
                        }
                        case IrOp::ExprConst: {
                            const uint32_t raw = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t cid = raw >> 1u;
                            if (lebFail || cid >= pkg.constCount() ||
                                    !pkg.isConstPresent(uint16_t(cid))) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": ExprConst index out of range";
                                return false;
                            }
                            break;
                        }
                        case IrOp::ExprLoadLocal: {
                            const uint32_t raw = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t lidx = raw >> 2u;
                            if (lebFail || lidx >= fn.localVarCount ||
                                    !isReadableLocalFlag(pkg.localVar(fnLvStart + lidx).flags)) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": ExprLoadLocal index or local flags invalid";
                                return false;
                            }
                            break;
                        }
                        case IrOp::ExprLoadGlobal: {
                            const uint32_t raw = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t gidx = raw >> 2u;
                            if (lebFail || gidx >= pkg.globalCount() ||
                                    !pkg.isGlobalPresent(uint16_t(gidx)) ||
                                    (!isEntry && callerAllowedGlobals[gidx] == 0u)) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": ExprLoadGlobal index out of range or disallowed";
                                return false;
                            }
                            break;
                        }
                        case IrOp::ExprLoadChainLocal: {
                            const uint32_t lidx = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t w1 = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t n = w1 >> 2u;
                            if (lebFail || n == 0u || n > kMaxAccessChainIndices ||
                                    lidx >= fn.localVarCount ||
                                    !isChainLoadableLocalFlag(
                                            pkg.localVar(fnLvStart + lidx).flags)) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": ExprLoadChainLocal index, flags, or chain depth invalid";
                                return false;
                            }
                            add = n;
                            break;
                        }
                        case IrOp::ExprLoadChainGlobal: {
                            const uint32_t gidx = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t w1 = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t n = w1 >> 2u;
                            if (lebFail || n == 0u || n > kMaxAccessChainIndices ||
                                    gidx >= pkg.globalCount() ||
                                    !pkg.isGlobalPresent(uint16_t(gidx)) ||
                                    (!isEntry && callerAllowedGlobals[gidx] == 0u)) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": ExprLoadChainGlobal index or chain depth invalid";
                                return false;
                            }
                            add = n;
                            break;
                        }
                        case IrOp::ExprWidthCast:
                            if (!checkTag()) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprWidthCast tag";
                                return false;
                            }
                            add = 1u;
                            break;
                        case IrOp::ExprConstruct: {
                            if (!checkTag()) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprConstruct tag";
                                return false;
                            }
                            const uint32_t arity = readUlebChecked(opndP, opndEnd, lebFail);
                            add = arity;
                            break;
                        }
                        case IrOp::ExprExtract: {
                            const uint32_t w = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t n = w >> 2u;
                            if (lebFail || n == 0u || n > kMaxExtractInsertIndices) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprExtract index count";
                                return false;
                            }
                            for (uint32_t i = 0u; i < n; ++i) {
                                (void)readUlebChecked(opndP, opndEnd, lebFail);
                            }
                            add = 1u;
                            break;
                        }
                        case IrOp::ExprInsert: {
                            if (!checkTag()) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprInsert tag";
                                return false;
                            }
                            const uint32_t n = readUlebChecked(opndP, opndEnd, lebFail);
                            if (lebFail || n == 0u || n > kMaxExtractInsertIndices) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprInsert index count";
                                return false;
                            }
                            for (uint32_t i = 0u; i < n; ++i) {
                                (void)readUlebChecked(opndP, opndEnd, lebFail);
                            }
                            add = 2u;
                            break;
                        }
                        case IrOp::ExprSwizzle: {
                            const uint32_t lf = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t len = lf & 7u;
                            const bool sameVec = (lf & 0x20u) != 0u;
                            if (lebFail || len < 1u || len > 4u) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprSwizzle length";
                                return false;
                            }
                            const uint32_t cnt = sameVec ? 1u : len;
                            for (uint32_t i = 0u; i < cnt; ++i) {
                                (void)readUlebChecked(opndP, opndEnd, lebFail);
                            }
                            add = sameVec ? 1u : 2u;
                            break;
                        }
                        case IrOp::ExprVecDynExtract:
                        case IrOp::ExprVecDynInsert: {
                            const uint32_t pc = readUlebChecked(opndP, opndEnd, lebFail);
                            if (lebFail || pc > 3u) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprVecDyn precision";
                                return false;
                            }
                            add = (op == IrOp::ExprVecDynExtract) ? 2u : 3u;
                            break;
                        }
                        case IrOp::ExprSpvUnary: {
                            const uint32_t w = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t sub = w >> 2u;
                            if (lebFail || sub >= uint32_t(UOP_COUNT)) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprSpvUnary sub-opcode";
                                return false;
                            }
                            if (opNeedsExplicitTag(op, sub) && !checkTag()) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprSpvUnary tag";
                                return false;
                            }
                            add = 1u;
                            break;
                        }
                        case IrOp::ExprSpvBinary: {
                            const uint32_t w = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t sub = w >> 2u;
                            if (lebFail || sub >= uint32_t(BOP_COUNT)) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprSpvBinary sub-opcode";
                                return false;
                            }
                            if (opNeedsExplicitTag(op, sub) && !checkTag()) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprSpvBinary tag";
                                return false;
                            }
                            add = 2u;
                            break;
                        }
                        case IrOp::ExprSelect:
                            if (!checkTag()) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprSelect tag";
                                return false;
                            }
                            add = 3u;
                            break;
                        case IrOp::ExprExtInst: {
                            const uint32_t w = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t sub = w >> 2u;
                            if (lebFail || sub >= uint32_t(EOP_COUNT)) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprExtInst sub-opcode";
                                return false;
                            }
                            if (opNeedsExplicitTag(op, sub) && !checkTag()) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprExtInst tag";
                                return false;
                            }
                            add = kExtOpTable[sub].arity;
                            break;
                        }
                        case IrOp::ExprTexOp: {
                            if (!checkTag()) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprTexOp tag";
                                return false;
                            }
                            const uint32_t spvImgOp = readUlebChecked(opndP, opndEnd, lebFail);
                            (void)readUlebChecked(opndP, opndEnd, lebFail); // mask
                            const uint32_t rawRef = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t imgTy = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t extra = readUlebChecked(opndP, opndEnd, lebFail);
                            if (lebFail || !isTexOpOpcode(spv::Op(spvImgOp)) ||
                                    imgTy >= pkg.typeCount() ||
                                    !pkg.isTypePresent(uint16_t(imgTy))) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprTexOp operands";
                                return false;
                            }
                            const TypeRecord& imgTr = pkg.type(uint16_t(imgTy));
                            const bool hasDref = texOpHasDrefOrGather(spvImgOp);
                            if (hasDref && (imgTr.flags & TF_IMAGE_SUBPASS) != 0u) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": SubpassData image cannot use dref/gather texture op";
                                return false;
                            }
                            if (!validateSamplerRef(rawRef, uint16_t(imgTy), imgTr, true,
                                    spvImgOp)) {
                                return false;
                            }
                            add = 1ull + (hasDref ? 1ull : 0ull) + uint64_t(extra);
                            break;
                        }
                        case IrOp::ExprImageQuery: {
                            if (!checkTag()) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprImageQuery tag";
                                return false;
                            }
                            const uint32_t spvQOp = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t rawRef = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t imgTy = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t hasLod = readUlebChecked(opndP, opndEnd, lebFail);
                            if (lebFail || !isImageQueryOpcode(spv::Op(spvQOp)) || hasLod > 1u ||
                                    imgTy >= pkg.typeCount() ||
                                    !pkg.isTypePresent(uint16_t(imgTy))) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": invalid ExprImageQuery operands";
                                return false;
                            }
                            const TypeRecord& imgTr = pkg.type(uint16_t(imgTy));
                            if (!validateSamplerRef(rawRef, uint16_t(imgTy), imgTr, false,
                                    spvQOp)) {
                                return false;
                            }
                            add = hasLod;
                            break;
                        }
                        case IrOp::ExprClipSpaceFixup: {
                            const uint32_t uboGlobP1 = readUlebChecked(opndP, opndEnd, lebFail);
                            (void)readUlebChecked(opndP, opndEnd, lebFail); // fieldIdx
                            if (lebFail) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": malformed ExprClipSpaceFixup operands";
                                return false;
                            }
                            if (uboGlobP1 > 0u) {
                                const uint32_t g = uboGlobP1 - 1u;
                                if (g >= pkg.globalCount() || !pkg.isGlobalPresent(uint16_t(g)) ||
                                        (!isEntry && callerAllowedGlobals[g] == 0u)) {
                                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                                            ": ExprClipSpaceFixup global out of range or "
                                            "disallowed";
                                    return false;
                                }
                            }
                            add = 1u;
                            break;
                        }
                        case IrOp::ExprCall: {
                            uint32_t valCnt = 0u;
                            uint16_t expectedValTypes[kMaxFuncParams];
                            if (!validateCallHeader(true, opndP, opndEnd, valCnt,
                                    expectedValTypes)) {
                                return false;
                            }
                            const uint64_t avail = uint64_t(opEnd - opP);
                            if (valCnt > avail || exprStack.size() > avail - valCnt) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": ExprCall child count exceeds remaining opcodes";
                                return false;
                            }
                            // Push in reverse so LIFO pops valArg[0] first.
                            for (uint32_t k = valCnt; k > 0u; --k) {
                                exprStack.push_back({ expectedValTypes[k - 1u], true });
                            }
                            break;
                        }
                        default:
                            outError = "UirEncoder: round-trip verify failed on " + prefix +
                                    ": unexpected expression opcode " +
                                    std::to_string(uint32_t(op));
                            return false;
                    }
                    if (lebFail) {
                        outError = "UirEncoder: round-trip verify failed on " + prefix +
                                ": truncated ULEB128 in expression stream";
                        return false;
                    }
                    if (add > 0u) {
                        const uint64_t avail = uint64_t(opEnd - opP);
                        if (add > avail || exprStack.size() > avail - add) {
                            outError = "UirEncoder: round-trip verify failed on " + prefix +
                                    ": expression child count exceeds remaining opcodes";
                            return false;
                        }
                        for (uint64_t i = 0u; i < add; ++i) {
                            exprStack.push_back({ TYPE_VOID, false });
                        }
                    }
                }
                return true;
            };

            std::function<bool(uint32_t, uint32_t, bool)> walkBlock = [&](uint32_t blkId,
                    uint32_t depth, bool inLoopCont) -> bool {
                if (blkId >= blockCount) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": block ID " + std::to_string(blkId) + " out of range";
                    return false;
                }
                if (depth >= kMaxBlockDepth) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": block nesting depth exceeded 64";
                    return false;
                }
                if (++blockVisits > kMaxBlockVisits) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": block visit limit exceeded";
                    return false;
                }

                const UirPackageView::BlockView bv = pkg.block(blkId);
                const uint8_t* opP = bv.opPtr;
                const uint8_t* const opEnd = bv.opPtr + bv.opCount;
                const uint8_t* tagP = bv.tagPtr;
                const uint8_t* const tagEnd = bv.tagEnd;
                const uint8_t* opndP = bv.opndPtr;
                const uint8_t* const opndEnd = bv.opndEnd;
                const size_t savedDepth = letTypePrecs.size();

                auto checkExpr = [&](ExprTypePrec& outEtp) -> bool {
                    if (!inferAt(opP, opEnd, tagP, tagEnd, opndP, opndEnd, blkId, outEtp)) {
                        return false;
                    }
                    return validateExprSubtree(opP, opEnd, tagP, tagEnd, opndP, opndEnd, blkId);
                };

                while (opP < opEnd) {
                    if (++stmtVisits > kMaxStmtVisits) {
                        outError = "UirEncoder: round-trip verify failed on " + prefix +
                                ": statement visit limit exceeded";
                        return false;
                    }
                    const auto op = IrOp(*opP++);
                    bool lebFail = false;
                    ExprTypePrec etp{};
                    switch (op) {
                        case IrOp::StmtStoreLocal: {
                            const uint32_t lidx = readUlebChecked(opndP, opndEnd, lebFail);
                            if (lebFail || lidx >= fn.localVarCount ||
                                    !isWritableLocalFlag(pkg.localVar(fnLvStart + lidx).flags)) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": StmtStoreLocal index out of range or not writable";
                                return false;
                            }
                            if (!checkExpr(etp)) {
                                return false;
                            }
                            break;
                        }
                        case IrOp::StmtStoreGlobal: {
                            const uint32_t gidx = readUlebChecked(opndP, opndEnd, lebFail);
                            if (lebFail || gidx >= pkg.globalCount() ||
                                    !pkg.isGlobalPresent(uint16_t(gidx)) ||
                                    (!isEntry && callerAllowedGlobals[gidx] == 0u)) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": StmtStoreGlobal index out of range or disallowed";
                                return false;
                            }
                            if (!checkExpr(etp)) {
                                return false;
                            }
                            break;
                        }
                        case IrOp::StmtStoreChainLocal:
                        case IrOp::StmtStoreChainGlobal: {
                            const uint32_t idx = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t n = readUlebChecked(opndP, opndEnd, lebFail);
                            if (lebFail || n == 0u || n > kMaxAccessChainIndices) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": StmtStoreChain index count invalid";
                                return false;
                            }
                            if (op == IrOp::StmtStoreChainLocal) {
                                if (idx >= fn.localVarCount ||
                                        !isWritableLocalFlag(
                                                pkg.localVar(fnLvStart + idx).flags)) {
                                    outError = "UirEncoder: round-trip verify failed on " +
                                            prefix +
                                            ": StmtStoreChainLocal index out of range or not "
                                            "writable";
                                    return false;
                                }
                            } else if (idx >= pkg.globalCount() ||
                                    !pkg.isGlobalPresent(uint16_t(idx)) ||
                                    (!isEntry && callerAllowedGlobals[idx] == 0u)) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": StmtStoreChainGlobal index out of range or disallowed";
                                return false;
                            }
                            for (uint32_t i = 0u; i < n; ++i) {
                                if (!checkExpr(etp)) {
                                    return false;
                                }
                            }
                            if (!checkExpr(etp)) {
                                return false;
                            }
                            break;
                        }
                        case IrOp::StmtLet: {
                            if (!checkExpr(etp)) {
                                return false;
                            }
                            letTypePrecs.push_back(
                                    (uint32_t(etp.typeId) << 2u) | uint32_t(etp.prec));
                            break;
                        }
                        case IrOp::StmtIfElse: {
                            const uint32_t tb = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t eb = readUlebChecked(opndP, opndEnd, lebFail);
                            if (lebFail) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": malformed StmtIfElse operands";
                                return false;
                            }
                            if (!checkExpr(etp)) {
                                return false;
                            }
                            if (tb != 0u && !walkBlock(tb - 1u, depth + 1u, inLoopCont)) {
                                return false;
                            }
                            if (eb != 0u && !walkBlock(eb - 1u, depth + 1u, inLoopCont)) {
                                return false;
                            }
                            break;
                        }
                        case IrOp::StmtSwitch: {
                            const uint32_t db = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t cc = readUlebChecked(opndP, opndEnd, lebFail);
                            if (lebFail || cc > kMaxSwitchCasesPerSwitch ||
                                    cc > kMaxCumulativeSwitchCases - activeSwitchCases ||
                                    cc > size_t(opndEnd - opndP) / 2u) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": StmtSwitch case count invalid or out of bounds";
                                return false;
                            }
                            std::vector<uint32_t> cbs(cc);
                            for (uint32_t i = 0u; i < cc; ++i) {
                                (void)readSlebChecked(opndP, opndEnd, lebFail);
                                cbs[i] = readUlebChecked(opndP, opndEnd, lebFail);
                                if (lebFail) {
                                    outError = "UirEncoder: round-trip verify failed on " +
                                            prefix + ": malformed StmtSwitch case pair";
                                    return false;
                                }
                            }
                            if (!checkExpr(etp)) {
                                return false;
                            }
                            activeSwitchCases += cc;
                            bool ok = true;
                            for (uint32_t cb : cbs) {
                                if (cb != 0u && !walkBlock(cb - 1u, depth + 1u, inLoopCont)) {
                                    ok = false;
                                    break;
                                }
                            }
                            if (ok && db != 0u && !walkBlock(db - 1u, depth + 1u, inLoopCont)) {
                                ok = false;
                            }
                            activeSwitchCases -= cc;
                            if (!ok) {
                                return false;
                            }
                            break;
                        }
                        case IrOp::StmtLoop: {
                            const uint32_t bbId = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t cbId = readUlebChecked(opndP, opndEnd, lebFail);
                            const uint32_t flags = readUlebChecked(opndP, opndEnd, lebFail);
                            if (lebFail || flags > 3u) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": malformed StmtLoop operands or flags";
                                return false;
                            }
                            if (!walkBlock(bbId, depth + 1u, inLoopCont)) {
                                return false;
                            }
                            if (cbId != 0u && !walkBlock(cbId - 1u, depth + 1u, true)) {
                                return false;
                            }
                            break;
                        }
                        case IrOp::StmtBreak:
                        case IrOp::StmtContinue:
                            break;
                        case IrOp::StmtReturn:
                            if (fn.retTypeId != TYPE_VOID) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": StmtReturn in non-void function";
                                return false;
                            }
                            if (inLoopCont) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": StmtReturn inside loop continue block";
                                return false;
                            }
                            break;
                        case IrOp::StmtDiscard:
                            if (er.stage != uint8_t(filament::backend::ShaderStage::FRAGMENT)) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": StmtDiscard in non-fragment entry";
                                return false;
                            }
                            if (inLoopCont) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": StmtDiscard inside loop continue block";
                                return false;
                            }
                            break;
                        case IrOp::StmtReturnVal:
                            if (!pkg.hasFuncExt() || isEntry || fn.retTypeId == TYPE_VOID) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": StmtReturnVal requires non-entry non-void function "
                                        "with HDR_HAS_FUNC_EXT";
                                return false;
                            }
                            if (inLoopCont) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": StmtReturnVal inside loop continue block";
                                return false;
                            }
                            if (!checkExpr(etp)) {
                                return false;
                            }
                            if (etp.typeId != fn.retTypeId) {
                                outError = "UirEncoder: round-trip verify failed on " + prefix +
                                        ": StmtReturnVal expression type mismatches callee return "
                                        "type";
                                return false;
                            }
                            break;
                        case IrOp::StmtCall: {
                            uint32_t valCnt = 0u;
                            uint16_t expectedValTypes[kMaxFuncParams];
                            if (!validateCallHeader(false, opndP, opndEnd, valCnt,
                                    expectedValTypes)) {
                                return false;
                            }
                            for (uint32_t k = 0u; k < valCnt; ++k) {
                                if (!checkExpr(etp)) {
                                    return false;
                                }
                                if (etp.typeId != expectedValTypes[k]) {
                                    outError = "UirEncoder: round-trip verify failed on " +
                                            prefix + ": StmtCall value argument type mismatch";
                                    return false;
                                }
                            }
                            break;
                        }
                        default:
                            outError = "UirEncoder: round-trip verify failed on " + prefix +
                                    ": unexpected statement opcode " +
                                    std::to_string(uint32_t(op));
                            return false;
                    }
                }

                if (opP != opEnd || tagP != tagEnd || opndP != opndEnd) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix + " block " +
                            std::to_string(blkId) + ": trailing unconsumed SoA stream bytes";
                    return false;
                }
                letTypePrecs.resize(savedDepth);
                return true;
            };

            if (!walkBlock(fn.rootBlockId, 0u, false)) {
                return false;
            }
            if (!letTypePrecs.empty()) {
                outError = "UirEncoder: round-trip verify failed on " + prefix +
                        ": unbalanced StmtLet stack at function exit";
                return false;
            }
            if (fext) {
                for (uint32_t i = 0u; i < fext->ifaceCount; ++i) {
                    callerAllowedGlobals[pkg.ifaceGlobalId(fext->ifaceStart + i)] = 0u;
                }
            }
            // Reset transient per-frame edge-dedup marks (3 -> 0) before descending into any child
            // so sibling branches sharing a diamond callee still fold its subtree height.
            for (size_t i = edgeBase; i < calleeEdges.size(); ++i) {
                funcState[calleeEdges[i]] = 0u;
            }
            return true;
        };

        funcState[entryRootFid] = 1u;
        dfsFrames.push_back({ entryRootFid, 0u, 0u });
        if (!scanFunction(entryRootFid, 0u, 0u)) {
            return false;
        }
        while (!dfsFrames.empty()) {
            CallDfsFrame& frame = dfsFrames.back();
            const uint32_t curDepth = uint32_t(dfsFrames.size() - 1u);
            if (frame.edgeCursor < calleeEdges.size()) {
                const uint16_t curFn = frame.funcId;
                const uint16_t childId = calleeEdges[frame.edgeCursor++];
                const uint8_t st = funcState[childId];
                if (st == 1u) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": recursive call cycle detected";
                    return false;
                }
                if (st == 2u) {
                    if (!foldChildHeight(curFn, curDepth, childId)) {
                        return false;
                    }
                    continue;
                }
                if (curDepth >= kMaxCallDepth) {
                    outError = "UirEncoder: round-trip verify failed on " + prefix +
                            ": call graph depth exceeds " + std::to_string(kMaxCallDepth);
                    return false;
                }
                funcState[childId] = 1u;
                const uint32_t childEdgeBase = uint32_t(calleeEdges.size());
                dfsFrames.push_back({ childId, childEdgeBase, childEdgeBase });
                if (!scanFunction(childId, curDepth + 1u, childEdgeBase)) {
                    return false;
                }
                continue;
            }
            calleeEdges.resize(frame.edgeBase);
            const uint16_t curFn = frame.funcId;
            dfsFrames.pop_back();
            funcState[curFn] = 2u;
            if (curFn != entryRootFid && ++finishedNonEntry > kMaxReachableFuncs) {
                outError = "UirEncoder: round-trip verify failed on " + prefix +
                        ": reachable non-entry function count exceeds " +
                        std::to_string(kMaxReachableFuncs);
                return false;
            }
            if (!dfsFrames.empty()) {
                if (!foldChildHeight(dfsFrames.back().funcId, uint32_t(dfsFrames.size() - 1u),
                        curFn)) {
                    return false;
                }
            }
        }

        for (uint32_t i = 0u; i < er.ifaceCount; ++i) {
            entryIfaceMask[pkg.ifaceGlobalId(er.ifaceStart + i)] = 0u;
        }
    }
    return true;
}

bool serializeAndVerifyPackage(const EncodeOptions& opts,
        const std::vector<std::vector<RawDescEntry>>& uniqueMslProfiles,
        const std::vector<std::vector<uint16_t>>& entrySpecConsts,
        ModuleBuilder& mb, EncodedUirPackage& out, std::string& outError) {
    const size_t maxU32 = size_t(std::numeric_limits<uint32_t>::max());

    // 1. Append deduplicated ascending entry spec-const slices strictly AFTER all Composite and
    //    SpecOp children so ConstRecord::payloadIdx stays <= 0xFFFFu.
    std::unordered_map<std::string, uint32_t> specSliceMap;
    for (size_t e = 0u; e < mb.entries.size(); ++e) {
        const std::vector<uint16_t>& slice = entrySpecConsts[e];
        if (slice.empty()) {
            mb.entries[e].specConstStart = 0u;
            mb.entries[e].specConstCount = 0u;
            continue;
        }
        if (slice.size() > 0xFFFFu) {
            outError = "UirEncoder: entry spec-const slice length exceeds uint16_t (65535)";
            return false;
        }
        std::string sliceKey(reinterpret_cast<const char*>(slice.data()), slice.size() * 2u);
        auto it = specSliceMap.find(sliceKey);
        if (it != specSliceMap.end()) {
            mb.entries[e].specConstStart = it->second;
            mb.entries[e].specConstCount = uint16_t(slice.size());
        } else {
            if (slice.size() > maxU32 - mb.constChildren.size()) {
                outError = "UirEncoder: SEC_CONSTS children pool exceeds uint32_t";
                return false;
            }
            const uint32_t start = uint32_t(mb.constChildren.size());
            mb.constChildren.insert(mb.constChildren.end(), slice.begin(), slice.end());
            specSliceMap.emplace(std::move(sliceKey), start);
            mb.entries[e].specConstStart = start;
            mb.entries[e].specConstCount = uint16_t(slice.size());
        }
    }

    // 2. Build MAT_UIRS sideband (interning strings strictly BEFORE serializing SEC_STRINGS!).
    out.sidebandBytes.clear();
    if (opts.emitMetalSideband && !uniqueMslProfiles.empty()) {
        if (uniqueMslProfiles.size() > kMaxMslProfiles) {
            outError = "UirEncoder: MAT_UIRS profile count exceeds limit (16)";
            return false;
        }
        std::vector<MslProfileSlice> mslProfiles;
        std::vector<MslSidebandDesc> mslSideband;
        mslProfiles.reserve(uniqueMslProfiles.size());
        for (const auto& prof : uniqueMslProfiles) {
            if (prof.size() > 0xFFFFu || prof.size() > 0xFFFFu - mslSideband.size()) {
                outError = "UirEncoder: MAT_UIRS total descriptor count exceeds uint16_t (65535)";
                return false;
            }
            MslProfileSlice sl{};
            sl.start = uint16_t(mslSideband.size());
            sl.count = uint16_t(prof.size());
            for (const RawDescEntry& dm : prof) {
                MslSidebandDesc sd{};
                sd.set = dm.set;
                sd.binding = dm.binding;
                sd.stageMask = dm.stageMask;
                sd.kindAndFlags = dm.kindAndFlags;
                if (!mb.internString(dm.name, sd.nameStrId, outError)) {
                    return false;
                }
                if (!dm.typeName.empty()) {
                    if (!mb.internString(dm.typeName, sd.typeNameStrId, outError)) {
                        return false;
                    }
                }
                mslSideband.push_back(sd);
            }
            mslProfiles.push_back(sl);
        }
        const uint16_t pCnt = uint16_t(mslProfiles.size());
        const uint16_t dCnt = uint16_t(mslSideband.size());
        const size_t totalSbBytes = 4u + size_t(pCnt) * sizeof(MslProfileSlice) +
                size_t(dCnt) * sizeof(MslSidebandDesc);
        if (totalSbBytes > maxU32) {
            outError = "UirEncoder: MAT_UIRS byte size exceeds uint32_t";
            return false;
        }
        out.sidebandBytes.resize(totalSbBytes);
        std::memcpy(out.sidebandBytes.data(), &pCnt, 2u);
        std::memcpy(out.sidebandBytes.data() + 2u, &dCnt, 2u);
        if (pCnt > 0u) {
            std::memcpy(out.sidebandBytes.data() + 4u, mslProfiles.data(),
                    size_t(pCnt) * sizeof(MslProfileSlice));
        }
        if (dCnt > 0u) {
            std::memcpy(out.sidebandBytes.data() + 4u + size_t(pCnt) * sizeof(MslProfileSlice),
                    mslSideband.data(), size_t(dCnt) * sizeof(MslSidebandDesc));
        }
    }
    out.stats.mslSidebandBytes = uint32_t(out.sidebandBytes.size());

    // 3. Serialize MAT_UIR (irVersion = 1) with exact section alignments {1,4,4,4,8,4,4,1,1,1}.
    out.uirBytes.clear();
    out.uirBytes.resize(sizeof(UirHeader), 0u);
    UirHeader hdr{};

    auto addSection = [&](SectionId id, const void* ptr, size_t len, size_t alignPow2) -> bool {
        while ((out.uirBytes.size() & (alignPow2 - 1u)) != 0u) {
            if (out.uirBytes.size() >= maxU32) {
                outError = "UirEncoder: MAT_UIR payload exceeds uint32_t byte size";
                return false;
            }
            out.uirBytes.push_back(0u);
        }
        if (len > maxU32 || len > maxU32 - out.uirBytes.size()) {
            outError = "UirEncoder: MAT_UIR section byte range exceeds uint32_t";
            return false;
        }
        hdr.sections[id].byteOffset = uint32_t(out.uirBytes.size());
        hdr.sections[id].countOrByteLen = uint32_t(len);
        out.stats.secBytes[id] = uint32_t(len);
        if (len > 0u) {
            const auto* bytes = static_cast<const uint8_t*>(ptr);
            out.uirBytes.insert(out.uirBytes.end(), bytes, bytes + len);
        }
        return true;
    };

    // SEC_STRINGS (align 1)
    if (!addSection(SEC_STRINGS, mb.stringPool.data(), mb.stringPool.size(), 1u)) {
        return false;
    }

    // SEC_TYPES (align 4): [u32 sharedTypeMask, u32 storedTypeCount] + TypeRecord[] + Field[]
    {
        std::vector<TypeRecord> storedTypes;
        for (uint32_t b = 0u; b < kSharedTypeCount; ++b) {
            if ((mb.sharedTypeMask & (uint32_t(1u) << b)) != 0u) {
                storedTypes.push_back(mb.sharedTypes[b]);
            }
        }
        storedTypes.insert(storedTypes.end(), mb.matTypes.begin(), mb.matTypes.end());
        const uint32_t storedCnt = uint32_t(storedTypes.size());
        const uint64_t secBytes64 = 8ull + uint64_t(storedTypes.size()) * sizeof(TypeRecord) +
                uint64_t(mb.fields.size()) * sizeof(StructFieldRecord);
        if (secBytes64 > maxU32) {
            outError = "UirEncoder: SEC_TYPES byte size exceeds uint32_t";
            return false;
        }
        std::vector<uint8_t> sec(static_cast<size_t>(secBytes64));
        std::memcpy(sec.data(), &mb.sharedTypeMask, 4u);
        std::memcpy(sec.data() + 4u, &storedCnt, 4u);
        if (!storedTypes.empty()) {
            std::memcpy(sec.data() + 8u, storedTypes.data(),
                    storedTypes.size() * sizeof(TypeRecord));
        }
        if (!mb.fields.empty()) {
            std::memcpy(sec.data() + 8u + storedTypes.size() * sizeof(TypeRecord),
                    mb.fields.data(), mb.fields.size() * sizeof(StructFieldRecord));
        }
        if (!addSection(SEC_TYPES, sec.data(), sec.size(), 4u)) {
            return false;
        }
    }

    // SEC_CONSTS (align 4): [u32 lit32Count, u32 childCount] + ConstRecord[] + u32[] + u16[]
    {
        if (mb.constLit32.size() > maxU32 || mb.constChildren.size() > maxU32) {
            outError = "UirEncoder: SEC_CONSTS pool count exceeds uint32_t";
            return false;
        }
        const uint32_t lc = uint32_t(mb.constLit32.size());
        const uint32_t cc = uint32_t(mb.constChildren.size());
        const uint64_t secBytes64 = 8ull + uint64_t(mb.storedConsts.size()) * sizeof(ConstRecord) +
                uint64_t(lc) * 4ull + uint64_t(cc) * 2ull;
        if (secBytes64 > maxU32) {
            outError = "UirEncoder: SEC_CONSTS byte size exceeds uint32_t";
            return false;
        }
        std::vector<uint8_t> sec(static_cast<size_t>(secBytes64));
        uint8_t* p = sec.data();
        std::memcpy(p, &lc, 4u);
        p += 4u;
        std::memcpy(p, &cc, 4u);
        p += 4u;
        if (!mb.storedConsts.empty()) {
            const size_t cb = mb.storedConsts.size() * sizeof(ConstRecord);
            std::memcpy(p, mb.storedConsts.data(), cb);
            p += cb;
        }
        if (lc > 0u) {
            std::memcpy(p, mb.constLit32.data(), size_t(lc) * 4u);
            p += size_t(lc) * 4u;
        }
        if (cc > 0u) {
            std::memcpy(p, mb.constChildren.data(), size_t(cc) * 2u);
        }
        if (!addSection(SEC_CONSTS, sec.data(), sec.size(), 4u)) {
            return false;
        }
    }

    // SEC_GLOBALS (align 4): [u64 sharedGlobalMask, u32 storedGlobalCount] (12B memcpy!) +
    //                        GlobalRecord[] + u16[] ifaceGlobals
    {
        std::vector<GlobalRecord> storedGlobals;
        for (uint32_t b = 0u; b < kSharedGlobalCount; ++b) {
            if ((mb.sharedGlobalMask & (uint64_t(1u) << b)) != 0u) {
                storedGlobals.push_back(mb.sharedGlobals[b]);
            }
        }
        storedGlobals.insert(storedGlobals.end(), mb.matGlobals.begin(), mb.matGlobals.end());
        const uint32_t storedCnt = uint32_t(storedGlobals.size());
        const uint64_t secBytes64 = 12ull + uint64_t(storedGlobals.size()) * sizeof(GlobalRecord) +
                uint64_t(mb.ifaceGlobalPool.size()) * 2ull;
        if (secBytes64 > maxU32) {
            outError = "UirEncoder: SEC_GLOBALS byte size exceeds uint32_t";
            return false;
        }
        std::vector<uint8_t> sec(static_cast<size_t>(secBytes64));
        std::memcpy(sec.data(), &mb.sharedGlobalMask, 8u);
        std::memcpy(sec.data() + 8u, &storedCnt, 4u);
        if (!storedGlobals.empty()) {
            std::memcpy(sec.data() + 12u, storedGlobals.data(),
                    storedGlobals.size() * sizeof(GlobalRecord));
        }
        if (!mb.ifaceGlobalPool.empty()) {
            std::memcpy(sec.data() + 12u + storedGlobals.size() * sizeof(GlobalRecord),
                    mb.ifaceGlobalPool.data(), mb.ifaceGlobalPool.size() * 2u);
        }
        if (!addSection(SEC_GLOBALS, sec.data(), sec.size(), 4u)) {
            return false;
        }
    }

    // SEC_ENTRIES (align 8): EntryRecord[] + trailing ComputeEntryMeta[]
    {
        const uint64_t secBytes64 = uint64_t(mb.entries.size()) * sizeof(EntryRecord) +
                uint64_t(mb.computeMetas.size()) * sizeof(ComputeEntryMeta);
        if (secBytes64 > maxU32) {
            outError = "UirEncoder: SEC_ENTRIES byte size exceeds uint32_t";
            return false;
        }
        std::vector<uint8_t> sec(static_cast<size_t>(secBytes64));
        if (!mb.entries.empty()) {
            std::memcpy(sec.data(), mb.entries.data(), mb.entries.size() * sizeof(EntryRecord));
        }
        if (!mb.computeMetas.empty()) {
            std::memcpy(sec.data() + mb.entries.size() * sizeof(EntryRecord),
                    mb.computeMetas.data(), mb.computeMetas.size() * sizeof(ComputeEntryMeta));
        }
        if (!addSection(SEC_ENTRIES, sec.data(), sec.size(), 8u)) {
            return false;
        }
    }

    // SEC_FUNCS (align 4):
    //   !needsFuncExt: FuncRecord[N] + LocalVarDecl[M] (byte-identical to M2)
    //   needsFuncExt:  [u32 lvCount] + FuncRecord[N] + LocalVarDecl[M] + FuncExtMeta[N]
    {
        if (mb.funcs.size() > 0xFFFFu) {
            outError = "UirEncoder: SEC_FUNCS unique function count exceeds uint16_t (65535)";
            return false;
        }
        if (mb.localVars.size() > maxU32) {
            outError = "UirEncoder: SEC_FUNCS LocalVarDecl count exceeds uint32_t";
            return false;
        }
        if (mb.funcExtMeta.size() != mb.funcs.size()) {
            outError = "UirEncoder: internal error: funcExtMeta size mismatch with funcs";
            return false;
        }
        // Verify every function's 32-bit LocalVarDecl slice stays in range even when
        // opts.verifyRoundTrip == false.
        for (size_t i = 0u; i < mb.funcs.size(); ++i) {
            const uint32_t lvStart32 = uint32_t(mb.funcs[i].localVarStart) |
                    (uint32_t(mb.funcExtMeta[i].localVarStartHi) << 16u);
            if (uint64_t(lvStart32) + uint64_t(mb.funcs[i].localVarCount) >
                    uint64_t(mb.localVars.size())) {
                outError = "UirEncoder: internal error: function " + std::to_string(i) +
                        " LocalVarDecl slice exceeds pool size";
                return false;
            }
        }
        if (mb.needsFuncExt) {
            const uint64_t secBytes64 = 4ull +
                    uint64_t(mb.funcs.size()) * (sizeof(FuncRecord) + sizeof(FuncExtMeta)) +
                    uint64_t(mb.localVars.size()) * sizeof(LocalVarDecl);
            if (secBytes64 > maxU32) {
                outError = "UirEncoder: SEC_FUNCS byte size exceeds uint32_t";
                return false;
            }
            const uint32_t lvCnt = uint32_t(mb.localVars.size());
            const size_t funcsBytes = mb.funcs.size() * sizeof(FuncRecord);
            const size_t localsBytes = mb.localVars.size() * sizeof(LocalVarDecl);
            const size_t extBytes = mb.funcExtMeta.size() * sizeof(FuncExtMeta);
            std::vector<uint8_t> sec(static_cast<size_t>(secBytes64));
            uint8_t* p = sec.data();
            std::memcpy(p, &lvCnt, 4u);
            p += 4u;
            if (!mb.funcs.empty()) {
                std::memcpy(p, mb.funcs.data(), funcsBytes);
                p += funcsBytes;
            }
            if (!mb.localVars.empty()) {
                std::memcpy(p, mb.localVars.data(), localsBytes);
                p += localsBytes;
            }
            if (!mb.funcExtMeta.empty()) {
                std::memcpy(p, mb.funcExtMeta.data(), extBytes);
            }
            if (!addSection(SEC_FUNCS, sec.data(), sec.size(), 4u)) {
                return false;
            }
        } else {
            for (const FuncExtMeta& ext : mb.funcExtMeta) {
                if (ext.ifaceStart != 0u || ext.ifaceCount != 0u || ext.localVarStartHi != 0u) {
                    outError = "UirEncoder: internal error: non-zero FuncExtMeta without "
                            "HDR_HAS_FUNC_EXT";
                    return false;
                }
            }
            const uint64_t secBytes64 = uint64_t(mb.funcs.size()) * sizeof(FuncRecord) +
                    uint64_t(mb.localVars.size()) * sizeof(LocalVarDecl);
            if (secBytes64 > maxU32) {
                outError = "UirEncoder: SEC_FUNCS byte size exceeds uint32_t";
                return false;
            }
            const size_t funcsBytes = mb.funcs.size() * sizeof(FuncRecord);
            const size_t localsBytes = mb.localVars.size() * sizeof(LocalVarDecl);
            std::vector<uint8_t> sec(static_cast<size_t>(secBytes64));
            if (!mb.funcs.empty()) {
                std::memcpy(sec.data(), mb.funcs.data(), funcsBytes);
            }
            if (!mb.localVars.empty()) {
                std::memcpy(sec.data() + funcsBytes, mb.localVars.data(), localsBytes);
            }
            if (!addSection(SEC_FUNCS, sec.data(), sec.size(), 4u)) {
                return false;
            }
        }
    }

    // SEC_BLOCKS (align 4)
    {
        const uint64_t blkBytes64 = uint64_t(mb.blocks.size()) * sizeof(RawBlockRecord);
        if (blkBytes64 > maxU32) {
            outError = "UirEncoder: SEC_BLOCKS byte size exceeds uint32_t";
            return false;
        }
        if (!addSection(SEC_BLOCKS, mb.blocks.data(), size_t(blkBytes64), 4u)) {
            return false;
        }
    }

    // SEC_OPCODES / SEC_TYPETAGS / SEC_OPERANDS (align 1)
    if (!addSection(SEC_OPCODES, mb.opcodes.data(), mb.opcodes.size(), 1u) ||
            !addSection(SEC_TYPETAGS, mb.typetags.data(), mb.typetags.size(), 1u) ||
            !addSection(SEC_OPERANDS, mb.operands.data(), mb.operands.size(), 1u)) {
        return false;
    }

    hdr.magic = UIR_MAGIC;
    hdr.irVersion = UIR_VERSION;
    hdr.flags = mb.needsFuncExt ? uint16_t(HDR_HAS_FUNC_EXT) : uint16_t(HDR_NONE);
    hdr.supportedApiMask = opts.targetApiMask;
    hdr.shaderModelMask = 0u;
    for (const EntryRecord& e : mb.entries) {
        hdr.shaderModelMask |= uint16_t(1u << uint32_t(e.shaderModel - 1u));
    }
    hdr.entryCount = uint32_t(mb.entries.size());
    hdr.uniqueFuncCount = uint32_t(mb.funcs.size());
    hdr.typeCount = kMaterialTypeBase + uint32_t(mb.matTypes.size());
    hdr.constCount = kBuiltinConstCount + uint32_t(mb.storedConsts.size());
    hdr.globalCount = kMaterialGlobalBase + uint32_t(mb.matGlobals.size());
    std::memcpy(out.uirBytes.data(), &hdr, sizeof(hdr));

    out.stats.uniqueFunctions = hdr.uniqueFuncCount;
    out.stats.totalBlocksBeforeDedup = mb.totalBlocksCreated;
    out.stats.uniqueBlocksAfterDedup = uint32_t(mb.blocks.size());

    if (opts.verifyRoundTrip) {
        UirPackageView verifyPkg;
        const uint8_t* sbData = out.sidebandBytes.empty() ? nullptr : out.sidebandBytes.data();
        if (!verifyPkg.parse(out.uirBytes.data(), out.uirBytes.size(), sbData,
                out.sidebandBytes.size())) {
            outError = "UirEncoder: round-trip self-check UirPackageView::parse() failed";
            return false;
        }
        if (!verifyEncodedPackageStreams(verifyPkg, mb.computeMetas, outError)) {
            return false;
        }
    }
    return true;
}

} // namespace

bool encodeMaterialToUir(
        const MaterialInfo& info,
        const std::vector<InputEntry>& entries,
        const EncodeOptions& opts,
        EncodedUirPackage& out,
        std::string& outError) {
    out = {};
    outError.clear();

    auto fail = [&]() -> bool {
        out = {};
        return false;
    };

    if (entries.empty()) {
        outError = "UirEncoder: input entry list is empty";
        return fail();
    }
    if (opts.targetApiMask > 0x0Fu) {
        outError = "UirEncoder: EncodeOptions::targetApiMask (" +
                std::to_string(opts.targetApiMask) + ") contains unknown bits outside 0x0F";
        return fail();
    }

    bool isOptimized = true;
    switch (opts.optimization) {
        case MaterialBuilder::Optimization::PERFORMANCE:
        case MaterialBuilder::Optimization::SIZE:
            isOptimized = true;
            break;
        case MaterialBuilder::Optimization::NONE:
        case MaterialBuilder::Optimization::PREPROCESSOR:
            isOptimized = false;
            break;
        default:
            outError = "UirEncoder: unknown MaterialBuilder::Optimization value (" +
                    std::to_string(int(opts.optimization)) + ")";
            return fail();
    }

    if (entries.size() > size_t(std::numeric_limits<uint32_t>::max())) {
        outError = "UirEncoder: input entry count exceeds uint32_t";
        return fail();
    }

    std::vector<const InputEntry*> sortedEntries;
    sortedEntries.reserve(entries.size());
    for (const InputEntry& e : entries) {
        const uint8_t model = uint8_t(e.model);
        const uint8_t stage = uint8_t(e.stage);
        const std::string prefix = formatEntryPrefix(e);
        if (model != uint8_t(filament::backend::ShaderModel::MOBILE) &&
                model != uint8_t(filament::backend::ShaderModel::DESKTOP)) {
            outError = "UirEncoder: " + prefix + ": unsupported ShaderModel (expected MOBILE=1 "
                    "or DESKTOP=2)";
            return fail();
        }
        if (stage != uint8_t(filament::backend::ShaderStage::VERTEX) &&
                stage != uint8_t(filament::backend::ShaderStage::FRAGMENT) &&
                stage != uint8_t(filament::backend::ShaderStage::COMPUTE)) {
            outError = "UirEncoder: " + prefix + ": unsupported ShaderStage (expected VERTEX=0, "
                    "FRAGMENT=1, or COMPUTE=2)";
            return fail();
        }
        if (e.spirv.empty()) {
            outError = "UirEncoder: " + prefix + ": input SPIR-V buffer is empty";
            return fail();
        }
        sortedEntries.push_back(&e);
    }

    auto entryKey = [](const InputEntry* e) noexcept -> uint32_t {
        return (uint32_t(e->model) << 16u) | (uint32_t(e->variant.key) << 8u) | uint32_t(e->stage);
    };
    std::sort(sortedEntries.begin(), sortedEntries.end(),
            [&](const InputEntry* a, const InputEntry* b) {
                return entryKey(a) < entryKey(b);
            });
    for (size_t i = 1u; i < sortedEntries.size(); ++i) {
        if (entryKey(sortedEntries[i]) == entryKey(sortedEntries[i - 1u])) {
            outError = "UirEncoder: duplicate input entry key for " +
                    formatEntryPrefix(*sortedEntries[i]);
            return fail();
        }
    }

    out.stats.totalInputEntries = uint32_t(sortedEntries.size());

    AbiSymbolTable abiSyms;
    populateMaterialInfoSymbols(info, abiSyms);

    // Stage-descending encode order (FS before VS) keeps hotter FS IDs in 1-byte ULEB128 range,
    // while EntryRecord[] stays strictly ascending by (model, variant, stage).
    std::vector<size_t> encodeOrder(sortedEntries.size());
    for (size_t i = 0u; i < sortedEntries.size(); ++i) {
        encodeOrder[i] = i;
    }
    std::stable_sort(encodeOrder.begin(), encodeOrder.end(), [&](size_t a, size_t b) {
        return uint8_t(sortedEntries[a]->stage) > uint8_t(sortedEntries[b]->stage);
    });

    // Phase 1a: Stage A + Stage B on a single IRContext per entry.
    std::vector<PreparedEntry> prepared(encodeOrder.size());
    for (size_t ordIdx = 0u; ordIdx < encodeOrder.size(); ++ordIdx) {
        const size_t entryIdx = encodeOrder[ordIdx];
        const InputEntry& entry = *sortedEntries[entryIdx];
        PreparedEntry& pe = prepared[ordIdx];
        pe.entryIdx = entryIdx;
        pe.prefix = formatEntryPrefix(entry);

        if (!runStageAOnEntry(entry, opts, isOptimized, abiSyms, pe, outError)) {
            return fail();
        }

        // Prune dead Function* keys freed by Stage A before Stage C can allocate new clones
        // (prevents heap-allocator ABA stale-name inheritance).
        pruneStaleFuncNameEntries(pe.ctx->module(), pe.preStripFuncNames);
        if (!discoverAndValidateCallGraph(pe.ctx.get(), pe, pe.reachableFuncs, outError)) {
            return fail();
        }

        // Stage C: External-only sampler parameter specialization (Option S1).
        pe.externalSamplerParams.clear();
        if (pe.reachableFuncs.size() > 1u && !abiSyms.externalSamplerDescs.empty()) {
            std::unordered_set<uint32_t> externalGlobalIds;
            if (!collectExternalSamplerGlobalIds(pe.ctx->module(), abiSyms, pe.prefix,
                    externalGlobalIds, outError)) {
                return fail();
            }
            if (!externalGlobalIds.empty()) {
                const Function* entryFnPtr = nullptr;
                const Function* sentinelFnPtr = nullptr;
                std::unordered_set<const Function*> killHelperFnPtrs;
                for (const Function& fn : *pe.ctx->module()) {
                    const uint32_t fid = fn.result_id();
                    if (fid == pe.entryFnId) {
                        entryFnPtr = &fn;
                    }
                    if (pe.sentinelFuncId != 0u && fid == pe.sentinelFuncId) {
                        sentinelFnPtr = &fn;
                    }
                    if (pe.killHelperFuncIds.count(fid) != 0u) {
                        killHelperFnPtrs.insert(&fn);
                    }
                }

                bool cloneChanged = false;
                std::string cloneErr;
                if (!cloneExternalSamplerCallees(pe.ctx.get(), pe.entryFnId, pe.sentinelFuncId,
                        pe.killHelperFuncIds, externalGlobalIds, pe.preStripFuncNames,
                        pe.externalSamplerParams, cloneChanged, cloneErr)) {
                    outError = "UirEncoder: " + pe.prefix + ": " + cloneErr;
                    return fail();
                }

                if (cloneChanged) {
                    std::string& diag = *pe.diagSink;
                    PassManager pm;
                    pm.SetTargetEnv(SPV_ENV_UNIVERSAL_1_3);
                    pm.SetMessageConsumer(makeDiagnosticConsumer(diag));
                    pm.AddPass<spvtools::opt::EliminateDeadFunctionsPass>();
                    pm.AddPass<spvtools::opt::CompactIdsPass>();
                    if (!runPassManagerChecked(pe.ctx.get(), pm, pe.prefix,
                            "StageC-PostCloneCleanup", diag, outError)) {
                        return fail();
                    }

                    // Refresh compacted IDs by live Function* membership without dereferencing
                    // any snapshotted pointer that EliminateDeadFunctionsPass may have freed.
                    std::unordered_set<const Function*> liveFns;
                    uint32_t newEntryFnId = 0u;
                    uint32_t newSentinelFnId = 0u;
                    std::unordered_set<uint32_t> newKillHelperFuncIds;
                    for (const Function& fn : *pe.ctx->module()) {
                        const Function* fp = &fn;
                        const uint32_t fid = fn.result_id();
                        liveFns.insert(fp);
                        if (fp == entryFnPtr) {
                            newEntryFnId = fid;
                        }
                        if (sentinelFnPtr != nullptr && fp == sentinelFnPtr) {
                            newSentinelFnId = fid;
                        }
                        if (killHelperFnPtrs.count(fp) != 0u) {
                            newKillHelperFuncIds.insert(fid);
                        }
                    }
                    if (newEntryFnId == 0u) {
                        outError = "UirEncoder: " + pe.prefix +
                                ": entry function lost after Stage C cleanup";
                        return fail();
                    }
                    pe.entryFnId = newEntryFnId;
                    pe.sentinelFuncId = newSentinelFnId;
                    pe.killHelperFuncIds = std::move(newKillHelperFuncIds);

                    for (auto it = pe.externalSamplerParams.begin();
                            it != pe.externalSamplerParams.end(); ) {
                        if (liveFns.count(it->first) == 0u) {
                            it = pe.externalSamplerParams.erase(it);
                        } else {
                            ++it;
                        }
                    }
                    for (auto it = pe.preStripFuncNames.begin();
                            it != pe.preStripFuncNames.end(); ) {
                        if (liveFns.count(it->first) == 0u) {
                            it = pe.preStripFuncNames.erase(it);
                        } else {
                            ++it;
                        }
                    }

                    if (!discoverAndValidateCallGraph(pe.ctx.get(), pe, pe.reachableFuncs,
                            outError)) {
                        return fail();
                    }
                }
            }
        }

        std::string stageBErr;
        if (!computeStageBPrecision(pe.ctx.get(), pe.precInfo, stageBErr)) {
            outError = "UirEncoder: " + pe.prefix + ": " + stageBErr;
            return fail();
        }
        accumulateStageBStats(out.stageBStats, pe.precInfo.stats);
    }

    // Stage C: Build MAT_UIRS sideband profiles directly from InputEntry::metalDescriptors.
    std::vector<std::vector<RawDescEntry>> uniqueMslProfiles;
    std::vector<uint8_t> entryMslProfileIdx;
    if (!buildMetalSidebandProfiles(sortedEntries, opts, prepared, uniqueMslProfiles,
            entryMslProfileIdx, outError)) {
        return fail();
    }

    // Phase 1b: Validate module declarations and attach ABI struct names.
    for (PreparedEntry& pe : prepared) {
        if (!validateAndCollectEntryDeclarations(*sortedEntries[pe.entryIdx], opts, abiSyms, pe,
                outError)) {
            return fail();
        }
    }

    // Phase 2: Deterministic cross-material pool canonicalization & per-entry pool mapping.
    ModuleBuilder mb;
    if (!preInternSpecConstants(prepared, mb, outError) ||
            !preInternScalarConstants(prepared, mb, outError)) {
        return fail();
    }
    for (PreparedEntry& pe : prepared) {
        if (!buildEntryPools(*sortedEntries[pe.entryIdx], opts, abiSyms, pe, mb, outError)) {
            return fail();
        }
    }

    // Phase 3: Stage D structured CFG & expression lowering.
    mb.entries.resize(sortedEntries.size());
    std::vector<std::vector<uint16_t>> entrySpecConsts(sortedEntries.size());
    for (PreparedEntry& pe : prepared) {
        const size_t entryIdx = pe.entryIdx;
        if (!encodeEntryBody(*sortedEntries[entryIdx], entryMslProfileIdx[entryIdx], opts,
                isOptimized, pe, mb, out.stats, entrySpecConsts[entryIdx], outError)) {
            return fail();
        }
    }

    // Phase 4: Serialize MAT_UIRS + MAT_UIR and run round-trip verification.
    if (!serializeAndVerifyPackage(opts, uniqueMslProfiles, entrySpecConsts, mb, out, outError)) {
        return fail();
    }
    return true;
}

} // namespace filamat::uir
