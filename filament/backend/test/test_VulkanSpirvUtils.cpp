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

#include "BackendTest.h"
#include "Lifetimes.h"
#include "ShaderGenerator.h"
#include "Skip.h"
#include "TrianglePrimitive.h"

#include "vulkan/utils/Spirv.h"
#include "vulkan/VulkanContext.h"

#include <backend/CallbackHandler.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PipelineState.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>
#include <backend/Program.h>

#include <bluevk/BlueVK.h>

#include <private/utils/FeatureFlagManager.h>
#include <private/utils/InternalDebugRegistry.h>

#include <utils/Condition.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Mutex.h>

#include <gtest/gtest.h>
#include <spirv/unified1/spirv.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace filament::backend::fvkutils {

namespace {

constexpr uint32_t makeOp(uint32_t wordCount, spv::Op op) {
    return (wordCount << 16) | static_cast<uint32_t>(op);
}

std::vector<uint32_t> makeSpirvHeader() {
    return {
        spv::MagicNumber,
        0x00010000u, // version 1.0
        0u,          // generator
        16u,         // bound
        0u,          // schema
    };
}

Program::ShaderBlob toShaderBlob(std::vector<uint32_t> const& words) {
    Program::ShaderBlob blob(words.size() * sizeof(uint32_t));
    if (!words.empty()) {
        std::memcpy(blob.data(), words.data(), blob.size());
    }
    return blob;
}

uint32_t floatBits(float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

} // anonymous namespace

TEST(VulkanSpirvUtilsTest, TransformsBoolIntAndFloatSpecConstants) {
    std::vector<uint32_t> words = makeSpirvHeader();
    // Non-SpecId decoration (3 words): OpDecorate %10 RelaxedPrecision
    words.push_back(makeOp(3, spv::Op::OpDecorate));
    words.push_back(10u);
    words.push_back(static_cast<uint32_t>(spv::Decoration::DecorationRelaxedPrecision));

    // OpDecorate %1 SpecId 0
    words.push_back(makeOp(4, spv::Op::OpDecorate));
    words.push_back(1u);
    words.push_back(static_cast<uint32_t>(spv::Decoration::DecorationSpecId));
    words.push_back(0u);

    // OpDecorate %2 SpecId 1
    words.push_back(makeOp(4, spv::Op::OpDecorate));
    words.push_back(2u);
    words.push_back(static_cast<uint32_t>(spv::Decoration::DecorationSpecId));
    words.push_back(1u);

    // OpDecorate %3 SpecId 2
    words.push_back(makeOp(4, spv::Op::OpDecorate));
    words.push_back(3u);
    words.push_back(static_cast<uint32_t>(spv::Decoration::DecorationSpecId));
    words.push_back(2u);

    // %1 = OpSpecConstantTrue %bool (type id 11)
    words.push_back(makeOp(3, spv::Op::OpSpecConstantTrue));
    words.push_back(11u);
    words.push_back(1u);

    // %2 = OpSpecConstant %int 10 (type id 12)
    words.push_back(makeOp(4, spv::Op::OpSpecConstant));
    words.push_back(12u);
    words.push_back(2u);
    words.push_back(10u);

    // %3 = OpSpecConstant %float 1.0 (type id 13)
    words.push_back(makeOp(4, spv::Op::OpSpecConstant));
    words.push_back(13u);
    words.push_back(3u);
    words.push_back(floatBits(1.0f));

    auto specConstants = utils::FixedCapacityVector<Program::SpecializationConstant>::with_capacity(3);
    specConstants.push_back(false);
    specConstants.push_back(int32_t(-42));
    specConstants.push_back(3.5f);

    std::vector<uint32_t> output;
    workaroundSpecConstant(toShaderBlob(words), specConstants, output);

    // Expected: 5 header + 3 RelaxedPrecision + 3 bool + 4 int + 4 float = 19 words.
    ASSERT_EQ(output.size(), 19u);

    // RelaxedPrecision decoration preserved at offset 5.
    EXPECT_EQ(output[5], makeOp(3, spv::Op::OpDecorate));
    EXPECT_EQ(output[6], 10u);
    EXPECT_EQ(output[7], static_cast<uint32_t>(spv::Decoration::DecorationRelaxedPrecision));

    // %1 transformed to OpConstantFalse at offset 8.
    EXPECT_EQ(output[8], makeOp(3, spv::Op::OpConstantFalse));
    EXPECT_EQ(output[9], 11u);
    EXPECT_EQ(output[10], 1u);

    // %2 transformed to OpConstant -42 at offset 11.
    EXPECT_EQ(output[11], makeOp(4, spv::Op::OpConstant));
    EXPECT_EQ(output[12], 12u);
    EXPECT_EQ(output[13], 2u);
    EXPECT_EQ(output[14], static_cast<uint32_t>(int32_t(-42)));

    // %3 transformed to OpConstant 3.5f at offset 15.
    EXPECT_EQ(output[15], makeOp(4, spv::Op::OpConstant));
    EXPECT_EQ(output[16], 13u);
    EXPECT_EQ(output[17], 3u);
    EXPECT_EQ(output[18], floatBits(3.5f));
}

TEST(VulkanSpirvUtilsTest, RejectsBlobSmallerThanHeader) {
    auto specConstants = utils::FixedCapacityVector<Program::SpecializationConstant>::with_capacity(1);
    specConstants.push_back(int32_t(1));

    std::vector<uint32_t> output = { 1u, 2u, 3u };
    Program::ShaderBlob const emptyBlob;
    workaroundSpecConstant(emptyBlob, specConstants, output);
    EXPECT_TRUE(output.empty());

    output = { 1u, 2u, 3u };
    std::vector<uint32_t> const shortWords = { spv::MagicNumber, 0x00010000u, 0u };
    workaroundSpecConstant(toShaderBlob(shortWords), specConstants, output);
    EXPECT_TRUE(output.empty());
}

TEST(VulkanSpirvUtilsTest, RejectsWordCountExceedingRemainingBuffer) {
    // Matches the PoC in issue #10525: 13-word buffer where OpSpecConstant declares wordCount = 200.
    std::vector<uint32_t> words = makeSpirvHeader();
    words.push_back(makeOp(4, spv::Op::OpDecorate));
    words.push_back(1u);
    words.push_back(static_cast<uint32_t>(spv::Decoration::DecorationSpecId));
    words.push_back(0u);

    words.push_back(makeOp(200, spv::Op::OpSpecConstant));
    words.push_back(2u);
    words.push_back(1u);
    words.push_back(42u);

    auto specConstants = utils::FixedCapacityVector<Program::SpecializationConstant>::with_capacity(1);
    specConstants.push_back(int32_t(42));

    std::vector<uint32_t> output;
    workaroundSpecConstant(toShaderBlob(words), specConstants, output);

    // Only the 5-word header should remain (OpDecorate SpecId was skipped and the overflowing
    // OpSpecConstant was rejected).
    EXPECT_EQ(output.size(), 5u);

    // Also test a non-spec-constant instruction with an overflowing wordCount (e.g. 65535).
    std::vector<uint32_t> defaultWords = makeSpirvHeader();
    defaultWords.push_back(makeOp(65535, spv::Op::OpCapability));
    defaultWords.push_back(1u);

    workaroundSpecConstant(toShaderBlob(defaultWords), specConstants, output);
    EXPECT_EQ(output.size(), 5u);
}

TEST(VulkanSpirvUtilsTest, StopsOnZeroWordCount) {
    std::vector<uint32_t> words = makeSpirvHeader();
    words.push_back(makeOp(0, spv::Op::OpNop));
    words.push_back(makeOp(2, spv::Op::OpCapability));
    words.push_back(1u);

    auto specConstants = utils::FixedCapacityVector<Program::SpecializationConstant>::with_capacity(1);
    specConstants.push_back(true);

    std::vector<uint32_t> output;
    workaroundSpecConstant(toShaderBlob(words), specConstants, output);
    EXPECT_EQ(output.size(), 5u);
}

TEST(VulkanSpirvUtilsTest, RejectsTruncatedOpDecorate) {
    auto specConstants = utils::FixedCapacityVector<Program::SpecializationConstant>::with_capacity(1);
    specConstants.push_back(int32_t(7));

    // OpDecorate with wordCount = 2 at end of buffer (missing Decoration operand at cursor + 2).
    {
        std::vector<uint32_t> words = makeSpirvHeader();
        words.push_back(makeOp(2, spv::Op::OpDecorate));
        words.push_back(1u);

        std::vector<uint32_t> output;
        workaroundSpecConstant(toShaderBlob(words), specConstants, output);
        EXPECT_EQ(output.size(), 7u);
    }

    // OpDecorate SpecId with wordCount = 3 at end of buffer (missing specId operand at cursor + 3).
    {
        std::vector<uint32_t> words = makeSpirvHeader();
        words.push_back(makeOp(3, spv::Op::OpDecorate));
        words.push_back(1u);
        words.push_back(static_cast<uint32_t>(spv::Decoration::DecorationSpecId));

        std::vector<uint32_t> output;
        workaroundSpecConstant(toShaderBlob(words), specConstants, output);
        EXPECT_EQ(output.size(), 8u);
    }
}

TEST(VulkanSpirvUtilsTest, RejectsTruncatedOrMismatchedOpSpecConstant) {
    auto specConstants = utils::FixedCapacityVector<Program::SpecializationConstant>::with_capacity(1);
    specConstants.push_back(int32_t(99));

    // OpSpecConstantTrue with wordCount = 2 at end of buffer (missing targetVar at cursor + 2).
    {
        std::vector<uint32_t> words = makeSpirvHeader();
        words.push_back(makeOp(2, spv::Op::OpSpecConstantTrue));
        words.push_back(2u);

        std::vector<uint32_t> output;
        workaroundSpecConstant(toShaderBlob(words), specConstants, output);
        ASSERT_EQ(output.size(), 7u);
        EXPECT_EQ(output[5], makeOp(2, spv::Op::OpSpecConstantTrue));
    }

    // OpSpecConstant with wordCount = 3 at end of buffer (missing value word at cursor + 3).
    {
        std::vector<uint32_t> words = makeSpirvHeader();
        words.push_back(makeOp(4, spv::Op::OpDecorate));
        words.push_back(1u);
        words.push_back(static_cast<uint32_t>(spv::Decoration::DecorationSpecId));
        words.push_back(0u);
        words.push_back(makeOp(3, spv::Op::OpSpecConstant));
        words.push_back(2u);
        words.push_back(1u);

        std::vector<uint32_t> output;
        workaroundSpecConstant(toShaderBlob(words), specConstants, output);
        ASSERT_EQ(output.size(), 8u);
        EXPECT_EQ(output[5], makeOp(3, spv::Op::OpSpecConstant));
    }

    // OpSpecConstantTrue (3 words) paired with a non-bool (int) specialization constant.
    {
        std::vector<uint32_t> words = makeSpirvHeader();
        words.push_back(makeOp(4, spv::Op::OpDecorate));
        words.push_back(1u);
        words.push_back(static_cast<uint32_t>(spv::Decoration::DecorationSpecId));
        words.push_back(0u);
        words.push_back(makeOp(3, spv::Op::OpSpecConstantTrue));
        words.push_back(2u);
        words.push_back(1u);

        std::vector<uint32_t> output;
        workaroundSpecConstant(toShaderBlob(words), specConstants, output);
        ASSERT_EQ(output.size(), 8u);
        EXPECT_EQ(output[5], makeOp(3, spv::Op::OpSpecConstantTrue));
    }
}

TEST(VulkanSpirvUtilsTest, HandlesMissingOrOutOfRangeSpecId) {
    auto specConstants = utils::FixedCapacityVector<Program::SpecializationConstant>::with_capacity(1);
    specConstants.push_back(int32_t(77));

    // OpSpecConstant without any prior SpecId decoration, and one with SpecId = 50 (>= size).
    std::vector<uint32_t> words = makeSpirvHeader();
    words.push_back(makeOp(4, spv::Op::OpDecorate));
    words.push_back(2u);
    words.push_back(static_cast<uint32_t>(spv::Decoration::DecorationSpecId));
    words.push_back(50u);

    // %1 has no SpecId decoration.
    words.push_back(makeOp(4, spv::Op::OpSpecConstant));
    words.push_back(10u);
    words.push_back(1u);
    words.push_back(5u);

    // %2 has SpecId 50, which is out of range of specConstants (size 1).
    words.push_back(makeOp(4, spv::Op::OpSpecConstant));
    words.push_back(10u);
    words.push_back(2u);
    words.push_back(6u);

    std::vector<uint32_t> output;
    workaroundSpecConstant(toShaderBlob(words), specConstants, output);

    ASSERT_EQ(output.size(), 13u);
    EXPECT_EQ(output[5], makeOp(4, spv::Op::OpSpecConstant));
    EXPECT_EQ(output[8], 5u);
    EXPECT_EQ(output[9], makeOp(4, spv::Op::OpSpecConstant));
    EXPECT_EQ(output[12], 6u);
}

TEST(VulkanSpirvUtilsTest, BulkCopiesOpFunctionTailPreservingWords) {
    std::vector<uint32_t> words = makeSpirvHeader();

    // OpDecorate %1 SpecId 0
    words.push_back(makeOp(4, spv::Op::OpDecorate));
    words.push_back(1u);
    words.push_back(static_cast<uint32_t>(spv::Decoration::DecorationSpecId));
    words.push_back(0u);

    // %1 = OpSpecConstantTrue %bool (type id 10)
    words.push_back(makeOp(3, spv::Op::OpSpecConstantTrue));
    words.push_back(10u);
    words.push_back(1u);

    // Record start of OpFunction tail.
    size_t const opFunctionStart = words.size();
    // OpFunction %void %fn None %fnType (5 words)
    words.push_back(makeOp(5, spv::Op::OpFunction));
    words.push_back(20u);
    words.push_back(21u);
    words.push_back(0u);
    words.push_back(22u);

    // Deliberately place words that look like OpDecorate SpecId and OpSpecConstant after
    // OpFunction; the bulk tail copy must preserve them verbatim without rewriting or dropping.
    words.push_back(makeOp(4, spv::Op::OpDecorate));
    words.push_back(1u);
    words.push_back(static_cast<uint32_t>(spv::Decoration::DecorationSpecId));
    words.push_back(0u);

    words.push_back(makeOp(4, spv::Op::OpSpecConstant));
    words.push_back(10u);
    words.push_back(1u);
    words.push_back(0xDEADBEEFu);

    words.push_back(makeOp(1, spv::Op::OpReturn));
    words.push_back(makeOp(1, spv::Op::OpFunctionEnd));

    std::vector<uint32_t> const tailWords(words.begin() + opFunctionStart, words.end());

    auto specConstants =
            utils::FixedCapacityVector<Program::SpecializationConstant>::with_capacity(1);
    specConstants.push_back(false);

    std::vector<uint32_t> output;
    workaroundSpecConstant(toShaderBlob(words), specConstants, output);

    // Expected: 5 header + 3 bool constant + tailWords.size() (4-word SpecId decoration removed).
    ASSERT_EQ(output.size(), 5u + 3u + tailWords.size());
    EXPECT_EQ(output[5], makeOp(3, spv::Op::OpConstantFalse));
    EXPECT_EQ(output[6], 10u);
    EXPECT_EQ(output[7], 1u);

    for (size_t i = 0; i < tailWords.size(); ++i) {
        EXPECT_EQ(output[8u + i], tailWords[i]) << "tail mismatch at word " << i;
    }
}

TEST(VulkanSpirvUtilsTest, RejectsTruncatedOpFunction) {
    std::vector<uint32_t> words = makeSpirvHeader();
    words.push_back(makeOp(10, spv::Op::OpFunction));
    words.push_back(1u);
    words.push_back(2u);

    auto specConstants =
            utils::FixedCapacityVector<Program::SpecializationConstant>::with_capacity(1);
    specConstants.push_back(true);

    std::vector<uint32_t> output;
    workaroundSpecConstant(toShaderBlob(words), specConstants, output);
    EXPECT_EQ(output.size(), 5u);
}

TEST(VulkanSpirvUtilsTest, HandlesMoreThan32SpecIdConstantsAndOverwrites) {
    constexpr uint32_t kCount = 40;
    std::vector<uint32_t> words = makeSpirvHeader();
    auto specConstants =
            utils::FixedCapacityVector<Program::SpecializationConstant>::with_capacity(kCount);

    for (uint32_t i = 0; i < kCount; ++i) {
        uint32_t const varId = 100u + i;
        // Overwrite varId -> specId for one inline entry and one overflow entry to verify
        // duplicate SpecId handling matches map overwrite semantics.
        uint32_t const initialSpecId = (i == 5 || i == 35) ? 0u : i;
        words.push_back(makeOp(4, spv::Op::OpDecorate));
        words.push_back(varId);
        words.push_back(static_cast<uint32_t>(spv::Decoration::DecorationSpecId));
        words.push_back(initialSpecId);

        if (i == 5 || i == 35) {
            words.push_back(makeOp(4, spv::Op::OpDecorate));
            words.push_back(varId);
            words.push_back(static_cast<uint32_t>(spv::Decoration::DecorationSpecId));
            words.push_back(i);
        }

        if (i % 3 == 0) {
            specConstants.push_back((i % 2) == 0);
        } else if (i % 3 == 1) {
            specConstants.push_back(static_cast<int32_t>(1000 + i));
        } else {
            specConstants.push_back(static_cast<float>(i) * 0.5f);
        }
    }

    for (uint32_t i = 0; i < kCount; ++i) {
        uint32_t const varId = 100u + i;
        if (i % 3 == 0) {
            words.push_back(makeOp(3, spv::Op::OpSpecConstantFalse));
            words.push_back(10u);
            words.push_back(varId);
        } else {
            words.push_back(makeOp(4, spv::Op::OpSpecConstant));
            words.push_back(11u);
            words.push_back(varId);
            words.push_back(0u);
        }
    }

    std::vector<uint32_t> output;
    workaroundSpecConstant(toShaderBlob(words), specConstants, output);

    size_t cursor = 5;
    for (uint32_t i = 0; i < kCount; ++i) {
        uint32_t const varId = 100u + i;
        ASSERT_LT(cursor + 2, output.size()) << "constant " << i;
        if (i % 3 == 0) {
            bool const expected = (i % 2) == 0;
            spv::Op const expectedOp = expected ? spv::Op::OpConstantTrue : spv::Op::OpConstantFalse;
            EXPECT_EQ(output[cursor + 0], makeOp(3, expectedOp)) << "constant " << i;
            EXPECT_EQ(output[cursor + 1], 10u);
            EXPECT_EQ(output[cursor + 2], varId);
            cursor += 3;
        } else if (i % 3 == 1) {
            ASSERT_LT(cursor + 3, output.size()) << "constant " << i;
            EXPECT_EQ(output[cursor + 0], makeOp(4, spv::Op::OpConstant)) << "constant " << i;
            EXPECT_EQ(output[cursor + 1], 11u);
            EXPECT_EQ(output[cursor + 2], varId);
            EXPECT_EQ(output[cursor + 3], static_cast<uint32_t>(int32_t(1000 + i)));
            cursor += 4;
        } else {
            ASSERT_LT(cursor + 3, output.size()) << "constant " << i;
            EXPECT_EQ(output[cursor + 0], makeOp(4, spv::Op::OpConstant)) << "constant " << i;
            EXPECT_EQ(output[cursor + 1], 11u);
            EXPECT_EQ(output[cursor + 2], varId);
            EXPECT_EQ(output[cursor + 3], floatBits(static_cast<float>(i) * 0.5f));
            cursor += 4;
        }
    }
    EXPECT_EQ(cursor, output.size());
}

TEST(VulkanSpirvUtilsTest, SpecConstantWorkaroundPolicy) {
    using filament::backend::VulkanContext;

    // Driver properties absent or driverID == 0: vendor fallback (unversioned Apple stays true).
    EXPECT_FALSE(VulkanContext::shouldUseSpecConstantWorkaround(
            static_cast<VkDriverId>(0), 0x10DE, 0, false));
    EXPECT_FALSE(VulkanContext::shouldUseSpecConstantWorkaround(
            static_cast<VkDriverId>(0), 0x1002, 0, false));
    EXPECT_FALSE(VulkanContext::shouldUseSpecConstantWorkaround(
            static_cast<VkDriverId>(0), 0x8086, 0, false));
    EXPECT_FALSE(VulkanContext::shouldUseSpecConstantWorkaround(
            static_cast<VkDriverId>(0), 0x10005, 0, false));
    EXPECT_TRUE(VulkanContext::shouldUseSpecConstantWorkaround(
            static_cast<VkDriverId>(0), 0x106B, 0, false));
    EXPECT_TRUE(VulkanContext::shouldUseSpecConstantWorkaround(
            static_cast<VkDriverId>(0), 0x5143, 0, false));
    EXPECT_TRUE(VulkanContext::shouldUseSpecConstantWorkaround(
            static_cast<VkDriverId>(0), 0x13B5, 0, false));
    EXPECT_TRUE(VulkanContext::shouldUseSpecConstantWorkaround(
            static_cast<VkDriverId>(0), 0x1010, 0, false));
    EXPECT_TRUE(VulkanContext::shouldUseSpecConstantWorkaround(
            static_cast<VkDriverId>(0), 0x9999, 0, false));
    EXPECT_TRUE(VulkanContext::shouldUseSpecConstantWorkaround(
            static_cast<VkDriverId>(0), 0x5143, 0, true));

    // Concrete driverIDs not known to be affected.
    for (VkDriverId const id : {
            VK_DRIVER_ID_NVIDIA_PROPRIETARY,
            VK_DRIVER_ID_AMD_PROPRIETARY,
            VK_DRIVER_ID_AMD_OPEN_SOURCE,
            VK_DRIVER_ID_MESA_RADV,
            VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS,
            VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA,
            VK_DRIVER_ID_MESA_LLVMPIPE,
            VK_DRIVER_ID_GOOGLE_SWIFTSHADER,
    }) {
        EXPECT_FALSE(VulkanContext::shouldUseSpecConstantWorkaround(id, 0x9999, 0, true))
                << "driverID=" << static_cast<uint32_t>(id);
    }

    // MoltenVK: only 1.3.0+ (MVK_VERSION 10300) supports macro-based array-length spec constants.
    EXPECT_TRUE(VulkanContext::shouldUseSpecConstantWorkaround(
            VK_DRIVER_ID_MOLTENVK, 0x106B, 10211u, true));
    EXPECT_FALSE(VulkanContext::shouldUseSpecConstantWorkaround(
            VK_DRIVER_ID_MOLTENVK, 0x106B, 10300u, true));
    EXPECT_FALSE(VulkanContext::shouldUseSpecConstantWorkaround(
            VK_DRIVER_ID_MOLTENVK, 0x106B, 10301u, true));

    // Mobile, Mesa-mobile, and unknown driverIDs stay on the workaround path.
    for (VkDriverId const id : {
            VK_DRIVER_ID_QUALCOMM_PROPRIETARY,
            VK_DRIVER_ID_ARM_PROPRIETARY,
            VK_DRIVER_ID_SAMSUNG_PROPRIETARY,
            VK_DRIVER_ID_IMAGINATION_PROPRIETARY,
            VK_DRIVER_ID_MESA_TURNIP,
            VK_DRIVER_ID_MESA_PANVK,
            VK_DRIVER_ID_MESA_NVK,
            VK_DRIVER_ID_MESA_VENUS,
            static_cast<VkDriverId>(99999),
    }) {
        EXPECT_TRUE(VulkanContext::shouldUseSpecConstantWorkaround(id, 0x10DE, 99999u, true))
                << "driverID=" << static_cast<uint32_t>(id);
    }
}

} // namespace filament::backend::fvkutils

