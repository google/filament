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

#include "DualPrecisionPass.h"

#include <filair/Format.h>

#include <source/operand.h>
#include <source/opt/basic_block.h>
#include <source/opt/build_module.h>
#include <source/opt/def_use_manager.h>
#include <source/opt/function.h>
#include <source/opt/instruction.h>
#include <source/opt/ir_context.h>
#include <source/opt/module.h>
#include <source/opt/reflect.h>
#include <spirv-tools/libspirv.h>
#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp11>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace filamat::uir {
namespace {

using spvtools::opt::BasicBlock;
using spvtools::opt::Function;
using spvtools::opt::IRContext;
using spvtools::opt::Instruction;
using spvtools::opt::Module;
using spvtools::opt::Operand;
using spvtools::opt::analysis::DefUseManager;

constexpr size_t kSpirvHeaderWords = 5u;
constexpr uint32_t kMaxTypeDepth = 64u;
constexpr uint32_t kMaxConstDepth = 64u;
constexpr uint32_t kF32AbsMask = 0x7FFFFFFFu;
constexpr uint32_t kF32MaxHalfFiniteBits = 0x477FE000u; // 65504.0f
constexpr uint32_t kF32InfBits = 0x7F800000u;           // +INFINITY

bool isFloatCompareOp(spv::Op op) noexcept {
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

bool isClosureOp(spv::Op op) noexcept {
    switch (op) {
        case spv::Op::OpVectorExtractDynamic:
        case spv::Op::OpVectorInsertDynamic:
        case spv::Op::OpVectorShuffle:
        case spv::Op::OpCompositeConstruct:
        case spv::Op::OpCompositeInsert:
        case spv::Op::OpCompositeExtract:
        case spv::Op::OpCopyObject:
        case spv::Op::OpTranspose:
        case spv::Op::OpPhi:
            return true;
        default:
            return false;
    }
}

bool isNonSemanticUserOp(spv::Op op) noexcept {
    return spvtools::opt::IsAnnotationInst(op) ||
            spvtools::opt::IsDebug1Inst(op) ||
            spvtools::opt::IsDebug2Inst(op) ||
            spvtools::opt::IsDebug3Inst(op) ||
            spvtools::opt::IsOpLineInst(op);
}

enum class ConstSafety : uint8_t {
    Safe,
    Unsafe,
    Indeterminate,
};

uint32_t getBaseFloatWidth(const DefUseManager* defUse, uint32_t typeId) noexcept {
    if (defUse == nullptr || typeId == 0u) {
        return 0u;
    }
    const Instruction* def = defUse->GetDef(typeId);
    if (def == nullptr) {
        return 0u;
    }
    if (def->opcode() == spv::Op::OpTypeMatrix) {
        if (def->NumInOperands() < 1u || def->GetInOperand(0u).words.size() != 1u) {
            return 0u;
        }
        def = defUse->GetDef(def->GetInOperand(0u).words[0]);
        if (def == nullptr || def->opcode() != spv::Op::OpTypeVector) {
            return 0u;
        }
    }
    if (def->opcode() == spv::Op::OpTypeVector) {
        if (def->NumInOperands() < 1u || def->GetInOperand(0u).words.size() != 1u) {
            return 0u;
        }
        def = defUse->GetDef(def->GetInOperand(0u).words[0]);
        if (def == nullptr || def->opcode() != spv::Op::OpTypeFloat) {
            return 0u;
        }
    }
    if (def->opcode() != spv::Op::OpTypeFloat ||
            def->NumInOperands() < 1u || def->GetInOperand(0u).words.size() != 1u) {
        return 0u;
    }
    return def->GetInOperand(0u).words[0];
}

bool isFloatWidthBased(IRContext* ctx, uint32_t typeId, uint32_t width) noexcept {
    if (ctx == nullptr || ctx->module() == nullptr || typeId == 0u) {
        return false;
    }
    return getBaseFloatWidth(ctx->get_def_use_mgr(), typeId) == width;
}

bool isScalarTypeOp(spv::Op op) noexcept {
    return op == spv::Op::OpTypeBool || op == spv::Op::OpTypeInt || op == spv::Op::OpTypeFloat;
}

bool isGeneratedTypeInst(const Instruction* inst) noexcept {
    return inst != nullptr &&
            inst->opcode() != spv::Op::OpTypeForwardPointer &&
            spvtools::opt::IsTypeInst(inst->opcode());
}

// Returns true (fail closed) if typeId may contain any non-16-bit floating-point element, or if
// typeId is invalid, non-type, cyclic, unrecognized, or exceeds kMaxTypeDepth.
bool mayContainNon16Float(
        const DefUseManager* defUse,
        uint32_t typeId,
        uint32_t depth,
        std::unordered_set<uint32_t>& visiting,
        std::unordered_set<uint32_t>& safeTypeMemo) {
    if (defUse == nullptr || typeId == 0u || depth > kMaxTypeDepth) {
        return true;
    }
    if (safeTypeMemo.count(typeId) != 0u) {
        return false;
    }
    const Instruction* def = defUse->GetDef(typeId);
    if (def == nullptr || !visiting.insert(typeId).second) {
        return true;
    }

    bool unsafe = true;
    switch (def->opcode()) {
        case spv::Op::OpTypeBool:
        case spv::Op::OpTypeInt:
            unsafe = false;
            break;
        case spv::Op::OpTypeFloat:
            unsafe = (def->NumInOperands() < 1u ||
                    def->GetInOperand(0u).words.size() != 1u ||
                    def->GetInOperand(0u).words[0] != 16u);
            break;
        case spv::Op::OpTypeVector:
            if (def->NumInOperands() >= 1u && def->GetInOperand(0u).words.size() == 1u) {
                const uint32_t elemId = def->GetInOperand(0u).words[0];
                const Instruction* elem = defUse->GetDef(elemId);
                if (elem != nullptr && isScalarTypeOp(elem->opcode())) {
                    unsafe = mayContainNon16Float(
                            defUse, elemId, depth + 1u, visiting, safeTypeMemo);
                }
            }
            break;
        case spv::Op::OpTypeMatrix:
            if (def->NumInOperands() >= 1u && def->GetInOperand(0u).words.size() == 1u) {
                const uint32_t colId = def->GetInOperand(0u).words[0];
                const Instruction* col = defUse->GetDef(colId);
                if (col != nullptr && col->opcode() == spv::Op::OpTypeVector) {
                    unsafe = mayContainNon16Float(
                            defUse, colId, depth + 1u, visiting, safeTypeMemo);
                }
            }
            break;
        case spv::Op::OpTypeArray:
        case spv::Op::OpTypeRuntimeArray:
            if (def->NumInOperands() >= 1u && def->GetInOperand(0u).words.size() == 1u) {
                unsafe = mayContainNon16Float(defUse, def->GetInOperand(0u).words[0],
                        depth + 1u, visiting, safeTypeMemo);
            }
            break;
        case spv::Op::OpTypeStruct:
            unsafe = false;
            for (uint32_t i = 0u; i < def->NumInOperands(); ++i) {
                const Operand& op = def->GetInOperand(i);
                if (op.words.size() != 1u || mayContainNon16Float(
                        defUse, op.words[0], depth + 1u, visiting, safeTypeMemo)) {
                    unsafe = true;
                    break;
                }
            }
            break;
        default:
            unsafe = true;
            break;
    }

    visiting.erase(typeId);
    if (!unsafe) {
        safeTypeMemo.insert(typeId);
    }
    return unsafe;
}

bool hasFloat32CompareOperands(const DefUseManager* defUse, const Instruction& ins) noexcept {
    if (ins.NumInOperands() < 2u) {
        return false;
    }
    const Operand& op0 = ins.GetInOperand(0u);
    const Operand& op1 = ins.GetInOperand(1u);
    if (op0.words.size() != 1u || op1.words.size() != 1u) {
        return false;
    }
    const Instruction* def0 = defUse->GetDef(op0.words[0]);
    const Instruction* def1 = defUse->GetDef(op1.words[0]);
    return def0 != nullptr && def1 != nullptr &&
            getBaseFloatWidth(defUse, def0->type_id()) == 32u &&
            getBaseFloatWidth(defUse, def1->type_id()) == 32u;
}

bool hasTerminatingNull(const Operand::OperandData& words) noexcept {
    for (uint32_t w : words) {
        if ((w & 0x000000FFu) == 0u ||
                (w & 0x0000FF00u) == 0u ||
                (w & 0x00FF0000u) == 0u ||
                (w & 0xFF000000u) == 0u) {
            return true;
        }
    }
    return false;
}

bool validateModuleBeforeDefUse(const Module& mod, std::string& outError) {
    std::unordered_map<uint32_t, const Instruction*> idToInst;
    bool ok = true;

    // Pass 1: collect all defined result IDs and reject duplicates or malformed result operands.
    mod.ForEachInst([&](const Instruction* inst) {
        if (!ok) {
            return;
        }
        for (uint32_t i = 0u; i < inst->NumOperands(); ++i) {
            const Operand& op = inst->GetOperand(i);
            if (op.type == SPV_OPERAND_TYPE_RESULT_ID) {
                if (op.words.size() != 1u || op.words[0] == 0u) {
                    ok = false;
                    outError = "DualPrecisionPass: invalid result ID operand";
                    return;
                }
            }
        }
        const uint32_t rid = inst->result_id();
        if (rid != 0u && !idToInst.emplace(rid, inst).second) {
            ok = false;
            outError = "DualPrecisionPass: duplicate result ID %" + std::to_string(rid);
        }
    }, /*run_on_debug_line_insts=*/true);
    if (!ok) {
        return false;
    }

    auto findDef = [&idToInst](uint32_t id) -> const Instruction* {
        auto it = idToInst.find(id);
        return (it != idToInst.end()) ? it->second : nullptr;
    };

    auto isValidArrayLengthConst = [&findDef](uint32_t lenId) -> bool {
        const Instruction* lenDef = findDef(lenId);
        if (lenDef == nullptr || lenDef->type_id() == 0u) {
            return false;
        }
        const spv::Op lop = lenDef->opcode();
        if (lop != spv::Op::OpConstant && lop != spv::Op::OpSpecConstant &&
                lop != spv::Op::OpSpecConstantOp) {
            return false;
        }
        const Instruction* lenTy = findDef(lenDef->type_id());
        if (lenTy == nullptr || lenTy->opcode() != spv::Op::OpTypeInt ||
                lenTy->NumInOperands() < 2u ||
                lenTy->GetInOperand(0u).words.size() != 1u ||
                lenTy->GetInOperand(1u).words.size() != 1u) {
            return false;
        }
        const uint32_t width = lenTy->GetInOperand(0u).words[0];
        const uint32_t isSigned = lenTy->GetInOperand(1u).words[0];
        if (width == 0u) {
            return false;
        }
        if (lop == spv::Op::OpConstant) {
            if (lenDef->NumInOperands() < 1u || lenDef->GetInOperand(0u).words.empty()) {
                return false;
            }
            const Operand::OperandData& words = lenDef->GetInOperand(0u).words;
            bool anyNonZero = false;
            for (uint32_t w : words) {
                if (w != 0u) {
                    anyNonZero = true;
                    break;
                }
            }
            if (!anyNonZero) {
                return false;
            }
            if (isSigned != 0u && width <= 64u && ((width + 31u) / 32u) == words.size()) {
                const uint32_t signBit = 1u << ((width - 1u) % 32u);
                if ((words[words.size() - 1u] & signBit) != 0u) {
                    return false;
                }
            }
        }
        return true;
    };

    // Pass 2: verify every non-result ID operand (excluding OpSpecConstantOp's opcode literal,
    // whose operand type is SPV_OPERAND_TYPE_SPEC_CONSTANT_OP_NUMBER) is single-word and defined,
    // and check OpType* and instruction operand shapes inspected by Stage B.
    mod.ForEachInst([&](const Instruction* inst) {
        if (!ok) {
            return;
        }
        for (uint32_t i = 0u; i < inst->NumOperands(); ++i) {
            const Operand& op = inst->GetOperand(i);
            if (op.type != SPV_OPERAND_TYPE_RESULT_ID && spvIsIdType(op.type)) {
                if (op.words.size() != 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: non-single-word ID operand";
                    return;
                }
                const uint32_t useId = op.words[0];
                if (idToInst.count(useId) == 0u) {
                    ok = false;
                    outError = "DualPrecisionPass: undefined referenced ID %" +
                            std::to_string(useId);
                    return;
                }
            }
        }
        switch (inst->opcode()) {
            case spv::Op::OpTypeFloat:
                if (inst->NumInOperands() < 1u ||
                        inst->GetInOperand(0u).words.size() != 1u ||
                        inst->GetInOperand(0u).words[0] == 0u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpTypeFloat instruction";
                }
                break;
            case spv::Op::OpTypeInt:
                if (inst->NumInOperands() < 2u ||
                        inst->GetInOperand(0u).words.size() != 1u ||
                        inst->GetInOperand(0u).words[0] == 0u ||
                        inst->GetInOperand(1u).words.size() != 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpTypeInt instruction";
                }
                break;
            case spv::Op::OpTypeVector: {
                if (inst->NumInOperands() < 2u ||
                        inst->GetInOperand(0u).words.size() != 1u ||
                        inst->GetInOperand(1u).words.size() != 1u ||
                        inst->GetInOperand(1u).words[0] < 2u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpTypeVector instruction";
                    return;
                }
                const Instruction* elem = findDef(inst->GetInOperand(0u).words[0]);
                if (elem == nullptr || !isScalarTypeOp(elem->opcode())) {
                    ok = false;
                    outError = "DualPrecisionPass: OpTypeVector element must be a scalar type";
                }
                break;
            }
            case spv::Op::OpTypeMatrix: {
                if (inst->NumInOperands() < 2u ||
                        inst->GetInOperand(0u).words.size() != 1u ||
                        inst->GetInOperand(1u).words.size() != 1u ||
                        inst->GetInOperand(1u).words[0] < 2u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpTypeMatrix instruction";
                    return;
                }
                const Instruction* col = findDef(inst->GetInOperand(0u).words[0]);
                if (col == nullptr || col->opcode() != spv::Op::OpTypeVector ||
                        col->NumInOperands() < 1u ||
                        col->GetInOperand(0u).words.size() != 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: OpTypeMatrix column must be OpTypeVector";
                    return;
                }
                const Instruction* elem = findDef(col->GetInOperand(0u).words[0]);
                if (elem == nullptr || elem->opcode() != spv::Op::OpTypeFloat) {
                    ok = false;
                    outError = "DualPrecisionPass: OpTypeMatrix column must have float components";
                }
                break;
            }
            case spv::Op::OpTypeArray: {
                if (inst->NumInOperands() < 2u ||
                        inst->GetInOperand(0u).words.size() != 1u ||
                        inst->GetInOperand(1u).words.size() != 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpTypeArray instruction";
                    return;
                }
                const Instruction* elem = findDef(inst->GetInOperand(0u).words[0]);
                if (!isGeneratedTypeInst(elem) || elem->opcode() == spv::Op::OpTypeVoid) {
                    ok = false;
                    outError = "DualPrecisionPass: OpTypeArray element must be a non-void type";
                    return;
                }
                if (!isValidArrayLengthConst(inst->GetInOperand(1u).words[0])) {
                    ok = false;
                    outError = "DualPrecisionPass: OpTypeArray length must be an integer constant";
                }
                break;
            }
            case spv::Op::OpTypeRuntimeArray: {
                if (inst->NumInOperands() < 1u || inst->GetInOperand(0u).words.size() != 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpTypeRuntimeArray instruction";
                    return;
                }
                const Instruction* elem = findDef(inst->GetInOperand(0u).words[0]);
                if (!isGeneratedTypeInst(elem) || elem->opcode() == spv::Op::OpTypeVoid) {
                    ok = false;
                    outError = "DualPrecisionPass: OpTypeRuntimeArray element must be a non-void "
                            "type";
                }
                break;
            }
            case spv::Op::OpTypeStruct:
                for (uint32_t i = 0u; i < inst->NumInOperands(); ++i) {
                    if (inst->GetInOperand(i).words.size() != 1u) {
                        ok = false;
                        outError = "DualPrecisionPass: malformed OpTypeStruct member operand";
                        return;
                    }
                    const Instruction* member = findDef(inst->GetInOperand(i).words[0]);
                    if (!isGeneratedTypeInst(member) || member->opcode() == spv::Op::OpTypeVoid) {
                        ok = false;
                        outError = "DualPrecisionPass: OpTypeStruct member must be a non-void type";
                        return;
                    }
                }
                break;
            case spv::Op::OpTypeImage: {
                if (inst->NumInOperands() < 1u || inst->GetInOperand(0u).words.size() != 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpTypeImage instruction";
                    return;
                }
                const Instruction* sampled = findDef(inst->GetInOperand(0u).words[0]);
                if (sampled == nullptr || (sampled->opcode() != spv::Op::OpTypeVoid &&
                        !isScalarTypeOp(sampled->opcode()))) {
                    ok = false;
                    outError = "DualPrecisionPass: OpTypeImage sampled type must be void or scalar";
                }
                break;
            }
            case spv::Op::OpTypeSampledImage: {
                if (inst->NumInOperands() < 1u || inst->GetInOperand(0u).words.size() != 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpTypeSampledImage instruction";
                    return;
                }
                const Instruction* img = findDef(inst->GetInOperand(0u).words[0]);
                if (img == nullptr || img->opcode() != spv::Op::OpTypeImage) {
                    ok = false;
                    outError = "DualPrecisionPass: OpTypeSampledImage operand must be OpTypeImage";
                }
                break;
            }
            case spv::Op::OpTypePointer: {
                if (inst->NumInOperands() < 2u ||
                        inst->GetInOperand(0u).words.size() != 1u ||
                        inst->GetInOperand(1u).words.size() != 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpTypePointer instruction";
                    return;
                }
                if (!isGeneratedTypeInst(findDef(inst->GetInOperand(1u).words[0]))) {
                    ok = false;
                    outError = "DualPrecisionPass: OpTypePointer pointee must be a type";
                }
                break;
            }
            case spv::Op::OpTypeForwardPointer: {
                if (inst->NumInOperands() < 2u ||
                        inst->GetInOperand(0u).words.size() != 1u ||
                        inst->GetInOperand(1u).words.size() != 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpTypeForwardPointer instruction";
                    return;
                }
                const Instruction* ptr = findDef(inst->GetInOperand(0u).words[0]);
                if (ptr == nullptr || ptr->opcode() != spv::Op::OpTypePointer) {
                    ok = false;
                    outError = "DualPrecisionPass: OpTypeForwardPointer target must be "
                            "OpTypePointer";
                }
                break;
            }
            case spv::Op::OpTypeFunction:
                if (inst->NumInOperands() < 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpTypeFunction instruction";
                    return;
                }
                for (uint32_t i = 0u; i < inst->NumInOperands(); ++i) {
                    if (inst->GetInOperand(i).words.size() != 1u) {
                        ok = false;
                        outError = "DualPrecisionPass: malformed OpTypeFunction operand";
                        return;
                    }
                    const Instruction* ty = findDef(inst->GetInOperand(i).words[0]);
                    if (!isGeneratedTypeInst(ty) ||
                            (i > 0u && ty->opcode() == spv::Op::OpTypeVoid)) {
                        ok = false;
                        outError = "DualPrecisionPass: OpTypeFunction operand must be a valid type";
                        return;
                    }
                }
                break;
            case spv::Op::OpExtInstImport:
                if (inst->NumInOperands() < 1u ||
                        inst->GetInOperand(0u).type != SPV_OPERAND_TYPE_LITERAL_STRING ||
                        !hasTerminatingNull(inst->GetInOperand(0u).words)) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed or unterminated OpExtInstImport name";
                }
                break;
            case spv::Op::OpDecorate:
                if (inst->NumInOperands() < 2u ||
                        inst->GetInOperand(0u).words.size() != 1u ||
                        inst->GetInOperand(1u).words.size() != 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpDecorate instruction";
                }
                break;
            case spv::Op::OpGroupDecorate:
                if (inst->NumInOperands() < 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpGroupDecorate instruction";
                    return;
                }
                for (uint32_t i = 0u; i < inst->NumInOperands(); ++i) {
                    if (inst->GetInOperand(i).words.size() != 1u) {
                        ok = false;
                        outError = "DualPrecisionPass: non-single-word OpGroupDecorate operand";
                        return;
                    }
                }
                break;
            case spv::Op::OpExtInst:
                if (inst->NumInOperands() < 2u ||
                        inst->GetInOperand(0u).words.size() != 1u ||
                        inst->GetInOperand(1u).words.size() != 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpExtInst instruction";
                }
                break;
            case spv::Op::OpFConvert:
                if (inst->NumInOperands() < 1u || inst->GetInOperand(0u).words.size() != 1u) {
                    ok = false;
                    outError = "DualPrecisionPass: malformed OpFConvert instruction";
                }
                break;
            case spv::Op::OpPhi:
                if ((inst->NumInOperands() % 2u) != 0u) {
                    ok = false;
                    outError = "DualPrecisionPass: odd operand count in OpPhi instruction";
                    return;
                }
                for (uint32_t i = 0u; i < inst->NumInOperands(); ++i) {
                    if (inst->GetInOperand(i).words.size() != 1u) {
                        ok = false;
                        outError = "DualPrecisionPass: non-single-word OpPhi operand";
                        return;
                    }
                }
                break;
            default:
                break;
        }
    }, /*run_on_debug_line_insts=*/true);
    if (!ok) {
        return false;
    }

    // Pass 3: reject cyclic non-pointer composite type definitions (allowing recursive pointer
    // cycles via OpTypeForwardPointer / OpTypePointer).
    auto nonPointerChildCount = [](const Instruction* inst) -> uint32_t {
        switch (inst->opcode()) {
            case spv::Op::OpTypeVector:
            case spv::Op::OpTypeMatrix:
            case spv::Op::OpTypeArray:
            case spv::Op::OpTypeRuntimeArray:
                return 1u;
            case spv::Op::OpTypeStruct:
                return inst->NumInOperands();
            default:
                return 0u;
        }
    };
    // 0 = unvisited, 1 = active on DFS stack, 2 = completed.
    std::unordered_map<uint32_t, uint8_t> color;
    struct TypeFrame {
        const Instruction* inst;
        uint32_t nextChild;
    };
    std::vector<TypeFrame> stack;
    for (const Instruction& tv : mod.types_values()) {
        const uint32_t startId = tv.result_id();
        if (startId == 0u || nonPointerChildCount(&tv) == 0u || color[startId] != 0u) {
            continue;
        }
        color[startId] = 1u;
        stack.push_back({ &tv, 0u });
        while (!stack.empty()) {
            TypeFrame& top = stack.back();
            const uint32_t count = nonPointerChildCount(top.inst);
            if (top.nextChild >= count) {
                color[top.inst->result_id()] = 2u;
                stack.pop_back();
                continue;
            }
            const uint32_t childId = top.inst->GetInOperand(top.nextChild++).words[0];
            const uint8_t c = color[childId];
            if (c == 1u) {
                outError = "DualPrecisionPass: cyclic non-pointer type definition %" +
                        std::to_string(childId);
                return false;
            }
            if (c == 0u) {
                const Instruction* childInst = findDef(childId);
                if (childInst != nullptr && nonPointerChildCount(childInst) > 0u) {
                    color[childId] = 1u;
                    stack.push_back({ childInst, 0u });
                } else {
                    color[childId] = 2u;
                }
            }
        }
    }

    return true;
}

ConstSafety isHalfFloatConstantSafeImpl(
        const DefUseManager* defUse,
        uint32_t constId,
        uint32_t depth,
        std::unordered_set<uint32_t>& visiting,
        std::unordered_set<uint32_t>& safeMemo,
        std::unordered_set<uint32_t>& unsafeMemo) {
    if (constId == 0u) {
        return ConstSafety::Unsafe;
    }
    if (depth > kMaxConstDepth) {
        return ConstSafety::Indeterminate;
    }
    if (safeMemo.count(constId) != 0u) {
        return ConstSafety::Safe;
    }
    if (unsafeMemo.count(constId) != 0u) {
        return ConstSafety::Unsafe;
    }
    if (!visiting.insert(constId).second) {
        return ConstSafety::Indeterminate;
    }

    ConstSafety result = ConstSafety::Unsafe;
    const Instruction* def = defUse->GetDef(constId);
    if (def != nullptr) {
        switch (def->opcode()) {
            case spv::Op::OpConstant: {
                const Instruction* typeDef =
                        (def->type_id() != 0u) ? defUse->GetDef(def->type_id()) : nullptr;
                if (typeDef != nullptr) {
                    const spv::Op top = typeDef->opcode();
                    if (top == spv::Op::OpTypeFloat && typeDef->NumInOperands() >= 1u &&
                            typeDef->GetInOperand(0u).words.size() == 1u) {
                        const uint32_t width = typeDef->GetInOperand(0u).words[0];
                        if (width == 16u) {
                            result = ConstSafety::Safe;
                        } else if (width == 32u && def->NumInOperands() >= 1u &&
                                def->GetInOperand(0u).words.size() == 1u) {
                            result = isHalfFloatBitsSafe(def->GetInOperand(0u).words[0])
                                    ? ConstSafety::Safe
                                    : ConstSafety::Unsafe;
                        }
                    } else if (top == spv::Op::OpTypeInt || top == spv::Op::OpTypeBool) {
                        result = ConstSafety::Safe;
                    }
                }
                break;
            }
            case spv::Op::OpConstantTrue:
            case spv::Op::OpConstantFalse:
            case spv::Op::OpConstantNull:
            case spv::Op::OpUndef:
            case spv::Op::OpConstantSampler:
            case spv::Op::OpSpecConstantTrue:
            case spv::Op::OpSpecConstantFalse:
                result = ConstSafety::Safe;
                break;
            case spv::Op::OpConstantComposite:
            case spv::Op::OpSpecConstantComposite: {
                result = ConstSafety::Safe;
                for (uint32_t i = 0u; i < def->NumInOperands(); ++i) {
                    const Operand& op = def->GetInOperand(i);
                    if (!spvIsIdType(op.type) || op.words.size() != 1u) {
                        result = ConstSafety::Unsafe;
                        break;
                    }
                    const ConstSafety child = isHalfFloatConstantSafeImpl(
                            defUse, op.words[0], depth + 1u, visiting, safeMemo, unsafeMemo);
                    if (child == ConstSafety::Unsafe) {
                        result = ConstSafety::Unsafe;
                        break;
                    }
                    if (child == ConstSafety::Indeterminate) {
                        result = ConstSafety::Indeterminate;
                    }
                }
                break;
            }
            case spv::Op::OpSpecConstant: {
                const Instruction* typeDef =
                        (def->type_id() != 0u) ? defUse->GetDef(def->type_id()) : nullptr;
                if (typeDef != nullptr) {
                    const spv::Op top = typeDef->opcode();
                    if (top == spv::Op::OpTypeFloat && typeDef->NumInOperands() >= 1u &&
                            typeDef->GetInOperand(0u).words.size() == 1u) {
                        // Runtime overrides of non-16-bit float spec constants can exceed
                        // kMaxHalfFinite regardless of their default value.
                        result = (typeDef->GetInOperand(0u).words[0] == 16u)
                                ? ConstSafety::Safe
                                : ConstSafety::Unsafe;
                    } else if (top == spv::Op::OpTypeInt || top == spv::Op::OpTypeBool) {
                        result = ConstSafety::Safe;
                    }
                }
                break;
            }
            case spv::Op::OpSpecConstantOp: {
                std::unordered_set<uint32_t> typeVisiting;
                std::unordered_set<uint32_t> safeTypeMemo;
                result = (def->type_id() != 0u && !mayContainNon16Float(
                        defUse, def->type_id(), 0u, typeVisiting, safeTypeMemo))
                        ? ConstSafety::Safe
                        : ConstSafety::Unsafe;
                break;
            }
            default:
                result = ConstSafety::Unsafe;
                break;
        }
    }

    visiting.erase(constId);
    if (result == ConstSafety::Safe) {
        safeMemo.insert(constId);
    } else if (result == ConstSafety::Unsafe) {
        unsafeMemo.insert(constId);
    }
    return result;
}

bool hasStructOperand(IRContext* ctx, const DefUseManager* defUse,
        const Instruction& ins) noexcept {
    bool found = false;
    ins.ForEachInId([&](const uint32_t* idp) {
        if (found) {
            return;
        }
        const Instruction* opDef = defUse->GetDef(*idp);
        if (opDef != nullptr && isStructBased(ctx, opDef->type_id())) {
            found = true;
        }
    });
    return found;
}

bool hasUnsafeConstOperand(const Instruction& ins, const DualPrecisionInfo& info) noexcept {
    if (info.unsafeHalfConstIds.empty()) {
        return false;
    }
    bool found = false;
    ins.ForEachInId([&](const uint32_t* idp) {
        if (info.unsafeHalfConstIds.count(*idp) != 0u) {
            found = true;
        }
    });
    return found;
}

bool hasAllUsersRelaxed(IRContext* ctx, const DefUseManager* defUse,
        const DualPrecisionInfo& info, const Instruction& ins, bool& outHasUser) {
    bool allUsersRelaxed = true;
    outHasUser = false;
    defUse->ForEachUser(&ins, [&](const Instruction* u) {
        outHasUser = true;
        const uint32_t uid = u->result_id();
        if (uid == 0u || !isFloat32Based(ctx, u->type_id()) ||
                info.closedRelaxed.count(uid) == 0u ||
                isImageOp(static_cast<uint32_t>(u->opcode())) ||
                u->opcode() == spv::Op::OpFunctionCall) {
            allUsersRelaxed = false;
        }
    });
    return outHasUser && allUsersRelaxed;
}

} // namespace

