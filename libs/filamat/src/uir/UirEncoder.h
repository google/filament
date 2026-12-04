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

#ifndef TNT_FILAMAT_UIR_UIR_ENCODER_H
#define TNT_FILAMAT_UIR_UIR_ENCODER_H

#include "DualPrecisionPass.h"

#include <private/filament/SamplerInterfaceBlock.h>
#include <private/filament/Variant.h>

#include <filamat/MaterialBuilder.h>

#include <backend/DriverEnums.h>

#include <filair/Format.h>

#include <utils/CString.h>
#include <utils/FixedCapacityVector.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace filamat {
struct MaterialInfo;
} // namespace filamat

namespace filamat::uir {

// Type-identical to filamat::Descriptor{Info,SetInfo,Sets} in GLSLPostProcessor without pulling
// glslang or SPIRV-Tools optimizer headers into this header. Verified via static_assert in
// UirEncoder.cpp.
using DescriptorInfo = std::tuple<
        utils::CString,
        filament::backend::DescriptorSetLayoutDescriptor,
        std::optional<filament::SamplerInterfaceBlock::SamplerInfo>>;
using DescriptorSetInfo = utils::FixedCapacityVector<DescriptorInfo>;
using DescriptorSets = std::array<DescriptorSetInfo, filament::backend::MAX_DESCRIPTOR_SET_COUNT>;

struct InputEntry {
    filament::backend::ShaderModel model = filament::backend::ShaderModel::MOBILE;
    filament::Variant variant{};
    filament::backend::ShaderStage stage = filament::backend::ShaderStage::VERTEX;
    std::vector<uint32_t> spirv; // Raw post-glslang SPIR-V 1.3 (OpName/OpMemberName intact).
    // ClipDistance contract: GLSLPostProcessor::compileToRawSpirv() runs filamat::fixupClipDistance
    // once when usesClipDistance is true. UirEncoder applies a zero-overhead idempotency guard
    // before StripDebugInfoPass so direct callers passing raw un-fixed SPIR-V are also handled
    // without double-running disassembly/assembly.
    bool usesClipDistance = false;
    // Snapshot from filamat::msl::collectDescriptorSets(); leave default-empty when
    // EncodeOptions::emitMetalSideband is false.
    DescriptorSets metalDescriptors{};
};

struct EncodeOptions {
    uint16_t targetApiMask = 0u; // Bitmask of filair::ApiMask bits (0..3).
    MaterialBuilder::Optimization optimization = MaterialBuilder::Optimization::PERFORMANCE;
    bool emitMetalSideband = false; // Emit MAT_UIRS iff TargetApi::METAL is requested.
    bool verifyRoundTrip = true;    // Run UirPackageView::parse() + stream verification.
    // Element limit passed verbatim to spvtools::opt::ScalarReplacementPass
    // (0 = unlimited, NOT disabled).
    uint32_t scalarReplacementLimit = 100u;
};

struct EncodeStats {
    uint32_t totalInputEntries = 0u;
    uint32_t uniqueFunctions = 0u;
    uint32_t totalBlocksBeforeDedup = 0u;
    uint32_t uniqueBlocksAfterDedup = 0u;
    uint32_t totalWidthCasts = 0u;
    uint32_t totalFoldedSingleUseExprs = 0u;
    uint32_t totalLetBindings = 0u;
    uint32_t secBytes[filair::SEC_COUNT] = {};
    uint32_t mslSidebandBytes = 0u;
};

struct EncodedUirPackage {
    std::vector<uint8_t> uirBytes;      // Raw MAT_UIR  payload (unpadded; 8B padded by EIFF).
    std::vector<uint8_t> sidebandBytes; // Raw MAT_UIRS payload (empty when !emitMetalSideband).
    // Saturating sum of per-entry Stage B DualPrecisionStats (note: includes the surviving highp
    // body of filament_uirClipSpaceFixup on vertex entries; contributes 0 half ops).
    DualPrecisionStats stageBStats{};
    EncodeStats stats{};
};

// Runs Stage A -> Stage B -> Stage C -> Stage D (+ optional round-trip self-check) across all
// entries of a material, targeting filair irVersion = 1 (single- or multi-function).
// Rejects empty `entries` and duplicate (model, variant, stage) keys. Resets `out` and `outError`
// on entry. On failure, resets `out`, writes a diagnostic naming the offending entry (model,
// variant, stage), SPIR-V opcode, and ID into `outError`, and returns false without asserting or
// aborting.
bool encodeMaterialToUir(
        const MaterialInfo& info,
        const std::vector<InputEntry>& entries,
        const EncodeOptions& opts,
        EncodedUirPackage& out,
        std::string& outError);

} // namespace filamat::uir

#endif // TNT_FILAMAT_UIR_UIR_ENCODER_H