namespace test {

using namespace filament;
using namespace filament::backend;

namespace {

constexpr uint32_t kSpecTestSize = 8;

static char const* const kSpecVs = R"(#version 450 core

layout(constant_id = 0) const bool kFlipColor = false;
layout(constant_id = 1) const float kVertexScale = 1.0;
layout(constant_id = 2) const int kOffsetSteps = 0;

layout(location = 0) in vec4 mesh_position;
void main() {
    float scale = kVertexScale;
    int offset = kOffsetSteps;
    gl_Position = vec4(mesh_position.xy * scale + vec2(float(offset)), 0.0, 1.0);
#if defined(TARGET_VULKAN_ENVIRONMENT)
    gl_Position.y = -gl_Position.y;
#endif
})";

static char const* const kSpecFs = R"(#version 450 core

layout(constant_id = 0) const bool kFlipColor = false;
layout(constant_id = 3) const float kRed = 0.0;
layout(constant_id = 4) const int kGreenQuarterSteps = 0;
layout(constant_id = 5) const bool kZeroBlue = false;

precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
void main() {
    float red = kRed;
    float green = float(kGreenQuarterSteps) * 0.25;
    float blue = kZeroBlue ? 0.0 : 1.0;
    if (kFlipColor) {
        fragColor = vec4(blue, green, red, 1.0);
    } else {
        fragColor = vec4(red, green, blue, 1.0);
    }
})";

