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

#include "SpirvFixup.h"

#include <private/filament/Variant.h>

#include <filament/MaterialChunkType.h>
#include <filament/MaterialEnums.h>

#include <filamat/MaterialBuilder.h>
#include <filamat/Package.h>

#include <filaflat/ChunkContainer.h>
#include <filaflat/DictionaryReader.h>
#include <filaflat/MaterialChunk.h>

#include <backend/DriverEnums.h>

#include <utils/JobSystem.h>

#include <gtest/gtest.h>
#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/spirv.hpp11>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

struct ClipDistanceSpirvInfo {
    bool validHeader = false;
    bool malformed = false;
    uint32_t version = 0;
    uint32_t clipDistanceCapCount = 0;
    uint32_t clipDistanceVarId = 0;
    std::vector<uint32_t> builtInClipDistanceTargets;
    std::vector<std::pair<uint32_t, uint32_t>> locationDecorations;

    size_t locationDecorationsFor(uint32_t const targetId) const noexcept {
        size_t count = 0;
        for (std::pair<uint32_t, uint32_t> const& entry : locationDecorations) {
            if (entry.first == targetId) {
                ++count;
            }
        }
        return count;
    }

    size_t locationDecorationsWithValue(uint32_t const location) const noexcept {
        size_t count = 0;
        for (std::pair<uint32_t, uint32_t> const& entry : locationDecorations) {
            if (entry.second == location) {
                ++count;
            }
        }
        return count;
    }
};

ClipDistanceSpirvInfo inspectClipDistanceSpirv(std::vector<uint32_t> const& words) {
    ClipDistanceSpirvInfo info;
    constexpr size_t SPIRV_HEADER_WORDS = 5;
    if (words.size() < SPIRV_HEADER_WORDS || words[0] != spv::MagicNumber) {
        return info;
    }
    info.validHeader = true;
    info.version = words[1];

    for (size_t i = SPIRV_HEADER_WORDS; i < words.size(); ) {
        uint32_t const firstWord = words[i];
        uint32_t const wordCount = firstWord >> spv::WordCountShift;
        spv::Op const opcode = static_cast<spv::Op>(firstWord & spv::OpCodeMask);
        if (wordCount == 0 || i + wordCount > words.size()) {
            info.malformed = true;
            break;
        }
        if (opcode == spv::Op::OpCapability && wordCount >= 2) {
            if (static_cast<spv::Capability>(words[i + 1]) == spv::Capability::ClipDistance) {
                ++info.clipDistanceCapCount;
            }
        } else if (opcode == spv::Op::OpName && wordCount >= 3) {
            char const* const strPtr = reinterpret_cast<char const*>(&words[i + 2]);
            size_t const maxBytes = static_cast<size_t>(wordCount - 2) * sizeof(uint32_t);
            void const* const nul = std::memchr(strPtr, '\0', maxBytes);
            size_t const len = nul
                    ? static_cast<size_t>(static_cast<char const*>(nul) - strPtr)
                    : maxBytes;
            if (std::string_view(strPtr, len) == "filament_gl_ClipDistance") {
                info.clipDistanceVarId = words[i + 1];
            }
        } else if (opcode == spv::Op::OpDecorate && wordCount >= 4) {
            uint32_t const targetId = words[i + 1];
            spv::Decoration const deco = static_cast<spv::Decoration>(words[i + 2]);
            if (deco == spv::Decoration::BuiltIn &&
                    static_cast<spv::BuiltIn>(words[i + 3]) == spv::BuiltIn::ClipDistance) {
                info.builtInClipDistanceTargets.push_back(targetId);
            } else if (deco == spv::Decoration::Location) {
                info.locationDecorations.emplace_back(targetId, words[i + 3]);
            }
        }
        i += wordCount;
    }
    return info;
}

void attachDiagnostics(spvtools::SpirvTools& tools, std::string& diagnostics) {
    tools.SetMessageConsumer([&diagnostics](spv_message_level_t, char const*,
            spv_position_t const& position, char const* message) {
        diagnostics += "line " + std::to_string(position.line) + ":" +
                std::to_string(position.column) + ": " + (message ? message : "") + "\n";
    });
}

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
class ScopedMaterialBuilder {
public:
    ScopedMaterialBuilder() {
        mJobSystem = std::make_unique<utils::JobSystem>();
        mJobSystem->adopt();
        filamat::MaterialBuilder::init();
    }

    ~ScopedMaterialBuilder() {
        mJobSystem->emancipate();
        filamat::MaterialBuilder::shutdown();
    }

