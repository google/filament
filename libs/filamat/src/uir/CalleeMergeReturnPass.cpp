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

#include "CalleeMergeReturnPass.h"

#include <source/operand.h>
#include <source/opt/basic_block.h>
#include <source/opt/build_module.h>
#include <source/opt/cfg.h>
#include <source/opt/def_use_manager.h>
#include <source/opt/dominator_analysis.h>
#include <source/opt/feature_manager.h>
#include <source/opt/function.h>
#include <source/opt/instruction.h>
#include <source/opt/ir_context.h>
#include <source/opt/module.h>
#include <source/opt/struct_cfg_analysis.h>
#include <source/opt/type_manager.h>
#include <spirv-tools/libspirv.h>
#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/spirv.hpp11>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace filamat::uir {
namespace {

using spvtools::opt::BasicBlock;
using spvtools::opt::CFG;
using spvtools::opt::DominatorAnalysis;
using spvtools::opt::Function;
using spvtools::opt::IRContext;
using spvtools::opt::Instruction;
using spvtools::opt::Module;
using spvtools::opt::Operand;
using spvtools::opt::StructuredCFGAnalysis;
using spvtools::opt::analysis::DefUseManager;

constexpr size_t kSpirvHeaderWords = 5u;
constexpr uint32_t kMaxTypeDepth = 64u;
constexpr uint64_t kMaxSpirvInstWords = 65535u;

bool isReturnOp(spv::Op op) noexcept {
    return op == spv::Op::OpReturn || op == spv::Op::OpReturnValue;
}

bool isNonStorableReturnType(
        const DefUseManager* defUse,
        uint32_t typeId,
        uint32_t depth,
        std::unordered_set<uint32_t>& visiting,
        std::unordered_set<uint32_t>& storableMemo) {
    if (defUse == nullptr || typeId == 0u || depth > kMaxTypeDepth) {
        return true;
    }
    if (storableMemo.count(typeId) != 0u) {
        return false;
    }
    const Instruction* def = defUse->GetDef(typeId);
    if (def == nullptr || !visiting.insert(typeId).second) {
        return true;
    }

    bool nonStorable = false;
    switch (def->opcode()) {
        case spv::Op::OpTypeVoid:
        case spv::Op::OpTypePointer:
        case spv::Op::OpTypeImage:
        case spv::Op::OpTypeSampler:
        case spv::Op::OpTypeSampledImage:
        case spv::Op::OpTypeRuntimeArray:
        case spv::Op::OpTypeForwardPointer:
        case spv::Op::OpTypeAccelerationStructureKHR:
        case spv::Op::OpTypeFunction:
        case spv::Op::OpTypeOpaque:
        case spv::Op::OpTypeRayQueryKHR:
            nonStorable = true;
            break;
        case spv::Op::OpTypeArray:
            if (def->NumInOperands() < 1u || def->GetInOperand(0u).words.size() != 1u) {
                nonStorable = true;
            } else {
                nonStorable = isNonStorableReturnType(defUse, def->GetInOperand(0u).words[0],
                        depth + 1u, visiting, storableMemo);
            }
            break;
        case spv::Op::OpTypeStruct:
            for (uint32_t i = 0u; i < def->NumInOperands(); ++i) {
                const Operand& op = def->GetInOperand(i);
                if (op.words.size() != 1u || isNonStorableReturnType(
                        defUse, op.words[0], depth + 1u, visiting, storableMemo)) {
                    nonStorable = true;
                    break;
                }
            }
            break;
        default:
            break;
    }

    visiting.erase(typeId);
    if (!nonStorable) {
        storableMemo.insert(typeId);
    }
    return nonStorable;
}

uint64_t countDebugLineIds(const Instruction& ins) noexcept {
    uint64_t count = 0u;
    for (const Instruction& dbg : ins.dbg_line_insts()) {
        if (dbg.IsDebugLineInst()) {
            ++count;
        }
    }
    return count;
}

// Validates unique result IDs, defined ID references, and annotation operand widths before
// triggering DefUseManager / CFG construction (avoiding Debug assertions on malformed binaries).
bool validateModuleIdsAndAnnotations(const Module& mod, std::string& outError) {
    std::unordered_set<uint32_t> definedIds;
    bool ok = true;

    mod.ForEachInst([&](const Instruction* inst) {
        if (!ok) {
            return;
        }
        for (uint32_t i = 0u; i < inst->NumOperands(); ++i) {
            const Operand& op = inst->GetOperand(i);
            if (op.type == SPV_OPERAND_TYPE_RESULT_ID) {
                if (op.words.size() != 1u || op.words[0] == 0u) {
                    ok = false;
                    outError = "CalleeMergeReturnPass: invalid result ID operand";
                    return;
                }
            }
        }
        const uint32_t rid = inst->result_id();
        if (rid != 0u) {
            if (rid >= mod.id_bound()) {
                ok = false;
                outError = "CalleeMergeReturnPass: result ID %" + std::to_string(rid) +
                        " exceeds module id_bound " + std::to_string(mod.id_bound());
                return;
            }
            if (!definedIds.insert(rid).second) {
                ok = false;
                outError = "CalleeMergeReturnPass: duplicate result ID %" + std::to_string(rid);
            }
        }
    }, /*run_on_debug_line_insts=*/true);
    if (!ok) {
        return false;
    }

    mod.ForEachInst([&](const Instruction* inst) {
        if (!ok) {
            return;
        }
        for (uint32_t i = 0u; i < inst->NumOperands(); ++i) {
            const Operand& op = inst->GetOperand(i);
            if (op.type != SPV_OPERAND_TYPE_RESULT_ID && spvIsIdType(op.type)) {
                if (op.words.size() != 1u) {
                    ok = false;
                    outError = "CalleeMergeReturnPass: non-single-word ID operand";
                    return;
                }
                const uint32_t useId = op.words[0];
                if (definedIds.count(useId) == 0u) {
                    ok = false;
                    outError = "CalleeMergeReturnPass: undefined referenced ID %" +
                            std::to_string(useId);
                    return;
                }
            }
        }
    }, /*run_on_debug_line_insts=*/true);
    if (!ok) {
        return false;
    }

    for (const Instruction& ann : mod.annotations()) {
        switch (ann.opcode()) {
            case spv::Op::OpDecorate:
            case spv::Op::OpDecorateId:
            case spv::Op::OpDecorateString:
                if (ann.NumInOperands() < 2u ||
                        ann.GetInOperand(0u).words.size() != 1u ||
                        ann.GetInOperand(1u).words.size() != 1u) {
                    outError = "CalleeMergeReturnPass: malformed decoration annotation";
                    return false;
                }
                break;
            case spv::Op::OpGroupDecorate:
                if (ann.NumInOperands() < 1u) {
                    outError = "CalleeMergeReturnPass: malformed OpGroupDecorate annotation";
                    return false;
                }
                for (uint32_t i = 0u; i < ann.NumInOperands(); ++i) {
                    if (ann.GetInOperand(i).words.size() != 1u) {
                        outError = "CalleeMergeReturnPass: non-single-word OpGroupDecorate operand";
                        return false;
                    }
                }
                break;
            default:
                break;
        }
    }
    return true;
}

bool validateFunctionCfg(Function& fn, std::string& outError) {
    if (fn.result_id() == 0u || fn.type_id() == 0u ||
            fn.DefInst().NumInOperands() < 2u ||
            fn.DefInst().GetInOperand(0u).words.size() != 1u) {
        outError = "CalleeMergeReturnPass: malformed OpFunction header";
        return false;
    }
    if (fn.IsDeclaration()) {
        return true;
    }

    std::unordered_set<uint32_t> blockIds;
    for (BasicBlock& bb : fn) {
        if (bb.GetLabelInst() == nullptr || bb.id() == 0u) {
            outError = "CalleeMergeReturnPass: block missing valid OpLabel in function %" +
                    std::to_string(fn.result_id());
            return false;
        }
        if (!blockIds.insert(bb.id()).second) {
            outError = "CalleeMergeReturnPass: duplicate block label %" +
                    std::to_string(bb.id()) + " in function %" + std::to_string(fn.result_id());
            return false;
        }
        if (bb.begin() == bb.end()) {
            outError = "CalleeMergeReturnPass: empty basic block %" + std::to_string(bb.id()) +
                    " in function %" + std::to_string(fn.result_id());
            return false;
        }
        const Instruction* term = &*bb.tail();
        if (!term->IsBlockTerminator()) {
            outError = "CalleeMergeReturnPass: unterminated basic block %" +
                    std::to_string(bb.id()) + " in function %" + std::to_string(fn.result_id());
            return false;
        }
        auto beforeTail = bb.tail();
        const bool hasPrev = (beforeTail != bb.begin());
        const Instruction* allowedMergePos = nullptr;
        if (hasPrev) {
            --beforeTail;
            allowedMergePos = &*beforeTail;
        }
        for (const Instruction& ins : bb) {
            const spv::Op op = ins.opcode();
            if ((op == spv::Op::OpSelectionMerge || op == spv::Op::OpLoopMerge) &&
                    &ins != allowedMergePos) {
                outError = "CalleeMergeReturnPass: misplaced merge instruction in block %" +
                        std::to_string(bb.id());
                return false;
            }
        }
        if (const Instruction* merge = bb.GetMergeInst()) {
            const bool isLoop = (merge->opcode() == spv::Op::OpLoopMerge);
            if (merge->NumInOperands() < (isLoop ? 2u : 1u) ||
                    merge->GetInOperand(0u).words.size() != 1u ||
                    (isLoop && merge->GetInOperand(1u).words.size() != 1u)) {
                outError = "CalleeMergeReturnPass: malformed merge instruction in block %" +
                        std::to_string(bb.id());
                return false;
            }
            if (merge->GetSingleWordInOperand(0u) == bb.id()) {
                outError = "CalleeMergeReturnPass: self-targeting merge block %" +
                        std::to_string(bb.id());
                return false;
            }
        }
        switch (term->opcode()) {
            case spv::Op::OpBranch:
                if (term->NumInOperands() < 1u || term->GetInOperand(0u).words.size() != 1u) {
                    outError = "CalleeMergeReturnPass: malformed OpBranch in block %" +
                            std::to_string(bb.id());
                    return false;
                }
                break;
            case spv::Op::OpBranchConditional:
                if (term->NumInOperands() < 3u ||
                        term->GetInOperand(1u).words.size() != 1u ||
                        term->GetInOperand(2u).words.size() != 1u) {
                    outError = "CalleeMergeReturnPass: malformed OpBranchConditional in block %" +
                            std::to_string(bb.id());
                    return false;
                }
                break;
            case spv::Op::OpSwitch:
                if (term->NumInOperands() < 2u || (term->NumInOperands() % 2u) != 0u ||
                        term->GetInOperand(1u).words.size() != 1u) {
                    outError = "CalleeMergeReturnPass: malformed OpSwitch in block %" +
                            std::to_string(bb.id());
                    return false;
                }
                break;
            default:
                break;
        }
    }

    for (const BasicBlock& bb : fn) {
        const uint32_t mergeId = bb.MergeBlockIdIfAny();
        if (mergeId != 0u && blockIds.count(mergeId) == 0u) {
            outError = "CalleeMergeReturnPass: merge target %" + std::to_string(mergeId) +
                    " not found in function %" + std::to_string(fn.result_id());
            return false;
        }
        const uint32_t contId = bb.ContinueBlockIdIfAny();
        if (contId != 0u && blockIds.count(contId) == 0u) {
            outError = "CalleeMergeReturnPass: continue target %" + std::to_string(contId) +
                    " not found in function %" + std::to_string(fn.result_id());
            return false;
        }
        bool succOk = true;
        uint32_t badSucc = 0u;
        bb.ForEachSuccessorLabel([&](const uint32_t succId) {
            if (succOk && blockIds.count(succId) == 0u) {
                succOk = false;
                badSucc = succId;
            }
        });
        if (!succOk) {
            outError = "CalleeMergeReturnPass: successor label %" + std::to_string(badSucc) +
                    " not found in function %" + std::to_string(fn.result_id());
            return false;
        }
    }
    return true;
}

bool hasUnstructuredCycle(const Function& fn, const CFG& cfg) {
    // 3-color iterative DFS: 0 = unvisited, 1 = active (on stack), 2 = done.
    std::unordered_map<uint32_t, uint8_t> color;
    struct Frame {
        uint32_t id;
        std::vector<uint32_t> succs;
        size_t nextIdx;
    };
    auto pushBlock = [&](std::vector<Frame>& stack, uint32_t id) {
        color[id] = 1u;
        Frame frame{ id, {}, 0u };
        const BasicBlock* bb = cfg.block(id);
        bb->ForEachSuccessorLabel([&frame](const uint32_t succId) {
            frame.succs.push_back(succId);
        });
        stack.push_back(std::move(frame));
    };

    std::vector<Frame> stack;
    pushBlock(stack, fn.begin()->id());
    while (!stack.empty()) {
        Frame& top = stack.back();
        if (top.nextIdx >= top.succs.size()) {
            color[top.id] = 2u;
            stack.pop_back();
            continue;
        }
        const uint32_t succId = top.succs[top.nextIdx++];
        const uint8_t c = color[succId];
        if (c == 1u) {
            return true;
        }
        if (c == 0u) {
            pushBlock(stack, succId);
        }
    }
    return false;
}

struct UniquePredInfo {
    std::vector<uint32_t> uniquePreds;
    size_t reachableCount = 0u;
};

UniquePredInfo collectUniquePreds(const CFG& cfg, const DominatorAnalysis& dom, uint32_t bbId) {
    UniquePredInfo info;
    std::unordered_set<uint32_t> seen;
    size_t firstReachableIdx = SIZE_MAX;
    for (uint32_t predId : cfg.preds(bbId)) {
        if (!seen.insert(predId).second) {
            continue;
        }
        if (dom.IsReachable(predId)) {
            if (firstReachableIdx == SIZE_MAX) {
                firstReachableIdx = info.uniquePreds.size();
            }
            ++info.reachableCount;
        }
        info.uniquePreds.push_back(predId);
    }
    if (firstReachableIdx != SIZE_MAX && firstReachableIdx != 0u) {
        std::rotate(info.uniquePreds.begin(),
                info.uniquePreds.begin() + static_cast<std::ptrdiff_t>(firstReachableIdx),
                info.uniquePreds.begin() + static_cast<std::ptrdiff_t>(firstReachableIdx + 1u));
    }
    return info;
}

bool isLoneUnreachable(const BasicBlock& bb) noexcept {
    if (bb.begin() == bb.end()) {
        return false;
    }
    auto it = bb.begin();
    if (it->opcode() != spv::Op::OpUnreachable) {
        return false;
    }
    ++it;
    return it == bb.end();
}

bool hasDbgLineResultId(const Instruction& ins) noexcept {
    for (const Instruction& dbg : ins.dbg_line_insts()) {
        if (dbg.result_id() != 0u) {
            return true;
        }
    }
    return false;
}

void collectInstAndDbgResultIds(const Instruction& ins, std::unordered_set<uint32_t>& out) {
    if (ins.result_id() != 0u) {
        out.insert(ins.result_id());
    }
    for (const Instruction& dbg : ins.dbg_line_insts()) {
        if (dbg.result_id() != 0u) {
            out.insert(dbg.result_id());
        }
    }
}

bool usesAnyId(const Instruction& ins, const std::unordered_set<uint32_t>& ids) {
    bool found = false;
    auto check = [&ids, &found](const uint32_t* idp) {
        if (ids.count(*idp) != 0u) {
            found = true;
        }
    };
    ins.ForEachInId(check);
    if (!found) {
        for (const Instruction& dbg : ins.dbg_line_insts()) {
            dbg.ForEachInId(check);
            if (found) {
                break;
            }
        }
    }
    return found;
}

void pinInstAndDbgInIds(const Instruction& ins, std::unordered_set<uint32_t>& pinned) {
    auto add = [&pinned](const uint32_t* idp) {
        pinned.insert(*idp);
    };
    ins.ForEachInId(add);
    for (const Instruction& dbg : ins.dbg_line_insts()) {
        dbg.ForEachInId(add);
    }
}

void collectExternalPinnedIds(
        const Module& mod, const Function& fn, std::unordered_set<uint32_t>& pinned) {
    auto pinRange = [&pinned](const auto& range) {
        for (const Instruction& ins : range) {
            pinInstAndDbgInIds(ins, pinned);
        }
    };
    pinRange(mod.entry_points());
    pinRange(mod.execution_modes());
    pinRange(mod.debugs1());
    pinRange(mod.debugs3());
    pinRange(mod.ext_inst_debuginfo());
    pinRange(mod.types_values());
    pinRange(mod.trailing_dbg_line_info());

    for (const Function& otherFn : mod) {
        if (&otherFn == &fn) {
            continue;
        }
        otherFn.WhileEachInst([&pinned](const Instruction* ins) {
            ins->ForEachInId([&pinned](const uint32_t* idp) {
                pinned.insert(*idp);
            });
            return true;
        }, /*run_on_debug_line_insts=*/true, /*run_on_non_semantic_insts=*/true);
    }

    // Pin references from fn's own non-block instructions (header, params, end, non-semantic).
    std::unordered_set<const Instruction*> inBlockInsts;
    for (const BasicBlock& bb : fn) {
        const Instruction* label = bb.GetLabelInst();
        inBlockInsts.insert(label);
        for (const Instruction& dbg : label->dbg_line_insts()) {
            inBlockInsts.insert(&dbg);
        }
        for (const Instruction& ins : bb) {
            inBlockInsts.insert(&ins);
            for (const Instruction& dbg : ins.dbg_line_insts()) {
                inBlockInsts.insert(&dbg);
            }
        }
    }
    fn.WhileEachInst([&inBlockInsts, &pinned](const Instruction* ins) {
        if (inBlockInsts.count(ins) == 0u) {
            ins->ForEachInId([&pinned](const uint32_t* idp) {
                pinned.insert(*idp);
            });
        }
        return true;
    }, /*run_on_debug_line_insts=*/true, /*run_on_non_semantic_insts=*/true);

    for (const Instruction& ann : mod.annotations()) {
        const spv::Op aop = ann.opcode();
        if (aop == spv::Op::OpGroupDecorate) {
            if (hasDbgLineResultId(ann) || ann.NumInOperands() < 1u ||
                    ann.GetInOperand(0u).words.size() != 1u) {
                pinInstAndDbgInIds(ann, pinned);
            } else {
                pinned.insert(ann.GetInOperand(0u).words[0]);
                for (const Instruction& dbg : ann.dbg_line_insts()) {
                    pinInstAndDbgInIds(dbg, pinned);
                }
            }
        } else if (aop == spv::Op::OpGroupMemberDecorate) {
            bool shapeOk = !hasDbgLineResultId(ann) && ann.NumInOperands() >= 1u &&
                    ((ann.NumInOperands() - 1u) % 2u) == 0u &&
                    ann.GetInOperand(0u).words.size() == 1u;
            for (uint32_t oi = 1u; shapeOk && oi < ann.NumInOperands(); oi += 2u) {
                if (ann.GetInOperand(oi).words.size() != 1u) {
                    shapeOk = false;
                }
            }
            if (!shapeOk) {
                pinInstAndDbgInIds(ann, pinned);
            } else {
                pinned.insert(ann.GetInOperand(0u).words[0]);
                for (const Instruction& dbg : ann.dbg_line_insts()) {
                    pinInstAndDbgInIds(dbg, pinned);
                }
            }
        } else if (ann.result_id() != 0u || hasDbgLineResultId(ann)) {
            pinInstAndDbgInIds(ann, pinned);
        }
    }

    for (const Instruction& dbg : mod.debugs2()) {
        if (dbg.result_id() != 0u || hasDbgLineResultId(dbg)) {
            pinInstAndDbgInIds(dbg, pinned);
        }
    }
}

// Removes or prunes annotations and OpName/OpMemberName entries referencing deadIds without
// querying DefUseManager or DecorationManager (safe under -UNDEBUG during simultaneous removal).
void scrubDeadIdsFromAnnotationsAndNames(
        Module* mod, const std::unordered_set<uint32_t>& deadIds) {
    if (deadIds.empty()) {
        return;
    }
    for (auto it = mod->annotation_begin(); it != mod->annotation_end(); ) {
        if (hasDbgLineResultId(*it)) {
            ++it;
            continue;
        }
        const spv::Op aop = it->opcode();
        if (aop == spv::Op::OpGroupDecorate) {
            Instruction::OperandList keptOps;
            keptOps.reserve(it->NumInOperands());
            keptOps.push_back(it->GetInOperand(0u));
            bool modified = false;
            for (uint32_t oi = 1u; oi < it->NumInOperands(); ++oi) {
                const Operand& op = it->GetInOperand(oi);
                if (op.words.size() == 1u && deadIds.count(op.words[0]) != 0u) {
                    modified = true;
                } else {
                    keptOps.push_back(op);
                }
            }
            if (modified) {
                if (keptOps.size() == 1u) {
                    it = it.Erase();
                    continue;
                }
                it->SetInOperands(std::move(keptOps));
            }
            ++it;
        } else if (aop == spv::Op::OpGroupMemberDecorate &&
                it->NumInOperands() >= 1u && ((it->NumInOperands() - 1u) % 2u) == 0u) {
            Instruction::OperandList keptOps;
            keptOps.reserve(it->NumInOperands());
            keptOps.push_back(it->GetInOperand(0u));
            bool modified = false;
            for (uint32_t oi = 1u; oi + 1u < it->NumInOperands(); oi += 2u) {
                const Operand& targetOp = it->GetInOperand(oi);
                if (targetOp.words.size() == 1u && deadIds.count(targetOp.words[0]) != 0u) {
                    modified = true;
                } else {
                    keptOps.push_back(targetOp);
                    keptOps.push_back(it->GetInOperand(oi + 1u));
                }
            }
            if (modified) {
                if (keptOps.size() == 1u) {
                    it = it.Erase();
                    continue;
                }
                it->SetInOperands(std::move(keptOps));
            }
            ++it;
        } else if (it->result_id() == 0u && usesAnyId(*it, deadIds)) {
            it = it.Erase();
        } else {
            ++it;
        }
    }
    for (auto it = mod->debug2_begin(); it != mod->debug2_end(); ) {
        if (it->result_id() == 0u && !hasDbgLineResultId(*it) && usesAnyId(*it, deadIds)) {
            it = it.Erase();
        } else {
            ++it;
        }
    }
}

struct UnreachablePlan {
    std::unordered_map<uint32_t, BasicBlock*> idToBlock;
    std::unordered_set<const BasicBlock*> liveBlocks;
    std::vector<BasicBlock*> unreachableBlocks;
    std::unordered_set<uint32_t> referencedMergeTargets;
    std::unordered_set<uint32_t> deadBlockIds;
    std::unordered_set<uint32_t> deadIds;
    std::unordered_set<uint32_t> externalPinnedIds;
    bool anyNonCanonical = false;
    bool bulkSafe = true;
};

UnreachablePlan analyzeUnreachableBlocks(const Module& mod, Function& fn) {
    UnreachablePlan plan;
    for (BasicBlock& bb : fn) {
        plan.idToBlock[bb.id()] = &bb;
    }

    // BFS from entry block to identify reachable blocks in fn.
    std::vector<BasicBlock*> queue;
    BasicBlock* entryBb = &*fn.begin();
    plan.liveBlocks.insert(entryBb);
    queue.push_back(entryBb);
    for (size_t qi = 0u; qi < queue.size(); ++qi) {
        const BasicBlock* cur = queue[qi];
        cur->ForEachSuccessorLabel([&](const uint32_t succId) {
            auto it = plan.idToBlock.find(succId);
            if (it != plan.idToBlock.end() && plan.liveBlocks.insert(it->second).second) {
                queue.push_back(it->second);
            }
        });
    }

    for (BasicBlock& bb : fn) {
        if (plan.liveBlocks.count(&bb) == 0u) {
            plan.unreachableBlocks.push_back(&bb);
            plan.deadBlockIds.insert(bb.id());
        }
    }
    if (plan.unreachableBlocks.empty()) {
        return plan;
    }

    for (const BasicBlock* bb : plan.liveBlocks) {
        if (const uint32_t m = bb->MergeBlockIdIfAny(); m != 0u) {
            plan.referencedMergeTargets.insert(m);
        }
        if (const uint32_t c = bb->ContinueBlockIdIfAny(); c != 0u) {
            plan.referencedMergeTargets.insert(c);
        }
    }

    for (const BasicBlock* bb : plan.unreachableBlocks) {
        const bool isKeptMerge = (plan.referencedMergeTargets.count(bb->id()) != 0u);
        if (!isKeptMerge) {
            plan.anyNonCanonical = true;
            collectInstAndDbgResultIds(*bb->GetLabelInst(), plan.deadIds);
            for (const Instruction& ins : *bb) {
                collectInstAndDbgResultIds(ins, plan.deadIds);
            }
        } else if (!isLoneUnreachable(*bb)) {
            plan.anyNonCanonical = true;
            for (const Instruction& ins : *bb) {
                collectInstAndDbgResultIds(ins, plan.deadIds);
            }
        }
    }

    for (const BasicBlock* bb : plan.liveBlocks) {
        for (const Instruction& dbg : bb->GetLabelInst()->dbg_line_insts()) {
            if (usesAnyId(dbg, plan.deadIds)) {
                plan.bulkSafe = false;
            }
        }
        for (const Instruction& ins : *bb) {
            for (const Instruction& dbg : ins.dbg_line_insts()) {
                if (usesAnyId(dbg, plan.deadIds)) {
                    plan.bulkSafe = false;
                }
            }
            if (ins.opcode() == spv::Op::OpPhi) {
                if ((ins.NumInOperands() % 2u) != 0u) {
                    plan.bulkSafe = false;
                    continue;
                }
                size_t keptPairs = 0u;
                for (uint32_t k = 0u; k < ins.NumInOperands(); k += 2u) {
                    const Operand& valOp = ins.GetInOperand(k);
                    const Operand& lblOp = ins.GetInOperand(k + 1u);
                    if (valOp.words.size() != 1u || lblOp.words.size() != 1u) {
                        plan.bulkSafe = false;
                        break;
                    }
                    if (plan.deadBlockIds.count(lblOp.words[0]) != 0u) {
                        plan.anyNonCanonical = true;
                        continue;
                    }
                    if (plan.deadIds.count(valOp.words[0]) != 0u) {
                        plan.bulkSafe = false;
                    }
                    ++keptPairs;
                }
                if (keptPairs == 0u) {
                    plan.bulkSafe = false;
                }
            } else if (usesAnyId(ins, plan.deadIds)) {
                plan.bulkSafe = false;
            }
        }
    }
    if (!plan.anyNonCanonical) {
        return plan;
    }

    // Check kept unreachable merge target labels (and unchanged lone OpUnreachable bodies).
    for (const BasicBlock* bb : plan.unreachableBlocks) {
        if (plan.referencedMergeTargets.count(bb->id()) == 0u) {
            continue;
        }
        for (const Instruction& dbg : bb->GetLabelInst()->dbg_line_insts()) {
            if (usesAnyId(dbg, plan.deadIds)) {
                plan.bulkSafe = false;
            }
        }
        if (isLoneUnreachable(*bb) && usesAnyId(*bb->begin(), plan.deadIds)) {
            plan.bulkSafe = false;
        }
    }

    collectExternalPinnedIds(mod, fn, plan.externalPinnedIds);
    for (uint32_t deadId : plan.deadIds) {
        if (plan.externalPinnedIds.count(deadId) != 0u) {
            plan.bulkSafe = false;
            break;
        }
    }
    return plan;
}

// Canonicalizes unreachable blocks in fn (replacing retained merge targets with lone OpUnreachable,
// pruning dead incoming pairs from live OpPhis, scrubbing dead IDs from annotations/names, and
// erasing unreferenced unreachable blocks) without calling KillInst / DefUseManager so mutually-
// or cross-referencing unreachable blocks never trigger Debug assertions or dangling SSA IDs.
// Returns true iff the module was modified (and invalidates all analyses to kAnalysisNone).
bool cleanupDeadBlocksInFunction(IRContext* ctx, Function& fn) {
    Module* mod = ctx->module();
    UnreachablePlan plan = analyzeUnreachableBlocks(*mod, fn);
    if (!plan.anyNonCanonical) {
        return false;
    }

    if (plan.bulkSafe) {
        ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);

        // Strip incoming (value, pred) pairs originating from unreachable blocks in live OpPhis.
        for (BasicBlock& bb : fn) {
            if (plan.liveBlocks.count(&bb) == 0u) {
                continue;
            }
            for (Instruction& ins : bb) {
                if (ins.opcode() != spv::Op::OpPhi) {
                    continue;
                }
                Instruction::OperandList keptOps;
                keptOps.reserve(ins.NumInOperands());
                bool changedPhi = false;
                for (uint32_t k = 0u; k < ins.NumInOperands(); k += 2u) {
                    const Operand& valOp = ins.GetInOperand(k);
                    const Operand& lblOp = ins.GetInOperand(k + 1u);
                    if (plan.deadBlockIds.count(lblOp.words[0]) != 0u) {
                        changedPhi = true;
                    } else {
                        keptOps.push_back(valOp);
                        keptOps.push_back(lblOp);
                    }
                }
                if (changedPhi) {
                    ins.SetInOperands(std::move(keptOps));
                }
            }
        }

        scrubDeadIdsFromAnnotationsAndNames(mod, plan.deadIds);

        for (auto bi = fn.begin(); bi != fn.end(); ) {
            if (plan.liveBlocks.count(&*bi) != 0u) {
                ++bi;
                continue;
            }
            if (plan.referencedMergeTargets.count(bi->id()) != 0u) {
                if (!isLoneUnreachable(*bi)) {
                    for (auto ii = bi->begin(); ii != bi->end(); ) {
                        ii = ii.Erase();
                    }
                    bi->AddInstruction(std::make_unique<Instruction>(
                            ctx, spv::Op::OpUnreachable, 0u, 0u, Instruction::OperandList{}));
                }
                ++bi;
            } else {
                bi = bi.Erase();
            }
        }
        return true;
    }