static char const* const kSpecArrayFs = R"(#version 450 core

layout(constant_id = 0) const int kArraySize = 1;

precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
void main() {
    float values[kArraySize];
    float sum = 0.0;
    for (int i = 0; i < kArraySize; ++i) {
        values[i] = 0.25;
        sum += values[i];
    }
    fragColor = vec4(sum, 0.0, 0.0, 1.0);
})";

bool spirvContainsSpecIdDecoration(uint32_t const* code, size_t codeSizeBytes) {
    size_t const wordCount = codeSizeBytes / sizeof(uint32_t);
    for (size_t cursor = 5; cursor < wordCount;) {
        uint32_t const word = code[cursor];
        uint32_t const len = word >> 16;
        uint32_t const op = word & 0xFFFFu;
        if (len == 0 || cursor + len > wordCount) {
            break;
        }
        if (op == static_cast<uint32_t>(spv::Op::OpDecorate) && len >= 4 &&
                code[cursor + 2] == static_cast<uint32_t>(spv::Decoration::DecorationSpecId)) {
            return true;
        }
        cursor += len;
    }
    return false;
}

struct CapturedSpecInfo {
    bool hasSpecInfo = false;
    uint32_t stage = 0;
    std::vector<VkSpecializationMapEntry> entries;
    std::vector<uint32_t> words;
};