    ScopedMaterialBuilder(ScopedMaterialBuilder const&) = delete;
    ScopedMaterialBuilder& operator=(ScopedMaterialBuilder const&) = delete;

    utils::JobSystem& jobSystem() noexcept {
        return *mJobSystem;
    }

private:
    std::unique_ptr<utils::JobSystem> mJobSystem;
};

bool extractVertexSpirv(filamat::Package const& package,
        filament::Variant const variant,
        std::vector<uint32_t>& outWords) {
    filaflat::ChunkContainer container(package.getData(), package.getSize());
    if (!container.parse()) {
        return false;
    }
    filaflat::BlobDictionary dictionary;
    if (!filaflat::DictionaryReader::unflatten(container,
            filamat::ChunkType::DictionarySpirv, dictionary)) {
        return false;
    }
    filaflat::MaterialChunk materialChunk(container);
    if (!materialChunk.initialize(filamat::ChunkType::MaterialSpirv)) {
        return false;
    }
    filaflat::ShaderContent content;
    if (!materialChunk.getShader(content, dictionary,
            filament::backend::ShaderModel::MOBILE, variant,
            filament::backend::ShaderStage::VERTEX)) {
        return false;
    }
    if (content.empty() || (content.size() % sizeof(uint32_t)) != 0) {
        return false;
    }
    outWords.resize(content.size() / sizeof(uint32_t));
    std::memcpy(outWords.data(), content.data(), content.size());
    return true;
}
#endif // defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)

} // anonymous namespace

TEST(ClipDistanceFixup, NoReplacement) {
    std::string disassembly =
            "       OpDecorate %gl_PerVertex Block\n"
            "       %void = OpTypeVoid\n"
            "       %3 = OpTypeFunction %void\n";
    std::string expected = disassembly;
    EXPECT_FALSE(filamat::fixupClipDistance(disassembly));
    EXPECT_EQ(disassembly, expected);
}

TEST(ClipDistanceFixup, NoReplacementForCommentsOrOtherDecorations) {
    std::string disassembly =
            "; OpDecorate %filament_gl_ClipDistance Location 100\n"
            "       OpCapability Shader\n"
            "       OpName %filament_gl_ClipDistance \"filament_gl_ClipDistance\"\n"
            "       OpDecorate %filament_gl_ClipDistance RelaxedPrecision\n"
            "       OpDecorate %filament_gl_ClipDistance LocationFoo 100\n";
    std::string expected = disassembly;
    EXPECT_FALSE(filamat::fixupClipDistance(disassembly));
    EXPECT_EQ(disassembly, expected);
}

TEST(ClipDistanceFixup, NoReplacementFullSpirv13NonStereoShader) {
    std::string disassembly =
            "; SPIR-V\n"
            "; Version: 1.3\n"
            "; Generator: Khronos Glslang Reference Front End; 11\n"
            "; Bound: 17\n"
            "; Schema: 0\n"
            "               OpCapability Shader\n"
            "          %1 = OpExtInstImport \"GLSL.std.450\"\n"
            "               OpMemoryModel Logical GLSL450\n"
            "               OpEntryPoint Vertex %main \"main\" %_\n"
            "               OpSource ESSL 310\n"
            "               OpName %main \"main\"\n"
            "               OpName %gl_PerVertex \"gl_PerVertex\"\n"
            "               OpMemberName %gl_PerVertex 0 \"gl_Position\"\n"
            "               OpName %_ \"\"\n"
            "               OpMemberDecorate %gl_PerVertex 0 BuiltIn Position\n"
            "               OpDecorate %gl_PerVertex Block\n"
            "       %void = OpTypeVoid\n"
            "          %3 = OpTypeFunction %void\n"
            "      %float = OpTypeFloat 32\n"
            "    %v4float = OpTypeVector %float 4\n"
            "%gl_PerVertex = OpTypeStruct %v4float\n"
            "%_ptr_Output_gl_PerVertex = OpTypePointer Output %gl_PerVertex\n"
            "          %_ = OpVariable %_ptr_Output_gl_PerVertex Output\n"
            "        %int = OpTypeInt 32 1\n"
            "      %int_0 = OpConstant %int 0\n"
            "    %float_0 = OpConstant %float 0\n"
            "    %float_1 = OpConstant %float 1\n"
            "         %14 = OpConstantComposite %v4float %float_0 %float_0 %float_0 %float_1\n"
            "%_ptr_Output_v4float = OpTypePointer Output %v4float\n"
            "       %main = OpFunction %void None %3\n"
            "          %5 = OpLabel\n"
            "         %16 = OpAccessChain %_ptr_Output_v4float %_ %int_0\n"
            "               OpStore %16 %14\n"
            "               OpReturn\n"
            "               OpFunctionEnd\n";
    std::string const expected = disassembly;
    EXPECT_FALSE(filamat::fixupClipDistance(disassembly));
    EXPECT_EQ(disassembly, expected);

    std::string diagnostics;
    spvtools::SpirvTools tools(SPV_ENV_UNIVERSAL_1_3);
    attachDiagnostics(tools, diagnostics);
    std::vector<uint32_t> spirv;
    ASSERT_TRUE(tools.Assemble(disassembly, &spirv)) << diagnostics;
    ASSERT_TRUE(tools.Validate(spirv)) << diagnostics;
    EXPECT_TRUE(diagnostics.empty()) << diagnostics;

    ClipDistanceSpirvInfo const info = inspectClipDistanceSpirv(spirv);
    EXPECT_TRUE(info.validHeader);
    EXPECT_FALSE(info.malformed);
    EXPECT_EQ(info.clipDistanceCapCount, 0u);
    EXPECT_TRUE(info.builtInClipDistanceTargets.empty());
}

