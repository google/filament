/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "vulkan/utils/Spirv.h"

#include <utils/compiler.h>
#include <utils/FixedCapacityVector.h>

#include <spirv/unified1/spirv.hpp>

#include <array>
#include <cstring>
#include <utility>
#include <vector>

namespace filament::backend::fvkutils {

namespace {

// This function transforms an OpSpecConstant instruction into just a OpConstant instruction.
// Additionally, it will adjust the value of the constant as given by the program.
void getTransformedConstantInst(Program::SpecializationConstant const& value, uint32_t* inst) {

    // The first word is the size of the instruction and the instruction type.
    // The second word is the type of the instruction.
    // The third word is the "result id" (i.e. the variable to store into).
    // The fourth word (only for floats and ints) is the literal representing the value.
    // We only want to change the first and fourth words.
    constexpr size_t const OP = 0;
    constexpr size_t const VALUE = 3;

    if (std::holds_alternative<bool>(value)) {
        inst[OP] = (3 << 16)
                | (std::get<bool>(value) ? spv::Op::OpConstantTrue : spv::Op::OpConstantFalse);
    } else if (std::holds_alternative<float>(value)) {
        float const fval = std::get<float>(value);
        inst[OP] = (4 << 16) | spv::Op::OpConstant;
        inst[VALUE] = *reinterpret_cast<uint32_t const*>(&fval);
    } else {
        int const ival = std::get<int>(value);
        inst[OP] = (4 << 16) | spv::Op::OpConstant;
        inst[VALUE] = *reinterpret_cast<uint32_t const*>(&ival);
    }
}

class SpecIdMap {
public:
    static constexpr size_t INLINE_CAPACITY = 32;

    void set(uint32_t varId, uint32_t specId) {
        for (size_t i = 0; i < mInlineCount; ++i) {
            if (mInlineEntries[i].first == varId) {
                mInlineEntries[i].second = specId;
                return;
            }
        }
        for (auto& entry : mOverflowEntries) {
            if (entry.first == varId) {
                entry.second = specId;
                return;
            }
        }
        if (mInlineCount < INLINE_CAPACITY) {
            mInlineEntries[mInlineCount++] = { varId, specId };
        } else {
            mOverflowEntries.emplace_back(varId, specId);
        }
    }

    bool find(uint32_t varId, uint32_t& outSpecId) const noexcept {
        for (size_t i = 0; i < mInlineCount; ++i) {
            if (mInlineEntries[i].first == varId) {
                outSpecId = mInlineEntries[i].second;
                return true;
            }
        }
        for (auto const& entry : mOverflowEntries) {
            if (entry.first == varId) {
                outSpecId = entry.second;
                return true;
            }
        }
        return false;
    }

private:
    std::array<std::pair<uint32_t, uint32_t>, INLINE_CAPACITY> mInlineEntries;
    size_t mInlineCount = 0;
    std::vector<std::pair<uint32_t, uint32_t>> mOverflowEntries;
};

} // anonymous namespace

void workaroundSpecConstant(Program::ShaderBlob const& blob,
        utils::FixedCapacityVector<Program::SpecializationConstant> const& specConstants,
        std::vector<uint32_t>& output) {
    constexpr size_t HEADER_SIZE = 5;

    SpecIdMap varToIdMap;

    // The follow loop will iterate through all the instructions and look for instructions of the
    // form:
    //
    //     OpDecorate %1 SpecId 0
    //     %1 = OpSpecConstantFalse %bool
    //
    // We want to track the mapping between the variable id %1 and the specId 0. And when seeing a
    // %1 as the result, we want to change that instruction to just an OpConsant where the constant
    // value is adjusted by the spec values provided in the program.
    // Additionally, we will turn the SpecId decorations to no-ops.
    size_t const dataSize = blob.size() / 4;
    if (UTILS_UNLIKELY(dataSize < HEADER_SIZE)) {
        output.clear();
        return;
    }

    output.resize(dataSize);
    uint32_t const* data = (uint32_t*) blob.data();
    uint32_t* outputData = output.data();

    memcpy(&outputData[0], &data[0], HEADER_SIZE * 4);
    size_t outputCursor = HEADER_SIZE;

    for (size_t cursor = HEADER_SIZE, cursorEnd = dataSize; cursor < cursorEnd;) {
        uint32_t const firstWord = data[cursor];
        uint32_t const wordCount = firstWord >> 16;
        uint32_t const op = firstWord & 0x0000FFFF;

        if (UTILS_UNLIKELY(wordCount == 0 || cursor + wordCount > cursorEnd ||
                    outputCursor + wordCount > output.size())) {
            break;
        }

        switch(op) {
            case spv::Op::OpSpecConstant:
            case spv::Op::OpSpecConstantTrue:
            case spv::Op::OpSpecConstantFalse: {
                std::memcpy(&outputData[outputCursor], &data[cursor], wordCount * 4);
                uint32_t const minWordCount = (op == spv::Op::OpSpecConstant) ? 4 : 3;
                if (wordCount >= minWordCount) {
                    uint32_t const targetVar = data[cursor + 2];
                    uint32_t specId = 0;
                    if (varToIdMap.find(targetVar, specId) && specId < specConstants.size()) {
                        auto const& val = specConstants[specId];
                        uint32_t const requiredWords = std::holds_alternative<bool>(val) ? 3 : 4;
                        if (wordCount >= requiredWords) {
                            getTransformedConstantInst(val, &outputData[outputCursor]);
                        }
                    }
                }
                outputCursor += wordCount;
                break;
            }
            case spv::Op::OpFunction: {
                // Per the SPIR-V logical layout, all OpDecorate and OpSpecConstant*
                // instructions precede the first OpFunction, so bulk-copy the remainder.
                size_t const remaining = cursorEnd - cursor;
                if (UTILS_LIKELY(outputCursor + remaining <= output.size())) {
                    std::memcpy(&outputData[outputCursor], &data[cursor],
                            remaining * sizeof(uint32_t));
                    outputCursor += remaining;
                }
                cursor = cursorEnd;
                continue;
            }
            case spv::Op::OpDecorate: {
                if (wordCount >= 4 && data[cursor + 2] == spv::Decoration::DecorationSpecId) {
                    uint32_t const targetVar = data[cursor + 1];
                    uint32_t const specId = data[cursor + 3];
                    varToIdMap.set(targetVar, specId);

                    // Note these decorations do not need to be written to the output.
                    break;
                }
                // else fallthrough and copy like all other instructions
                UTILS_FALLTHROUGH;
            }
            default:
                std::memcpy(&outputData[outputCursor], &data[cursor], wordCount * 4);
                outputCursor += wordCount;
                break;
        }
        cursor += wordCount;
    }
    output.resize(outputCursor);
}

} // namespace filament::backend::fvkutils
