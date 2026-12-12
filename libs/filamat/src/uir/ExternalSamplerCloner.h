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

#ifndef TNT_FILAMAT_UIR_EXTERNAL_SAMPLER_CLONER_H
#define TNT_FILAMAT_UIR_EXTERNAL_SAMPLER_CLONER_H

#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace spvtools::opt {
class Function;
class IRContext;
} // namespace spvtools::opt

namespace filamat::uir {

// Maximum number of cloned helper function specializations created per entry point in Stage C.
inline constexpr uint32_t kMaxExternalSamplerClonesPerEntry = 256u;

// Stage C external-only sampler parameter specialization (Option S1).
// Resets outExternalSamplerParams, outChanged = false, and outError on entry.
// - Single specialization with all-zero flags: untouched (0 clones, outChanged = false).
// - Single specialization with external sampler arg(s): tagged in-place in
//   outExternalSamplerParams as (fn, 0-based paramIdx) (0 clones, outChanged = false).
// - Multiple distinct external-flag vectors for a callee: keeps slot 0 in-place on origFn and
//   clones slots 1..k-1 from untouched origFn (capped at kMaxExternalSamplerClonesPerEntry
//   total clones before any IR mutation), propagates preStripFuncNames, rewrites OpFunctionCall
//   targets, invalidates all IRContext analyses (kAnalysisNone), and sets outChanged = true.
// - On failure: clears outExternalSamplerParams, leaves outChanged = false (existing functions,
//   calls, and annotations are untouched), populates outError, and returns false.
bool cloneExternalSamplerCallees(
        spvtools::opt::IRContext* ctx,
        uint32_t entryFnId,
        uint32_t sentinelFuncId,
        const std::unordered_set<uint32_t>& killHelperFuncIds,
        const std::unordered_set<uint32_t>& externalGlobalIds,
        std::unordered_map<const spvtools::opt::Function*, std::string>& preStripFuncNames,
        std::set<std::pair<const spvtools::opt::Function*, uint32_t>>& outExternalSamplerParams,
        bool& outChanged,
        std::string& outError);

} // namespace filamat::uir

#endif // TNT_FILAMAT_UIR_EXTERNAL_SAMPLER_CLONER_H