struct InternedModule {
    std::vector<uint32_t> code;
    VkShaderModule handle = VK_NULL_HANDLE;
    uint32_t refCount = 0;
};

struct SpecHookState {
    utils::Mutex mutex;
    PFN_vkCreateShaderModule origCreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule origDestroyShaderModule = nullptr;
    PFN_vkCreateGraphicsPipelines origCreateGraphicsPipelines = nullptr;
    bool internModules = false;
    uint32_t shaderModuleCount = 0;
    uint32_t shaderModulesWithSpecId = 0;
    std::vector<VkShaderModule> createdHandles;
    std::vector<InternedModule> interned;
    std::vector<CapturedSpecInfo> stageSpecInfos;
};

SpecHookState& getSpecHookState() {
    static SpecHookState state;
    return state;
}

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateShaderModule(VkDevice device,
        VkShaderModuleCreateInfo const* pCreateInfo,
        VkAllocationCallbacks const* pAllocator,
        VkShaderModule* pShaderModule) {
    SpecHookState& state = getSpecHookState();
    bool const hasSpecId = (pCreateInfo != nullptr && pCreateInfo->pCode != nullptr)
            ? spirvContainsSpecIdDecoration(pCreateInfo->pCode, pCreateInfo->codeSize)
            : false;

    PFN_vkCreateShaderModule orig = nullptr;
    bool intern = false;
    std::vector<uint32_t> codeCopy;
    {
        utils::LockGuard const lock(state.mutex);
        state.shaderModuleCount++;
        if (hasSpecId) {
            state.shaderModulesWithSpecId++;
        }
        orig = state.origCreateShaderModule;
        intern = state.internModules;
        if (intern && pCreateInfo != nullptr && pCreateInfo->pCode != nullptr) {
            size_t const wordCount = pCreateInfo->codeSize / sizeof(uint32_t);
            codeCopy.assign(pCreateInfo->pCode, pCreateInfo->pCode + wordCount);
            for (InternedModule& entry : state.interned) {
                if (entry.code == codeCopy) {
                    entry.refCount++;
                    *pShaderModule = entry.handle;
                    state.createdHandles.push_back(entry.handle);
                    return VK_SUCCESS;
                }
            }
        }
    }

    VkResult const res = orig(device, pCreateInfo, pAllocator, pShaderModule);
    if (res == VK_SUCCESS) {
        utils::LockGuard const lock(state.mutex);
        state.createdHandles.push_back(*pShaderModule);
        if (intern) {
            state.interned.push_back({ std::move(codeCopy), *pShaderModule, 1u });
        }
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL hookedDestroyShaderModule(VkDevice device,
        VkShaderModule shaderModule, VkAllocationCallbacks const* pAllocator) {
    SpecHookState& state = getSpecHookState();
    PFN_vkDestroyShaderModule orig = nullptr;
    bool shouldDestroy = true;
    {
        utils::LockGuard const lock(state.mutex);
        orig = state.origDestroyShaderModule;
        if (state.internModules) {
            for (size_t i = 0; i < state.interned.size(); ++i) {
                if (state.interned[i].handle == shaderModule) {
                    if (--state.interned[i].refCount > 0) {
                        shouldDestroy = false;
                    } else {
                        state.interned.erase(state.interned.begin() + i);
                    }
                    break;
                }
            }
        }
    }
    if (shouldDestroy) {
        orig(device, shaderModule, pAllocator);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateGraphicsPipelines(VkDevice device,
        VkPipelineCache pipelineCache, uint32_t createInfoCount,
        VkGraphicsPipelineCreateInfo const* pCreateInfos,
        VkAllocationCallbacks const* pAllocator, VkPipeline* pPipelines) {
    SpecHookState& state = getSpecHookState();
    PFN_vkCreateGraphicsPipelines orig = nullptr;
    {
        utils::LockGuard const lock(state.mutex);
        for (uint32_t i = 0; i < createInfoCount; ++i) {
            VkGraphicsPipelineCreateInfo const& info = pCreateInfos[i];
            for (uint32_t s = 0; s < info.stageCount; ++s) {
                VkPipelineShaderStageCreateInfo const& stage = info.pStages[s];
                CapturedSpecInfo captured;
                captured.stage = static_cast<uint32_t>(stage.stage);
                if (stage.pSpecializationInfo != nullptr) {
                    captured.hasSpecInfo = true;
                    VkSpecializationInfo const& si = *stage.pSpecializationInfo;
                    captured.entries.assign(si.pMapEntries, si.pMapEntries + si.mapEntryCount);
                    size_t const wordCount = si.dataSize / sizeof(uint32_t);
                    captured.words.resize(wordCount);
                    if (si.pData != nullptr && wordCount > 0) {
                        std::memcpy(captured.words.data(), si.pData, wordCount * sizeof(uint32_t));
                    }
                }
                state.stageSpecInfos.push_back(std::move(captured));
            }
        }
        orig = state.origCreateGraphicsPipelines;
    }
    return orig(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
}

class ScopedSpecHooks {
public:
    explicit ScopedSpecHooks(bool internModules = false) {
        SpecHookState& state = getSpecHookState();
        utils::LockGuard const lock(state.mutex);
        state.internModules = internModules;
        state.shaderModuleCount = 0;
        state.shaderModulesWithSpecId = 0;
        state.createdHandles.clear();
        state.interned.clear();
        state.stageSpecInfos.clear();
        state.origCreateShaderModule = bluevk::vkCreateShaderModule;
        state.origDestroyShaderModule = bluevk::vkDestroyShaderModule;
        state.origCreateGraphicsPipelines = bluevk::vkCreateGraphicsPipelines;
        bluevk::vkCreateShaderModule = &hookedCreateShaderModule;
        bluevk::vkDestroyShaderModule = &hookedDestroyShaderModule;
        bluevk::vkCreateGraphicsPipelines = &hookedCreateGraphicsPipelines;
    }

    ~ScopedSpecHooks() {
        SpecHookState& state = getSpecHookState();
        utils::LockGuard const lock(state.mutex);
        bluevk::vkCreateShaderModule = state.origCreateShaderModule;
        bluevk::vkDestroyShaderModule = state.origDestroyShaderModule;
        bluevk::vkCreateGraphicsPipelines = state.origCreateGraphicsPipelines;
        state.origCreateShaderModule = nullptr;
        state.origDestroyShaderModule = nullptr;
        state.origCreateGraphicsPipelines = nullptr;
        state.internModules = false;
        state.interned.clear();
    }
};

Program::SpecializationConstantsInfo makeSpecConstants(bool flipColor, float red,
        int32_t greenSteps, bool zeroBlue) {
    auto constants = Program::SpecializationConstantsInfo::with_capacity(6);
    constants.push_back(flipColor);
    constants.push_back(2.0f);
    constants.push_back(int32_t(1));
    constants.push_back(red);
    constants.push_back(greenSteps);
    constants.push_back(zeroBlue);
    return constants;
}

uint32_t toFloatBits(float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

class VulkanSpecConstantOverrideTest : public BackendTest {
protected:
    explicit VulkanSpecConstantOverrideTest(bool forceWorkaround)
            : BackendTest(makeConfig(forceWorkaround)) {}

    void renderAndVerify(bool flipColor, float red, int32_t greenSteps, bool zeroBlue,
            std::array<uint8_t, 4> expectedRgba, bool expectNativeSpecInfo) {
        DriverApi& api = getDriverApi();
        auto swapChain = addCleanup(api.createSwapChainHeadless(kSpecTestSize, kSpecTestSize, 0));
        api.makeCurrent(swapChain, swapChain);

        auto colorTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, kSpecTestSize, kSpecTestSize, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
        auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
                kSpecTestSize, kSpecTestSize, 1, 1, {{ colorTex }}, {}, {}));

        TrianglePrimitive triangle(api);
        ShaderGenerator shaderGen(kSpecVs, kSpecFs, sBackend, sIsMobilePlatform);
        Program prog = shaderGen.getProgramWithSpecializationConstants(
                api, makeSpecConstants(flipColor, red, greenSteps, zeroBlue));

        std::vector<uint8_t> pixels(kSpecTestSize * kSpecTestSize * 4, 0);
        bool readDone = false;

        ScopedSpecHooks hooks;
        {
            ProgramHandle program = addCleanup(api.createProgram(std::move(prog)));

            RenderPassParams params = getClearColorDepthRenderPass({ 0.0, 0.0, 0.0, 1.0 });
            params.viewport = { 0, 0, kSpecTestSize, kSpecTestSize };

            PipelineState ps = getColorWritePipelineState();
            ps.rasterState.culling = CullingMode::NONE;
            ps.rasterState.depthWrite = false;
            ps.program = program;
            ps.vertexBufferInfo = triangle.getVertexBufferInfo();
            ps.primitiveType = PrimitiveType::TRIANGLES;

            RenderFrame frame(api);
            api.beginRenderPass(rt, params);
            api.bindPipeline(ps);
            api.bindRenderPrimitive(triangle.getRenderPrimitive());
            api.draw2(0, 3, 1);
            api.endRenderPass();

            PixelBufferDescriptor pbd(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                    PixelDataType::UBYTE,
                    [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &readDone);
            api.readPixels(rt, 0, 0, kSpecTestSize, kSpecTestSize, std::move(pbd));
            api.commit(swapChain);
        }
        flushAndWait();

        ASSERT_TRUE(readDone);
        // Center pixel is covered by the full-viewport triangle.
        size_t const offset = ((kSpecTestSize / 2) * kSpecTestSize + (kSpecTestSize / 2)) * 4;
        EXPECT_NEAR(pixels[offset + 0], expectedRgba[0], 1);
        EXPECT_NEAR(pixels[offset + 1], expectedRgba[1], 1);
        EXPECT_NEAR(pixels[offset + 2], expectedRgba[2], 1);
        EXPECT_NEAR(pixels[offset + 3], expectedRgba[3], 1);

        SpecHookState& state = getSpecHookState();
        utils::LockGuard const lock(state.mutex);
        ASSERT_EQ(state.shaderModuleCount, 2u);
        ASSERT_GE(state.stageSpecInfos.size(), 2u);

        if (expectNativeSpecInfo) {
            EXPECT_EQ(state.shaderModulesWithSpecId, 2u);
            for (CapturedSpecInfo const& info : state.stageSpecInfos) {
                ASSERT_TRUE(info.hasSpecInfo);
                ASSERT_EQ(info.entries.size(), 6u);
                ASSERT_EQ(info.words.size(), 6u);
                for (uint32_t i = 0; i < 6; ++i) {
                    EXPECT_EQ(info.entries[i].constantID, i);
                    EXPECT_EQ(info.entries[i].offset, i * sizeof(uint32_t));
                    EXPECT_EQ(info.entries[i].size, sizeof(uint32_t));
                }
                EXPECT_EQ(info.words[0], flipColor ? VK_TRUE : VK_FALSE);
                EXPECT_EQ(info.words[1], toFloatBits(2.0f));
                EXPECT_EQ(info.words[2], 1u);
                EXPECT_EQ(info.words[3], toFloatBits(red));
                EXPECT_EQ(info.words[4], static_cast<uint32_t>(greenSteps));
                EXPECT_EQ(info.words[5], zeroBlue ? VK_TRUE : VK_FALSE);
            }
        } else {
            EXPECT_EQ(state.shaderModulesWithSpecId, 0u);
            for (CapturedSpecInfo const& info : state.stageSpecInfos) {
                EXPECT_FALSE(info.hasSpecInfo);
            }
        }
    }

private:
    static Platform::DriverConfig makeConfig(bool forceWorkaround) {
        static bool sWorkaroundFalse = false;
        static bool sWorkaroundTrue = true;
        static utils::InternalDebugRegistry sRegistryFalse;
        static utils::InternalDebugRegistry sRegistryTrue;
        static bool const sRegistered = [] {
            sRegistryFalse.registerProperty("d.vulkan.spec_constant_workaround", &sWorkaroundFalse);
            sRegistryTrue.registerProperty("d.vulkan.spec_constant_workaround", &sWorkaroundTrue);
            // Set explicitly after registration so an env var cannot override these test fixtures.
            sWorkaroundFalse = false;
            sWorkaroundTrue = true;
            return true;
        }();
        (void) sRegistered;
        Platform::DriverConfig config = getDriverConfig();
        config.debugRegistry = forceWorkaround ? &sRegistryTrue : &sRegistryFalse;
        return config;
    }
};

class VulkanNativeSpecConstantsTest : public VulkanSpecConstantOverrideTest {
protected:
    VulkanNativeSpecConstantsTest() : VulkanSpecConstantOverrideTest(false) {}
};

class VulkanWorkaroundSpecConstantsTest : public VulkanSpecConstantOverrideTest {
protected:
    VulkanWorkaroundSpecConstantsTest() : VulkanSpecConstantOverrideTest(true) {}
};

class VulkanAsyncPrewarmSpecConstantsTest : public BackendTest {
protected:
    VulkanAsyncPrewarmSpecConstantsTest() : BackendTest(makeConfig()) {}

private:
    static Platform::DriverConfig makeConfig() {
        static bool sWorkaroundFalse = false;
        static utils::InternalDebugRegistry sRegistry;
        static utils::FeatureFlagManager sFeatureFlags;
        static bool const sInitialized = [] {
            sRegistry.registerProperty("d.vulkan.spec_constant_workaround", &sWorkaroundFalse);
            sWorkaroundFalse = false;
            sFeatureFlags.features.backend.vulkan.enable_pipeline_cache_prewarming = true;
            sFeatureFlags.features.backend.vulkan.enable_pipeline_dynamic_state = true;
            return true;
        }();
        (void) sInitialized;
        Platform::DriverConfig config = getDriverConfig();
        config.debugRegistry = &sRegistry;
        config.featureFlagManager = &sFeatureFlags;
        return config;
    }
};

struct SyncCallbackHandler : CallbackHandler {
    void post(void* user, Callback callback) override { callback(user); }
};

} // anonymous namespace

TEST_F(VulkanNativeSpecConstantsTest, FalseBranchPassesSpecializationInfoAndRenders) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan specialization constant handling");
    // kFlipColor = false, kRed = 0.25, kGreenQuarterSteps = 2 (0.5), kZeroBlue = false (1.0).
    renderAndVerify(false, 0.25f, 2, false, { 64, 128, 255, 255 }, true);
}

TEST_F(VulkanNativeSpecConstantsTest, TrueBranchPassesSpecializationInfoAndRenders) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan specialization constant handling");
    // kFlipColor = true, kRed = 0.25, kGreenQuarterSteps = 2 (0.5), kZeroBlue = true (blue=0.0).
    // Output swaps R and B -> (0, 128, 64, 255).
    renderAndVerify(true, 0.25f, 2, true, { 0, 128, 64, 255 }, true);
}

TEST_F(VulkanWorkaroundSpecConstantsTest, RewritesSpirvAndOmitsSpecializationInfo) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan specialization constant workaround");
    // kFlipColor = false, kRed = 0.25, kGreenQuarterSteps = 2 (0.5), kZeroBlue = false (1.0).
    renderAndVerify(false, 0.25f, 2, false, { 64, 128, 255, 255 }, false);
}

TEST_F(VulkanNativeSpecConstantsTest, InternedShaderModulesDoNotAlias) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan specialization constant pipeline keying");

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(kSpecTestSize, kSpecTestSize, 0));
    api.makeCurrent(swapChain, swapChain);

    auto colorTexA = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSpecTestSize, kSpecTestSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rtA = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSpecTestSize, kSpecTestSize, 1, 1, {{ colorTexA }}, {}, {}));

    auto colorTexB = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSpecTestSize, kSpecTestSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rtB = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSpecTestSize, kSpecTestSize, 1, 1, {{ colorTexB }}, {}, {}));

    TrianglePrimitive triangle(api);
    ShaderGenerator shaderGen(kSpecVs, kSpecFs, sBackend, sIsMobilePlatform);
    Program progA = shaderGen.getProgramWithSpecializationConstants(
            api, makeSpecConstants(false, 0.25f, 2, false));
    Program progB = shaderGen.getProgramWithSpecializationConstants(
            api, makeSpecConstants(true, 0.25f, 2, true));

    // Create a distinct non-interned program beforehand so a later bindPipeline() releases
    // VulkanDriver::mPipelineState.program's reference to programB before ~ScopedSpecHooks().
    ShaderGenerator releaseShaderGen(kSpecVs, kSpecArrayFs, sBackend, sIsMobilePlatform);
    auto releaseConstants = Program::SpecializationConstantsInfo::with_capacity(3);
    releaseConstants.push_back(int32_t(1));
    releaseConstants.push_back(2.0f);
    releaseConstants.push_back(int32_t(1));
    ProgramHandle releaseProgram = addCleanup(api.createProgram(
            releaseShaderGen.getProgramWithSpecializationConstants(
                    api, std::move(releaseConstants))));
    flushAndWait();

    std::vector<uint8_t> pixelsA(kSpecTestSize * kSpecTestSize * 4, 0);
    std::vector<uint8_t> pixelsB(kSpecTestSize * kSpecTestSize * 4, 0);
    bool readDoneA = false;
    bool readDoneB = false;

    ScopedSpecHooks hooks(/*internModules=*/true);
    {
        ProgramHandle programA = api.createProgram(std::move(progA));
        ProgramHandle programB = api.createProgram(std::move(progB));

        RenderPassParams params = getClearColorDepthRenderPass({ 0.0, 0.0, 0.0, 1.0 });
        params.viewport = { 0, 0, kSpecTestSize, kSpecTestSize };

        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        ps.rasterState.depthWrite = false;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();
        ps.primitiveType = PrimitiveType::TRIANGLES;

        {
            RenderFrame frame(api);
            api.beginRenderPass(rtA, params);
            ps.program = programA;
            api.bindPipeline(ps);
            api.bindRenderPrimitive(triangle.getRenderPrimitive());
            api.draw2(0, 3, 1);
            api.endRenderPass();

            api.beginRenderPass(rtB, params);
            ps.program = programB;
            api.bindPipeline(ps);
            api.bindRenderPrimitive(triangle.getRenderPrimitive());
            api.draw2(0, 3, 1);
            api.endRenderPass();

            PixelBufferDescriptor pbdA(pixelsA.data(), pixelsA.size(), PixelDataFormat::RGBA,
                    PixelDataType::UBYTE,
                    [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; },
                    &readDoneA);
            PixelBufferDescriptor pbdB(pixelsB.data(), pixelsB.size(), PixelDataFormat::RGBA,
                    PixelDataType::UBYTE,
                    [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; },
                    &readDoneB);
            api.readPixels(rtA, 0, 0, kSpecTestSize, kSpecTestSize, std::move(pbdA));
            api.readPixels(rtB, 0, 0, kSpecTestSize, kSpecTestSize, std::move(pbdB));

            // Clear mPipelineState.program so programB can be destroyed during skipFrame below.
            api.beginRenderPass(rtA, params);
            ps.program = releaseProgram;
            api.bindPipeline(ps);
            api.endRenderPass();

            api.commit(swapChain);
        }
        flushAndWait();

        // Destroy programs and drain GC before ~ScopedSpecHooks restores vkDestroyShaderModule
        // so interned refcounts reach zero cleanly.
        api.destroyProgram(programA);
        api.destroyProgram(programB);
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        flushAndWait();
    }

    ASSERT_TRUE(readDoneA);
    ASSERT_TRUE(readDoneB);
    size_t const offset = ((kSpecTestSize / 2) * kSpecTestSize + (kSpecTestSize / 2)) * 4;
    EXPECT_NEAR(pixelsA[offset + 0], 64, 1);
    EXPECT_NEAR(pixelsA[offset + 1], 128, 1);
    EXPECT_NEAR(pixelsA[offset + 2], 255, 1);
    EXPECT_NEAR(pixelsA[offset + 3], 255, 1);
    EXPECT_NEAR(pixelsB[offset + 0], 0, 1);
    EXPECT_NEAR(pixelsB[offset + 1], 128, 1);
    EXPECT_NEAR(pixelsB[offset + 2], 64, 1);
    EXPECT_NEAR(pixelsB[offset + 3], 255, 1);

    SpecHookState& state = getSpecHookState();
    utils::LockGuard const lock(state.mutex);
    ASSERT_EQ(state.createdHandles.size(), 4u);
    EXPECT_EQ(state.interned.size(), 0u);
    // Confirm the interning hook actually handed back identical handles for A and B.
    EXPECT_EQ(state.createdHandles[0], state.createdHandles[2]);
    EXPECT_EQ(state.createdHandles[1], state.createdHandles[3]);
    EXPECT_EQ(state.shaderModulesWithSpecId, 4u);
    ASSERT_GE(state.stageSpecInfos.size(), 4u);
    for (size_t i = 0; i < 4; ++i) {
        ASSERT_TRUE(state.stageSpecInfos[i].hasSpecInfo) << "stage " << i;
        ASSERT_FALSE(state.stageSpecInfos[i].words.empty()) << "stage " << i;
        EXPECT_EQ(state.stageSpecInfos[i].words[0], i < 2 ? VK_FALSE : VK_TRUE) << "stage " << i;
    }
}

