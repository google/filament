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

#include "SharedIdDictionary.h"

#include "../shaders/CodeGenerator.h"
#include "../shaders/SibGenerator.h"
#include "../shaders/UibGenerator.h"

#include <private/filament/BufferInterfaceBlock.h>
#include <private/filament/DescriptorSets.h>
#include <private/filament/EngineEnums.h>
#include <private/filament/SamplerInterfaceBlock.h>
#include <private/filament/Variant.h>

#include <filair/EncoderHelpers.h>
#include <filair/Format.h>

#include <utils/BitmaskEnum.h>
#include <utils/CString.h>
#include <utils/debug.h>

#include <spirv/unified1/spirv.hpp11>

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace filamat::uir {
namespace {

std::string toBlockName(std::string_view name) {
    std::string blockName{ name };
    if (!blockName.empty()) {
        blockName.front() = static_cast<char>(
                std::toupper(static_cast<unsigned char>(blockName.front())));
    }
    return blockName;
}

struct SamplerSlotInfo {
    uint8_t set = 0;
    uint8_t binding = 0;
    bool hasDepth = false;
    bool hasNonDepth = false;
};

struct DictionaryOwner {
    std::vector<std::string> ownedStructNames;
    std::vector<const char*> structNamePtrs;
    std::vector<filair::SharedIdDictionary::Resource> resources;
    filair::SharedIdDictionary dict{};

    DictionaryOwner(const DictionaryOwner&) = delete;
    DictionaryOwner& operator=(const DictionaryOwner&) = delete;
    DictionaryOwner(DictionaryOwner&&) = delete;
    DictionaryOwner& operator=(DictionaryOwner&&) = delete;

    DictionaryOwner() {
        using filament::BufferInterfaceBlock;
        using filament::DescriptorSetBindingPoints;
        using filament::SamplerInterfaceBlock;
        using filament::SibGenerator;
        using filament::UibGenerator;
        using Dict = filair::SharedIdDictionary;

        static_assert(filair::kSharedTypeSlotPerVertex == 0u,
                "kSharedTypeSlotPerVertex must be slot 0");
        static_assert(filair::SGLOB_FIRST_RESOURCE < filair::kSharedGlobalCount,
                "Invalid shared global resource slot range");
        static_assert(filair::kSharedGlobalCount <= 0xFFu,
                "Shared global slots must fit in uint8_t");

        constexpr size_t uboCount = utils::Enum::count<UibGenerator::Ubo>();

        // 1. Nested Type::STRUCT element structs first (topological order: child before parent).
        for (size_t i = 0; i < uboCount; ++i) {
            const auto ubo = static_cast<UibGenerator::Ubo>(i);
            if (ubo == UibGenerator::Ubo::MaterialParams) {
                continue;
            }
            const BufferInterfaceBlock& uib = UibGenerator::get(ubo);
            const std::string blockName = toBlockName(uib.getName());
            const auto& fields = uib.getFieldInfoList();
            for (size_t fieldIdx = 0; fieldIdx < fields.size(); ++fieldIdx) {
                if (fields[fieldIdx].type == BufferInterfaceBlock::Type::STRUCT) {
                    ownedStructNames.push_back(blockName + "_S" + std::to_string(fieldIdx));
                }
            }
        }

        // 2. Top-level UBO block names (matching CodeGenerator::generateBufferInterfaceBlock).
        for (size_t i = 0; i < uboCount; ++i) {
            const auto ubo = static_cast<UibGenerator::Ubo>(i);
            if (ubo == UibGenerator::Ubo::MaterialParams) {
                const UibGenerator::Binding binding = UibGenerator::getBinding(ubo);
                const utils::CString name = filament::descriptor_sets::getDescriptorName(
                        static_cast<DescriptorSetBindingPoints>(binding.set), binding.binding);
                ownedStructNames.push_back(toBlockName({ name.data(), name.size() }));
            } else {
                ownedStructNames.push_back(toBlockName(UibGenerator::get(ubo).getName()));
            }
        }

        // 3. Push-constant block struct name.
        ownedStructNames.emplace_back(CodeGenerator::PUSH_CONSTANT_STRUCT_NAME);

        // Populate pointer table only after ownedStructNames is finalized (no reallocation).
        structNamePtrs.reserve(ownedStructNames.size() + 1u);
        structNamePtrs.push_back(nullptr); // slot 0 = kSharedTypeSlotPerVertex
        for (const std::string& name : ownedStructNames) {
            structNamePtrs.push_back(name.c_str());
        }
        assert_invariant(structNamePtrs.size() <= filair::kSharedTypeCount);

#if !defined(NDEBUG)
        for (size_t i = 0; i < structNamePtrs.size(); ++i) {
            if (structNamePtrs[i] == nullptr) {
                continue;
            }
            const std::string_view lhs{ structNamePtrs[i] };
            for (size_t j = i + 1u; j < structNamePtrs.size(); ++j) {
                if (structNamePtrs[j] != nullptr) {
                    assert_invariant(lhs != std::string_view{ structNamePtrs[j] });
                }
            }
        }
#endif

        auto pushResource = [this](uint8_t storageClass, uint8_t set, uint8_t binding,
                Dict::Depth depth) {
            const uint32_t slot = static_cast<uint32_t>(filair::SGLOB_FIRST_RESOURCE) +
                    static_cast<uint32_t>(resources.size());
            assert_invariant(slot < filair::kSharedGlobalCount);
            assert_invariant(set == Dict::kAny || set <= 0x0Fu);
            resources.push_back({
                storageClass,
                set,
                binding,
                static_cast<uint8_t>(depth),
                static_cast<uint8_t>(slot),
            });
        };

        // 1. Push constants (at most one global in PushConstant storage class).
        pushResource(static_cast<uint8_t>(spv::StorageClass::PushConstant),
                Dict::kAny, Dict::kAny, Dict::DEPTH_ANY);

        // 2. Engine UBOs.
        for (size_t i = 0; i < uboCount; ++i) {
            const auto ubo = static_cast<UibGenerator::Ubo>(i);
            const UibGenerator::Binding binding = UibGenerator::getBinding(ubo);
            assert_invariant(binding.set != Dict::kAny);
            assert_invariant(binding.binding != Dict::kAny);
            pushResource(static_cast<uint8_t>(spv::StorageClass::Uniform),
                    binding.set, binding.binding, Dict::DEPTH_ANY);
        }

        // 3. Engine samplers across all per-view SIB variants and per-renderable SIB.
        std::vector<SamplerSlotInfo> samplers;
        auto recordSib = [&samplers](uint8_t set, const SamplerInterfaceBlock& sib) {
            for (const auto& sampler : sib.getSamplerInfoList()) {
                assert_invariant(sampler.binding != Dict::kAny);
                const bool isDepth = (sampler.format == SamplerInterfaceBlock::Format::SHADOW);
                bool found = false;
                for (SamplerSlotInfo& entry : samplers) {
                    if (entry.set == set && entry.binding == sampler.binding) {
                        entry.hasDepth = entry.hasDepth || isDepth;
                        entry.hasNonDepth = entry.hasNonDepth || !isDepth;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    samplers.push_back({ set, sampler.binding, isDepth, !isDepth });
                }
            }
        };

        // Qualify filament::Variant; MaterialBuilder.h forward-declares filamat::Variant.
        const uint8_t perViewSet = static_cast<uint8_t>(+DescriptorSetBindingPoints::PER_VIEW);
        const filament::Variant perViewVariants[] = {
            filament::Variant{},
            filament::Variant(filament::Variant::S2D),
            filament::Variant(filament::Variant::SPECIAL_SSR_VARIANT),
        };
        for (const filament::Variant v : perViewVariants) {
            recordSib(perViewSet, SibGenerator::getPerViewSib(v));
        }
        const uint8_t perRenderableSet =
                static_cast<uint8_t>(+DescriptorSetBindingPoints::PER_RENDERABLE);
        recordSib(perRenderableSet, SibGenerator::getPerRenderableSib(filament::Variant{}));

        const uint8_t uniformConstantSc =
                static_cast<uint8_t>(spv::StorageClass::UniformConstant);
        for (const SamplerSlotInfo& entry : samplers) {
            if (entry.hasDepth && entry.hasNonDepth) {
                pushResource(uniformConstantSc, entry.set, entry.binding, Dict::DEPTH_ONLY);
                pushResource(uniformConstantSc, entry.set, entry.binding, Dict::NON_DEPTH_ONLY);
            } else {
                pushResource(uniformConstantSc, entry.set, entry.binding, Dict::DEPTH_ANY);
            }
        }

        assert_invariant(resources.size() <=
                static_cast<size_t>(filair::kSharedGlobalCount - filair::SGLOB_FIRST_RESOURCE));

#if !defined(NDEBUG)
        for (size_t i = 0; i < resources.size(); ++i) {
            const Dict::Resource& lhs = resources[i];
            for (size_t j = i + 1u; j < resources.size(); ++j) {
                const Dict::Resource& rhs = resources[j];
                const bool sameKey = lhs.storageClass == rhs.storageClass &&
                        lhs.set == rhs.set &&
                        lhs.binding == rhs.binding &&
                        lhs.depth == rhs.depth;
                assert_invariant(!sameKey);
            }
        }
#endif

        // Leave counts unclamped so any future capacity overflow stays observable in Release tests.
        dict.structNames = structNamePtrs.data();
        dict.structCount = static_cast<uint32_t>(structNamePtrs.size());
        dict.resources = resources.data();
        dict.resourceCount = static_cast<uint32_t>(resources.size());
    }
};

} // namespace

const filair::SharedIdDictionary& getFilamentSharedIdDictionary() noexcept {
    static const DictionaryOwner sOwner;
    return sOwner.dict;
}

} // namespace filamat::uir