bool isHalfFloatBitsSafe(uint32_t f32Bits) noexcept {
    const uint32_t absBits = f32Bits & kF32AbsMask;
    return absBits <= kF32MaxHalfFiniteBits || absBits >= kF32InfBits;
}

bool isHalfFloatLiteralSafe(float value) noexcept {
    static_assert(std::numeric_limits<float>::is_iec559 && sizeof(float) == sizeof(uint32_t),
            "IEEE-754 32-bit float required");
    uint32_t bits = 0u;
    std::memcpy(&bits, &value, sizeof(bits));
    return isHalfFloatBitsSafe(bits);
}

bool isHalfFloatConstantSafe(IRContext* ctx, uint32_t constId) {
    if (ctx == nullptr || ctx->module() == nullptr || constId == 0u) {
        return false;
    }
    const DefUseManager* defUse = ctx->get_def_use_mgr();
    if (defUse == nullptr) {
        return false;
    }
    std::unordered_set<uint32_t> visiting;
    std::unordered_set<uint32_t> safeMemo;
    std::unordered_set<uint32_t> unsafeMemo;
    return isHalfFloatConstantSafeImpl(
            defUse, constId, 0u, visiting, safeMemo, unsafeMemo) == ConstSafety::Safe;
}

bool isFloat32Based(IRContext* ctx, uint32_t typeId) noexcept {
    return isFloatWidthBased(ctx, typeId, 32u);
}