    // Conservative fallback (only reachable on malformed SPIR-V where live/external code uses an
    // unreachable def or a live OpPhi has zero reachable predecessors): iteratively clobber only
    // unreferenced unreachable merge blocks, retain the full transitive dependency closure across
    // all blocks, and rewrite any surviving unreachable OpReturn* terminator in-place.
    bool modified = false;
    bool progress = true;
    while (progress) {
        progress = false;
        std::unordered_map<uint32_t, const BasicBlock*> singleUserBlock;
        std::unordered_set<uint32_t> multiUserIds = plan.externalPinnedIds;
        std::unordered_map<uint32_t, const BasicBlock*> singlePhiBlock;
        std::unordered_set<uint32_t> multiPhiIds;
        auto recordUse = [&](uint32_t id, const BasicBlock* userBb) {
            if (multiUserIds.count(id) != 0u) {
                return;
            }
            auto [it, inserted] = singleUserBlock.emplace(id, userBb);
            if (!inserted && it->second != userBb) {
                multiUserIds.insert(id);
            }
        };
        auto recordPhiLabel = [&](uint32_t id, const BasicBlock* userBb) {
            if (multiPhiIds.count(id) != 0u) {
                return;
            }
            auto [it, inserted] = singlePhiBlock.emplace(id, userBb);
            if (!inserted && it->second != userBb) {
                multiPhiIds.insert(id);
            }
        };
        for (const BasicBlock& other : fn) {
            for (const Instruction& dbg : other.GetLabelInst()->dbg_line_insts()) {
                dbg.ForEachInId([&](const uint32_t* idp) { recordUse(*idp, &other); });
            }
            for (const Instruction& ins : other) {
                if (ins.opcode() == spv::Op::OpPhi) {
                    for (uint32_t k = 0u; k + 1u < ins.NumInOperands(); k += 2u) {
                        const Operand& lblOp = ins.GetInOperand(k + 1u);
                        if (lblOp.words.size() == 1u) {
                            recordPhiLabel(lblOp.words[0], &other);
                        }
                    }
                }
                ins.ForEachInId([&](const uint32_t* idp) { recordUse(*idp, &other); });
                for (const Instruction& dbg : ins.dbg_line_insts()) {
                    dbg.ForEachInId([&](const uint32_t* idp) { recordUse(*idp, &other); });
                }
            }
        }
        auto usedOutsideBlock = [&](uint32_t id, const BasicBlock* bb) -> bool {
            if (multiUserIds.count(id) != 0u) {
                return true;
            }
            auto it = singleUserBlock.find(id);
            return it != singleUserBlock.end() && it->second != bb;
        };
        auto labelUsedByOtherPhi = [&](uint32_t labelId, const BasicBlock* bb) -> bool {
            if (multiPhiIds.count(labelId) != 0u) {
                return true;
            }
            auto it = singlePhiBlock.find(labelId);
            return it != singlePhiBlock.end() && it->second != bb;
        };

        for (BasicBlock& bb : fn) {
            if (plan.liveBlocks.count(&bb) != 0u ||
                    plan.referencedMergeTargets.count(bb.id()) == 0u ||
                    isLoneUnreachable(bb) ||
                    labelUsedByOtherPhi(bb.id(), &bb)) {
                continue;
            }
            std::unordered_set<uint32_t> clobberIds;
            for (const Instruction& ins : bb) {
                collectInstAndDbgResultIds(ins, clobberIds);
            }
            bool anyExternalUse = false;
            for (uint32_t id : clobberIds) {
                if (usedOutsideBlock(id, &bb)) {
                    anyExternalUse = true;
                    break;
                }
            }
            if (!anyExternalUse) {
                scrubDeadIdsFromAnnotationsAndNames(mod, clobberIds);
                for (auto ii = bb.begin(); ii != bb.end(); ) {
                    ii = ii.Erase();
                }
                bb.AddInstruction(std::make_unique<Instruction>(
                        ctx, spv::Op::OpUnreachable, 0u, 0u, Instruction::OperandList{}));
                modified = true;
                progress = true;
            }
        }
    }

