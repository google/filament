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

#ifndef TNT_FILAMAT_UIR_CALLEE_MERGE_RETURN_PASS_H
#define TNT_FILAMAT_UIR_CALLEE_MERGE_RETURN_PASS_H

#include <cstdint>
#include <string>
#include <vector>

namespace spvtools::opt {
class IRContext;
} // namespace spvtools::opt

namespace filamat::uir {

/**
 * Merges multiple or early (non-tail / in-construct) returns inside non-entry, non-DontInline,
 * acyclic helper functions in-place on a SPIR-V 1.3 Shader IRContext without touching the entry
 * point function (avoiding single-case OpSwitch / do-while(false) wrappers on main()).
 *
 * Always resets outChanged = false, outHasLoopMultiReturnCallee = false, and outError.clear() at
 * entry.
 *
 * Eligibility per function fn:
 * - Skips the single OpEntryPoint function, declaration-only functions, DontInline functions,
 *   functions with zero reachable OpReturn/OpReturnValue blocks (after canonicalizing any
 *   unreachable non-tail OpReturn/OpReturnValue blocks in acyclic callees, or setting
 *   outHasLoopMultiReturnCallee = true if the callee contains OpLoopMerge), and functions with a
 *   single OpReturn/OpReturnValue block sitting at fn.tail() outside any structured construct
 *   (including single-return-at-tail callees that contain loops).
 * - If a candidate callee contains OpLoopMerge, or if its acyclic structured CFG cannot be
 *   widened safely via trampolines without predication (failing C1/C2/C3/C4 pre-flight checks),
 *   leaves that callee untouched, sets outHasLoopMultiReturnCallee = true (signaling the caller
 *   to run CreateMergeReturnPass() fallback before InlineExhaustivePass), and continues
 *   processing remaining callees.
 * - Preserves RelaxedPrecision on synthesized return variables/loads and clones OpDecorate,
 *   OpDecorateId, OpDecorateString, and OpGroupDecorate memberships onto cloned instructions.
 * - Invalidates all IRContext analyses (kAnalysisNone) whenever the module is modified.
 *
 * Returns true on success (outChanged is true iff at least one callee was modified).
 * Returns false with a diagnostic message in outError on invalid input (null ctx/module, missing
 * Shader capability, != 1 entry point, duplicate, out-of-bound, or undefined IDs, malformed CFG,
 * unstructured cycle without OpLoopMerge in non-entry non-DontInline acyclic functions with
 * returns, or—on non-skipped candidate callees—malformed OpPhi/return, non-storable return type,
 * or SPIR-V ID bound exhaustion). Individual callees are never left partially mutated; on
 * mid-module failure of this IRContext* overload, outChanged stays true and analyses are
 * invalidated if an earlier callee was already modified (unlike the binary overload below, which
 * always resets outChanged = false and leaves spirv unmodified on failure).
 */
bool runCalleeMergeReturnPass(
        spvtools::opt::IRContext* ctx,
        bool& outChanged,
        bool& outHasLoopMultiReturnCallee,
        std::string& outError);

/**
 * Binary wrapper around runCalleeMergeReturnPass(IRContext*, ...).
 *
 * Parses spirv as SPV_ENV_UNIVERSAL_1_3 (capturing spirv-tools error diagnostics into outError),
 * executes the pass, and overwrites spirv ONLY when the pass returns true AND outChanged == true.
 * When outChanged == false, spirv is left byte-identical. On failure (returns false), spirv is
 * guaranteed unmodified, outChanged == false, outHasLoopMultiReturnCallee == false, and outError
 * contains a non-empty diagnostic.
 */
bool runCalleeMergeReturnPass(
        std::vector<uint32_t>& spirv,
        bool& outChanged,
        bool& outHasLoopMultiReturnCallee,
        std::string& outError);

} // namespace filamat::uir

#endif // TNT_FILAMAT_UIR_CALLEE_MERGE_RETURN_PASS_H