bool isFloat16Based(IRContext* ctx, uint32_t typeId) noexcept {
    return isFloatWidthBased(ctx, typeId, 16u);
}

bool isStructBased(IRContext* ctx, uint32_t typeId) noexcept {
    if (ctx == nullptr || ctx->module() == nullptr || typeId == 0u) {
        return false;
    }
    const DefUseManager* defUse = ctx->get_def_use_mgr();
    if (defUse == nullptr) {
        return false;
    }
    uint32_t curId = typeId;
    for (uint32_t depth = 0u; curId != 0u && depth < kMaxTypeDepth; ++depth) {
        const Instruction* def = defUse->GetDef(curId);
        if (def == nullptr) {
            return false;
        }
        switch (def->opcode()) {
            case spv::Op::OpTypeArray:
            case spv::Op::OpTypeRuntimeArray:
                if (def->NumInOperands() < 1u || def->GetInOperand(0u).words.size() != 1u) {
                    return false;
                }
                curId = def->GetInOperand(0u).words[0];
                break;
            case spv::Op::OpTypePointer:
                if (def->NumInOperands() < 2u || def->GetInOperand(1u).words.size() != 1u) {
                    return false;
                }
                curId = def->GetInOperand(1u).words[0];
                break;
            case spv::Op::OpTypeStruct:
                return true;
            default:
                return false;
        }
    }
    return false;
}