    std::unordered_map<uint32_t, const BasicBlock*> defIdToBlock;
    for (const BasicBlock& bb : fn) {
        std::unordered_set<uint32_t> bbDefs;
        collectInstAndDbgResultIds(*bb.GetLabelInst(), bbDefs);
        for (const Instruction& ins : bb) {
            collectInstAndDbgResultIds(ins, bbDefs);
        }
        for (uint32_t id : bbDefs) {
            defIdToBlock[id] = &bb;
        }
    }

    std::unordered_set<const BasicBlock*> keptBlocks = plan.liveBlocks;
    std::vector<const BasicBlock*> keepWorklist(plan.liveBlocks.begin(), plan.liveBlocks.end());
    auto markKeptByDefId = [&](uint32_t id) {
        auto it = defIdToBlock.find(id);
        if (it != defIdToBlock.end() && keptBlocks.insert(it->second).second) {
            keepWorklist.push_back(it->second);
        }
    };
    for (uint32_t id : plan.referencedMergeTargets) {
        markKeptByDefId(id);
    }
    for (uint32_t id : plan.externalPinnedIds) {
        markKeptByDefId(id);
    }
    for (size_t wi = 0u; wi < keepWorklist.size(); ++wi) {
        const BasicBlock* kb = keepWorklist[wi];
        for (const Instruction& dbg : kb->GetLabelInst()->dbg_line_insts()) {
            dbg.ForEachInId([&](const uint32_t* idp) { markKeptByDefId(*idp); });
        }
        for (const Instruction& ins : *kb) {
            ins.ForEachInId([&](const uint32_t* idp) { markKeptByDefId(*idp); });
            for (const Instruction& dbg : ins.dbg_line_insts()) {
                dbg.ForEachInId([&](const uint32_t* idp) { markKeptByDefId(*idp); });
            }
        }
    }

