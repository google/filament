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

#include "ExternalSamplerCloner.h"

#include <source/operand.h>
#include <source/opt/basic_block.h>
#include <source/opt/function.h>
#include <source/opt/instruction.h>
#include <source/opt/ir_context.h>
#include <source/opt/module.h>
#include <spirv-tools/libspirv.h>
#include <spirv/unified1/spirv.hpp11>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace filamat::uir {
namespace {

using spvtools::opt::BasicBlock;
using spvtools::opt::Function;
using spvtools::opt::Instruction;
using spvtools::opt::IRContext;
using spvtools::opt::Module;
using spvtools::opt::Operand;

constexpr uint32_t kMaxCopyObjectDepth = 64u;

bool hasSingleWordOperand(const Instruction& ins, uint32_t idx) noexcept {
    return idx < ins.NumInOperands() && ins.GetInOperand(idx).words.size() == 1u;
}

std::string formatFnName(
        const std::unordered_map<const Function*, std::string>& preStripFuncNames,
        const Function* fn, uint32_t fnId) {
    auto it = preStripFuncNames.find(fn);
    const bool hasName = (it != preStripFuncNames.end() && !it->second.empty());
    return "%" + std::to_string(fnId) + " ('" + (hasName ? it->second : std::string("<unnamed>")) +
            "')";
}

uint32_t unwrapCopyObject(const std::unordered_map<uint32_t, const Instruction*>& idToInst,
        uint32_t id) noexcept {
    uint32_t cur = id;
    for (uint32_t step = 0u; step < kMaxCopyObjectDepth; ++step) {
        auto it = idToInst.find(cur);
        if (it == idToInst.end() || it->second == nullptr) {
            return cur;
        }
        const Instruction& ins = *it->second;
        if (ins.opcode() != spv::Op::OpCopyObject) {
            return cur;
        }
        if (!hasSingleWordOperand(ins, 0u)) {
            return 0u;
        }
        const uint32_t next = ins.GetSingleWordInOperand(0u);
        if (next == 0u || next == cur) {
            return 0u;
        }
        cur = next;
    }
    return 0u;
}

bool isUcPointerType(const std::unordered_map<uint32_t, const Instruction*>& idToInst,
        uint32_t typeId, uint32_t& outPointeeTypeId) noexcept {
    auto it = idToInst.find(typeId);
    if (it == idToInst.end() || it->second == nullptr) {
        return false;
    }
    const Instruction& ty = *it->second;
    if (ty.opcode() != spv::Op::OpTypePointer || ty.NumInOperands() != 2u ||
            !hasSingleWordOperand(ty, 0u) || !hasSingleWordOperand(ty, 1u)) {
        return false;
    }
    if (spv::StorageClass(ty.GetSingleWordInOperand(0u)) != spv::StorageClass::UniformConstant) {
        return false;
    }
    outPointeeTypeId = ty.GetSingleWordInOperand(1u);
    return true;
}

// Matches live UirReader.cpp (LVF_PARAM_UC_EXT) and UirEncoder.cpp (mapType OpTypeImage):
// requires OpTypeSampledImage(img) or OpTypeImage with 7 single-word operands, 32-bit OpTypeFloat
// sampled type, Dim2D, depth == 0, arrayed == 0, ms == 0, sampled == 1, ImageFormat::Unknown (0).
bool isValidExternalSamplerPointeeType(
        const std::unordered_map<uint32_t, const Instruction*>& idToInst,
        uint32_t pointeeTypeId) noexcept {
    auto pit = idToInst.find(pointeeTypeId);
    if (pit == idToInst.end() || pit->second == nullptr) {
        return false;
    }
    const Instruction* pt = pit->second;
    const Instruction* img = nullptr;
    if (pt->opcode() == spv::Op::OpTypeSampledImage) {
        if (pt->NumInOperands() != 1u || !hasSingleWordOperand(*pt, 0u)) {
            return false;
        }
        auto iit = idToInst.find(pt->GetSingleWordInOperand(0u));
        if (iit == idToInst.end()) {
            return false;
        }
        img = iit->second;
    } else if (pt->opcode() == spv::Op::OpTypeImage) {
        img = pt;
    } else {
        return false;
    }

    if (img == nullptr || img->opcode() != spv::Op::OpTypeImage || img->NumInOperands() != 7u) {
        return false;
    }
    for (uint32_t k = 0u; k < 7u; ++k) {
        if (!hasSingleWordOperand(*img, k)) {
            return false;
        }
    }

    auto sit = idToInst.find(img->GetSingleWordInOperand(0u));
    if (sit == idToInst.end() || sit->second == nullptr) {
        return false;
    }
    const Instruction& sampledTy = *sit->second;
    if (sampledTy.opcode() != spv::Op::OpTypeFloat || sampledTy.NumInOperands() != 1u ||
            !hasSingleWordOperand(sampledTy, 0u) || sampledTy.GetSingleWordInOperand(0u) != 32u) {
        return false;
    }

    const uint32_t dim = img->GetSingleWordInOperand(1u);
    const uint32_t depth = img->GetSingleWordInOperand(2u);
    const uint32_t arrayed = img->GetSingleWordInOperand(3u);
    const uint32_t ms = img->GetSingleWordInOperand(4u);
    const uint32_t sampled = img->GetSingleWordInOperand(5u);
    const uint32_t imgFmt = img->GetSingleWordInOperand(6u);
    return spv::Dim(dim) == spv::Dim::Dim2D &&
            depth == 0u &&
            arrayed == 0u &&
            ms == 0u &&
            sampled == 1u &&
            imgFmt == uint32_t(spv::ImageFormat::Unknown);
}

struct UcArgOrigin {
    uint32_t calleeParamIdx = 0u;
    bool isGlobal = false;
    bool isExternalGlobal = false; // Valid when isGlobal == true.
    uint32_t callerParamIdx = 0u;  // Valid when isGlobal == false.
};

struct CallSiteDesc {
    Function* origCallee = nullptr;
    std::vector<UcArgOrigin> ucArgs; // Only UC pointer parameter slots of origCallee.
};

struct FuncInfo {
    uint32_t paramCount = 0u;
    std::vector<uint8_t> isUcParam;
    std::vector<uint32_t> ucPointeeTypeId;
    std::unordered_map<uint32_t, uint32_t> ucParamIndexById; // Strictly own parameters.
    bool callSitesParsed = false;
    std::vector<CallSiteDesc> callSites; // 1-to-1 with non-sentinel/non-kill OpFunctionCalls.
};

struct SpecGroup {
    std::vector<std::vector<uint8_t>> distinctFlags; // Slot 0 stays in-place on origFn.
    std::map<std::vector<uint8_t>, size_t> flagsToSlot;
    std::vector<Function*> slotFns; // Populated in Phase 2: [0] = origFn, [1..k-1] = clones.
};

} // namespace