TEST_F(VulkanNativeSpecConstantsTest, SpecConstantSizedArrayRenders) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests native spec-constant array sizing");

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(kSpecTestSize, kSpecTestSize, 0));
    api.makeCurrent(swapChain, swapChain);

    auto colorTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSpecTestSize, kSpecTestSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSpecTestSize, kSpecTestSize, 1, 1, {{ colorTex }}, {}, {}));

    TrianglePrimitive triangle(api);
    ShaderGenerator shaderGen(kSpecVs, kSpecArrayFs, sBackend, sIsMobilePlatform);
    auto constants = Program::SpecializationConstantsInfo::with_capacity(3);
    constants.push_back(int32_t(3)); // kArraySize = 3 -> sum = 0.75 (R = 191)
    constants.push_back(2.0f);       // kVertexScale
    constants.push_back(int32_t(1)); // kOffsetSteps
    Program prog = shaderGen.getProgramWithSpecializationConstants(api, std::move(constants));

    std::vector<uint8_t> pixels(kSpecTestSize * kSpecTestSize * 4, 0);
    bool readDone = false;

    ScopedSpecHooks hooks;
    {
        ProgramHandle program = addCleanup(api.createProgram(std::move(prog)));

        RenderPassParams params = getClearColorDepthRenderPass({ 0.0, 0.0, 0.0, 1.0 });
        params.viewport = { 0, 0, kSpecTestSize, kSpecTestSize };

        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        ps.rasterState.depthWrite = false;
        ps.program = program;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();
        ps.primitiveType = PrimitiveType::TRIANGLES;

        RenderFrame frame(api);
        api.beginRenderPass(rt, params);
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();

        PixelBufferDescriptor pbd(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &readDone);
        api.readPixels(rt, 0, 0, kSpecTestSize, kSpecTestSize, std::move(pbd));
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    size_t const offset = ((kSpecTestSize / 2) * kSpecTestSize + (kSpecTestSize / 2)) * 4;
    EXPECT_NEAR(pixels[offset + 0], 191, 1);
    EXPECT_NEAR(pixels[offset + 1], 0, 1);
    EXPECT_NEAR(pixels[offset + 2], 0, 1);
    EXPECT_NEAR(pixels[offset + 3], 255, 1);

    SpecHookState& state = getSpecHookState();
    utils::LockGuard const lock(state.mutex);
    EXPECT_EQ(state.shaderModulesWithSpecId, 2u);
    ASSERT_GE(state.stageSpecInfos.size(), 2u);
    EXPECT_TRUE(state.stageSpecInfos[0].hasSpecInfo);
}