    std::unordered_set<uint32_t> erasedIds;
    bool anyErased = false;
    for (const BasicBlock& bb : fn) {
        if (keptBlocks.count(&bb) != 0u) {
            continue;
        }
        anyErased = true;
        collectInstAndDbgResultIds(*bb.GetLabelInst(), erasedIds);
        for (const Instruction& ins : bb) {
            collectInstAndDbgResultIds(ins, erasedIds);
        }
    }
    if (anyErased) {
        scrubDeadIdsFromAnnotationsAndNames(mod, erasedIds);
        for (auto bi = fn.begin(); bi != fn.end(); ) {
            if (keptBlocks.count(&*bi) != 0u) {
                ++bi;
            } else {
                bi = bi.Erase();
            }
        }
        modified = true;
    }

    for (BasicBlock& bb : fn) {
        if (plan.liveBlocks.count(&bb) == 0u && isReturnOp(bb.terminator()->opcode())) {
            Instruction* term = bb.terminator();
            term->SetOpcode(spv::Op::OpUnreachable);
            term->ReplaceOperands({});
            modified = true;
        }
    }

    if (modified) {
        ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);
    }
    return modified;
}

void addRelaxedPrecisionDecorate(IRContext* ctx, Module* mod, uint32_t targetId) {
    mod->AddAnnotationInst(std::make_unique<Instruction>(
            ctx, spv::Op::OpDecorate, 0u, 0u,
            Instruction::OperandList{
                { SPV_OPERAND_TYPE_ID, { targetId } },
                { SPV_OPERAND_TYPE_DECORATION,
                  { static_cast<uint32_t>(spv::Decoration::RelaxedPrecision) } },
            }));
}

} // namespace