bool cloneExternalSamplerCallees(
        IRContext* ctx,
        uint32_t entryFnId,
        uint32_t sentinelFuncId,
        const std::unordered_set<uint32_t>& killHelperFuncIds,
        const std::unordered_set<uint32_t>& externalGlobalIds,
        std::unordered_map<const Function*, std::string>& preStripFuncNames,
        std::set<std::pair<const Function*, uint32_t>>& outExternalSamplerParams,
        bool& outChanged,
        std::string& outError) {
    outExternalSamplerParams.clear();
    outChanged = false;
    outError.clear();

    if (ctx == nullptr || ctx->module() == nullptr) {
        outError = "ExternalSamplerCloner: null IRContext or module";
        return false;
    }

    // Fast-path 1: no external sampler globals in this entry point.
    if (externalGlobalIds.empty()) {
        return true;
    }

    Module* mod = ctx->module();
    std::unordered_map<uint32_t, Function*> fnById;
    for (Function& fn : *mod) {
        const uint32_t fid = fn.result_id();
        if (fid == 0u) {
            outError = "ExternalSamplerCloner: encountered function with result ID 0";
            return false;
        }
        if (!fnById.emplace(fid, &fn).second) {
            outError = "ExternalSamplerCloner: duplicate function result ID %" +
                    std::to_string(fid);
            return false;
        }
    }

    auto entryIt = fnById.find(entryFnId);
    if (entryIt == fnById.end() || entryIt->second->cbegin() == entryIt->second->cend()) {
        outError = "ExternalSamplerCloner: entry function %" + std::to_string(entryFnId) +
                " is missing or declaration-only";
        return false;
    }
    Function* const entryFn = entryIt->second;

    // Build a read-only ID-to-instruction table without constructing DefUseManager.
    std::unordered_map<uint32_t, const Instruction*> idToInst;
    std::unordered_set<uint32_t> moduleUcVarIds;
    auto recordInst = [&](const Instruction* ins) -> bool {
        if (ins == nullptr) {
            return true;
        }
        const uint32_t rid = ins->result_id();
        if (rid == 0u) {
            return true;
        }
        if (!idToInst.emplace(rid, ins).second) {
            outError = "ExternalSamplerCloner: duplicate SPIR-V result ID %" + std::to_string(rid);
            return false;
        }
        return true;
    };

    for (const Instruction& tv : mod->types_values()) {
        if (!recordInst(&tv)) {
            return false;
        }
        if (tv.opcode() == spv::Op::OpVariable && tv.result_id() != 0u &&
                hasSingleWordOperand(tv, 0u) &&
                spv::StorageClass(tv.GetSingleWordInOperand(0u)) ==
                        spv::StorageClass::UniformConstant) {
            moduleUcVarIds.insert(tv.result_id());
        }
    }
    for (const Function& fn : *mod) {
        if (!recordInst(&fn.DefInst())) {
            return false;
        }
        bool paramOk = true;
        fn.ForEachParam([&](const Instruction* param) {
            if (paramOk && !recordInst(param)) {
                paramOk = false;
            }
        }, /*run_on_debug_line_insts=*/false);
        if (!paramOk) {
            return false;
        }
        for (const BasicBlock& bb : fn) {
            if (!recordInst(bb.GetLabelInst())) {
                return false;
            }
            for (const Instruction& ins : bb) {
                if (!recordInst(&ins)) {
                    return false;
                }
            }
        }
    }

    // Fast-path 2: if no non-entry helper has a UniformConstant pointer parameter, nothing to do.
    bool anyCalleeHasUcParam = false;
    for (const Function& fn : *mod) {
        if (&fn == entryFn || fn.cbegin() == fn.cend()) {
            continue;
        }
        const uint32_t fid = fn.result_id();
        if ((sentinelFuncId != 0u && fid == sentinelFuncId) ||
                killHelperFuncIds.count(fid) != 0u) {
            continue;
        }
        fn.ForEachParam([&](const Instruction* param) {
            uint32_t ignoredPointee = 0u;
            if (!anyCalleeHasUcParam && param != nullptr &&
                    isUcPointerType(idToInst, param->type_id(), ignoredPointee)) {
                anyCalleeHasUcParam = true;
            }
        }, /*run_on_debug_line_insts=*/false);
        if (anyCalleeHasUcParam) {
            break;
        }
    }
    if (!anyCalleeHasUcParam) {
        return true;
    }

    // -------------------------------------------------------------------------
    // Phase 1: Deterministic top-down BFS worklist (strictly read-only).
    // -------------------------------------------------------------------------
    std::unordered_map<const Function*, FuncInfo> funcInfos;
    auto getOrParseFuncInfo = [&](Function* fn, FuncInfo*& outInfo) -> bool {
        auto it = funcInfos.find(fn);
        if (it != funcInfos.end()) {
            outInfo = &it->second;
            return true;
        }
        const Instruction& def = fn->DefInst();
        const uint32_t fid = fn->result_id();
        if (def.NumInOperands() < 2u || !hasSingleWordOperand(def, 1u)) {
            outError = "ExternalSamplerCloner: malformed OpFunction header on " +
                    formatFnName(preStripFuncNames, fn, fid);
            return false;
        }
        const uint32_t fnTyId = def.GetSingleWordInOperand(1u);
        auto ftit = idToInst.find(fnTyId);
        if (ftit == idToInst.end() || ftit->second == nullptr ||
                ftit->second->opcode() != spv::Op::OpTypeFunction ||
                ftit->second->NumInOperands() < 1u) {
            outError = "ExternalSamplerCloner: invalid OpTypeFunction %" + std::to_string(fnTyId) +
                    " on " + formatFnName(preStripFuncNames, fn, fid);
            return false;
        }
        const Instruction& fnTy = *ftit->second;

        FuncInfo info;
        bool ok = true;
        fn->ForEachParam([&](const Instruction* param) {
            if (!ok) {
                return;
            }
            const uint32_t pIdx = info.paramCount;
            if (param == nullptr || param->opcode() != spv::Op::OpFunctionParameter ||
                    param->result_id() == 0u) {
                outError = "ExternalSamplerCloner: malformed parameter " + std::to_string(pIdx) +
                        " on " + formatFnName(preStripFuncNames, fn, fid);
                ok = false;
                return;
            }
            const uint32_t tyOpIdx = 1u + pIdx;
            if (tyOpIdx >= fnTy.NumInOperands() || !hasSingleWordOperand(fnTy, tyOpIdx) ||
                    param->type_id() != fnTy.GetSingleWordInOperand(tyOpIdx)) {
                outError = "ExternalSamplerCloner: parameter " + std::to_string(pIdx) +
                        " type mismatches OpTypeFunction on " +
                        formatFnName(preStripFuncNames, fn, fid);
                ok = false;
                return;
            }
            uint32_t pointeeTyId = 0u;
            const bool isUc = isUcPointerType(idToInst, param->type_id(), pointeeTyId);
            info.isUcParam.push_back(isUc ? 1u : 0u);
            info.ucPointeeTypeId.push_back(pointeeTyId);
            if (isUc) {
                info.ucParamIndexById.emplace(param->result_id(), pIdx);
            }
            ++info.paramCount;
        }, /*run_on_debug_line_insts=*/false);
        if (!ok) {
            return false;
        }
        if (fnTy.NumInOperands() != 1u + info.paramCount) {
            outError = "ExternalSamplerCloner: OpTypeFunction parameter count mismatch on " +
                    formatFnName(preStripFuncNames, fn, fid);
            return false;
        }
        auto [insertedIt, _] = funcInfos.emplace(fn, std::move(info));
        outInfo = &insertedIt->second;
        return true;
    };

    FuncInfo* entryInfo = nullptr;
    if (!getOrParseFuncInfo(entryFn, entryInfo)) {
        return false;
    }
    if (entryInfo->paramCount != 0u) {
        outError = "ExternalSamplerCloner: entry function " +
                formatFnName(preStripFuncNames, entryFn, entryFnId) + " must have 0 parameters";
        return false;
    }

    auto ensureCallSitesParsed = [&](Function* callerFn, FuncInfo& callerInfo) -> bool {
        if (callerInfo.callSitesParsed) {
            return true;
        }
        const uint32_t callerId = callerFn->result_id();
        for (const BasicBlock& bb : *callerFn) {
            for (const Instruction& ins : bb) {
                if (ins.opcode() != spv::Op::OpFunctionCall) {
                    continue;
                }
                if (!hasSingleWordOperand(ins, 0u)) {
                    outError = "ExternalSamplerCloner: malformed OpFunctionCall in " +
                            formatFnName(preStripFuncNames, callerFn, callerId);
                    return false;
                }
                const uint32_t calleeId = ins.GetSingleWordInOperand(0u);
                if ((sentinelFuncId != 0u && calleeId == sentinelFuncId) ||
                        killHelperFuncIds.count(calleeId) != 0u) {
                    continue;
                }
                if (calleeId == entryFnId) {
                    outError = "ExternalSamplerCloner: call targets entry function " +
                            formatFnName(preStripFuncNames, entryFn, entryFnId);
                    return false;
                }
                auto cit = fnById.find(calleeId);
                if (cit == fnById.end() || cit->second->cbegin() == cit->second->cend()) {
                    outError = "ExternalSamplerCloner: call to missing or declaration-only "
                            "callee %" + std::to_string(calleeId);
                    return false;
                }
                Function* const calleeFn = cit->second;
                FuncInfo* calleeInfo = nullptr;
                if (!getOrParseFuncInfo(calleeFn, calleeInfo)) {
                    return false;
                }
                if (ins.NumInOperands() - 1u != calleeInfo->paramCount) {
                    outError = "ExternalSamplerCloner: OpFunctionCall argument count mismatch "
                            "for callee " + formatFnName(preStripFuncNames, calleeFn, calleeId);
                    return false;
                }

                CallSiteDesc site;
                site.origCallee = calleeFn;
                for (uint32_t p = 0u; p < calleeInfo->paramCount; ++p) {
                    if (calleeInfo->isUcParam[p] == 0u) {
                        continue;
                    }
                    if (!hasSingleWordOperand(ins, 1u + p)) {
                        outError = "ExternalSamplerCloner: malformed UniformConstant argument " +
                                std::to_string(p) + " in call to " +
                                formatFnName(preStripFuncNames, calleeFn, calleeId);
                        return false;
                    }
                    const uint32_t rawArgId = ins.GetSingleWordInOperand(1u + p);
                    const uint32_t rootId = unwrapCopyObject(idToInst, rawArgId);
                    if (rootId == 0u) {
                        outError = "ExternalSamplerCloner: cyclic or too-deep OpCopyObject on "
                                "UniformConstant argument " + std::to_string(p) + " (%" +
                                std::to_string(rawArgId) + ") in call to " +
                                formatFnName(preStripFuncNames, calleeFn, calleeId);
                        return false;
                    }
                    if (auto pit = callerInfo.ucParamIndexById.find(rootId);
                            pit != callerInfo.ucParamIndexById.end()) {
                        site.ucArgs.push_back(UcArgOrigin{
                                p, /*isGlobal=*/false, /*isExternalGlobal=*/false, pit->second });
                    } else if (moduleUcVarIds.count(rootId) != 0u) {
                        site.ucArgs.push_back(UcArgOrigin{
                                p, /*isGlobal=*/true, externalGlobalIds.count(rootId) != 0u, 0u });
                    } else {
                        outError = "ExternalSamplerCloner: unsupported UniformConstant argument "
                                "origin for parameter " + std::to_string(p) + " (arg %" +
                                std::to_string(rawArgId) + ", root %" + std::to_string(rootId) +
                                ") in call to " +
                                formatFnName(preStripFuncNames, calleeFn, calleeId);
                        return false;
                    }
                }
                callerInfo.callSites.push_back(std::move(site));
            }
        }
        callerInfo.callSitesParsed = true;
        return true;
    };

    std::unordered_map<const Function*, SpecGroup> specGroups;
    std::vector<Function*> discoveredCallees;
    std::deque<std::pair<Function*, size_t>> worklist;
    uint32_t totalClonesNeeded = 0u;

    auto processCaller = [&](Function* callerFn, const std::vector<uint8_t>& callerFlags) -> bool {
        FuncInfo& callerInfo = funcInfos.at(callerFn);
        if (!ensureCallSitesParsed(callerFn, callerInfo)) {
            return false;
        }
        for (const CallSiteDesc& site : callerInfo.callSites) {
            Function* const calleeFn = site.origCallee;
            const FuncInfo& calleeInfo = funcInfos.at(calleeFn);
            std::vector<uint8_t> calleeFlags(calleeInfo.paramCount, 0u);
            for (const UcArgOrigin& arg : site.ucArgs) {
                const bool isExt = arg.isGlobal
                        ? arg.isExternalGlobal
                        : (callerFlags[arg.callerParamIdx] != 0u);
                if (isExt) {
                    if (!isValidExternalSamplerPointeeType(
                            idToInst, calleeInfo.ucPointeeTypeId[arg.calleeParamIdx])) {
                        outError = "ExternalSamplerCloner: external sampler argument passed to "
                                "incompatible UniformConstant parameter " +
                                std::to_string(arg.calleeParamIdx) + " of " +
                                formatFnName(preStripFuncNames, calleeFn, calleeFn->result_id());
                        return false;
                    }
                    calleeFlags[arg.calleeParamIdx] = 1u;
                }
            }

            auto [git, firstTime] = specGroups.try_emplace(calleeFn);
            if (firstTime) {
                discoveredCallees.push_back(calleeFn);
            }
            SpecGroup& group = git->second;
            const size_t candSlot = group.distinctFlags.size();
            auto [fit, inserted] = group.flagsToSlot.emplace(calleeFlags, candSlot);
            if (inserted) {
                if (candSlot > 0u) {
                    if (totalClonesNeeded >= kMaxExternalSamplerClonesPerEntry) {
                        outError = "ExternalSamplerCloner: external sampler specialization clone "
                                "limit (" + std::to_string(kMaxExternalSamplerClonesPerEntry) +
                                ") exceeded";
                        return false;
                    }
                    ++totalClonesNeeded;
                }
                group.distinctFlags.push_back(std::move(calleeFlags));
                worklist.emplace_back(calleeFn, candSlot);
            }
        }
        return true;
    };

    const std::vector<uint8_t> emptyFlags;
    if (!processCaller(entryFn, emptyFlags)) {
        return false;
    }
    while (!worklist.empty()) {
        const auto [callerFn, slot] = worklist.front();
        worklist.pop_front();
        // Copy flags vector: processCaller may append to distinctFlags on other functions.
        const std::vector<uint8_t> callerFlags = specGroups.at(callerFn).distinctFlags[slot];
        if (!processCaller(callerFn, callerFlags)) {
            return false;
        }
    }

    // Zero-clone exit: tag any single-specialization external params in-place with
    // outChanged = false.
    if (totalClonesNeeded == 0u) {
        for (Function* origFn : discoveredCallees) {
            const std::vector<uint8_t>& flags0 = specGroups.at(origFn).distinctFlags[0];
            for (uint32_t p = 0u; p < flags0.size(); ++p) {
                if (flags0[p] != 0u) {
                    outExternalSamplerParams.emplace(origFn, p);
                }
            }
        }
        return true;
    }

    // -------------------------------------------------------------------------
    // Phase 2: Stage all clones & annotations from untouched origFns, then commit.
    // -------------------------------------------------------------------------
    for (Function* origFn : discoveredCallees) {
        const SpecGroup& group = specGroups.at(origFn);
        if (group.distinctFlags.size() > 1u &&
                (origFn->EndInst() == nullptr || origFn->cbegin() == origFn->cend())) {
            outError = "ExternalSamplerCloner: cannot clone malformed function " +
                    formatFnName(preStripFuncNames, origFn, origFn->result_id());
            return false;
        }
    }

    // Snapshot annotations BEFORE any mod->AddAnnotationInst call.
    std::unordered_map<uint32_t, std::vector<const Instruction*>> directAnns;
    std::unordered_set<uint32_t> groupAnnotatedIds;
    for (const Instruction& ann : mod->annotations()) {
        const spv::Op aop = ann.opcode();
        if (aop == spv::Op::OpDecorate || aop == spv::Op::OpDecorateId ||
                aop == spv::Op::OpDecorateString) {
            if (ann.NumInOperands() >= 2u && hasSingleWordOperand(ann, 0u)) {
                directAnns[ann.GetSingleWordInOperand(0u)].push_back(&ann);
            }
        } else if (aop == spv::Op::OpGroupDecorate) {
            for (uint32_t oi = 1u; oi < ann.NumInOperands(); ++oi) {
                if (hasSingleWordOperand(ann, oi)) {
                    groupAnnotatedIds.insert(ann.GetSingleWordInOperand(oi));
                }
            }
        }
    }

    // Invalidate analyses BEFORE the first origFn->Clone(ctx) so BasicBlock::Clone does not
    // record transient clone Instruction* pointers in instr_to_block_ if Phase 2 aborts early.
    ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);

    std::vector<std::unique_ptr<Function>> pendingClones;
    std::vector<std::unique_ptr<Instruction>> pendingAnnotations;
    pendingClones.reserve(totalClonesNeeded);

    for (Function* origFn : discoveredCallees) {
        SpecGroup& group = specGroups.at(origFn);
        group.slotFns.assign(group.distinctFlags.size(), nullptr);
        group.slotFns[0] = origFn;

        for (size_t slot = 1u; slot < group.distinctFlags.size(); ++slot) {
            std::unique_ptr<Function> clone(origFn->Clone(ctx));
            if (!clone || ctx->id_overflow()) {
                outExternalSamplerParams.clear();
                outError = "ExternalSamplerCloner: failed to clone function " +
                        formatFnName(preStripFuncNames, origFn, origFn->result_id()) +
                        " (SPIR-V ID overflow)";
                return false;
            }

            // Pass 2a: allocate fresh result IDs for every instruction inside the clone.
            std::unordered_map<uint32_t, uint32_t> idMap;
            std::vector<std::pair<uint32_t, uint32_t>> clonedIds;
            bool allocOk = true;
            clone->WhileEachInst([&](Instruction* inst) -> bool {
                const uint32_t oldId = inst->result_id();
                if (oldId == 0u) {
                    return true;
                }
                const uint32_t newId = ctx->TakeNextId();
                if (newId == 0u || ctx->id_overflow()) {
                    allocOk = false;
                    return false;
                }
                inst->SetResultId(newId);
                idMap.emplace(oldId, newId);
                clonedIds.emplace_back(oldId, newId);
                return true;
            }, /*run_on_debug_line_insts=*/true, /*run_on_non_semantic_insts=*/true);
            if (!allocOk) {
                outExternalSamplerParams.clear();
                outError = "ExternalSamplerCloner: SPIR-V ID overflow while cloning function " +
                        formatFnName(preStripFuncNames, origFn, origFn->result_id());
                return false;
            }

            // Pass 2b: remap all intra-function input IDs (leaving types/globals/control mask).
            clone->ForEachInst([&idMap](Instruction* inst) {
                inst->ForEachInId([&idMap](uint32_t* idp) {
                    auto it = idMap.find(*idp);
                    if (it != idMap.end()) {
                        *idp = it->second;
                    }
                });
            }, /*run_on_debug_line_insts=*/true, /*run_on_non_semantic_insts=*/true);

            // Pass 2c: stage cloned decorations for every remapped ID.
            for (const auto& [oldId, newId] : clonedIds) {
                if (groupAnnotatedIds.count(oldId) != 0u) {
                    outExternalSamplerParams.clear();
                    outError = "ExternalSamplerCloner: unflattened OpGroupDecorate targets "
                            "cloned ID %" + std::to_string(oldId);
                    return false;
                }
                auto dit = directAnns.find(oldId);
                if (dit == directAnns.end()) {
                    continue;
                }
                for (const Instruction* ann : dit->second) {
                    std::unique_ptr<Instruction> ac(ann->Clone(ctx));
                    if (!ac || ctx->id_overflow()) {
                        outExternalSamplerParams.clear();
                        outError = "ExternalSamplerCloner: failed to clone decoration for ID %" +
                                std::to_string(oldId) + " (SPIR-V ID overflow)";
                        return false;
                    }
                    ac->SetInOperand(0u, { newId });
                    if (ac->opcode() == spv::Op::OpDecorateId) {
                        for (uint32_t oi = 2u; oi < ac->NumInOperands(); ++oi) {
                            Operand& opnd = ac->GetInOperand(oi);
                            if (spvIsInIdType(opnd.type) && opnd.words.size() == 1u) {
                                auto it = idMap.find(opnd.words[0]);
                                if (it != idMap.end()) {
                                    opnd.words[0] = it->second;
                                }
                            }
                        }
                    }
                    pendingAnnotations.push_back(std::move(ac));
                }
            }

            group.slotFns[slot] = clone.get();
            pendingClones.push_back(std::move(clone));
        }
    }

    // Infallible commit phase (no early returns from this point on).
    for (std::unique_ptr<Function>& clone : pendingClones) {
        ctx->AddFunction(std::move(clone));
    }
    for (std::unique_ptr<Instruction>& ac : pendingAnnotations) {
        mod->AddAnnotationInst(std::move(ac));
    }

    // Propagate preStripFuncNames safely across map rehash and heap-allocator ABA pointer reuse.
    for (Function* origFn : discoveredCallees) {
        const SpecGroup& group = specGroups.at(origFn);
        if (group.slotFns.size() <= 1u) {
            continue;
        }
        auto nit = preStripFuncNames.find(origFn);
        const bool hasName = (nit != preStripFuncNames.end() && !nit->second.empty());
        const std::string nameCopy = hasName ? nit->second : std::string();
        for (size_t slot = 1u; slot < group.slotFns.size(); ++slot) {
            if (hasName) {
                preStripFuncNames[group.slotFns[slot]] = nameCopy;
            } else {
                preStripFuncNames.erase(group.slotFns[slot]);
            }
        }
    }

    // Rewrite OpFunctionCall targets using Phase 1's cached CallSiteDesc entries in 1:1 lockstep.
    auto rewriteCalls = [&](Function* instFn, const FuncInfo& origInfo,
            const std::vector<uint8_t>& callerFlags) {
        size_t siteIdx = 0u;
        for (BasicBlock& bb : *instFn) {
            for (Instruction& ins : bb) {
                if (ins.opcode() != spv::Op::OpFunctionCall) {
                    continue;
                }
                const uint32_t curCalleeId = ins.GetSingleWordInOperand(0u);
                if ((sentinelFuncId != 0u && curCalleeId == sentinelFuncId) ||
                        killHelperFuncIds.count(curCalleeId) != 0u) {
                    continue;
                }
                const CallSiteDesc& site = origInfo.callSites[siteIdx++];
                const FuncInfo& calleeInfo = funcInfos.at(site.origCallee);
                std::vector<uint8_t> targetFlags(calleeInfo.paramCount, 0u);
                for (const UcArgOrigin& arg : site.ucArgs) {
                    const bool isExt = arg.isGlobal
                            ? arg.isExternalGlobal
                            : (callerFlags[arg.callerParamIdx] != 0u);
                    if (isExt) {
                        targetFlags[arg.calleeParamIdx] = 1u;
                    }
                }
                const SpecGroup& targetGroup = specGroups.at(site.origCallee);
                const size_t targetSlot = targetGroup.flagsToSlot.at(targetFlags);
                const uint32_t targetId = targetGroup.slotFns[targetSlot]->result_id();
                if (curCalleeId != targetId) {
                    ins.SetInOperand(0u, { targetId });
                }
            }
        }
    };

    rewriteCalls(entryFn, *entryInfo, emptyFlags);
    for (Function* origFn : discoveredCallees) {
        const FuncInfo& origInfo = funcInfos.at(origFn);
        const SpecGroup& group = specGroups.at(origFn);
        for (size_t slot = 0u; slot < group.slotFns.size(); ++slot) {
            rewriteCalls(group.slotFns[slot], origInfo, group.distinctFlags[slot]);
        }
    }

    for (Function* origFn : discoveredCallees) {
        const SpecGroup& group = specGroups.at(origFn);
        for (size_t slot = 0u; slot < group.distinctFlags.size(); ++slot) {
            const std::vector<uint8_t>& flags = group.distinctFlags[slot];
            for (uint32_t p = 0u; p < flags.size(); ++p) {
                if (flags[p] != 0u) {
                    outExternalSamplerParams.emplace(group.slotFns[slot], p);
                }
            }
        }
    }

    ctx->InvalidateAnalysesExceptFor(IRContext::kAnalysisNone);
    outChanged = true;
    return true;
}

} // namespace filamat::uir