TEST_F(VulkanAsyncPrewarmSpecConstantsTest, AsyncPrewarmPassesSpecializationInfo) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan async prewarm specialization constants");
    if (!getDriver().isParallelShaderCompileSupported()) {
        GTEST_SKIP() << "Async pipeline cache prewarming not supported on this device";
    }

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(kSpecTestSize, kSpecTestSize, 0));
    api.makeCurrent(swapChain, swapChain);

    ShaderGenerator shaderGen(kSpecVs, kSpecFs, sBackend, sIsMobilePlatform);
    Program prog = shaderGen.getProgramWithSpecializationConstants(
            api, makeSpecConstants(true, 0.25f, 2, true));

    // Keep callback state and handler alive past driver termination so a timeout cannot cause
    // use-after-scope if a worker finishes after the test returns.
    struct ReadyState {
        utils::Mutex mutex;
        utils::Condition cv;
        bool done = false;
    };
    static ReadyState sReady;
    static SyncCallbackHandler sCbHandler;
    {
        utils::LockGuard const lock(sReady.mutex);
        sReady.done = false;
    }

    auto hooks = std::make_shared<ScopedSpecHooks>();
    ProgramHandle program = addCleanup(api.createProgram(std::move(prog)));
    api.compilePrograms(CompilerPriorityQueue::HIGH, &sCbHandler,
            [](void* user) {
                auto* state = static_cast<ReadyState*>(user);
                utils::LockGuard const lock(state->mutex);
                state->done = true;
                state->cv.notify_all();
            },
            &sReady);
    flushAndWait();

    bool signaled = false;
    {
        utils::UniqueLock<utils::Mutex> lock(sReady.mutex);
        signaled = sReady.cv.wait_for(lock, std::chrono::seconds(10),
                []() UTILS_NO_THREAD_SAFETY_ANALYSIS { return sReady.done; });
    }
    if (!signaled) {
        ADD_FAILURE() << "Timed out waiting for async prewarm callback";
        // Retain hooks so a late prewarm worker cannot observe cleared orig* pointers.
        static std::shared_ptr<ScopedSpecHooks> sRetainedOnTimeout;
        sRetainedOnTimeout = hooks;
        return;
    }

    SpecHookState& state = getSpecHookState();
    utils::LockGuard const lock(state.mutex);
    ASSERT_EQ(state.shaderModuleCount, 2u);
    EXPECT_EQ(state.shaderModulesWithSpecId, 2u);
    ASSERT_EQ(state.stageSpecInfos.size(), 2u);
    for (CapturedSpecInfo const& info : state.stageSpecInfos) {
        ASSERT_TRUE(info.hasSpecInfo);
        ASSERT_EQ(info.entries.size(), 6u);
        ASSERT_EQ(info.words.size(), 6u);
        EXPECT_EQ(info.words[0], VK_TRUE);
        EXPECT_EQ(info.words[1], toFloatBits(2.0f));
        EXPECT_EQ(info.words[2], 1u);
        EXPECT_EQ(info.words[3], toFloatBits(0.25f));
        EXPECT_EQ(info.words[4], 2u);
        EXPECT_EQ(info.words[5], VK_TRUE);
    }
}