bool runCalleeMergeReturnPass(
        IRContext* ctx,
        bool& outChanged,
        bool& outHasLoopMultiReturnCallee,
        std::string& outError) {
    outChanged = false;
    outHasLoopMultiReturnCallee = false;
    outError.clear();

    if (ctx == nullptr || ctx->module() == nullptr) {
        outError = "CalleeMergeReturnPass: null IRContext or Module";
        return false;
    }

    Module* mod = ctx->module();

    // Stage 0: pre-validate IDs, annotations, capability, single entry point, and all CFGs
    // before invoking DefUseManager / CFG / DominatorAnalysis / StructuredCFGAnalysis.
    if (!validateModuleIdsAndAnnotations(*mod, outError)) {
        return false;
    }
    if (!ctx->get_feature_mgr()->HasCapability(spv::Capability::Shader)) {
        outError = "CalleeMergeReturnPass: module is missing OpCapability Shader";
        return false;
    }

    size_t entryCount = 0u;
    const Instruction* entryInst = nullptr;
    for (const Instruction& ep : mod->entry_points()) {
        ++entryCount;
        entryInst = &ep;
    }
    if (entryCount == 0u) {
        outError = "CalleeMergeReturnPass: module has no OpEntryPoint";
        return false;
    }
    if (entryCount != 1u) {
        outError = "CalleeMergeReturnPass: expected exactly 1 OpEntryPoint, found " +
                std::to_string(entryCount);
        return false;
    }
    if (entryInst->NumInOperands() < 3u || entryInst->GetInOperand(1u).words.size() != 1u) {
        outError = "CalleeMergeReturnPass: malformed OpEntryPoint instruction";
        return false;
    }
    const uint32_t entryId = entryInst->GetSingleWordInOperand(1u);
    if (entryId == 0u) {
        outError = "CalleeMergeReturnPass: OpEntryPoint references null function ID 0";
        return false;
    }

    Function* entryFn = nullptr;
    for (Function& fn : *mod) {
        if (!validateFunctionCfg(fn, outError)) {
            return false;
        }
        if (fn.result_id() == entryId) {
            entryFn = &fn;
        }
    }
    if (entryFn == nullptr) {
        outError = "CalleeMergeReturnPass: unresolved OpEntryPoint function ID %" +
                std::to_string(entryId);
        return false;
    }
    if (entryFn->IsDeclaration()) {
        outError = "CalleeMergeReturnPass: OpEntryPoint function %" +
                std::to_string(entryId) + " is a declaration";
        return false;
    }

    auto invalidateIfChanged = [ctx, &outChanged]() {
        if (outChanged) {
            ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);
        }
    };

    for (Function& fn : *mod) {
        // Stage 1: skip entry point, declarations, DontInline, and already-canonical callees.
        if (fn.result_id() == entryId || fn.IsDeclaration()) {
            continue;
        }
        if ((fn.control_mask() &
                static_cast<uint32_t>(spv::FunctionControlMask::DontInline)) != 0u) {
            continue;
        }

        bool fnHasLoop = false;
        std::vector<BasicBlock*> allRetBlocks;
        for (BasicBlock& bb : fn) {
            if (bb.GetLoopMergeInst() != nullptr) {
                fnHasLoop = true;
            }
            if (isReturnOp(bb.terminator()->opcode())) {
                allRetBlocks.push_back(&bb);
            }
        }
        if (allRetBlocks.empty()) {
            continue;
        }

        CFG* cfg = ctx->cfg();
        if (!fnHasLoop && hasUnstructuredCycle(fn, *cfg)) {
            outError = "CalleeMergeReturnPass: unstructured cycle without OpLoopMerge in "
                    "function %" + std::to_string(fn.result_id());
            invalidateIfChanged();
            return false;
        }

        DominatorAnalysis* dom = ctx->GetDominatorAnalysis(&fn);
        StructuredCFGAnalysis* scfg = ctx->GetStructuredCFGAnalysis();
        std::vector<BasicBlock*> reachableRetBlocks;
        std::unordered_set<uint32_t> reachableRetIds;
        for (BasicBlock* rb : allRetBlocks) {
            if (dom->IsReachable(rb)) {
                reachableRetBlocks.push_back(rb);
                reachableRetIds.insert(rb->id());
            }
        }
        if (reachableRetBlocks.empty()) {
            bool hasUnreachableNonTailRet = false;
            for (const BasicBlock* rb : allRetBlocks) {
                if (rb != fn.tail()) {
                    hasUnreachableNonTailRet = true;
                    break;
                }
            }
            if (hasUnreachableNonTailRet) {
                if (fnHasLoop) {
                    outHasLoopMultiReturnCallee = true;
                } else if (cleanupDeadBlocksInFunction(ctx, fn)) {
                    outChanged = true;
                }
            }
            continue;
        }

        if (allRetBlocks.size() == 1u && reachableRetBlocks.size() == 1u) {
            BasicBlock* onlyRet = reachableRetBlocks[0];
            if (scfg->ContainingConstruct(onlyRet->id()) == 0u && onlyRet == fn.tail()) {
                continue;
            }
        }

        if (fnHasLoop) {
            outHasLoopMultiReturnCallee = true;
            continue;
        }

        // Validate return type and all reachable OpReturn / OpReturnValue instructions.
        const uint32_t retTypeId = fn.type_id();
        auto* defUse = ctx->get_def_use_mgr();
        const Instruction* retTypeDef = defUse->GetDef(retTypeId);
        if (retTypeDef == nullptr) {
            outError = "CalleeMergeReturnPass: unresolved return type %" +
                    std::to_string(retTypeId) + " in function %" + std::to_string(fn.result_id());
            invalidateIfChanged();
            return false;
        }
        const bool isVoid = (retTypeDef->opcode() == spv::Op::OpTypeVoid);
        if (!isVoid) {
            std::unordered_set<uint32_t> typeVisiting;
            std::unordered_set<uint32_t> storableMemo;
            if (isNonStorableReturnType(defUse, retTypeId, 0u, typeVisiting, storableMemo)) {
                outError = "CalleeMergeReturnPass: non-storable return type %" +
                        std::to_string(retTypeId) + " in function %" +
                        std::to_string(fn.result_id());
                invalidateIfChanged();
                return false;
            }
            if (ctx->get_type_mgr()->GetType(retTypeId) == nullptr) {
                outError = "CalleeMergeReturnPass: invalid return type %" +
                        std::to_string(retTypeId) + " in function %" +
                        std::to_string(fn.result_id());
                invalidateIfChanged();
                return false;
            }
        }
        for (const BasicBlock* rb : reachableRetBlocks) {
            const Instruction* term = rb->terminator();
            if (isVoid) {
                if (term->opcode() != spv::Op::OpReturn) {
                    outError = "CalleeMergeReturnPass: OpReturnValue in void function %" +
                            std::to_string(fn.result_id()) + " block %" + std::to_string(rb->id());
                    invalidateIfChanged();
                    return false;
                }
            } else {
                if (term->opcode() != spv::Op::OpReturnValue ||
                        term->NumInOperands() != 1u ||
                        term->GetInOperand(0u).words.size() != 1u ||
                        term->GetSingleWordInOperand(0u) == 0u) {
                    outError = "CalleeMergeReturnPass: invalid return instruction in non-void "
                            "function %" + std::to_string(fn.result_id()) + " block %" +
                            std::to_string(rb->id());
                    invalidateIfChanged();
                    return false;
                }
            }
        }

        // Stage 2: deduplicate predecessors, validate OpPhi, and run zero-mutation C1/C2/C3/C4
        // structured-CFG pre-flight checks.
        std::unordered_map<uint32_t, std::vector<uint32_t>> retPreds;
        std::unordered_set<uint32_t> multiReachPredRetIds;
        for (const BasicBlock* rb : reachableRetBlocks) {
            UniquePredInfo predInfo = collectUniquePreds(*cfg, *dom, rb->id());
            if (predInfo.reachableCount > 1u) {
                multiReachPredRetIds.insert(rb->id());
            }
            for (const Instruction& ins : *rb) {
                if (ins.opcode() != spv::Op::OpPhi) {
                    continue;
                }
                if (ins.result_id() == 0u || ins.type_id() == 0u ||
                        ins.NumInOperands() < 2u || (ins.NumInOperands() % 2u) != 0u) {
                    outError = "CalleeMergeReturnPass: malformed OpPhi in block %" +
                            std::to_string(rb->id());
                    invalidateIfChanged();
                    return false;
                }
                std::unordered_map<uint32_t, uint32_t> phiPredToVal;
                for (uint32_t k = 0u; k < ins.NumInOperands(); k += 2u) {
                    const Operand& valOp = ins.GetInOperand(k);
                    const Operand& lblOp = ins.GetInOperand(k + 1u);
                    if (valOp.words.size() != 1u || lblOp.words.size() != 1u ||
                            valOp.words[0] == 0u || lblOp.words[0] == 0u) {
                        outError = "CalleeMergeReturnPass: invalid OpPhi operand in block %" +
                                std::to_string(rb->id());
                        invalidateIfChanged();
                        return false;
                    }
                    const uint32_t val = valOp.words[0];
                    const uint32_t lbl = lblOp.words[0];
                    auto [it, inserted] = phiPredToVal.emplace(lbl, val);
                    if (!inserted && it->second != val) {
                        outError = "CalleeMergeReturnPass: conflicting duplicate OpPhi label %" +
                                std::to_string(lbl) + " in block %" + std::to_string(rb->id());
                        invalidateIfChanged();
                        return false;
                    }
                }
                for (uint32_t predId : predInfo.uniquePreds) {
                    if (phiPredToVal.find(predId) == phiPredToVal.end()) {
                        outError = "CalleeMergeReturnPass: OpPhi in block %" +
                                std::to_string(rb->id()) + " missing predecessor %" +
                                std::to_string(predId);
                        invalidateIfChanged();
                        return false;
                    }
                }
            }
            retPreds.emplace(rb->id(), std::move(predInfo.uniquePreds));
        }

        std::list<BasicBlock*> order;
        cfg->ComputeStructuredOrder(&fn, &*fn.begin(), &order);
        std::vector<BasicBlock*> reachableBlocks;
        reachableBlocks.reserve(order.size());
        for (BasicBlock* bb : order) {
            if (dom->IsReachable(bb)) {
                reachableBlocks.push_back(bb);
            }
        }

        // Simulated post-Phase-1 selection headers requiring a trampoline merge block (set S).
        std::unordered_set<uint32_t> trampHeaders;
        for (BasicBlock* h : reachableBlocks) {
            const Instruction* merge = h->GetMergeInst();
            if (merge == nullptr || merge->opcode() != spv::Op::OpSelectionMerge) {
                continue;
            }
            const uint32_t origM = merge->GetSingleWordInOperand(0u);
            bool needsTramp = (multiReachPredRetIds.count(origM) != 0u);
            if (!needsTramp) {
                for (const BasicBlock* rb : reachableRetBlocks) {
                    if (h != rb && dom->Dominates(h->id(), rb->id()) &&
                            !dom->Dominates(origM, rb->id())) {
                        needsTramp = true;
                        break;
                    }
                }
            }
            if (!needsTramp && !multiReachPredRetIds.empty()) {
                for (const BasicBlock* p : reachableBlocks) {
                    if (!dom->Dominates(h->id(), p->id()) || dom->Dominates(origM, p->id())) {
                        continue;
                    }
                    p->ForEachSuccessorLabel([&](const uint32_t succId) {
                        if (multiReachPredRetIds.count(succId) != 0u) {
                            needsTramp = true;
                        }
                    });
                    if (needsTramp) {
                        break;
                    }
                }
            }
            if (needsTramp) {
                trampHeaders.insert(h->id());
            }
        }

        bool canRestructure = true;

        // C1: no reachable non-return block inside a widened selection construct may exit except
        // to a split return block or a block dominated by the header.
        for (const BasicBlock* h : reachableBlocks) {
            if (!canRestructure) {
                break;
            }
            if (trampHeaders.count(h->id()) == 0u) {
                continue;
            }
            for (const BasicBlock* b : reachableBlocks) {
                if (!canRestructure) {
                    break;
                }
                if (!dom->Dominates(h->id(), b->id()) || reachableRetIds.count(b->id()) != 0u) {
                    continue;
                }
                b->ForEachSuccessorLabel([&](const uint32_t u) {
                    if (!canRestructure) {
                        return;
                    }
                    if (multiReachPredRetIds.count(u) == 0u && !dom->Dominates(h->id(), u)) {
                        canRestructure = false;
                    }
                });
            }
        }

        // C2: no widened OpSwitch header may leave a multi-pred non-split original merge block.
        if (canRestructure) {
            for (const BasicBlock* h : reachableBlocks) {
                if (trampHeaders.count(h->id()) == 0u ||
                        h->terminator()->opcode() != spv::Op::OpSwitch) {
                    continue;
                }
                const uint32_t origM = h->MergeBlockIdIfAny();
                if (multiReachPredRetIds.count(origM) == 0u &&
                        collectUniquePreds(*cfg, *dom, origM).reachableCount > 1u) {
                    canRestructure = false;
                    break;
                }
            }
        }

        // C4: every unmerged OpBranchConditional (trueLabel != falseLabel) must still target an
        // unchanged, unsplit enclosing OpSelectionMerge merge block.
        if (canRestructure) {
            for (const BasicBlock* b : reachableBlocks) {
                if (b->terminator()->opcode() != spv::Op::OpBranchConditional ||
                        b->GetMergeInst() != nullptr) {
                    continue;
                }
                const uint32_t t = b->terminator()->GetSingleWordInOperand(1u);
                const uint32_t f = b->terminator()->GetSingleWordInOperand(2u);
                if (t == f) {
                    continue;
                }
                bool hasSeenMerge = false;
                for (const BasicBlock* k : reachableBlocks) {
                    const Instruction* km = k->GetMergeInst();
                    if (km == nullptr || km->opcode() != spv::Op::OpSelectionMerge) {
                        continue;
                    }
                    if (!dom->StrictlyDominates(k->id(), b->id()) ||
                            trampHeaders.count(k->id()) != 0u) {
                        continue;
                    }
                    const uint32_t kOrigM = km->GetSingleWordInOperand(0u);
                    if (multiReachPredRetIds.count(kOrigM) == 0u &&
                            (t == kOrigM || f == kOrigM)) {
                        hasSeenMerge = true;
                        break;
                    }
                }
                if (!hasSeenMerge) {
                    canRestructure = false;
                    break;
                }
            }
        }

        // C3: no widened selection header may lie strictly inside an unwidened enclosing
        // selection construct (which would interleave their merge blocks).
        if (canRestructure) {
            for (const BasicBlock* w : reachableBlocks) {
                const Instruction* wm = w->GetMergeInst();
                if (wm == nullptr || wm->opcode() != spv::Op::OpSelectionMerge ||
                        trampHeaders.count(w->id()) != 0u) {
                    continue;
                }
                const uint32_t wOrigM = wm->GetSingleWordInOperand(0u);
                for (const BasicBlock* h : reachableBlocks) {
                    if (trampHeaders.count(h->id()) == 0u) {
                        continue;
                    }
                    if (dom->StrictlyDominates(w->id(), h->id()) &&
                            !dom->Dominates(wOrigM, h->id())) {
                        canRestructure = false;
                        break;
                    }
                }
                if (!canRestructure) {
                    break;
                }
            }
        }

        // Defense-in-depth on malformed inputs whose unreachable blocks cannot be cleanly
        // bulk-canonicalized (e.g. a live instruction references an unreachable SSA def): verify
        // C1/C2/C4 conservatively across unreachable blocks as well before mutating fn.
        if (canRestructure) {
            const UnreachablePlan prePlan = analyzeUnreachableBlocks(*mod, fn);
            if (prePlan.anyNonCanonical && !prePlan.bulkSafe) {
                for (const BasicBlock* h : reachableBlocks) {
                    if (trampHeaders.count(h->id()) == 0u) {
                        continue;
                    }
                    if (h->terminator()->opcode() == spv::Op::OpSwitch) {
                        const uint32_t origM = h->MergeBlockIdIfAny();
                        if (multiReachPredRetIds.count(origM) == 0u &&
                                collectUniquePreds(*cfg, *dom, origM).uniquePreds.size() > 1u) {
                            canRestructure = false;
                            break;
                        }
                    }
                    for (const BasicBlock* b : reachableBlocks) {
                        if (b == h || !dom->Dominates(h->id(), b->id()) ||
                                multiReachPredRetIds.count(b->id()) != 0u) {
                            continue;
                        }
                        for (uint32_t predId : cfg->preds(b->id())) {
                            if (!dom->IsReachable(predId)) {
                                canRestructure = false;
                                break;
                            }
                        }
                        if (!canRestructure) {
                            break;
                        }
                    }
                    if (!canRestructure) {
                        break;
                    }
                }
                if (canRestructure) {
                    for (const BasicBlock* ub : prePlan.unreachableBlocks) {
                        if (ub->terminator()->opcode() == spv::Op::OpBranchConditional &&
                                ub->GetMergeInst() == nullptr) {
                            const uint32_t t = ub->terminator()->GetSingleWordInOperand(1u);
                            const uint32_t f = ub->terminator()->GetSingleWordInOperand(2u);
                            if (t != f) {
                                canRestructure = false;
                                break;
                            }
                        }
                    }
                }
            }
        }

        if (!canRestructure) {
            outHasLoopMultiReturnCallee = true;
            continue;
        }

        // Stage 3: snapshot annotations and verify uint64_t ID headroom & OpGroupDecorate width.
        std::unordered_map<uint32_t, std::vector<const Instruction*>> directAnns;
        std::unordered_map<uint32_t, std::vector<Instruction*>> groupAnns;
        std::unordered_set<uint32_t> relaxedGroupIds;
        bool fnHasRelaxedPrecision = false;

        auto collectAnnotations = [&]() {
            directAnns.clear();
            groupAnns.clear();
            relaxedGroupIds.clear();
            fnHasRelaxedPrecision = false;

            for (Instruction& ann : mod->annotations()) {
                const spv::Op aop = ann.opcode();
                if (aop == spv::Op::OpDecorate ||
                        aop == spv::Op::OpDecorateId ||
                        aop == spv::Op::OpDecorateString) {
                    const uint32_t targetId = ann.GetSingleWordInOperand(0u);
                    directAnns[targetId].push_back(&ann);
                    if (aop == spv::Op::OpDecorate &&
                            spv::Decoration(ann.GetSingleWordInOperand(1u)) ==
                                    spv::Decoration::RelaxedPrecision) {
                        if (targetId == fn.result_id()) {
                            fnHasRelaxedPrecision = true;
                        } else if (const Instruction* targetDef = defUse->GetDef(targetId);
                                targetDef != nullptr &&
                                targetDef->opcode() == spv::Op::OpDecorationGroup) {
                            relaxedGroupIds.insert(targetId);
                        }
                    }
                } else if (aop == spv::Op::OpGroupDecorate) {
                    const uint32_t groupId = ann.GetSingleWordInOperand(0u);
                    const bool groupIsRelaxed = (relaxedGroupIds.count(groupId) != 0u);
                    std::unordered_set<uint32_t> seenTargets;
                    for (uint32_t oi = 1u; oi < ann.NumInOperands(); ++oi) {
                        const uint32_t targetId = ann.GetSingleWordInOperand(oi);
                        if (groupIsRelaxed && targetId == fn.result_id()) {
                            fnHasRelaxedPrecision = true;
                        }
                        if (seenTargets.insert(targetId).second) {
                            groupAnns[targetId].push_back(&ann);
                        }
                    }
                }
            }
            // Handle forward-ordered OpGroupDecorate appearing before its group's OpDecorate.
            if (!fnHasRelaxedPrecision && !relaxedGroupIds.empty()) {
                for (const Instruction& ann : mod->annotations()) {
                    if (ann.opcode() != spv::Op::OpGroupDecorate) {
                        continue;
                    }
                    if (relaxedGroupIds.count(ann.GetSingleWordInOperand(0u)) == 0u) {
                        continue;
                    }
                    for (uint32_t oi = 1u; oi < ann.NumInOperands(); ++oi) {
                        if (ann.GetSingleWordInOperand(oi) == fn.result_id()) {
                            fnHasRelaxedPrecision = true;
                            break;
                        }
                    }
                    if (fnHasRelaxedPrecision) {
                        break;
                    }
                }
            }
        };
        collectAnnotations();

        uint64_t neededIds = 0u;
        std::unordered_map<const Instruction*, uint64_t> groupAddCounts;
        for (const BasicBlock* rb : reachableRetBlocks) {
            const auto& up = retPreds[rb->id()];
            if (up.size() <= 1u) {
                continue;
            }
            const uint64_t cloneCount = static_cast<uint64_t>(up.size() - 1u);
            uint64_t perClone = 1u; // OpLabel
            for (const Instruction& ins : *rb) {
                if (ins.opcode() == spv::Op::OpPhi) {
                    continue;
                }
                const uint32_t oldId = ins.result_id();
                if (oldId != 0u) {
                    ++perClone;
                    if (auto dit = directAnns.find(oldId); dit != directAnns.end()) {
                        for (const Instruction* ann : dit->second) {
                            perClone += countDebugLineIds(*ann);
                        }
                    }
                    if (auto git = groupAnns.find(oldId); git != groupAnns.end()) {
                        for (const Instruction* gAnn : git->second) {
                            groupAddCounts[gAnn] += cloneCount;
                        }
                    }
                }
                perClone += countDebugLineIds(ins);
            }
            neededIds += cloneCount * perClone;
        }
        neededIds += 1u; // finalExitId
        neededIds += static_cast<uint64_t>(trampHeaders.size());
        if (!isVoid) {
            bool hasUndecoratedFnPtr = false;
            for (const Instruction& tv : mod->types_values()) {
                if (tv.opcode() == spv::Op::OpTypePointer &&
                        tv.NumInOperands() >= 2u &&
                        tv.GetInOperand(0u).words.size() == 1u &&
                        tv.GetInOperand(1u).words.size() == 1u &&
                        spv::StorageClass(tv.GetSingleWordInOperand(0u)) ==
                                spv::StorageClass::Function &&
                        tv.GetSingleWordInOperand(1u) == retTypeId &&
                        directAnns.count(tv.result_id()) == 0u &&
                        groupAnns.count(tv.result_id()) == 0u) {
                    hasUndecoratedFnPtr = true;
                    break;
                }
            }
            if (!hasUndecoratedFnPtr) {
                neededIds += 1u;
            }
            neededIds += 2u; // retVarId + loadId
        }

        const uint64_t curBound = static_cast<uint64_t>(mod->id_bound());
        const uint64_t maxBound = static_cast<uint64_t>(ctx->max_id_bound());
        if (curBound > maxBound || neededIds > maxBound - curBound) {
            outError = "CalleeMergeReturnPass: ID bound exhaustion in function %" +
                    std::to_string(fn.result_id()) + " (need " + std::to_string(neededIds) +
                    " IDs, bound=" + std::to_string(curBound) + ", max=" +
                    std::to_string(maxBound) + ")";
            invalidateIfChanged();
            return false;
        }

        for (const auto& [gAnn, addCount] : groupAddCounts) {
            const uint64_t baseWords = 1u + static_cast<uint64_t>(gAnn->NumOperandWords());
            if (baseWords > kMaxSpirvInstWords || addCount > kMaxSpirvInstWords - baseWords) {
                outError = "CalleeMergeReturnPass: OpGroupDecorate exceeds 65535-word limit in "
                        "function %" + std::to_string(fn.result_id());
                invalidateIfChanged();
                return false;
            }
        }

        auto takeId = [ctx, &fn, &outError](uint32_t& out) -> bool {
            out = ctx->TakeNextId();
            if (out == 0u) {
                outError = "CalleeMergeReturnPass: SPIR-V ID bound exhausted in function %" +
                        std::to_string(fn.result_id());
                ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);
                return false;
            }
            return true;
        };

        // Canonicalize unreachable blocks (e.g. OpKill/OpTerminateInvocation/OpUnreachable merge
        // blocks) before splitting so C1/C2/C4 hold structurally, Stage 4 never clones dead return
        // paths, and live OpPhis drop unreachable predecessors. Runs after Stage 2/3 pre-flight so
        // rejected or fallback callees stay completely untouched; consumes 0 new IDs.
        if (cleanupDeadBlocksInFunction(ctx, fn)) {
            outChanged = true;
            std::vector<BasicBlock*> remainingRets;
            for (BasicBlock& bb : fn) {
                if (isReturnOp(bb.terminator()->opcode())) {
                    remainingRets.push_back(&bb);
                }
            }
            if (remainingRets.size() == 1u && remainingRets[0] == fn.tail() &&
                    ctx->GetStructuredCFGAnalysis()->ContainingConstruct(
                            remainingRets[0]->id()) == 0u) {
                continue;
            }
            cfg = ctx->cfg();
            dom = ctx->GetDominatorAnalysis(&fn);
            defUse = ctx->get_def_use_mgr();
            retPreds.clear();
            for (const BasicBlock* rb : reachableRetBlocks) {
                retPreds.emplace(rb->id(), collectUniquePreds(*cfg, *dom, rb->id()).uniquePreds);
            }
            collectAnnotations();
        }

        // Stage 4 (Phase 1): split multi-unique-predecessor return blocks and clone annotations.
        bool splitAny = false;
        std::vector<std::unique_ptr<Instruction>> pendingAnnotations;
        std::vector<std::pair<Instruction*, uint32_t>> pendingGroupAppends;

        for (BasicBlock* rb : reachableRetBlocks) {
            const uint32_t rbId = rb->id();
            const std::vector<uint32_t>& uniquePreds = retPreds[rbId];
            if (uniquePreds.size() <= 1u) {
                continue;
            }
            for (size_t pi = 1u; pi < uniquePreds.size(); ++pi) {
                const uint32_t predId = uniquePreds[pi];
                BasicBlock* predBb = cfg->block(predId);
                uint32_t cloneId = 0u;
                if (!takeId(cloneId)) {
                    return false;
                }
                auto cloneBb = std::make_unique<BasicBlock>(std::make_unique<Instruction>(
                        ctx, spv::Op::OpLabel, 0u, cloneId, Instruction::OperandList{}));

                std::unordered_map<uint32_t, uint32_t> idMap;
                std::vector<std::pair<uint32_t, uint32_t>> clonedIds;
                for (const Instruction& ins : *rb) {
                    if (ins.opcode() == spv::Op::OpPhi) {
                        for (uint32_t k = 0u; k < ins.NumInOperands(); k += 2u) {
                            if (ins.GetSingleWordInOperand(k + 1u) == predId) {
                                idMap[ins.result_id()] = ins.GetSingleWordInOperand(k);
                                break;
                            }
                        }
                        continue;
                    }
                    std::unique_ptr<Instruction> cp(ins.Clone(ctx));
                    if (!cp) {
                        outError = "CalleeMergeReturnPass: failed to clone instruction in "
                                "function %" + std::to_string(fn.result_id());
                        ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);
                        return false;
                    }
                    const uint32_t oldId = cp->result_id();
                    uint32_t newId = 0u;
                    if (oldId != 0u) {
                        if (!takeId(newId)) {
                            return false;
                        }
                        cp->SetResultId(newId);
                    }
                    cp->ForEachInId([&idMap](uint32_t* idp) {
                        auto it = idMap.find(*idp);
                        if (it != idMap.end()) {
                            *idp = it->second;
                        }
                    });
                    if (oldId != 0u) {
                        idMap[oldId] = newId;
                        clonedIds.emplace_back(oldId, newId);
                    }
                    cloneBb->AddInstruction(std::move(cp));
                }

                // Clone annotations for cloned SSA result IDs (never OpLabel).
                for (const auto& [oldId, newId] : clonedIds) {
                    if (auto dit = directAnns.find(oldId); dit != directAnns.end()) {
                        for (const Instruction* ann : dit->second) {
                            std::unique_ptr<Instruction> ac(ann->Clone(ctx));
                            if (!ac) {
                                outError = "CalleeMergeReturnPass: failed to clone decoration in "
                                        "function %" + std::to_string(fn.result_id());
                                ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);
                                return false;
                            }
                            ac->SetInOperand(0u, { newId });
                            if (ac->opcode() == spv::Op::OpDecorateId) {
                                for (uint32_t oi = 2u; oi < ac->NumInOperands(); ++oi) {
                                    Operand& opnd = ac->GetInOperand(oi);
                                    if (spvIsInIdType(opnd.type) && opnd.words.size() == 1u) {
                                        auto mit = idMap.find(opnd.words[0]);
                                        if (mit != idMap.end()) {
                                            opnd.words[0] = mit->second;
                                        }
                                    }
                                }
                            }
                            pendingAnnotations.push_back(std::move(ac));
                        }
                    }
                    if (auto git = groupAnns.find(oldId); git != groupAnns.end()) {
                        for (Instruction* gAnn : git->second) {
                            pendingGroupAppends.emplace_back(gAnn, newId);
                        }
                    }
                }

                predBb->ForEachSuccessorLabel([rbId, cloneId](uint32_t* idp) {
                    if (*idp == rbId) {
                        *idp = cloneId;
                    }
                });
                if (Instruction* merge = predBb->GetMergeInst();
                        merge != nullptr &&
                        merge->opcode() == spv::Op::OpSelectionMerge &&
                        merge->GetSingleWordInOperand(0u) == rbId) {
                    merge->SetInOperand(0u, { cloneId });
                }
                fn.AddBasicBlock(std::move(cloneBb));
                splitAny = true;
            }

            // Narrow OpPhi instructions in rb to the sole retained predecessor uniquePreds[0].
            const uint32_t keepPred = uniquePreds[0];
            for (Instruction& ins : *rb) {
                if (ins.opcode() != spv::Op::OpPhi) {
                    continue;
                }
                uint32_t keepVal = 0u;
                for (uint32_t k = 0u; k < ins.NumInOperands(); k += 2u) {
                    if (ins.GetSingleWordInOperand(k + 1u) == keepPred) {
                        keepVal = ins.GetSingleWordInOperand(k);
                        break;
                    }
                }
                ins.SetInOperands({
                    { SPV_OPERAND_TYPE_ID, { keepVal } },
                    { SPV_OPERAND_TYPE_ID, { keepPred } },
                });
            }
        }

        // Insert cloned annotations directly on Module to avoid DefUseManager / DecorationManager
        // asserts and map-rehash invalidation on newly allocated IDs.
        for (auto& ac : pendingAnnotations) {
            mod->AddAnnotationInst(std::move(ac));
        }
        for (const auto& [gAnn, newId] : pendingGroupAppends) {
            gAnn->AddOperand(Operand(SPV_OPERAND_TYPE_ID, { newId }));
        }
        if (splitAny) {
            ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);
        }

        // Stage 5 (Phase 2): synthesize return variable, selection trampolines, and single exit.
        uint32_t retVarId = 0u;
        if (!isVoid) {
            const uint32_t ptrTyId = ctx->get_type_mgr()->FindPointerToType(
                    retTypeId, spv::StorageClass::Function);
            if (ptrTyId == 0u) {
                outError = "CalleeMergeReturnPass: failed to obtain Function pointer type for %" +
                        std::to_string(retTypeId) + " in function %" +
                        std::to_string(fn.result_id());
                ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);
                return false;
            }
            if (!takeId(retVarId)) {
                return false;
            }
            fn.begin()->begin().InsertBefore(std::make_unique<Instruction>(
                    ctx, spv::Op::OpVariable, ptrTyId, retVarId,
                    Instruction::OperandList{
                        { SPV_OPERAND_TYPE_STORAGE_CLASS,
                          { static_cast<uint32_t>(spv::StorageClass::Function) } },
                    }));
            if (fnHasRelaxedPrecision) {
                addRelaxedPrecisionDecorate(ctx, mod, retVarId);
            }
        }

        std::list<BasicBlock*> postOrder;
        ctx->cfg()->ComputeStructuredOrder(&fn, &*fn.begin(), &postOrder);
        DominatorAnalysis* postDom = ctx->GetDominatorAnalysis(&fn);
        std::vector<BasicBlock*> postRetBlocks;
        for (BasicBlock* bb : postOrder) {
            if (postDom->IsReachable(bb) && isReturnOp(bb->terminator()->opcode())) {
                postRetBlocks.push_back(bb);
            }
        }

        uint32_t finalExitId = 0u;
        if (!takeId(finalExitId)) {
            return false;
        }
        auto exitBb = std::make_unique<BasicBlock>(std::make_unique<Instruction>(
                ctx, spv::Op::OpLabel, 0u, finalExitId, Instruction::OperandList{}));
        if (isVoid) {
            exitBb->AddInstruction(std::make_unique<Instruction>(
                    ctx, spv::Op::OpReturn, 0u, 0u, Instruction::OperandList{}));
        } else {
            uint32_t loadId = 0u;
            if (!takeId(loadId)) {
                return false;
            }
            exitBb->AddInstruction(std::make_unique<Instruction>(
                    ctx, spv::Op::OpLoad, retTypeId, loadId,
                    Instruction::OperandList{
                        { SPV_OPERAND_TYPE_ID, { retVarId } },
                    }));
            if (fnHasRelaxedPrecision) {
                addRelaxedPrecisionDecorate(ctx, mod, loadId);
            }
            exitBb->AddInstruction(std::make_unique<Instruction>(
                    ctx, spv::Op::OpReturnValue, 0u, 0u,
                    Instruction::OperandList{
                        { SPV_OPERAND_TYPE_ID, { loadId } },
                    }));
        }

        std::unordered_map<uint32_t, uint32_t> headerToTrampId;
        for (BasicBlock* bb : postOrder) {
            if (!postDom->IsReachable(bb)) {
                continue;
            }
            const Instruction* merge = bb->GetMergeInst();
            if (merge == nullptr || merge->opcode() != spv::Op::OpSelectionMerge) {
                continue;
            }
            const uint32_t origMergeId = merge->GetSingleWordInOperand(0u);
            for (const BasicBlock* rb : postRetBlocks) {
                if (bb != rb && postDom->Dominates(bb->id(), rb->id()) &&
                        !postDom->Dominates(origMergeId, rb->id())) {
                    uint32_t trampId = 0u;
                    if (!takeId(trampId)) {
                        return false;
                    }
                    headerToTrampId.emplace(bb->id(), trampId);
                    break;
                }
            }
        }

        auto findEnclosingTramp = [postDom, &headerToTrampId, finalExitId](
                const BasicBlock* b) -> uint32_t {
            const BasicBlock* cur = b;
            while (cur != nullptr) {
                const BasicBlock* next = postDom->ImmediateDominator(cur);
                if (next == nullptr || next == cur || next->id() == 0u) {
                    break;
                }
                auto it = headerToTrampId.find(next->id());
                if (it != headerToTrampId.end()) {
                    return it->second;
                }
                cur = next;
            }
            return finalExitId;
        };

        std::vector<std::unique_ptr<BasicBlock>> trampBlocks;
        trampBlocks.reserve(headerToTrampId.size());
        for (BasicBlock* bb : postOrder) {
            auto it = headerToTrampId.find(bb->id());
            if (it == headerToTrampId.end()) {
                continue;
            }
            const uint32_t trampId = it->second;
            const uint32_t nextTarget = findEnclosingTramp(bb);
            bb->GetMergeInst()->SetInOperand(0u, { trampId });
            auto tbb = std::make_unique<BasicBlock>(std::make_unique<Instruction>(
                    ctx, spv::Op::OpLabel, 0u, trampId, Instruction::OperandList{}));
            tbb->AddInstruction(std::make_unique<Instruction>(
                    ctx, spv::Op::OpBranch, 0u, 0u,
                    Instruction::OperandList{
                        { SPV_OPERAND_TYPE_ID, { nextTarget } },
                    }));
            trampBlocks.push_back(std::move(tbb));
        }

        for (BasicBlock* rb : postRetBlocks) {
            Instruction* term = rb->terminator();
            if (!isVoid) {
                const uint32_t valId = term->GetSingleWordInOperand(0u);
                term->InsertBefore(std::make_unique<Instruction>(
                        ctx, spv::Op::OpStore, 0u, 0u,
                        Instruction::OperandList{
                            { SPV_OPERAND_TYPE_ID, { retVarId } },
                            { SPV_OPERAND_TYPE_ID, { valId } },
                        }));
            }
            const uint32_t target = findEnclosingTramp(rb);
            term->SetOpcode(spv::Op::OpBranch);
            term->ReplaceOperands({ { SPV_OPERAND_TYPE_ID, { target } } });
        }

        for (auto it = trampBlocks.rbegin(); it != trampBlocks.rend(); ++it) {
            fn.AddBasicBlock(std::move(*it));
        }
        fn.AddBasicBlock(std::move(exitBb));
        ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);

        // Stage 6: per-callee dead-block cleanup (never touches main()).
        (void)cleanupDeadBlocksInFunction(ctx, fn);
        ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);
        outChanged = true;
    }

    return true;
}