TEST(ClipDistanceFixup, BasicReplacement) {
    std::string disassembly =
            "       OpDecorate %gl_PerVertex Block\n"
            "       OpDecorate %filament_gl_ClipDistance Location 100\n"
            "       %void = OpTypeVoid\n"
            "       %3 = OpTypeFunction %void\n";
    std::string expected =
            "       OpCapability ClipDistance\n"
            "       OpDecorate %gl_PerVertex Block\n"
            "       OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance\n"
            "       %void = OpTypeVoid\n"
            "       %3 = OpTypeFunction %void\n";
    EXPECT_TRUE(filamat::fixupClipDistance(disassembly));
    EXPECT_EQ(disassembly, expected);
}

TEST(ClipDistanceFixup, NoNewline) {
    {
        std::string disassembly =
                "       OpDecorate %gl_PerVertex Block\n"
                "       OpDecorate %filament_gl_ClipDistance Location 100";
        std::string expected =
                "       OpCapability ClipDistance\n"
                "       OpDecorate %gl_PerVertex Block\n"
                "       OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance";
        EXPECT_TRUE(filamat::fixupClipDistance(disassembly));
        EXPECT_EQ(disassembly, expected);
    }
    {
        std::string disassembly = "OpDecorate %filament_gl_ClipDistance Location 100";
        std::string expected =
                "OpCapability ClipDistance\n"
                "OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance";
        EXPECT_TRUE(filamat::fixupClipDistance(disassembly));
        EXPECT_EQ(disassembly, expected);
    }
    {
        // Edge case: `OpCapability` is the final line with no trailing newline.
        std::string disassembly =
                "OpDecorate %filament_gl_ClipDistance Location 100\n"
                "OpCapability Shader";
        std::string expected =
                "OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance\n"
                "OpCapability Shader\n"
                "OpCapability ClipDistance";
        EXPECT_TRUE(filamat::fixupClipDistance(disassembly));
        EXPECT_EQ(disassembly, expected);
    }
}

TEST(ClipDistanceFixup, CrLfPreserved) {
    {
        std::string disassembly =
                "               OpCapability Shader\r\n"
                "               OpDecorate %gl_PerVertex Block\r\n"
                "               OpDecorate %filament_gl_ClipDistance Location 100\r\n";
        std::string expected =
                "               OpCapability Shader\r\n"
                "               OpCapability ClipDistance\r\n"
                "               OpDecorate %gl_PerVertex Block\r\n"
                "               OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance\r\n";
        EXPECT_TRUE(filamat::fixupClipDistance(disassembly));
        EXPECT_EQ(disassembly, expected);
    }
    {
        std::string disassembly =
                "       OpDecorate %gl_PerVertex Block\r\n"
                "       OpDecorate %filament_gl_ClipDistance Location 100\r\n";
        std::string expected =
                "       OpCapability ClipDistance\r\n"
                "       OpDecorate %gl_PerVertex Block\r\n"
                "       OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance\r\n";
        EXPECT_TRUE(filamat::fixupClipDistance(disassembly));
        EXPECT_EQ(disassembly, expected);
    }
}