TEST_F(BackendTest, DefaultSpecConstantModeMatchesAllowlistedDriver) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan specialization constant driver gating");

    // Query the exact physical device used by the fixture so BlueVK entry points match the
    // owning VkInstance and the expected policy matches the real device.
    VkPhysicalDevice const pd =
            static_cast<VulkanPlatform*>(getPlatform())->getPhysicalDevice();
    bool expectedWorkaround = true;
    if (bluevk::vkGetPhysicalDeviceProperties2 != nullptr) {
        VkPhysicalDeviceDriverProperties driverProps = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
        };
        VkPhysicalDeviceProperties2 props2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &driverProps,
        };
        bluevk::vkGetPhysicalDeviceProperties2(pd, &props2);
        expectedWorkaround = VulkanContext::shouldUseSpecConstantWorkaround(
                driverProps.driverID, props2.properties.vendorID,
                props2.properties.driverVersion, true);
    } else {
        VkPhysicalDeviceProperties props = {};
        bluevk::vkGetPhysicalDeviceProperties(pd, &props);
        expectedWorkaround = VulkanContext::shouldUseSpecConstantWorkaround(
                static_cast<VkDriverId>(0), props.vendorID, props.driverVersion, false);
    }

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(kSpecTestSize, kSpecTestSize, 0));
    api.makeCurrent(swapChain, swapChain);

    auto colorTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSpecTestSize, kSpecTestSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSpecTestSize, kSpecTestSize, 1, 1, {{ colorTex }}, {}, {}));

    TrianglePrimitive triangle(api);
    ShaderGenerator shaderGen(kSpecVs, kSpecFs, sBackend, sIsMobilePlatform);
    Program prog = shaderGen.getProgramWithSpecializationConstants(
            api, makeSpecConstants(false, 0.25f, 2, false));

    std::vector<uint8_t> pixels(kSpecTestSize * kSpecTestSize * 4, 0);
    bool readDone = false;

    ScopedSpecHooks hooks;
    {
        ProgramHandle program = addCleanup(api.createProgram(std::move(prog)));

        RenderPassParams params = getClearColorDepthRenderPass({ 0.0, 0.0, 0.0, 1.0 });
        params.viewport = { 0, 0, kSpecTestSize, kSpecTestSize };

        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        ps.rasterState.depthWrite = false;
        ps.program = program;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();
        ps.primitiveType = PrimitiveType::TRIANGLES;

        RenderFrame frame(api);
        api.beginRenderPass(rt, params);
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();

        PixelBufferDescriptor pbd(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &readDone);
        api.readPixels(rt, 0, 0, kSpecTestSize, kSpecTestSize, std::move(pbd));
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    size_t const offset = ((kSpecTestSize / 2) * kSpecTestSize + (kSpecTestSize / 2)) * 4;
    EXPECT_NEAR(pixels[offset + 0], 64, 1);
    EXPECT_NEAR(pixels[offset + 1], 128, 1);
    EXPECT_NEAR(pixels[offset + 2], 255, 1);
    EXPECT_NEAR(pixels[offset + 3], 255, 1);

    SpecHookState& state = getSpecHookState();
    utils::LockGuard const lock(state.mutex);
    ASSERT_EQ(state.shaderModuleCount, 2u);
    ASSERT_GE(state.stageSpecInfos.size(), 2u);
    EXPECT_EQ(state.shaderModulesWithSpecId, expectedWorkaround ? 0u : 2u);
    for (CapturedSpecInfo const& info : state.stageSpecInfos) {
        EXPECT_EQ(info.hasSpecInfo, !expectedWorkaround);
    }
}

} // namespace test