bool runCalleeMergeReturnPass(
        std::vector<uint32_t>& spirv,
        bool& outChanged,
        bool& outHasLoopMultiReturnCallee,
        std::string& outError) {
    outChanged = false;
    outHasLoopMultiReturnCallee = false;
    outError.clear();

    if (spirv.size() < kSpirvHeaderWords) {
        outError = "CalleeMergeReturnPass: empty or truncated SPIR-V binary";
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
        outError = "CalleeMergeReturnPass: failed to parse SPIR-V module";
        if (!diag.empty()) {
            outError += ": " + diag;
        }
        return false;
    }

    bool changed = false;
    bool hasLoopMultiRet = false;
    if (!runCalleeMergeReturnPass(ctx.get(), changed, hasLoopMultiRet, outError)) {
        if (!diag.empty() && outError.find(diag) == std::string::npos) {
            outError += " (" + diag + ")";
        }
        return false;
    }

    if (!changed) {
        outHasLoopMultiReturnCallee = hasLoopMultiRet;
        return true;
    }

    ctx->clear_id_overflow();
    std::vector<uint32_t> outSpv;
    outSpv.reserve(spirv.size());
    ctx->module()->ToBinary(&outSpv, /*skip_nop=*/false);
    if (ctx->id_overflow() || outSpv.size() < kSpirvHeaderWords) {
        outError = "CalleeMergeReturnPass: failed to serialize transformed SPIR-V module";
        if (ctx->id_overflow()) {
            outError += " (ID bound overflow during serialization)";
        }
        if (!diag.empty()) {
            outError += ": " + diag;
        }
        return false;
    }

    spirv.swap(outSpv);
    outChanged = true;
    outHasLoopMultiReturnCallee = hasLoopMultiRet;
    return true;
}

} // namespace filamat::uir