TEST(ClipDistanceFixup, AlreadyHasCapability) {
    {
        std::string disassembly =
                "OpCapability Shader\n"
                "OpCapability ClipDistance\n"
                "OpDecorate %filament_gl_ClipDistance Location 100\n";
        std::string expected =
                "OpCapability Shader\n"
                "OpCapability ClipDistance\n"
                "OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance\n";
        EXPECT_TRUE(filamat::fixupClipDistance(disassembly));
        EXPECT_EQ(disassembly, expected);

        // Idempotence: running a second time must return false with 0 byte changes.
        EXPECT_FALSE(filamat::fixupClipDistance(disassembly));
        EXPECT_EQ(disassembly, expected);
    }
    {
        std::string disassembly =
                "               OpCapability Shader\r\n"
                "               OpCapability ClipDistance   \r\n"
                "               OpDecorate %filament_gl_ClipDistance Location 100\r\n";
        std::string expected =
                "               OpCapability Shader\r\n"
                "               OpCapability ClipDistance   \r\n"
                "               OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance\r\n";
        EXPECT_TRUE(filamat::fixupClipDistance(disassembly));
        EXPECT_EQ(disassembly, expected);
    }
    {
        std::string disassembly =
                "OpCapability Shader\n"
                "OpCapability ClipDistance ; stereo\n"
                "OpDecorate %filament_gl_ClipDistance Location 100\n";
        std::string expected =
                "OpCapability Shader\n"
                "OpCapability ClipDistance ; stereo\n"
                "OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance\n";
        EXPECT_TRUE(filamat::fixupClipDistance(disassembly));
        EXPECT_EQ(disassembly, expected);
    }
}

TEST(ClipDistanceFixup, CommentAndPrefixDoNotPreventCapabilityInsertion) {
    {
        std::string disassembly =
                "; OpCapability ClipDistance\n"
                "               OpCapability Shader\n"
                "               OpCapability ClipDistanceFoo\n"
                "               OpName %1 \"OpCapability ClipDistance\"\n"
                "               OpDecorate %filament_gl_ClipDistance Location 100\n";
        std::string expected =
                "; OpCapability ClipDistance\n"
                "               OpCapability Shader\n"
                "               OpCapability ClipDistance\n"
                "               OpCapability ClipDistanceFoo\n"
                "               OpName %1 \"OpCapability ClipDistance\"\n"
                "               OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance\n";
        EXPECT_TRUE(filamat::fixupClipDistance(disassembly));
        EXPECT_EQ(disassembly, expected);
    }
    {
        // Leading comments with no existing OpCapability: insert right after comments.
        std::string disassembly =
                "; SPIR-V\n"
                "; OpCapability ClipDistance\n"
                "       OpDecorate %filament_gl_ClipDistance Location 100\n";
        std::string expected =
                "; SPIR-V\n"
                "; OpCapability ClipDistance\n"
                "       OpCapability ClipDistance\n"
                "       OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance\n";
        EXPECT_TRUE(filamat::fixupClipDistance(disassembly));
        EXPECT_EQ(disassembly, expected);
    }
}

