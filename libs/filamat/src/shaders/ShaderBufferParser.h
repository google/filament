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

#ifndef TNT_FILAMAT_SHADER_BUFFER_PARSER_H
#define TNT_FILAMAT_SHADER_BUFFER_PARSER_H

#include <filamat/MaterialBuilder.h>

#include <backend/DriverEnums.h>

#include <utils/CString.h>
#include <utils/Slice.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace filamat {

struct ShaderBufferDeclaration {
    utils::CString name;
    filament::backend::ShaderStageFlags stages = filament::backend::ShaderStageFlags::NONE;
    filament::backend::ShaderStageFlags foundStages = filament::backend::ShaderStageFlags::NONE;
    std::string normalizedBody;
    std::string missingPrecision;
    uint8_t qualifiers = 0;
};

// Rewrites top-level GLSL `buffer <Name> { ... }` declarations inside shader stage blocks to attach
// the generated descriptor set/binding/std430 layout macro (`FILAMENT_BUFFER_LAYOUT_<Name>`) and
// `<Name>_ssbo` block name. Returns std::nullopt if no buffer declarations are rewritten.
std::optional<std::string> rewriteShaderBufferDeclarations(
        std::string_view src,
        utils::Slice<const std::string_view> declaredBufferNames,
        MaterialBuilder::PreprocessorDefineList const* defines = nullptr);

// Scans a shader stage block for GLSL storage buffer declarations, validating them against
// `inOutBuffers` (stage ownership, duplicates, cross-stage equivalence, explicit precision, and
// allowed layout qualifiers) and recording discovered stage metadata.
bool extractShaderBuffers(std::string_view src,
        filament::backend::ShaderStageFlags stage,
        MaterialBuilder::PreprocessorDefineList const& defines,
        std::vector<ShaderBufferDeclaration>& inOutBuffers) noexcept;

} // namespace filamat

#endif // TNT_FILAMAT_SHADER_BUFFER_PARSER_H