bool isCoreHalfArithOp(uint32_t spvOp) noexcept {
    switch (static_cast<spv::Op>(spvOp)) {
        case spv::Op::OpVectorExtractDynamic:
        case spv::Op::OpVectorInsertDynamic:
        case spv::Op::OpVectorShuffle:
        case spv::Op::OpCompositeConstruct:
        case spv::Op::OpCompositeInsert:
        case spv::Op::OpCompositeExtract:
        case spv::Op::OpCopyObject:
        case spv::Op::OpTranspose:
        case spv::Op::OpConvertSToF:
        case spv::Op::OpConvertUToF:
        case spv::Op::OpFNegate:
        case spv::Op::OpFAdd:
        case spv::Op::OpFSub:
        case spv::Op::OpFMul:
        case spv::Op::OpFDiv:
        case spv::Op::OpFMod:
        case spv::Op::OpVectorTimesScalar:
        case spv::Op::OpMatrixTimesScalar:
        case spv::Op::OpVectorTimesMatrix:
        case spv::Op::OpMatrixTimesVector:
        case spv::Op::OpMatrixTimesMatrix:
        case spv::Op::OpOuterProduct:
        case spv::Op::OpDot:
        case spv::Op::OpSelect:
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

bool isGlsl450HalfArithOp(uint32_t extOp) noexcept {
    switch (extOp) {
        case static_cast<uint32_t>(GLSLstd450Round):
        case static_cast<uint32_t>(GLSLstd450RoundEven):
        case static_cast<uint32_t>(GLSLstd450Trunc):
        case static_cast<uint32_t>(GLSLstd450FAbs):
        case static_cast<uint32_t>(GLSLstd450FSign):
        case static_cast<uint32_t>(GLSLstd450Floor):
        case static_cast<uint32_t>(GLSLstd450Ceil):
        case static_cast<uint32_t>(GLSLstd450Fract):
        case static_cast<uint32_t>(GLSLstd450Radians):
        case static_cast<uint32_t>(GLSLstd450Degrees):
        case static_cast<uint32_t>(GLSLstd450Sin):
        case static_cast<uint32_t>(GLSLstd450Cos):
        case static_cast<uint32_t>(GLSLstd450Tan):
        case static_cast<uint32_t>(GLSLstd450Asin):
        case static_cast<uint32_t>(GLSLstd450Acos):
        case static_cast<uint32_t>(GLSLstd450Atan):
        case static_cast<uint32_t>(GLSLstd450Sinh):
        case static_cast<uint32_t>(GLSLstd450Cosh):
        case static_cast<uint32_t>(GLSLstd450Tanh):
        case static_cast<uint32_t>(GLSLstd450Asinh):
        case static_cast<uint32_t>(GLSLstd450Acosh):
        case static_cast<uint32_t>(GLSLstd450Atanh):
        case static_cast<uint32_t>(GLSLstd450Atan2):
        case static_cast<uint32_t>(GLSLstd450Pow):
        case static_cast<uint32_t>(GLSLstd450Exp):
        case static_cast<uint32_t>(GLSLstd450Log):
        case static_cast<uint32_t>(GLSLstd450Exp2):
        case static_cast<uint32_t>(GLSLstd450Log2):
        case static_cast<uint32_t>(GLSLstd450Sqrt):
        case static_cast<uint32_t>(GLSLstd450InverseSqrt):
        case static_cast<uint32_t>(GLSLstd450Determinant):
        case static_cast<uint32_t>(GLSLstd450MatrixInverse):
        case static_cast<uint32_t>(GLSLstd450FMin):
        case static_cast<uint32_t>(GLSLstd450FMax):
        case static_cast<uint32_t>(GLSLstd450FClamp):
        case static_cast<uint32_t>(GLSLstd450FMix):
        case static_cast<uint32_t>(GLSLstd450Step):
        case static_cast<uint32_t>(GLSLstd450SmoothStep):
        case static_cast<uint32_t>(GLSLstd450Fma):
        case static_cast<uint32_t>(GLSLstd450Ldexp):
        case static_cast<uint32_t>(GLSLstd450Length):
        case static_cast<uint32_t>(GLSLstd450Distance):
        case static_cast<uint32_t>(GLSLstd450Cross):
        case static_cast<uint32_t>(GLSLstd450Normalize):
        case static_cast<uint32_t>(GLSLstd450FaceForward):
        case static_cast<uint32_t>(GLSLstd450Reflect):
        case static_cast<uint32_t>(GLSLstd450Refract):
        case static_cast<uint32_t>(GLSLstd450NMin):
        case static_cast<uint32_t>(GLSLstd450NMax):
        case static_cast<uint32_t>(GLSLstd450NClamp):
            return true;
        default:
            return false;
    }
}

bool isHalfArithOp(const Instruction* inst, const DualPrecisionInfo& info) noexcept {
    if (inst == nullptr) {
        return false;
    }
    const spv::Op op = inst->opcode();
    if (isCoreHalfArithOp(static_cast<uint32_t>(op))) {
        return true;
    }
    if (op == spv::Op::OpExtInst && inst->NumInOperands() >= 2u) {
        const Operand& setOp = inst->GetInOperand(0u);
        const Operand& extOp = inst->GetInOperand(1u);
        if (setOp.words.size() == 1u && extOp.words.size() == 1u &&
                info.isGlsl450Import(setOp.words[0])) {
            return isGlsl450HalfArithOp(extOp.words[0]);
        }
    }
    return false;
}

bool isImageOp(uint32_t spvOp) noexcept {
    switch (static_cast<spv::Op>(spvOp)) {
        case spv::Op::OpImageSampleImplicitLod:
        case spv::Op::OpImageSampleExplicitLod:
        case spv::Op::OpImageSampleDrefImplicitLod:
        case spv::Op::OpImageSampleDrefExplicitLod:
        case spv::Op::OpImageSampleProjImplicitLod:
        case spv::Op::OpImageSampleProjExplicitLod:
        case spv::Op::OpImageSampleProjDrefImplicitLod:
        case spv::Op::OpImageSampleProjDrefExplicitLod:
        case spv::Op::OpImageFetch:
        case spv::Op::OpImageGather:
        case spv::Op::OpImageDrefGather:
        case spv::Op::OpImageRead:
        case spv::Op::OpImageSparseSampleImplicitLod:
        case spv::Op::OpImageSparseSampleExplicitLod:
        case spv::Op::OpImageSparseSampleDrefImplicitLod:
        case spv::Op::OpImageSparseSampleDrefExplicitLod:
        case spv::Op::OpImageSparseSampleProjImplicitLod:
        case spv::Op::OpImageSparseSampleProjExplicitLod:
        case spv::Op::OpImageSparseSampleProjDrefImplicitLod:
        case spv::Op::OpImageSparseSampleProjDrefExplicitLod:
        case spv::Op::OpImageSparseFetch:
        case spv::Op::OpImageSparseGather:
        case spv::Op::OpImageSparseDrefGather:
        case spv::Op::OpImageSparseTexelsResident:
        case spv::Op::OpImageSparseRead:
        case spv::Op::OpImageWrite:
        case spv::Op::OpImageQuerySizeLod:
        case spv::Op::OpImageQuerySize:
        case spv::Op::OpImageQueryLevels:
        case spv::Op::OpImageQuerySamples:
        case spv::Op::OpImageQueryLod:
            return true;
        default:
            return false;
    }
}

bool isDerivativeOrImplicitLodOp(uint32_t spvOp) noexcept {
    switch (static_cast<spv::Op>(spvOp)) {
        case spv::Op::OpDPdx:
        case spv::Op::OpDPdy:
        case spv::Op::OpFwidth:
        case spv::Op::OpDPdxFine:
        case spv::Op::OpDPdyFine:
        case spv::Op::OpFwidthFine:
        case spv::Op::OpDPdxCoarse:
        case spv::Op::OpDPdyCoarse:
        case spv::Op::OpFwidthCoarse:
        case spv::Op::OpImageSampleImplicitLod:
        case spv::Op::OpImageSampleDrefImplicitLod:
        case spv::Op::OpImageSampleProjImplicitLod:
        case spv::Op::OpImageSampleProjDrefImplicitLod:
        case spv::Op::OpImageQueryLod:
            return true;
        default:
            return false;
    }
}

bool computeStageBPrecision(IRContext* ctx, DualPrecisionInfo& outInfo, std::string& outError) {
    outInfo = {};
    outError.clear();

    if (ctx == nullptr || ctx->module() == nullptr) {
        outError = "DualPrecisionPass: null IRContext or Module";
        return false;
    }

    Module* mod = ctx->module();
    if (!validateModuleBeforeDefUse(*mod, outError)) {
        outInfo = {};
        return false;
    }

    // Collect all "GLSL.std.450" extended instruction set import IDs.
    for (const Instruction& ei : mod->ext_inst_imports()) {
        const uint32_t importId = ei.result_id();
        if (importId == 0u) {
            continue;
        }
        if (ei.GetInOperand(0u).AsString() == "GLSL.std.450") {
            if (outInfo.glsl450ImportId == 0u) {
                outInfo.glsl450ImportId = importId;
            }
            outInfo.glsl450ImportIds.insert(importId);
        }
    }

    const DefUseManager* defUse = ctx->get_def_use_mgr();
    if (defUse == nullptr) {
        outInfo = {};
        outError = "DualPrecisionPass: failed to initialize SPIR-V analyses";
        return false;
    }

    // Resolve direct OpDecorate and OpDecorationGroup/OpGroupDecorate RelaxedPrecision targets.
    std::unordered_set<uint32_t> relaxedGroups;
    for (const Instruction& ann : mod->annotations()) {
        if (ann.opcode() == spv::Op::OpDecorate &&
                spv::Decoration(ann.GetSingleWordInOperand(1u)) ==
                        spv::Decoration::RelaxedPrecision) {
            const uint32_t targetId = ann.GetSingleWordInOperand(0u);
            const Instruction* targetDef = defUse->GetDef(targetId);
            if (targetDef != nullptr && targetDef->opcode() == spv::Op::OpDecorationGroup) {
                relaxedGroups.insert(targetId);
            } else {
                outInfo.decoratedRelaxed.insert(targetId);
            }
        }
    }
    if (!relaxedGroups.empty()) {
        for (const Instruction& ann : mod->annotations()) {
            if (ann.opcode() == spv::Op::OpGroupDecorate &&
                    relaxedGroups.count(ann.GetSingleWordInOperand(0u)) != 0u) {
                for (uint32_t oi = 1u; oi < ann.NumInOperands(); ++oi) {
                    outInfo.decoratedRelaxed.insert(ann.GetSingleWordInOperand(oi));
                }
            }
        }
    }

    // Identify constants that cannot safely be narrowed to binary16.
    std::unordered_set<uint32_t> visiting;
    std::unordered_set<uint32_t> safeMemo;
    std::unordered_set<uint32_t> unsafeMemo;
    for (const Instruction& tv : mod->types_values()) {
        const uint32_t id = tv.result_id();
        if (id == 0u) {
            continue;
        }
        switch (tv.opcode()) {
            case spv::Op::OpConstant:
            case spv::Op::OpConstantComposite:
            case spv::Op::OpSpecConstant:
            case spv::Op::OpSpecConstantComposite:
            case spv::Op::OpSpecConstantOp:
                if (isHalfFloatConstantSafeImpl(
                        defUse, id, 0u, visiting, safeMemo, unsafeMemo) != ConstSafety::Safe) {
                    outInfo.unsafeHalfConstIds.insert(id);
                }
                break;
            default:
                break;
        }
    }
    outInfo.stats.unsafeHalfConstCount = static_cast<uint32_t>(outInfo.unsafeHalfConstIds.size());

    std::unordered_set<uint32_t> zeroUserSkipped;
    std::unordered_set<uint32_t> demotedUnsafeConstOps;

    for (Function& fn : *mod) {
        if (fn.IsDeclaration()) {
            continue;
        }

        // Register native 16-bit by-value OpFunctionParameters (without counting as arith ops,
        // matching OpLoad/OpPhi/OpVariable/OpFConvert below). RelaxedPrecision parameters stay
        // out of closedRelaxed/halfIds so precOf() yields RelaxedKeep32OnMsl.
        fn.ForEachParam([&](const Instruction* param) {
            const uint32_t pid = param->result_id();
            if (pid != 0u && isFloat16Based(ctx, param->type_id())) {
                outInfo.explicit16Ids.insert(pid);
            }
        });

        // Monotone RelaxedPrecision closure over function body instructions.
        bool changed = true;
        while (changed) {
            changed = false;
            for (const BasicBlock& bb : fn) {
                for (const Instruction& ins : bb) {
                    const uint32_t rid = ins.result_id();
                    if (rid == 0u || outInfo.closedRelaxed.count(rid) != 0u) {
                        continue;
                    }
                    const spv::Op op = ins.opcode();
                    if (isFloatCompareOp(op)) {
                        if (outInfo.decoratedRelaxed.count(rid) != 0u &&
                                hasFloat32CompareOperands(defUse, ins) &&
                                !hasUnsafeConstOperand(ins, outInfo)) {
                            outInfo.closedRelaxed.insert(rid);
                            changed = true;
                        }
                        continue;
                    }
                    if (!isFloat32Based(ctx, ins.type_id())) {
                        continue;
                    }
                    if (hasUnsafeConstOperand(ins, outInfo)) {
                        continue;
                    }
                    if (outInfo.decoratedRelaxed.count(rid) != 0u) {
                        outInfo.closedRelaxed.insert(rid);
                        changed = true;
                        continue;
                    }
                    if (!isClosureOp(op)) {
                        continue;
                    }

                    bool hasStructOpnd = false;
                    bool hasFloat32Opnd = false;
                    bool allFloatOpndsRelaxed = true;
                    ins.ForEachInId([&](const uint32_t* idp) {
                        const Instruction* opDef = defUse->GetDef(*idp);
                        if (opDef == nullptr || opDef->type_id() == 0u) {
                            return;
                        }
                        if (isStructBased(ctx, opDef->type_id())) {
                            hasStructOpnd = true;
                        }
                        if (isFloat32Based(ctx, opDef->type_id())) {
                            hasFloat32Opnd = true;
                            if (outInfo.closedRelaxed.count(*idp) == 0u) {
                                allFloatOpndsRelaxed = false;
                            }
                        }
                    });
                    if (hasStructOpnd) {
                        continue;
                    }
                    if (hasFloat32Opnd && allFloatOpndsRelaxed) {
                        outInfo.closedRelaxed.insert(rid);
                        changed = true;
                        continue;
                    }

                    bool hasUser = false;
                    if (hasAllUsersRelaxed(ctx, defUse, outInfo, ins, hasUser)) {
                        outInfo.closedRelaxed.insert(rid);
                        changed = true;
                    }
                }
            }
        }

        // Populate halfIds, explicit16Ids, and post-convergence diagnostic counters.
        for (const BasicBlock& bb : fn) {
            for (const Instruction& ins : bb) {
                ++outInfo.stats.totalInstCount;
                const uint32_t rid = ins.result_id();
                if (rid == 0u) {
                    continue;
                }
                const spv::Op op = ins.opcode();
                const uint32_t typeId = ins.type_id();

                if (isFloat16Based(ctx, typeId)) {
                    outInfo.explicit16Ids.insert(rid);
                    if (op != spv::Op::OpLoad && op != spv::Op::OpPhi &&
                            op != spv::Op::OpVariable && op != spv::Op::OpFConvert) {
                        ++outInfo.stats.explicit16OpCount;
                    }
                    continue;
                }

                if (isFloatCompareOp(op)) {
                    if (outInfo.closedRelaxed.count(rid) != 0u) {
                        ++outInfo.stats.halfCompareCount;
                    } else if (outInfo.decoratedRelaxed.count(rid) != 0u &&
                            hasFloat32CompareOperands(defUse, ins) &&
                            hasUnsafeConstOperand(ins, outInfo)) {
                        demotedUnsafeConstOps.insert(rid);
                    }
                    continue;
                }

                if (!isFloat32Based(ctx, typeId)) {
                    continue;
                }

                const bool unsafeConst = hasUnsafeConstOperand(ins, outInfo);
                if (op == spv::Op::OpExtInst &&
                        outInfo.isGlsl450Import(ins.GetSingleWordInOperand(0u)) &&
                        ins.GetSingleWordInOperand(1u) ==
                                static_cast<uint32_t>(GLSLstd450UnpackHalf2x16) &&
                        !unsafeConst) {
                    bool anyUser = false;
                    bool allHalfUsers = true;
                    defUse->ForEachUser(&ins, [&](const Instruction* u) {
                        const spv::Op uop = u->opcode();
                        if (isNonSemanticUserOp(uop)) {
                            return;
                        }
                        anyUser = true;
                        const uint32_t uid = u->result_id();
                        if (uid == 0u || outInfo.closedRelaxed.count(uid) == 0u ||
                                isImageOp(static_cast<uint32_t>(uop)) ||
                                uop == spv::Op::OpFunctionCall) {
                            allHalfUsers = false;
                        }
                    });
                    if (anyUser && allHalfUsers) {
                        outInfo.halfIds.insert(rid);
                        ++outInfo.stats.promotedUnpackHalf2x16Count;
                    }
                } else if (outInfo.closedRelaxed.count(rid) != 0u) {
                    if (op == spv::Op::OpPhi) {
                        outInfo.halfIds.insert(rid);
                    } else if (op == spv::Op::OpFConvert) {
                        outInfo.halfIds.insert(rid);
                        ++outInfo.stats.relaxedFConvertCount;
                        const Instruction* srcDef = defUse->GetDef(ins.GetSingleWordInOperand(0u));
                        if (srcDef != nullptr && isFloat16Based(ctx, srcDef->type_id())) {
                            ++outInfo.stats.relaxedFConvertToCopyCount;
                        }
                    } else if (isHalfArithOp(&ins, outInfo)) {
                        if (op != spv::Op::OpCompositeExtract ||
                                !hasStructOperand(ctx, defUse, ins)) {
                            outInfo.halfIds.insert(rid);
                        }
                    }
                } else if (unsafeConst) {
                    const bool eligibleForHalf = (op == spv::Op::OpPhi) ||
                            (op == spv::Op::OpFConvert) ||
                            (isHalfArithOp(&ins, outInfo) &&
                             (op != spv::Op::OpCompositeExtract ||
                              !hasStructOperand(ctx, defUse, ins)));
                    if (eligibleForHalf) {
                        bool wouldRelax = (outInfo.decoratedRelaxed.count(rid) != 0u);
                        if (!wouldRelax && isClosureOp(op) &&
                                !hasStructOperand(ctx, defUse, ins)) {
                            bool hasUser = false;
                            wouldRelax = hasAllUsersRelaxed(ctx, defUse, outInfo, ins, hasUser);
                        }
                        if (wouldRelax) {
                            demotedUnsafeConstOps.insert(rid);
                        }
                    }
                } else if (outInfo.decoratedRelaxed.count(rid) == 0u &&
                        isClosureOp(op) && !hasStructOperand(ctx, defUse, ins)) {
                    // Computed post-convergence so ops relaxed via forward closure are excluded.
                    bool hasUser = false;
                    defUse->ForEachUser(&ins, [&hasUser](const Instruction*) {
                        hasUser = true;
                    });
                    if (!hasUser) {
                        zeroUserSkipped.insert(rid);
                    }
                }

                if (op != spv::Op::OpLoad && op != spv::Op::OpPhi && op != spv::Op::OpVariable) {
                    if (outInfo.halfIds.count(rid) != 0u) {
                        ++outInfo.stats.halfOpCountAll;
                        if (op != spv::Op::OpFConvert) {
                            ++outInfo.stats.halfOpCountNoFConvert;
                        }
                    } else if (op != spv::Op::OpFConvert) {
                        ++outInfo.stats.float32OpCount;
                    }
                }
            }
        }
    }

    outInfo.stats.zeroUserClosureSkippedCount = static_cast<uint32_t>(zeroUserSkipped.size());
    outInfo.stats.demotedUnsafeConstOpCount = static_cast<uint32_t>(demotedUnsafeConstOps.size());
    return true;
}

bool computeStageBPrecision(const std::vector<uint32_t>& spirv, DualPrecisionInfo& outInfo,
        std::string& outError) {
    outInfo = {};
    outError.clear();

    if (spirv.size() < kSpirvHeaderWords) {
        outError = "DualPrecisionPass: empty or truncated SPIR-V binary";
        return false;
    }

    std::string diag;
    spvtools::MessageConsumer consumer =
            [&diag](spv_message_level_t level, const char* /*source*/,
                    const spv_position_t& pos, const char* message) {
                if (level <= SPV_MSG_ERROR && message != nullptr) {
                    if (!diag.empty()) {
                        diag += "; ";
                    }
                    diag += "[word " + std::to_string(pos.index) + "] " + message;
                }
            };

    std::unique_ptr<IRContext> ctx = spvtools::BuildModule(
            SPV_ENV_UNIVERSAL_1_3, consumer, spirv.data(), spirv.size(),
            /*extra_line_tracking=*/false);
    if (!ctx || !ctx->module()) {
        outError = "DualPrecisionPass: failed to parse SPIR-V module";
        if (!diag.empty()) {
            outError += ": " + diag;
        }
        return false;
    }

    if (!computeStageBPrecision(ctx.get(), outInfo, outError)) {
        if (!diag.empty() && outError.find(diag) == std::string::npos) {
            outError += " (" + diag + ")";
        }
        outInfo = {};
        return false;
    }
    return true;
}

} // namespace filamat::uir