TEST(ClipDistanceFixup, ValidSpirv13StereoShader) {
    std::string const stereoShader =
            "; SPIR-V\n"
            "; Version: 1.3\n"
            "; Generator: Khronos Glslang Reference Front End; 11\n"
            "; Bound: 24\n"
            "; Schema: 0\n"
            "               OpCapability Shader\n"
            "          %1 = OpExtInstImport \"GLSL.std.450\"\n"
            "               OpMemoryModel Logical GLSL450\n"
            "               OpEntryPoint Vertex %main \"main\" %_ %filament_gl_ClipDistance\n"
            "               OpSource ESSL 310\n"
            "               OpName %main \"main\"\n"
            "               OpName %gl_PerVertex \"gl_PerVertex\"\n"
            "               OpMemberName %gl_PerVertex 0 \"gl_Position\"\n"
            "               OpName %_ \"\"\n"
            "               OpName %filament_gl_ClipDistance \"filament_gl_ClipDistance\"\n"
            "               OpMemberDecorate %gl_PerVertex 0 BuiltIn Position\n"
            "               OpDecorate %gl_PerVertex Block\n"
            "               OpDecorate %filament_gl_ClipDistance Location 100\n"
            "       %void = OpTypeVoid\n"
            "          %3 = OpTypeFunction %void\n"
            "      %float = OpTypeFloat 32\n"
            "    %v4float = OpTypeVector %float 4\n"
            "%gl_PerVertex = OpTypeStruct %v4float\n"
            "%_ptr_Output_gl_PerVertex = OpTypePointer Output %gl_PerVertex\n"
            "          %_ = OpVariable %_ptr_Output_gl_PerVertex Output\n"
            "        %int = OpTypeInt 32 1\n"
            "      %int_0 = OpConstant %int 0\n"
            "      %int_1 = OpConstant %int 1\n"
            "    %float_0 = OpConstant %float 0\n"
            "    %float_1 = OpConstant %float 1\n"
            "         %14 = OpConstantComposite %v4float %float_0 %float_0 %float_0 %float_1\n"
            "%_ptr_Output_v4float = OpTypePointer Output %v4float\n"
            "       %uint = OpTypeInt 32 0\n"
            "     %uint_2 = OpConstant %uint 2\n"
            "%_arr_float_uint_2 = OpTypeArray %float %uint_2\n"
            "%_ptr_Output__arr_float_uint_2 = OpTypePointer Output %_arr_float_uint_2\n"
            "%filament_gl_ClipDistance = OpVariable %_ptr_Output__arr_float_uint_2 Output\n"
            "%_ptr_Output_float = OpTypePointer Output %float\n"
            "       %main = OpFunction %void None %3\n"
            "          %5 = OpLabel\n"
            "         %16 = OpAccessChain %_ptr_Output_v4float %_ %int_0\n"
            "               OpStore %16 %14\n"
            "         %22 = OpAccessChain %_ptr_Output_float %filament_gl_ClipDistance %int_0\n"
            "               OpStore %22 %float_1\n"
            "         %23 = OpAccessChain %_ptr_Output_float %filament_gl_ClipDistance %int_1\n"
            "               OpStore %23 %float_1\n"
            "               OpReturn\n"
            "               OpFunctionEnd\n";

    // Sub-check A: Indented disassembly with `;` header comments.
    {
        std::string disassembly = stereoShader;
        ASSERT_TRUE(filamat::fixupClipDistance(disassembly));
        EXPECT_NE(disassembly.find(
                "               OpCapability Shader\n"
                "               OpCapability ClipDistance\n"), std::string::npos);
        EXPECT_NE(disassembly.find(
                "               OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance\n"),
                std::string::npos);
        EXPECT_EQ(disassembly.find(
                "OpDecorate %filament_gl_ClipDistance Location"), std::string::npos);

        std::string diagnostics;
        spvtools::SpirvTools tools(SPV_ENV_UNIVERSAL_1_3);
        attachDiagnostics(tools, diagnostics);
        std::vector<uint32_t> spirv;
        ASSERT_TRUE(tools.Assemble(disassembly, &spirv)) << diagnostics;
        ASSERT_TRUE(tools.Validate(spirv)) << diagnostics;
        EXPECT_TRUE(diagnostics.empty()) << diagnostics;

        ClipDistanceSpirvInfo const info = inspectClipDistanceSpirv(spirv);
        ASSERT_TRUE(info.validHeader);
        ASSERT_FALSE(info.malformed);
        EXPECT_EQ(info.version, 0x00010300u);
        EXPECT_EQ(info.clipDistanceCapCount, 1u);
        ASSERT_NE(info.clipDistanceVarId, 0u);
        ASSERT_EQ(info.builtInClipDistanceTargets.size(), 1u);
        EXPECT_EQ(info.builtInClipDistanceTargets[0], info.clipDistanceVarId);
        EXPECT_EQ(info.locationDecorationsFor(info.clipDistanceVarId), 0u);
        EXPECT_EQ(info.locationDecorationsWithValue(100u), 0u);
    }

    // Sub-check B: Exact GLSLPostProcessor round-trip (NO_HEADER | FRIENDLY_NAMES).
    {
        std::string diagnostics;
        spvtools::SpirvTools tools(SPV_ENV_UNIVERSAL_1_3);
        attachDiagnostics(tools, diagnostics);
        std::vector<uint32_t> unfixedSpirv;
        ASSERT_TRUE(tools.Assemble(stereoShader, &unfixedSpirv)) << diagnostics;

        std::string roundTripDisasm;
        ASSERT_TRUE(tools.Disassemble(unfixedSpirv, &roundTripDisasm)) << diagnostics;
        ASSERT_TRUE(filamat::fixupClipDistance(roundTripDisasm));
        EXPECT_NE(roundTripDisasm.find("OpCapability Shader\nOpCapability ClipDistance\n"),
                std::string::npos);
        EXPECT_NE(roundTripDisasm.find(
                "OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance\n"),
                std::string::npos);

        std::vector<uint32_t> fixedSpirv;
        ASSERT_TRUE(tools.Assemble(roundTripDisasm, &fixedSpirv)) << diagnostics;
        ASSERT_TRUE(tools.Validate(fixedSpirv)) << diagnostics;
        EXPECT_TRUE(diagnostics.empty()) << diagnostics;

        ClipDistanceSpirvInfo const info = inspectClipDistanceSpirv(fixedSpirv);
        ASSERT_TRUE(info.validHeader);
        ASSERT_FALSE(info.malformed);
        EXPECT_EQ(info.version, 0x00010300u);
        EXPECT_EQ(info.clipDistanceCapCount, 1u);
        ASSERT_NE(info.clipDistanceVarId, 0u);
        ASSERT_EQ(info.builtInClipDistanceTargets.size(), 1u);
        EXPECT_EQ(info.builtInClipDistanceTargets[0], info.clipDistanceVarId);
        EXPECT_EQ(info.locationDecorationsFor(info.clipDistanceVarId), 0u);
        EXPECT_EQ(info.locationDecorationsWithValue(100u), 0u);
    }
}

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
TEST(ClipDistanceFixup, MaterialBuilderInstancedStereoVulkan) {
    ScopedMaterialBuilder scoped;

    filamat::MaterialBuilder builder;
    builder.name("clip_distance_fixup_test")
            .material(R"(
                void material(inout MaterialInputs material) {
                    prepareMaterial(material);
                    material.baseColor = vec4(1.0);
                }
            )")
            .shading(filamat::MaterialBuilder::Shading::UNLIT)
            .platform(filamat::MaterialBuilder::Platform::MOBILE)
            .targetApi(filamat::MaterialBuilder::TargetApi::VULKAN)
            .stereoscopicType(filamat::MaterialBuilder::StereoscopicType::INSTANCED)
            .variantFilter(
                    uint32_t(filament::UserVariantFilterBit::ALL) &
                    ~uint32_t(filament::UserVariantFilterBit::STE));

    filamat::Package const pkg = builder.build(scoped.jobSystem());
    ASSERT_TRUE(pkg.isValid());

    // Instanced-stereo vertex shader must declare OpCapability ClipDistance and
    // decorate its clip-distance output with BuiltIn ClipDistance (not Location 100).
    {
        std::vector<uint32_t> stereoWords;
        ASSERT_TRUE(extractVertexSpirv(pkg, filament::Variant(filament::Variant::STE),
                stereoWords));

        std::string diagnostics;
        spvtools::SpirvTools tools(SPV_ENV_UNIVERSAL_1_3);
        attachDiagnostics(tools, diagnostics);
        ASSERT_TRUE(tools.Validate(stereoWords)) << diagnostics;
        EXPECT_TRUE(diagnostics.empty()) << diagnostics;

        ClipDistanceSpirvInfo const info = inspectClipDistanceSpirv(stereoWords);
        ASSERT_TRUE(info.validHeader);
        ASSERT_FALSE(info.malformed);
        EXPECT_EQ(info.clipDistanceCapCount, 1u);
        ASSERT_EQ(info.builtInClipDistanceTargets.size(), 1u);
        EXPECT_EQ(info.locationDecorationsFor(info.builtInClipDistanceTargets[0]), 0u);
        EXPECT_EQ(info.locationDecorationsWithValue(100u), 0u);
    }

    // Non-stereo vertex shader must not gain OpCapability ClipDistance or BuiltIn ClipDistance.
    {
        std::vector<uint32_t> nonStereoWords;
        ASSERT_TRUE(extractVertexSpirv(pkg, filament::Variant(0), nonStereoWords));

        std::string diagnostics;
        spvtools::SpirvTools tools(SPV_ENV_UNIVERSAL_1_3);
        attachDiagnostics(tools, diagnostics);
        ASSERT_TRUE(tools.Validate(nonStereoWords)) << diagnostics;
        EXPECT_TRUE(diagnostics.empty()) << diagnostics;

        ClipDistanceSpirvInfo const info = inspectClipDistanceSpirv(nonStereoWords);
        ASSERT_TRUE(info.validHeader);
        ASSERT_FALSE(info.malformed);
        EXPECT_EQ(info.clipDistanceCapCount, 0u);
        EXPECT_TRUE(info.builtInClipDistanceTargets.empty());
    }
}
#endif // defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
