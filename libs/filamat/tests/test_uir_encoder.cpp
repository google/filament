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

// Suppress pre-existing -Wunused-parameter in libs/utils/include/utils/Allocator.h:606-607 under
// -DNDEBUG (transitively included by <utils/JobSystem.h>); popped before any test code below.
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif

#include "GLSLPostProcessor.h"

#include "eiff/ChunkContainer.h"
#include "eiff/Flattener.h"
#include "eiff/MaterialUirChunk.h"
#include "eiff/SimpleFieldChunk.h"

#include "sca/builtinResource.h"
#include "sca/GLSLTools.h"

#include "shaders/CodeGenerator.h"
#include "shaders/MaterialInfo.h"
#include "shaders/ShaderGenerator.h"
#include "shaders/SibGenerator.h"
#include "shaders/UibGenerator.h"

#include "uir/CalleeMergeReturnPass.h"
#include "uir/DualPrecisionPass.h"
#include "uir/SharedIdDictionary.h"
#include "uir/UirEncoder.h"

#include <private/filament/BufferInterfaceBlock.h>
#include <private/filament/DescriptorSets.h>
#include <private/filament/EngineEnums.h>
#include <private/filament/SamplerInterfaceBlock.h>
#include <private/filament/Variant.h>

#include <filament/MaterialChunkType.h>
#include <filament/MaterialEnums.h>

#include <filamat/MaterialBuilder.h>
#include <filamat/Package.h>

#include <filaflat/ChunkContainer.h>

#include <backend/DriverEnums.h>

#include <filair/EncoderHelpers.h>
#include <filair/Format.h>
#include <filair/Reader.h>
#include <filair/Rehydrate.h>

#include <utils/BitmaskEnum.h>
#include <utils/CString.h>
#include <utils/JobSystem.h>
#include <utils/Log.h>
#include <utils/ostream.h>

#include <glslang/Public/ShaderLang.h>
#include <gtest/gtest.h>
#include <spirv-tools/libspirv.hpp>
#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp11>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace {

using namespace filament;
using namespace filamat;
using namespace filamat::uir;
using filament::Variant;
using backend::DescriptorFlags;
using backend::DescriptorSetLayout;
using backend::DescriptorSetLayoutDescriptor;
using backend::DescriptorType;
using backend::FeatureLevel;
using backend::SamplerFormat;
using backend::SamplerType;
using backend::ShaderModel;
using backend::ShaderStage;
using backend::ShaderStageFlags;
using backend::StereoscopicType;
using backend::SubpassType;
using backend::UniformType;

constexpr UserVariantFilterMask kFilterAll =
        static_cast<UserVariantFilterMask>(UserVariantFilterBit::ALL);

// Exposes MaterialBuilderBase::CodeGenParams for MaterialBuilder::peek() tests.
class PeekableMaterialBuilder : public MaterialBuilder {
public:
    using MaterialBuilderBase::CodeGenParams;
};

#if !defined(FILAMENT_USE_ABSEIL_LOGGING)
// RAII log stream consumer for utils::slog.w (which writes to stdout) and utils::slog.e.
class ScopedLogCapture {
public:
    explicit ScopedLogCapture(utils::io::ostream& stream) noexcept : mStream(stream) {
        mStream.setConsumer(&onLog, this);
    }

    ~ScopedLogCapture() noexcept {
        mStream.setConsumer(nullptr, nullptr);
    }

    ScopedLogCapture(const ScopedLogCapture&) = delete;
    ScopedLogCapture& operator=(const ScopedLogCapture&) = delete;

    std::string str() const {
        std::lock_guard<std::mutex> const lock(mMutex);
        return mCaptured;
    }

private:
    static void onLog(void* user, char const* msg) {
        auto* self = static_cast<ScopedLogCapture*>(user);
        std::lock_guard<std::mutex> const lock(self->mMutex);
        if (msg) {
            self->mCaptured += msg;
        }
    }

    utils::io::ostream& mStream;
    mutable std::mutex mMutex;
    std::string mCaptured;
};
#endif

// Test fixture matching existing libs/filamat/tests lifecycle conventions.
class UirEncoderTest : public ::testing::Test {
protected:
    void SetUp() override {
        mJs = std::make_unique<utils::JobSystem>();
        mJs->adopt();
        MaterialBuilder::init();
    }

    void TearDown() override {
        MaterialBuilder::shutdown();
        mJs->emancipate();
        mJs.reset();
    }

    // Re-initializes glslang process-global symbol tables to isolate tests that touch
    // (TargetApi::OPENGL, TargetLanguage::SPIRV, hasFramebufferFetch = true).
    static void resetGlslang() {
        MaterialBuilder::shutdown();
        MaterialBuilder::init();
    }

    std::unique_ptr<utils::JobSystem> mJs;
};

spvtools::MessageConsumer makeSpvMessageCollector(std::string& outLog) {
    return [&outLog](spv_message_level_t, char const*, const spv_position_t& pos,
                   char const* message) {
        outLog += "line " + std::to_string(pos.line) + ": " +
                (message ? message : "") + "\n";
    };
}

bool assembleSpirv(std::string const& text, std::vector<uint32_t>& outBin, std::string& outLog,
        uint32_t options = spvtools::SpirvTools::kDefaultAssembleOption) {
    outBin.clear();
    outLog.clear();
    spvtools::SpirvTools tools(SPV_ENV_UNIVERSAL_1_3);
    tools.SetMessageConsumer(makeSpvMessageCollector(outLog));
    return tools.Assemble(text, &outBin, options);
}

bool validateSpirv(std::vector<uint32_t> const& bin, std::string& outLog) {
    outLog.clear();
    spvtools::SpirvTools tools(SPV_ENV_UNIVERSAL_1_3);
    tools.SetMessageConsumer(makeSpvMessageCollector(outLog));
    return tools.Validate(bin);
}

bool disassembleSpirv(std::vector<uint32_t> const& bin, std::string& outText,
        uint32_t options = spvtools::SpirvTools::kDefaultDisassembleOption) {
    outText.clear();
    spvtools::SpirvTools tools(SPV_ENV_UNIVERSAL_1_3);
    return tools.Disassemble(bin, &outText, options);
}

size_t countOccurrences(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return 0u;
    }
    size_t count = 0u;
    size_t pos = 0u;
    while ((pos = haystack.find(needle, pos)) != std::string_view::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

testing::AssertionResult linkGlslPair(
        std::string_view vsSrc, std::string_view fsSrc, int defaultVersion) {
    glslang::TProgram program;
    glslang::TShader vs(EShLangVertex);
    glslang::TShader fs(EShLangFragment);
    // Declared after TProgram/TShader so cleaner destroys first while thread pools live.
    filamat::GLSLangCleaner const cleaner;

    std::string const vsCopy(vsSrc);
    std::string const fsCopy(fsSrc);
    char const* vsPtr = vsCopy.c_str();
    char const* fsPtr = fsCopy.c_str();
    vs.setStrings(&vsPtr, 1);
    fs.setStrings(&fsPtr, 1);

    if (!vs.parse(&DefaultTBuiltInResource, defaultVersion, false, EShMsgDefault)) {
        return testing::AssertionFailure() << "VS parse failed (defaultVersion="
                << defaultVersion << "):\n" << vs.getInfoLog() << "\n--- VS ---\n" << vsCopy;
    }
    if (!fs.parse(&DefaultTBuiltInResource, defaultVersion, false, EShMsgDefault)) {
        return testing::AssertionFailure() << "FS parse failed (defaultVersion="
                << defaultVersion << "):\n" << fs.getInfoLog() << "\n--- FS ---\n" << fsCopy;
    }
    program.addShader(&vs);
    program.addShader(&fs);
    if (!program.link(EShMsgDefault)) {
        return testing::AssertionFailure() << "Program link failed (defaultVersion="
                << defaultVersion << "):\n" << program.getInfoLog();
    }
    return testing::AssertionSuccess();
}

struct ParsedUirChunks {
    filaflat::ChunkContainer::ChunkDesc uirDesc{};
    filaflat::ChunkContainer::ChunkDesc sidebandDesc{};
    bool hasSideband = false;
    size_t uirPad = 0u;
    size_t sidebandPad = 0u;
    filair::UirPackageView view;
};

void extractAndVerifyUirChunks(
        Package const& pkg, bool expectSideband, ParsedUirChunks& out) {
    ASSERT_TRUE(pkg.isValid());
    uint8_t const* const base = pkg.getData();
    ASSERT_NE(base, nullptr);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(base) % 8u, 0u);

    filaflat::ChunkContainer container(base, pkg.getSize());
    ASSERT_TRUE(container.parse());
    ASSERT_TRUE(container.hasChunk(ChunkType::MaterialUir, &out.uirDesc));

    size_t const uirStartOff = static_cast<size_t>(out.uirDesc.start - base);
    size_t const uirPad = (8u - (uirStartOff % 8u)) % 8u;
    EXPECT_LE(uirPad, 7u);
    ASSERT_GE(out.uirDesc.size, uirPad + sizeof(filair::UirHeader));
    for (size_t i = 0u; i < uirPad; ++i) {
        EXPECT_EQ(out.uirDesc.start[i], 0u) << "non-zero MAT_UIR pad byte at " << i;
    }
    EXPECT_EQ((uirStartOff + uirPad) % 8u, 0u);
    uint32_t magic = 0u;
    std::memcpy(&magic, out.uirDesc.start + uirPad, sizeof(magic));
    EXPECT_EQ(magic, filair::UIR_MAGIC);
    out.uirPad = uirPad;

    out.hasSideband = container.hasChunk(ChunkType::MaterialUirSideband, &out.sidebandDesc);
    EXPECT_EQ(out.hasSideband, expectSideband);

    uint8_t const* sbPtr = nullptr;
    size_t sbSize = 0u;
    if (out.hasSideband) {
        size_t const sbStartOff = static_cast<size_t>(out.sidebandDesc.start - base);
        size_t const sbPad = (4u - (sbStartOff % 4u)) % 4u;
        EXPECT_LE(sbPad, 3u);
        ASSERT_GE(out.sidebandDesc.size, sbPad + 4u);
        for (size_t i = 0u; i < sbPad; ++i) {
            EXPECT_EQ(out.sidebandDesc.start[i], 0u) << "non-zero MAT_UIRS pad byte at " << i;
        }
        EXPECT_EQ((sbStartOff + sbPad) % 4u, 0u);
        out.sidebandPad = sbPad;
        sbPtr = out.sidebandDesc.start;
        sbSize = out.sidebandDesc.size;
    }

    ASSERT_TRUE(out.view.parse(out.uirDesc.start, out.uirDesc.size, sbPtr, sbSize));
    EXPECT_TRUE(out.view.valid());
    EXPECT_EQ(out.view.header()->irVersion, filair::UIR_VERSION);
}

std::vector<std::pair<uint16_t, uint16_t>> verifyEntrySpecConstSlice(
        filair::UirPackageView const& view, filair::EntryRecord const& entry) {
    std::vector<std::pair<uint16_t, uint16_t>> result;
    result.reserve(entry.specConstCount);
    uint16_t prevCid = 0u;
    for (uint32_t i = 0u; i < entry.specConstCount; ++i) {
        uint16_t const cid = view.entrySpecConstId(entry, i);
        EXPECT_NE(cid, filair::kInvalidConstId) << "invalid spec const at index " << i;
        if (cid == filair::kInvalidConstId) {
            continue;
        }
        if (i > 0u) {
            EXPECT_GT(cid, prevCid) << "spec const slice not strictly ascending at " << i;
        }
        prevCid = cid;
        EXPECT_TRUE(view.isConstPresent(cid));
        filair::ConstRecord const& cr = view.constant(cid);
        auto const kind = static_cast<filair::ConstKind>(cr.kind);
        EXPECT_TRUE(kind == filair::ConstKind::SpecBool ||
                    kind == filair::ConstKind::SpecScalar);
        result.emplace_back(cid, cr.specIdOrOp);
    }
    // Out-of-pool index (beyond entire SEC_CONSTS child array) must return kInvalidConstId.
    EXPECT_EQ(view.entrySpecConstId(entry, 0xFFFFu), filair::kInvalidConstId);
    return result;
}

struct GlslTarget {
    bool forceDesktop;
    bool es310;
    int defaultVersion;
    char const* baseHeader;
    char const* promotedHeader;
    bool isEs;
};

constexpr std::array<GlslTarget, 4> kAllGlslTargets = {{
    { false, false, 100, "#version 300 es\n", "#version 310 es\n", true },
    { false, true,  100, "#version 310 es\n", "#version 310 es\n", true },
    { true,  false, 110, "#version 410\n",    "#version 430\n",    false },
    { true,  true,  110, "#version 430\n",    "#version 430\n",    false },
}};

void validateGraphicsPackage(filair::UirPackageView const& view, bool isPostProcess) {
    ASSERT_GT(view.entryCount(), 0u);
    for (uint32_t i = 0u; i < view.entryCount(); ++i) {
        filair::EntryRecord const& entry = view.entry(i);
        ASSERT_TRUE(entry.stage == 0u || entry.stage == 1u);
        (void) verifyEntrySpecConstSlice(view, entry);

        for (filair::SpecConstMode mode : {
                filair::SpecConstMode::FOLD_AND_PRUNE,
                filair::SpecConstMode::NATIVE }) {
            filair::RehydrateOptions opts{};
            opts.specMode = mode;

            std::vector<uint32_t> spv;
            ASSERT_TRUE(filair::rehydrateSpirv(view, i, opts, spv))
                    << "rehydrateSpirv failed for entry " << i;
            std::string valLog;
            EXPECT_TRUE(validateSpirv(spv, valLog))
                    << "spirv-val failed for entry " << i << " (stage=" << int(entry.stage)
                    << ", variant=0x" << std::hex << int(entry.variant) << std::dec << "):\n"
                    << valLog;

            filair::TextBuffer msl;
            EXPECT_TRUE(filair::rehydrateMsl(view, i, opts, msl))
                    << "rehydrateMsl failed for entry " << i;
            EXPECT_FALSE(msl.empty());
        }

        for (GlslTarget const& target : kAllGlslTargets) {
            if (entry.shaderModel == 2u && target.isEs) {
                continue;
            }
            filair::RehydrateOptions opts{};
            opts.forceDesktopGlsl = target.forceDesktop;
            opts.es310 = target.es310;
            filair::TextBuffer glsl;
            ASSERT_TRUE(filair::rehydrateGlsl(view, i, opts, glsl))
                    << "rehydrateGlsl failed for entry " << i << " target " << target.baseHeader;
            std::string_view const sv(glsl.data(), glsl.size());
            EXPECT_TRUE(sv.rfind(target.baseHeader, 0) == 0 ||
                        sv.rfind(target.promotedHeader, 0) == 0)
                    << "unexpected GLSL version header: " << sv.substr(0, 32);
        }
    }

    // Collect unique (shaderModel, vsIdx, fsIdx) pairs covering every VS and FS entry.
    std::set<std::tuple<uint8_t, uint32_t, uint32_t>> pairs;
    for (uint32_t i = 0u; i < view.entryCount(); ++i) {
        filair::EntryRecord const& entry = view.entry(i);
        if (entry.stage == 1u) {
            uint8_t const vsVar = isPostProcess
                    ? entry.variant
                    : Variant::filterVariantVertex(Variant(entry.variant)).key;
            int32_t const vsIdx = view.findEntry(entry.shaderModel, vsVar, 0u);
            ASSERT_GE(vsIdx, 0) << "missing VS partner for FS variant " << int(entry.variant);
            pairs.emplace(entry.shaderModel, static_cast<uint32_t>(vsIdx), i);
        } else if (entry.stage == 0u) {
            uint8_t const fsVar = isPostProcess
                    ? entry.variant
                    : Variant::filterVariantFragment(Variant(entry.variant)).key;
            int32_t const fsIdx = view.findEntry(entry.shaderModel, fsVar, 1u);
            if (fsIdx >= 0) {
                pairs.emplace(entry.shaderModel, i, static_cast<uint32_t>(fsIdx));
            }
        }
    }
    ASSERT_FALSE(pairs.empty());

    for (auto const& [model, vsIdx, fsIdx] : pairs) {
        filair::EntryRecord const& vsEntry = view.entry(vsIdx);
        bool const usesClipDist = (vsEntry.featureFlags & filair::FEAT_USES_CLIP_DISTANCE) != 0u;
        for (GlslTarget const& target : kAllGlslTargets) {
            if (model == 2u && target.isEs) {
                continue;
            }
            filair::RehydrateOptions opts{};
            opts.forceDesktopGlsl = target.forceDesktop;
            opts.es310 = target.es310;
            filair::TextBuffer vsGlsl;
            filair::TextBuffer fsGlsl;
            ASSERT_TRUE(filair::rehydrateGlsl(view, vsIdx, opts, vsGlsl));
            ASSERT_TRUE(filair::rehydrateGlsl(view, fsIdx, opts, fsGlsl));
            std::string_view const vsSv(vsGlsl.data(), vsGlsl.size());
            std::string_view const fsSv(fsGlsl.data(), fsGlsl.size());
            if (target.isEs && usesClipDist) {
                // Vendored glslang lacks GL_EXT_clip_cull_distance on ES; verify directive/use.
                EXPECT_NE(vsSv.find("#extension GL_EXT_clip_cull_distance : require"),
                        std::string_view::npos);
                EXPECT_NE(vsSv.find("gl_ClipDistance"), std::string_view::npos);
                continue;
            }
            EXPECT_TRUE(linkGlslPair(vsSv, fsSv, target.defaultVersion))
                    << "model=" << int(model)
                    << " vsVar=" << int(vsEntry.variant)
                    << " fsVar=" << int(view.entry(fsIdx).variant)
                    << " target=" << target.baseHeader;
        }
    }
}

struct IrScanSummary {
    struct LoopInfo {
        uint32_t bodyBlockId;
        uint32_t contBlockIdPlus1;
        uint32_t flags;
    };
    struct ClipFixupInfo {
        uint32_t uboGlobIdxPlus1;
        uint32_t vecFieldIdx;
    };
    struct SwizzleInfo {
        uint32_t lf;
        std::vector<uint32_t> lanes;
        uint32_t packedMask = 0u;
    };
    struct TexOpInfo {
        uint32_t spvImgOp;
        uint32_t imgOperandsMask;
        uint32_t samplerGlobalIdx;
        uint32_t imgTypeId;
        uint32_t extraCount;
    };
    struct ImageQueryInfo {
        uint32_t spvQueryOp;
        uint32_t samplerGlobalIdx;
        uint32_t imgTypeId;
        uint32_t hasLod;
    };

    uint32_t discardCount = 0u;
    uint32_t switchCount = 0u;
    uint32_t rootSwitchCount = 0u;
    uint32_t rootLoopCount = 0u;
    std::vector<LoopInfo> loops;
    std::vector<ClipFixupInfo> clipFixups;
    std::vector<SwizzleInfo> swizzles;
    std::vector<TexOpInfo> texOps;
    std::vector<ImageQueryInfo> imageQueries;
    std::vector<uint16_t> constIds;
    bool streamDesync = false;
};

void scanExpr(uint8_t const*& opP, uint8_t const* opEnd,
        uint8_t const*& tagP, uint8_t const* tagEnd,
        uint8_t const*& opndP, uint8_t const* opndEnd,
        IrScanSummary& out) {
    uint64_t rem = 1u;
    while (rem > 0u) {
        if (opP >= opEnd) {
            out.streamDesync = true;
            return;
        }
        --rem;
        auto const op = static_cast<filair::IrOp>(*opP++);
        switch (op) {
            case filair::IrOp::ExprConst:
                out.constIds.push_back(static_cast<uint16_t>(
                        filair::readUleb(opndP, opndEnd) >> 1u));
                break;
            case filair::IrOp::ExprLocalLet:
            case filair::IrOp::ExprLoadLocal:
            case filair::IrOp::ExprLoadGlobal:
                (void) filair::readUleb(opndP, opndEnd);
                break;
            case filair::IrOp::ExprLoadChainLocal:
            case filair::IrOp::ExprLoadChainGlobal:
                (void) filair::readUleb(opndP, opndEnd);
                rem += filair::readUleb(opndP, opndEnd) >> 2u;
                break;
            case filair::IrOp::ExprWidthCast:
                (void) filair::readUleb(tagP, tagEnd);
                rem += 1u;
                break;
            case filair::IrOp::ExprConstruct:
                (void) filair::readUleb(tagP, tagEnd);
                rem += filair::readUleb(opndP, opndEnd);
                break;
            case filair::IrOp::ExprExtract:
            case filair::IrOp::ExprInsert: {
                bool const isIns = (op == filair::IrOp::ExprInsert);
                if (isIns) {
                    (void) filair::readUleb(tagP, tagEnd);
                }
                uint32_t const w = filair::readUleb(opndP, opndEnd);
                uint32_t const n = isIns ? w : (w >> 2u);
                for (uint32_t k = 0u; k < n; ++k) {
                    (void) filair::readUleb(opndP, opndEnd);
                }
                rem += isIns ? 2u : 1u;
                break;
            }
            case filair::IrOp::ExprSwizzle: {
                uint32_t const lf = filair::readUleb(opndP, opndEnd);
                bool const sameVec = (lf & 0x20u) != 0u;
                IrScanSummary::SwizzleInfo info{};
                info.lf = lf;
                if (sameVec) {
                    info.packedMask = filair::readUleb(opndP, opndEnd);
                    rem += 1u;
                } else {
                    uint32_t const len = lf & 0x07u;
                    for (uint32_t k = 0u; k < len; ++k) {
                        info.lanes.push_back(filair::readUleb(opndP, opndEnd));
                    }
                    rem += 2u;
                }
                out.swizzles.push_back(std::move(info));
                break;
            }
            case filair::IrOp::ExprVecDynExtract:
            case filair::IrOp::ExprVecDynInsert:
                (void) filair::readUleb(opndP, opndEnd);
                rem += (op == filair::IrOp::ExprVecDynExtract) ? 2u : 3u;
                break;
            case filair::IrOp::ExprSelect:
                (void) filair::readUleb(tagP, tagEnd);
                rem += 3u;
                break;
            case filair::IrOp::ExprSpvUnary:
            case filair::IrOp::ExprSpvBinary:
            case filair::IrOp::ExprExtInst: {
                uint32_t const subOp = filair::readUleb(opndP, opndEnd) >> 2u;
                if (filair::opNeedsExplicitTag(op, subOp)) {
                    (void) filair::readUleb(tagP, tagEnd);
                }
                if (op == filair::IrOp::ExprSpvUnary) {
                    rem += 1u;
                } else if (op == filair::IrOp::ExprSpvBinary) {
                    rem += 2u;
                } else if (subOp < filair::EOP_COUNT) {
                    rem += filair::kExtOpTable[subOp].arity;
                } else {
                    out.streamDesync = true;
                    return;
                }
                break;
            }
            case filair::IrOp::ExprTexOp: {
                (void) filair::readUleb(tagP, tagEnd);
                IrScanSummary::TexOpInfo ti{};
                ti.spvImgOp = filair::readUleb(opndP, opndEnd);
                ti.imgOperandsMask = filair::readUleb(opndP, opndEnd);
                ti.samplerGlobalIdx = filair::readUleb(opndP, opndEnd);
                ti.imgTypeId = filair::readUleb(opndP, opndEnd);
                ti.extraCount = filair::readUleb(opndP, opndEnd);
                auto const imgOp = static_cast<spv::Op>(ti.spvImgOp);
                bool const hasDrefOrGather =
                        (imgOp == spv::Op::OpImageSampleDrefImplicitLod ||
                         imgOp == spv::Op::OpImageSampleDrefExplicitLod ||
                         imgOp == spv::Op::OpImageSampleProjDrefImplicitLod ||
                         imgOp == spv::Op::OpImageSampleProjDrefExplicitLod ||
                         imgOp == spv::Op::OpImageGather ||
                         imgOp == spv::Op::OpImageDrefGather);
                rem += 1u + (hasDrefOrGather ? 1u : 0u) + ti.extraCount;
                out.texOps.push_back(ti);
                break;
            }
            case filair::IrOp::ExprImageQuery: {
                (void) filair::readUleb(tagP, tagEnd);
                IrScanSummary::ImageQueryInfo qi{};
                qi.spvQueryOp = filair::readUleb(opndP, opndEnd);
                qi.samplerGlobalIdx = filair::readUleb(opndP, opndEnd);
                qi.imgTypeId = filair::readUleb(opndP, opndEnd);
                qi.hasLod = filair::readUleb(opndP, opndEnd);
                rem += qi.hasLod;
                out.imageQueries.push_back(qi);
                break;
            }
            case filair::IrOp::ExprClipSpaceFixup: {
                IrScanSummary::ClipFixupInfo ci{};
                ci.uboGlobIdxPlus1 = filair::readUleb(opndP, opndEnd);
                ci.vecFieldIdx = filair::readUleb(opndP, opndEnd);
                out.clipFixups.push_back(ci);
                rem += 1u;
                break;
            }
            default:
                out.streamDesync = true;
                return;
        }
    }
}

IrScanSummary scanEntryIr(filair::UirPackageView const& view, uint32_t entryIdx) {
    IrScanSummary out{};
    uint32_t const rootBlock = view.func(view.entry(entryIdx).rootFuncId).rootBlockId;
    std::vector<uint32_t> stack{ rootBlock };
    std::set<uint32_t> visited;

    while (!stack.empty()) {
        uint32_t const blkId = stack.back();
        stack.pop_back();
        if (!visited.insert(blkId).second) {
            continue;
        }
        bool const isRoot = (blkId == rootBlock);
        filair::UirPackageView::BlockView const bv = view.block(blkId);
        uint8_t const* opP = bv.opPtr;
        uint8_t const* const opEnd = bv.opPtr + bv.opCount;
        uint8_t const* tagP = bv.tagPtr;
        uint8_t const* const tagEnd = bv.tagEnd;
        uint8_t const* opndP = bv.opndPtr;
        uint8_t const* const opndEnd = bv.opndEnd;

        while (opP < opEnd && !out.streamDesync) {
            auto const op = static_cast<filair::IrOp>(*opP++);
            switch (op) {
                case filair::IrOp::StmtStoreLocal:
                case filair::IrOp::StmtStoreGlobal:
                    (void) filair::readUleb(opndP, opndEnd);
                    scanExpr(opP, opEnd, tagP, tagEnd, opndP, opndEnd, out);
                    break;
                case filair::IrOp::StmtStoreChainLocal:
                case filair::IrOp::StmtStoreChainGlobal: {
                    (void) filair::readUleb(opndP, opndEnd);
                    uint32_t const numIdx = filair::readUleb(opndP, opndEnd);
                    for (uint32_t k = 0u; k <= numIdx; ++k) {
                        scanExpr(opP, opEnd, tagP, tagEnd, opndP, opndEnd, out);
                    }
                    break;
                }
                case filair::IrOp::StmtIfElse: {
                    uint32_t const thenP1 = filair::readUleb(opndP, opndEnd);
                    uint32_t const elseP1 = filair::readUleb(opndP, opndEnd);
                    if (thenP1 > 0u) {
                        stack.push_back(thenP1 - 1u);
                    }
                    if (elseP1 > 0u) {
                        stack.push_back(elseP1 - 1u);
                    }
                    scanExpr(opP, opEnd, tagP, tagEnd, opndP, opndEnd, out);
                    break;
                }
                case filair::IrOp::StmtLoop: {
                    uint32_t const bodyBlk = filair::readUleb(opndP, opndEnd);
                    uint32_t const contP1 = filair::readUleb(opndP, opndEnd);
                    uint32_t const flags = filair::readUleb(opndP, opndEnd);
                    out.loops.push_back({ bodyBlk, contP1, flags });
                    if (isRoot) {
                        ++out.rootLoopCount;
                    }
                    stack.push_back(bodyBlk);
                    if (contP1 > 0u) {
                        stack.push_back(contP1 - 1u);
                    }
                    break;
                }
                case filair::IrOp::StmtSwitch: {
                    uint32_t const defP1 = filair::readUleb(opndP, opndEnd);
                    uint32_t const caseCnt = filair::readUleb(opndP, opndEnd);
                    ++out.switchCount;
                    if (isRoot) {
                        ++out.rootSwitchCount;
                    }
                    if (defP1 > 0u) {
                        stack.push_back(defP1 - 1u);
                    }
                    for (uint32_t k = 0u; k < caseCnt; ++k) {
                        (void) filair::readSleb(opndP, opndEnd);
                        uint32_t const blkP1 = filair::readUleb(opndP, opndEnd);
                        if (blkP1 > 0u) {
                            stack.push_back(blkP1 - 1u);
                        }
                    }
                    scanExpr(opP, opEnd, tagP, tagEnd, opndP, opndEnd, out);
                    break;
                }
                case filair::IrOp::StmtBreak:
                case filair::IrOp::StmtContinue:
                case filair::IrOp::StmtReturn:
                    break;
                case filair::IrOp::StmtReturnVal:
                case filair::IrOp::StmtLet:
                    scanExpr(opP, opEnd, tagP, tagEnd, opndP, opndEnd, out);
                    break;
                case filair::IrOp::StmtDiscard:
                    ++out.discardCount;
                    break;
                default:
                    out.streamDesync = true;
                    break;
            }
        }
        if (opP != opEnd || tagP != tagEnd || opndP != opndEnd) {
            out.streamDesync = true;
        }
    }
    return out;
}

bool encodeSingleSpirv(std::string const& spvText, ShaderStage stage,
        MaterialBuilder::Optimization opt, EncodedUirPackage& out, std::string& outErr,
        bool emitMetalSideband = false, uint16_t apiMask = filair::API_VULKAN,
        DescriptorSets metalDescs = {}) {
    std::vector<uint32_t> bin;
    std::string asmLog;
    if (!assembleSpirv(spvText, bin, asmLog)) {
        outErr = "SPIR-V assemble failed: " + asmLog;
        return false;
    }
    MaterialInfo info{};
    InputEntry entry{};
    entry.model = ShaderModel::MOBILE;
    entry.variant = Variant{};
    entry.stage = stage;
    entry.spirv = std::move(bin);
    entry.metalDescriptors = std::move(metalDescs);
    EncodeOptions opts{};
    opts.targetApiMask = apiMask;
    opts.optimization = opt;
    opts.emitMetalSideband = emitMetalSideband;
    opts.verifyRoundTrip = true;
    return encodeMaterialToUir(info, { std::move(entry) }, opts, out, outErr);
}

void expectEncodeFailure(std::string const& spvText, ShaderStage stage,
        MaterialBuilder::Optimization opt, char const* expectedSubstring,
        bool emitMetalSideband = false, uint16_t apiMask = filair::API_VULKAN,
        DescriptorSets metalDescs = {}) {
    std::vector<uint32_t> bin;
    std::string asmLog;
    ASSERT_TRUE(assembleSpirv(spvText, bin, asmLog)) << asmLog;

    MaterialInfo info{};
    InputEntry entry{};
    entry.model = ShaderModel::MOBILE;
    entry.variant = Variant{};
    entry.stage = stage;
    entry.spirv = std::move(bin);
    entry.metalDescriptors = std::move(metalDescs);

    EncodeOptions opts{};
    opts.targetApiMask = apiMask;
    opts.optimization = opt;
    opts.emitMetalSideband = emitMetalSideband;
    opts.verifyRoundTrip = true;

    EncodedUirPackage out{};
    out.uirBytes = { 0xDEu };
    out.sidebandBytes = { 0xADu };
    std::string err;
    EXPECT_FALSE(encodeMaterialToUir(info, { std::move(entry) }, opts, out, err))
            << "expected failure containing: " << expectedSubstring;
    EXPECT_TRUE(out.uirBytes.empty());
    EXPECT_TRUE(out.sidebandBytes.empty());
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find(expectedSubstring), std::string::npos)
            << "actual error: " << err << "\nexpected substring: " << expectedSubstring;
}

uint8_t storageClassForDescriptor(DescriptorType dt) noexcept {
    if (dt == DescriptorType::UNIFORM_BUFFER) {
        return static_cast<uint8_t>(spv::StorageClass::Uniform);
    }
    return static_cast<uint8_t>(spv::StorageClass::UniformConstant);
}

std::vector<uint8_t> copyPackageBytes(Package const& pkg) {
    return std::vector<uint8_t>(pkg.getData(), pkg.getData() + pkg.getSize());
}

std::vector<uint8_t> copyChunkBytes(filaflat::ChunkContainer::ChunkDesc const& desc) {
    return std::vector<uint8_t>(desc.start, desc.start + desc.size);
}

// Counts top-level comma-separated arguments inside the first call matching `callee(`.
int countFirstCallArgs(std::string_view code, std::string_view callee) {
    size_t pos = code.find(callee);
    if (pos == std::string_view::npos) {
        return -1;
    }
    pos += callee.size();
    if (pos >= code.size() || code[pos] != '(') {
        return -1;
    }
    int depth = 1;
    int commas = 0;
    bool hasToken = false;
    for (size_t i = pos + 1u; i < code.size() && depth > 0; ++i) {
        char const c = code[i];
        if (c == '(') {
            ++depth;
        } else if (c == ')') {
            --depth;
        } else if (c == ',' && depth == 1) {
            ++commas;
        } else if (depth == 1 && c != ' ' && c != '\t' && c != '\n') {
            hasToken = true;
        }
    }
    if (depth != 0) {
        return -1;
    }
    return hasToken ? (commas + 1) : 0;
}

// ============================================================================
// Group 1 — SharedIdDictionary invariants
// ============================================================================

TEST_F(UirEncoderTest, SharedIdDictionaryCompletenessAndInvariants) {
    filair::SharedIdDictionary const& dict = getFilamentSharedIdDictionary();
    EXPECT_EQ(&dict, &getFilamentSharedIdDictionary());
    ASSERT_NE(dict.structNames, nullptr);
    ASSERT_NE(dict.resources, nullptr);

    EXPECT_EQ(dict.structCount, 14u);
    EXPECT_LE(dict.structCount, filair::kSharedTypeCount);
    EXPECT_EQ(dict.structNames[filair::kSharedTypeSlotPerVertex], nullptr);

    EXPECT_EQ(dict.resourceCount, 21u);
    EXPECT_LE(dict.resourceCount,
            static_cast<uint32_t>(filair::kSharedGlobalCount - filair::SGLOB_FIRST_RESOURCE));

    // Struct names (excluding slot 0 per-vertex nullptr) must be pairwise distinct.
    std::set<std::string> seenStructs;
    for (uint32_t i = 1u; i < dict.structCount; ++i) {
        ASSERT_NE(dict.structNames[i], nullptr) << "null struct name at slot " << i;
        EXPECT_TRUE(seenStructs.insert(dict.structNames[i]).second)
                << "duplicate struct name: " << dict.structNames[i];
    }

    // Resource slots must sit in [SGLOB_FIRST_RESOURCE, kSharedGlobalCount) with unique keys.
    std::set<uint8_t> seenSlots;
    std::set<std::tuple<uint8_t, uint8_t, uint8_t, uint8_t>> seenKeys;
    for (uint32_t i = 0u; i < dict.resourceCount; ++i) {
        filair::SharedIdDictionary::Resource const& r = dict.resources[i];
        EXPECT_GE(r.globalSlot, filair::SGLOB_FIRST_RESOURCE);
        EXPECT_LT(r.globalSlot, filair::kSharedGlobalCount);
        EXPECT_TRUE(seenSlots.insert(r.globalSlot).second)
                << "duplicate globalSlot " << int(r.globalSlot);
        EXPECT_TRUE(seenKeys.emplace(r.storageClass, r.set, r.binding, r.depth).second)
                << "duplicate resource key at index " << i;
    }

    // All 9 UibGenerator::Ubo entries (8 non-MaterialParams + MaterialParams).
    constexpr size_t kUboCount = utils::Enum::count<UibGenerator::Ubo>();
    EXPECT_EQ(kUboCount, 9u);
    for (size_t i = 0u; i < kUboCount; ++i) {
        auto const ubo = static_cast<UibGenerator::Ubo>(i);
        UibGenerator::Binding const b = UibGenerator::getBinding(ubo);
        filair::GlobalRecord gr{};
        gr.storageClass = static_cast<uint8_t>(spv::StorageClass::Uniform);
        gr.flags = filair::GF_HAS_SET_BND;
        gr.setOrBuiltIn = b.set;
        gr.bindingOrLoc = b.binding;
        int const gSlot = filair::findSharedGlobalSlot(dict, gr, false, false);
        EXPECT_GE(gSlot, static_cast<int>(filair::SGLOB_FIRST_RESOURCE)) << "ubo " << i;
        EXPECT_LT(gSlot, static_cast<int>(filair::kSharedGlobalCount)) << "ubo " << i;

        if (ubo == UibGenerator::Ubo::MaterialParams) {
            // UibGenerator::get(MaterialParams) intentionally aborts; query name via descriptors.
            utils::CString const name = descriptor_sets::getDescriptorName(
                    static_cast<DescriptorSetBindingPoints>(b.set), b.binding);
            EXPECT_GT(filair::findSharedTypeSlot(dict, name.c_str(), false), 0);
            continue;
        }

        BufferInterfaceBlock const& uib = UibGenerator::get(ubo);
        std::string const blockName(uib.getName());
        int const parentSlot = filair::findSharedTypeSlot(dict, blockName.c_str(), false);
        ASSERT_GT(parentSlot, 0) << "missing struct " << blockName;

        // Topological order: every nested *_S<idx> struct must precede its enclosing block.
        auto const& fields = uib.getFieldInfoList();
        for (size_t fIdx = 0u; fIdx < fields.size(); ++fIdx) {
            if (fields[fIdx].type == BufferInterfaceBlock::Type::STRUCT) {
                std::string const childName = blockName + "_S" + std::to_string(fIdx);
                int const childSlot = filair::findSharedTypeSlot(dict, childName.c_str(), false);
                EXPECT_GT(childSlot, 0) << "missing nested struct " << childName;
                EXPECT_LT(childSlot, parentSlot)
                        << childName << " (slot " << childSlot << ") must precede "
                        << blockName << " (slot " << parentSlot << ")";
            }
        }
    }

    // PushConstant ("Constants") and per-vertex slot 0.
    EXPECT_STREQ(CodeGenerator::PUSH_CONSTANT_STRUCT_NAME, "Constants");
    EXPECT_EQ(filair::findSharedTypeSlot(dict, CodeGenerator::PUSH_CONSTANT_STRUCT_NAME, false),
            13);
    EXPECT_EQ(filair::findSharedTypeSlot(dict, "gl_PerVertex", true),
            static_cast<int>(filair::kSharedTypeSlotPerVertex));
    filair::GlobalRecord pushGr{};
    pushGr.storageClass = static_cast<uint8_t>(spv::StorageClass::PushConstant);
    EXPECT_EQ(filair::findSharedGlobalSlot(dict, pushGr, false, false),
            static_cast<int>(filair::SGLOB_FIRST_RESOURCE));

    // Per-view descriptor set layouts (PCF, VSM, SSR) and per-renderable layout.
    auto checkLayout = [&](DescriptorSetLayout const& layout, uint8_t setIdx, char const* label) {
        for (DescriptorSetLayoutDescriptor const& d : layout.descriptors) {
            filair::GlobalRecord gr{};
            gr.storageClass = storageClassForDescriptor(d.type);
            gr.flags = filair::GF_HAS_SET_BND;
            gr.setOrBuiltIn = setIdx;
            gr.bindingOrLoc = d.binding;
            int const slot = filair::findSharedGlobalSlot(
                    dict, gr, false, isDepthDescriptor(d.type));
            EXPECT_GE(slot, static_cast<int>(filair::SGLOB_FIRST_RESOURCE))
                    << label << " set=" << int(setIdx) << " binding=" << int(d.binding);
            EXPECT_LT(slot, static_cast<int>(filair::kSharedGlobalCount))
                    << label << " set=" << int(setIdx) << " binding=" << int(d.binding);
        }
    };
    checkLayout(descriptor_sets::getPerViewDescriptorSetLayout(
            MaterialDomain::SURFACE, true, true, true, false), 0u, "perView-PCF");
    checkLayout(descriptor_sets::getPerViewDescriptorSetLayout(
            MaterialDomain::SURFACE, true, true, true, true), 0u, "perView-VSM");
    checkLayout(descriptor_sets::getSsrVariantLayout(), 0u, "perView-SSR");
    checkLayout(descriptor_sets::getPerViewDescriptorSetLayoutWithVariant(
            Variant(Variant::SPECIAL_SSR_VARIANT), MaterialDomain::SURFACE, true, true, true),
            0u, "perView-SSR-variant");
    checkLayout(descriptor_sets::getPerRenderableLayout(), 1u, "perRenderable");

    // SibGenerator across Variant{}, Variant::S2D, Variant::SPECIAL_SSR_VARIANT.
    for (Variant v : { Variant{}, Variant(Variant::S2D), Variant(Variant::SPECIAL_SSR_VARIANT) }) {
        SamplerInterfaceBlock const& sib = SibGenerator::getPerViewSib(v);
        for (auto const& s : sib.getSamplerInfoList()) {
            filair::GlobalRecord gr{};
            gr.storageClass = static_cast<uint8_t>(spv::StorageClass::UniformConstant);
            gr.flags = filair::GF_HAS_SET_BND;
            gr.setOrBuiltIn = 0u;
            gr.bindingOrLoc = s.binding;
            bool const isDepth = (s.format == SamplerInterfaceBlock::Format::SHADOW);
            int const slot = filair::findSharedGlobalSlot(dict, gr, false, isDepth);
            EXPECT_GE(slot, static_cast<int>(filair::SGLOB_FIRST_RESOURCE));
            EXPECT_LT(slot, static_cast<int>(filair::kSharedGlobalCount));
        }
    }
    for (auto const& s : SibGenerator::getPerRenderableSib(Variant{}).getSamplerInfoList()) {
        filair::GlobalRecord gr{};
        gr.storageClass = static_cast<uint8_t>(spv::StorageClass::UniformConstant);
        gr.flags = filair::GF_HAS_SET_BND;
        gr.setOrBuiltIn = 1u;
        gr.bindingOrLoc = s.binding;
        int const slot = filair::findSharedGlobalSlot(
                dict, gr, false, s.format == SamplerInterfaceBlock::Format::SHADOW);
        EXPECT_GE(slot, static_cast<int>(filair::SGLOB_FIRST_RESOURCE));
        EXPECT_LT(slot, static_cast<int>(filair::kSharedGlobalCount));
    }

    // shadowMap at (0, 6) splits into distinct depth (26) vs non-depth (27) slots.
    filair::GlobalRecord shadowGr{};
    shadowGr.storageClass = static_cast<uint8_t>(spv::StorageClass::UniformConstant);
    shadowGr.flags = filair::GF_HAS_SET_BND;
    shadowGr.setOrBuiltIn = 0u;
    shadowGr.bindingOrLoc = 6u;
    int const depthSlot = filair::findSharedGlobalSlot(dict, shadowGr, false, true);
    int const vsmSlot = filair::findSharedGlobalSlot(dict, shadowGr, false, false);
    EXPECT_EQ(depthSlot, 26);
    EXPECT_EQ(vsmSlot, 27);
    EXPECT_NE(depthSlot, vsmSlot);
}

TEST_F(UirEncoderTest, SharedIdDictionarySsrHistoryCollisionFallback) {
    filair::SharedIdDictionary const& dict = getFilamentSharedIdDictionary();
    filair::GlobalRecord ssrGr{};
    ssrGr.storageClass = static_cast<uint8_t>(spv::StorageClass::UniformConstant);
    ssrGr.flags = filair::GF_HAS_SET_BND;
    ssrGr.setOrBuiltIn = 0u;
    ssrGr.bindingOrLoc = 10u;
    ssrGr.valueTypeId = filair::TYPE_SIMG_2D_ARR;
    filair::GlobalRecord histGr = ssrGr;
    histGr.valueTypeId = filair::TYPE_SIMG_2D;

    EXPECT_EQ(filair::findSharedGlobalSlot(dict, ssrGr, false, false), 31);
    EXPECT_EQ(filair::findSharedGlobalSlot(dict, histGr, false, false), 31);

    std::string const spvSsrArr = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpName %ssr "frameUniforms_ssr"
        OpDecorate %out Location 0
        OpDecorate %ssr DescriptorSet 0
        OpDecorate %ssr Binding 10
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v3 = OpTypeVector %f32 3
        %v4 = OpTypeVector %f32 4
        %img = OpTypeImage %f32 2D 0 1 0 1 Unknown
        %simg = OpTypeSampledImage %img
        %ptr_s = OpTypePointer UniformConstant %simg
        %ptr_o = OpTypePointer Output %v4
        %ssr = OpVariable %ptr_s UniformConstant
        %out = OpVariable %ptr_o Output
        %f0 = OpConstant %f32 0.0
        %c3 = OpConstantComposite %v3 %f0 %f0 %f0
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %ld = OpLoad %simg %ssr
        %t = OpImageSampleExplicitLod %v4 %ld %c3 Lod %f0
        OpStore %out %t
        OpReturn
        OpFunctionEnd
    )";

    std::string const spvSsrHist = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpName %ssr "frameUniforms_ssr"
        OpDecorate %out Location 0
        OpDecorate %ssr DescriptorSet 0
        OpDecorate %ssr Binding 10
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v2 = OpTypeVector %f32 2
        %v4 = OpTypeVector %f32 4
        %img = OpTypeImage %f32 2D 0 0 0 1 Unknown
        %simg = OpTypeSampledImage %img
        %ptr_s = OpTypePointer UniformConstant %simg
        %ptr_o = OpTypePointer Output %v4
        %ssr = OpVariable %ptr_s UniformConstant
        %out = OpVariable %ptr_o Output
        %f0 = OpConstant %f32 0.0
        %c2 = OpConstantComposite %v2 %f0 %f0
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %ld = OpLoad %simg %ssr
        %t = OpImageSampleExplicitLod %v4 %ld %c2 Lod %f0
        OpStore %out %t
        OpReturn
        OpFunctionEnd
    )";

    std::vector<uint32_t> bin0, bin1;
    std::string log;
    ASSERT_TRUE(assembleSpirv(spvSsrArr, bin0, log)) << log;
    ASSERT_TRUE(assembleSpirv(spvSsrHist, bin1, log)) << log;

    InputEntry e0{};
    e0.model = ShaderModel::MOBILE;
    e0.variant = Variant{};
    e0.stage = ShaderStage::FRAGMENT;
    e0.spirv = std::move(bin0);

    InputEntry e1{};
    e1.model = ShaderModel::MOBILE;
    e1.variant = Variant(Variant::SPECIAL_SSR_VARIANT);
    e1.stage = ShaderStage::FRAGMENT;
    e1.spirv = std::move(bin1);

    MaterialInfo info{};
    EncodeOptions opts{};
    opts.targetApiMask = filair::API_OPENGL | filair::API_VULKAN | filair::API_METAL;
    opts.optimization = MaterialBuilder::Optimization::PERFORMANCE;
    opts.emitMetalSideband = false;
    opts.verifyRoundTrip = true;

    EncodedUirPackage encoded{};
    std::string err;
    ASSERT_TRUE(encodeMaterialToUir(info, { std::move(e0), std::move(e1) }, opts, encoded, err))
            << err;

    filair::UirPackageView view;
    ASSERT_TRUE(view.parse(encoded.uirBytes.data(), encoded.uirBytes.size()));
    ASSERT_EQ(view.entryCount(), 2u);

    auto findSet0Bind10 = [&](uint32_t entryIdx) -> int32_t {
        filair::EntryRecord const& e = view.entry(entryIdx);
        for (uint32_t i = 0u; i < e.ifaceCount; ++i) {
            uint16_t const gid = view.ifaceGlobalId(e.ifaceStart + i);
            filair::GlobalRecord const& g = view.global(gid);
            if ((g.flags & filair::GF_HAS_SET_BND) != 0u &&
                g.setOrBuiltIn == 0u && g.bindingOrLoc == 10u) {
                return static_cast<int32_t>(gid);
            }
        }
        return -1;
    };

    int32_t const gid0 = findSet0Bind10(0u);
    int32_t const gid1 = findSet0Bind10(1u);
    EXPECT_EQ(gid0, 31);
    // Slot 64 is occupied by the fragment Output (Location 0); colliding ssrHistory falls back to
    // material-local slot 65 (>= kMaterialGlobalBase).
    EXPECT_GE(gid1, static_cast<int32_t>(filair::kMaterialGlobalBase));
    EXPECT_EQ(gid1, 65);
    EXPECT_NE(gid0, gid1);
    EXPECT_EQ(view.global(static_cast<uint16_t>(gid0)).valueTypeId, filair::TYPE_SIMG_2D_ARR);
    EXPECT_EQ(view.global(static_cast<uint16_t>(gid1)).valueTypeId, filair::TYPE_SIMG_2D);

    for (uint32_t i = 0u; i < 2u; ++i) {
        filair::RehydrateOptions ro{};
        std::vector<uint32_t> spv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, i, ro, spv));
        EXPECT_TRUE(validateSpirv(spv, log)) << log;
        filair::TextBuffer glsl, msl;
        EXPECT_TRUE(filair::rehydrateGlsl(view, i, ro, glsl));
        EXPECT_TRUE(filair::rehydrateMsl(view, i, ro, msl));
    }
}

// ============================================================================
// Group 2 — End-to-end MaterialBuilder::useUniversalIr(true) & synthetic checks
// ============================================================================

TEST_F(UirEncoderTest, RoundTripSurfaceLitAndUnlit) {
    // Lit material with Metal requested -> MAT_UIRS present.
    {
        MaterialBuilder builder;
        builder.name("uir_lit")
                .shading(Shading::LIT)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::ALL)
                .variantFilter(kFilterAll &
                        ~static_cast<UserVariantFilterMask>(
                                UserVariantFilterBit::DIRECTIONAL_LIGHTING))
                .useUniversalIr(true, false)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = vec4(0.8, 0.2, 0.1, 1.0);
                        material.roughness = 0.5;
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
        EXPECT_GT(parsed.view.mslProfileCount(), 0u);
        validateGraphicsPackage(parsed.view, /*isPostProcess=*/false);
    }

    // Unlit material across Platform::ALL without Metal -> MAT_UIRS absent.
    {
        MaterialBuilder builder;
        builder.name("uir_unlit_all")
                .shading(Shading::UNLIT)
                .platform(MaterialBuilder::Platform::ALL)
                .targetApi(MaterialBuilder::TargetApi::OPENGL |
                           MaterialBuilder::TargetApi::VULKAN)
                .variantFilter(kFilterAll)
                .useUniversalIr(true, false)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = vec4(0.2, 0.6, 0.9, 1.0);
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/false, parsed);
        EXPECT_EQ(parsed.view.mslProfileCount(), 0u);
        EXPECT_EQ(parsed.view.mslDescCount(), 0u);
        EXPECT_GE(parsed.view.findEntry(1u, 0u, 0u), 0);
        EXPECT_GE(parsed.view.findEntry(2u, 0u, 0u), 0);
        validateGraphicsPackage(parsed.view, /*isPostProcess=*/false);
    }
}

TEST_F(UirEncoderTest, RoundTripSurfaceInstancedAndMultiviewStereo) {
    UserVariantFilterMask const filter = kFilterAll &
            ~static_cast<UserVariantFilterMask>(UserVariantFilterBit::STE);

    // Instanced stereo (+ ClipDistance fixup).
    {
        MaterialBuilder builder;
        builder.name("uir_stereo_instanced")
                .shading(Shading::UNLIT)
                .stereoscopicType(StereoscopicType::INSTANCED)
                .stereoscopicEyeCount(2)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::ALL)
                .variantFilter(filter)
                .useUniversalIr(true, false)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = vec4(1.0);
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
        int32_t const steVs = parsed.view.findEntry(1u, Variant::STE, 0u);
        ASSERT_GE(steVs, 0);
        EXPECT_NE(parsed.view.entry(static_cast<uint32_t>(steVs)).featureFlags &
                filair::FEAT_USES_CLIP_DISTANCE, 0u);
        validateGraphicsPackage(parsed.view, /*isPostProcess=*/false);
    }

    // Multiview stereo (gl_ViewIndex).
    {
        MaterialBuilder builder;
        builder.name("uir_stereo_multiview")
                .shading(Shading::UNLIT)
                .stereoscopicType(StereoscopicType::MULTIVIEW)
                .stereoscopicEyeCount(2)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::ALL)
                .variantFilter(filter)
                .useUniversalIr(true, false)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = vec4(1.0);
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
        int32_t const steVs = parsed.view.findEntry(1u, Variant::STE, 0u);
        ASSERT_GE(steVs, 0);
        EXPECT_NE(parsed.view.entry(static_cast<uint32_t>(steVs)).featureFlags &
                filair::FEAT_USES_MULTIVIEW, 0u);
        validateGraphicsPackage(parsed.view, /*isPostProcess=*/false);
    }
}

TEST_F(UirEncoderTest, RoundTripSurfaceSkinningMorphingPushConstants) {
    UserVariantFilterMask const filter = kFilterAll &
            ~static_cast<UserVariantFilterMask>(UserVariantFilterBit::SKINNING);
    MaterialBuilder builder;
    builder.name("uir_skinning")
            .shading(Shading::UNLIT)
            .platform(MaterialBuilder::Platform::MOBILE)
            .targetApi(MaterialBuilder::TargetApi::ALL)
            .variantFilter(filter)
            .useUniversalIr(true, false)
            .material(R"(
                void material(inout MaterialInputs material) {
                    prepareMaterial(material);
                    material.baseColor = vec4(0.5, 0.5, 0.5, 1.0);
                }
            )");
    Package const pkg = builder.build(*mJs);
    ParsedUirChunks parsed;
    extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);

    int32_t const sknVs = parsed.view.findEntry(1u, Variant::SKN, 0u);
    ASSERT_GE(sknVs, 0);
    filair::EntryRecord const& entry = parsed.view.entry(static_cast<uint32_t>(sknVs));
    bool foundPushConst = false;
    for (uint32_t i = 0u; i < entry.ifaceCount; ++i) {
        uint16_t const gid = parsed.view.ifaceGlobalId(entry.ifaceStart + i);
        filair::GlobalRecord const& g = parsed.view.global(gid);
        if (g.storageClass == static_cast<uint8_t>(spv::StorageClass::PushConstant)) {
            EXPECT_EQ(gid, filair::SGLOB_FIRST_RESOURCE);
            foundPushConst = true;
        }
    }
    EXPECT_TRUE(foundPushConst);
    validateGraphicsPackage(parsed.view, /*isPostProcess=*/false);
}

TEST_F(UirEncoderTest, RoundTripSurfaceVsmShadowsAndSsr) {
    // Shadow-receiving / VSM variants (base = 0x00 and S2D = 0x20; SRE is a spec constant).
    {
        UserVariantFilterMask const filter = kFilterAll &
                ~(static_cast<UserVariantFilterMask>(UserVariantFilterBit::SHADOW_RECEIVER) |
                  static_cast<UserVariantFilterMask>(UserVariantFilterBit::VSM));
        MaterialBuilder builder;
        builder.name("uir_vsm")
                .shading(Shading::LIT)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::ALL)
                .variantFilter(filter)
                .useUniversalIr(true, false)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = vec4(0.7, 0.7, 0.7, 1.0);
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
        EXPECT_GE(parsed.view.findEntry(1u, 0u, 1u), 0);
        EXPECT_GE(parsed.view.findEntry(1u, Variant::S2D, 1u), 0);
        EXPECT_LT(parsed.view.findEntry(1u, Variant::SRE, 1u), 0);
        EXPECT_LT(parsed.view.findEntry(1u, Variant::S2D | Variant::SRE, 1u), 0);
        validateGraphicsPackage(parsed.view, /*isPostProcess=*/false);
    }

    // SSR (Variant::SPECIAL_SSR_VARIANT = 0x39).
    {
        UserVariantFilterMask const filter = kFilterAll &
                ~static_cast<UserVariantFilterMask>(UserVariantFilterBit::SSR);
        MaterialBuilder builder;
        builder.name("uir_ssr")
                .shading(Shading::LIT)
                .reflectionMode(ReflectionMode::SCREEN_SPACE)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::ALL)
                .variantFilter(filter)
                .useUniversalIr(true, false)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = vec4(0.9, 0.9, 0.9, 1.0);
                        material.roughness = 0.2;
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
        EXPECT_GE(parsed.view.findEntry(1u, Variant::SPECIAL_SSR_VARIANT, 1u), 0);
        validateGraphicsPackage(parsed.view, /*isPostProcess=*/false);
    }
}

TEST_F(UirEncoderTest, RoundTripSurfaceExternalSamplerAndSpecIdOver64) {
    // SAMPLER_EXTERNAL.
    {
        MaterialBuilder builder;
        builder.name("uir_external_sampler")
                .shading(Shading::UNLIT)
                .require(VertexAttribute::UV0)
                .parameter("video", SamplerType::SAMPLER_EXTERNAL)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::ALL)
                .variantFilter(kFilterAll)
                .useUniversalIr(true, false)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = texture(materialParams_video, getUV0());
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
        int32_t const fsIdx = parsed.view.findEntry(1u, 0u, 1u);
        ASSERT_GE(fsIdx, 0);
        bool foundExternal = false;
        filair::EntryRecord const& fsEntry = parsed.view.entry(static_cast<uint32_t>(fsIdx));
        for (uint32_t i = 0u; i < fsEntry.ifaceCount; ++i) {
            uint16_t const gid = parsed.view.ifaceGlobalId(fsEntry.ifaceStart + i);
            if ((parsed.view.global(gid).flags & filair::GF_EXTERNAL_2D) != 0u) {
                foundExternal = true;
            }
        }
        EXPECT_TRUE(foundExternal);

        filair::RehydrateOptions esOpts{};
        filair::TextBuffer esGlsl;
        ASSERT_TRUE(filair::rehydrateGlsl(parsed.view, static_cast<uint32_t>(fsIdx),
                esOpts, esGlsl));
        EXPECT_NE(std::string_view(esGlsl.data(), esGlsl.size()).find("samplerExternalOES"),
                std::string_view::npos);

        filair::RehydrateOptions dtOpts{};
        dtOpts.forceDesktopGlsl = true;
        filair::TextBuffer dtGlsl;
        ASSERT_TRUE(filair::rehydrateGlsl(parsed.view, static_cast<uint32_t>(fsIdx),
                dtOpts, dtGlsl));
        EXPECT_EQ(std::string_view(dtGlsl.data(), dtGlsl.size()).find("samplerExternalOES"),
                std::string_view::npos);
        validateGraphicsPackage(parsed.view, /*isPostProcess=*/false);
    }

    // User spec constants starting at constant_id = 32; 69 constants puts c68 at specId = 100.
    {
        MaterialBuilder builder;
        builder.name("uir_spec_id_100")
                .shading(Shading::UNLIT)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::ALL)
                .variantFilter(kFilterAll)
                .useUniversalIr(true, false);
        std::vector<std::string> names;
        names.reserve(69u);
        for (int i = 0; i < 69; ++i) {
            names.push_back("c" + std::to_string(i));
            builder.constant(names.back().c_str(), MaterialBuilder::ConstantType::FLOAT, 0.5f);
        }
        builder.material(R"(
            void material(inout MaterialInputs material) {
                prepareMaterial(material);
                material.baseColor = vec4(
                        materialConstants_c0, materialConstants_c68, 0.0, 1.0);
            }
        )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
        int32_t const fsIdx = parsed.view.findEntry(1u, 0u, 1u);
        ASSERT_GE(fsIdx, 0);
        auto const specs = verifyEntrySpecConstSlice(
                parsed.view, parsed.view.entry(static_cast<uint32_t>(fsIdx)));
        bool saw32 = false;
        bool saw100 = false;
        for (auto const& [cid, specId] : specs) {
            (void) cid;
            saw32 |= (specId == 32u);
            saw100 |= (specId == 100u);
        }
        EXPECT_TRUE(saw32);
        EXPECT_TRUE(saw100);
        validateGraphicsPackage(parsed.view, /*isPostProcess=*/false);
    }

    // Synthetic upper boundary check: SpecId = 65535 (uint16_t max).
    {
        std::string const spv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %sc SpecId 65535
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %ptr_o = OpTypePointer Output %v4
            %out = OpVariable %ptr_o Output
            %sc = OpSpecConstant %f32 1.0
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %v = OpCompositeConstruct %v4 %sc %sc %sc %sc
            OpStore %out %v
            OpReturn
            OpFunctionEnd
        )";
        EncodedUirPackage enc{};
        std::string err;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err)) << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        auto const specs = verifyEntrySpecConstSlice(view, view.entry(0u));
        ASSERT_EQ(specs.size(), 1u);
        EXPECT_EQ(specs[0].second, 65535u);
    }
}

TEST_F(UirEncoderTest, RoundTripPostProcessFxaaGatherAndSubpass) {
    // fxaa-style + uvToRenderTargetUV + getFragCoord -> SPEC_ID_FLIP_RT_Y (2046) in VS & FS.
    {
        MaterialBuilder builder;
        builder.name("uir_pp_fxaa")
                .materialDomain(MaterialDomain::POST_PROCESS)
                .parameter("colorBuffer", SamplerType::SAMPLER_2D)
                .variable(MaterialBuilder::Variable::CUSTOM0, "uv")
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::ALL)
                .useUniversalIr(true, false)
                .materialVertex(R"(
                    void postProcessVertex(inout PostProcessVertexInputs postProcess) {
                        postProcess.uv.xy = uvToRenderTargetUV(postProcess.normalizedUV);
                    }
                )")
                .material(R"(
                    void postProcess(inout PostProcessInputs postProcess) {
                        highp vec2 uv = variable_uv.xy;
                        highp vec2 fc = getFragCoord(vec2(1280.0, 720.0));
                        vec4 c0 = textureLod(materialParams_colorBuffer, uv, 0.0);
                        vec4 c1 = textureLodOffset(
                                materialParams_colorBuffer, uv, 0.0, ivec2(1, 0));
                        postProcess.color = mix(c0, c1, clamp(fc.x * 0.001, 0.0, 1.0));
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
        int32_t const vsIdx = parsed.view.findEntry(1u, 0u, 0u);
        int32_t const fsIdx = parsed.view.findEntry(1u, 0u, 1u);
        ASSERT_GE(vsIdx, 0);
        ASSERT_GE(fsIdx, 0);
        auto hasSpecId = [&](int32_t idx, uint16_t targetId) {
            auto const specs = verifyEntrySpecConstSlice(
                    parsed.view, parsed.view.entry(static_cast<uint32_t>(idx)));
            for (auto const& [cid, sid] : specs) {
                (void) cid;
                if (sid == targetId) {
                    return true;
                }
            }
            return false;
        };
        EXPECT_TRUE(hasSpecId(vsIdx, filair::SPEC_ID_FLIP_RT_Y));
        EXPECT_TRUE(hasSpecId(fsIdx, filair::SPEC_ID_FLIP_RT_Y));
        validateGraphicsPackage(parsed.view, /*isPostProcess=*/true);
    }

    // textureGather -> SPEC_ID_EMULATE_TEXTURE_GATHER (2045) + FEAT_USES_TEX_GATHER.
    {
        MaterialBuilder builder;
        builder.name("uir_pp_gather")
                .materialDomain(MaterialDomain::POST_PROCESS)
                .parameter("color", SamplerType::SAMPLER_2D)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::ALL)
                .useUniversalIr(true, false)
                .material(R"(
                    void postProcess(inout PostProcessInputs postProcess) {
                        highp vec2 uv = vec2(0.5);
                        vec4 a = filament_textureGatherLodOffset(materialParams_color, uv, 0);
                        vec4 b = filament_textureGatherFetch(materialParams_color, uv, 1);
                        vec4 c, d;
                        filament_textureGatherFetchRG(materialParams_color, uv, c, d);
                        postProcess.color = a + b + c + d;
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
        int32_t const fsIdx = parsed.view.findEntry(1u, 0u, 1u);
        ASSERT_GE(fsIdx, 0);
        filair::EntryRecord const& fsEntry = parsed.view.entry(static_cast<uint32_t>(fsIdx));
        EXPECT_NE(fsEntry.featureFlags & filair::FEAT_USES_TEX_GATHER, 0u);
        auto const specs = verifyEntrySpecConstSlice(parsed.view, fsEntry);
        bool saw2045 = false;
        for (auto const& [cid, sid] : specs) {
            (void) cid;
            saw2045 |= (sid == filair::SPEC_ID_EMULATE_TEXTURE_GATHER);
        }
        EXPECT_TRUE(saw2045);
        validateGraphicsPackage(parsed.view, /*isPostProcess=*/true);
    }

    // Subpass / framebuffer fetch on POST_PROCESS (VULKAN | METAL avoids GL symbol table bug).
    {
        MaterialBuilder builder;
        builder.name("uir_pp_subpass")
                .materialDomain(MaterialDomain::POST_PROCESS)
                .subpass(SubpassType::SUBPASS_INPUT, SamplerFormat::FLOAT,
                        MaterialBuilder::ParameterPrecision::MEDIUM, "colorBuffer")
                .output(MaterialBuilder::VariableQualifier::OUT,
                        MaterialBuilder::OutputTarget::COLOR,
                        MaterialBuilder::Precision::DEFAULT,
                        MaterialBuilder::OutputType::FLOAT4, "dummy", 0)
                .output(MaterialBuilder::VariableQualifier::OUT,
                        MaterialBuilder::OutputTarget::COLOR,
                        MaterialBuilder::Precision::DEFAULT,
                        MaterialBuilder::OutputType::FLOAT4, "outColor", 1)
                .enableFramebufferFetch()
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::VULKAN |
                           MaterialBuilder::TargetApi::METAL)
                .useUniversalIr(true, false)
                .material(R"(
                    void postProcess(inout PostProcessInputs postProcess) {
                        postProcess.outColor = subpassLoad(materialParams_colorBuffer);
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
        int32_t const fsIdx = parsed.view.findEntry(1u, 0u, 1u);
        ASSERT_GE(fsIdx, 0);
        EXPECT_NE(parsed.view.entry(static_cast<uint32_t>(fsIdx)).featureFlags &
                filair::FEAT_USES_SUBPASS, 0u);
        validateGraphicsPackage(parsed.view, /*isPostProcess=*/true);

        filair::TextBuffer mslBuf;
        ASSERT_TRUE(filair::rehydrateMsl(parsed.view, static_cast<uint32_t>(fsIdx),
                filair::RehydrateOptions{}, mslBuf));
        std::string_view const mslSv(mslBuf.data(), mslBuf.size());
        EXPECT_NE(mslSv.find("float4 materialParams_colorBuffer [[color(0)]]"),
                std::string_view::npos) << mslSv;
        EXPECT_EQ(mslSv.find("spvDescriptorSet2.materialParams_colorBuffer"),
                std::string_view::npos) << mslSv;
        EXPECT_EQ(mslSv.find("spvDescriptorSetBuffer2"), std::string_view::npos) << mslSv;
        EXPECT_EQ(mslSv.find("gl_FragCoord"), std::string_view::npos) << mslSv;
    }

    // Coexisting MaterialParams UBO + subpassInput at (set=2, binding=0) across -O and -g
    // (regression test for D3 + D4, mirroring customResolveAsSubpass.mat).
    for (MaterialBuilder::Optimization const opt : {
            MaterialBuilder::Optimization::PERFORMANCE,
            MaterialBuilder::Optimization::NONE }) {
        MaterialBuilder builder;
        builder.name("uir_pp_custom_resolve_subpass")
                .materialDomain(MaterialDomain::POST_PROCESS)
                .parameter("direction", UniformType::FLOAT,
                        MaterialBuilder::ParameterPrecision::LOW)
                .subpass(SubpassType::SUBPASS_INPUT, SamplerFormat::FLOAT,
                        MaterialBuilder::ParameterPrecision::MEDIUM, "colorBuffer")
                .output(MaterialBuilder::VariableQualifier::OUT,
                        MaterialBuilder::OutputTarget::COLOR,
                        MaterialBuilder::Precision::DEFAULT,
                        MaterialBuilder::OutputType::FLOAT4, "tonemappedOutput", 0)
                .enableFramebufferFetch()
                .platform(MaterialBuilder::Platform::ALL)
                .targetApi(MaterialBuilder::TargetApi::VULKAN |
                           MaterialBuilder::TargetApi::METAL)
                .optimization(opt)
                .useUniversalIr(true, false)
                .material(R"(
                    void postProcess(inout PostProcessInputs postProcess) {
                        vec4 c = subpassLoad(materialParams_colorBuffer);
                        float d = materialParams.direction;
                        postProcess.tonemappedOutput = c / (1.0 + d * max(c.r, max(c.g, c.b)));
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
        validateGraphicsPackage(parsed.view, /*isPostProcess=*/true);

        for (uint8_t const model : { uint8_t(1u), uint8_t(2u) }) {
            int32_t const vsIdx = parsed.view.findEntry(model, 0u, 0u);
            int32_t const fsIdx = parsed.view.findEntry(model, 0u, 1u);
            ASSERT_GE(vsIdx, 0);
            ASSERT_GE(fsIdx, 0);
            filair::RehydrateOptions ro{};
            ro.forceDesktopGlsl = (model == 2u);
            filair::TextBuffer vsGlsl, fsGlsl;
            ASSERT_TRUE(filair::rehydrateGlsl(
                    parsed.view, static_cast<uint32_t>(vsIdx), ro, vsGlsl));
            ASSERT_TRUE(filair::rehydrateGlsl(
                    parsed.view, static_cast<uint32_t>(fsIdx), ro, fsGlsl));
            EXPECT_TRUE(linkGlslPair(
                    std::string_view(vsGlsl.data(), vsGlsl.size()),
                    std::string_view(fsGlsl.data(), fsGlsl.size()),
                    (model == 2u) ? 410 : 300));

            filair::TextBuffer mslBuf;
            ASSERT_TRUE(filair::rehydrateMsl(parsed.view, static_cast<uint32_t>(fsIdx),
                    filair::RehydrateOptions{}, mslBuf));
            std::string_view const mslSv(mslBuf.data(), mslBuf.size());
            EXPECT_NE(mslSv.find("constant MaterialParams* materialParams [[id(0)]];"),
                    std::string_view::npos) << mslSv;
            EXPECT_NE(mslSv.find("float4 materialParams_colorBuffer [[color(0)]]"),
                    std::string_view::npos) << mslSv;
            EXPECT_NE(mslSv.find("float4 output_tonemappedOutput [[color(0)]];"),
                    std::string_view::npos) << mslSv;
            EXPECT_EQ(mslSv.find("spvDescriptorSet2.materialParams_colorBuffer"),
                    std::string_view::npos) << mslSv;
            EXPECT_EQ(mslSv.find("materialParams_colorBuffer._f0"),
                    std::string_view::npos) << mslSv;
        }
    }
}

TEST_F(UirEncoderTest, RoundTripSimpleComputeContract) {
    // Subcase A: Compute shader without compute built-in references.
    {
        BufferInterfaceBlock ssbo = BufferInterfaceBlock::Builder()
                .name("OutBuf")
                .target(BufferInterfaceBlock::Target::SSBO)
                .alignment(BufferInterfaceBlock::Alignment::std430)
                .add({{ "values", 4, UniformType::FLOAT4, Precision::HIGH }})
                .build();
        MaterialBuilder builder;
        builder.name("uir_compute_const")
                .materialDomain(MaterialDomain::COMPUTE)
                .groupSize({ 8, 8, 1 })
                .buffer(std::move(ssbo))
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::VULKAN |
                           MaterialBuilder::TargetApi::METAL)
                .useUniversalIr(true, false)
                .material(R"(
                    void compute() {
                        outBuf.values[0] = vec4(1.0, 2.0, 3.0, 4.0);
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
        ASSERT_EQ(parsed.view.entryCount(), 1u);
        filair::EntryRecord const& entry = parsed.view.entry(0u);
        EXPECT_EQ(entry.stage, 2u);
        EXPECT_NE(entry.auxMetaIdx, 0xFFFFu);

        for (filair::SpecConstMode mode : {
                filair::SpecConstMode::FOLD_AND_PRUNE,
                filair::SpecConstMode::NATIVE }) {
            filair::RehydrateOptions opts{};
            opts.specMode = mode;
            uint32_t gs[3] = { 0u, 0u, 0u };
            ASSERT_TRUE(parsed.view.getComputeGroupSize(0u, opts, gs));
            EXPECT_EQ(gs[0], 8u);
            EXPECT_EQ(gs[1], 8u);
            EXPECT_EQ(gs[2], 1u);

            std::vector<uint32_t> spv;
            ASSERT_TRUE(filair::rehydrateSpirv(parsed.view, 0u, opts, spv));
            std::string log, disasm;
            EXPECT_TRUE(validateSpirv(spv, log)) << log;
            ASSERT_TRUE(disassembleSpirv(spv, disasm));
            EXPECT_NE(disasm.find("LocalSize 8 8 1"), std::string::npos);

            filair::TextBuffer msl;
            msl.assign("stale");
            EXPECT_FALSE(filair::rehydrateMsl(parsed.view, 0u, opts, msl));
            EXPECT_TRUE(msl.empty());
        }

        // Without compute built-ins, UirToGlsl returns true without local_size_*.
        for (GlslTarget const& target : kAllGlslTargets) {
            filair::RehydrateOptions opts{};
            opts.forceDesktopGlsl = target.forceDesktop;
            opts.es310 = target.es310;
            filair::TextBuffer glsl;
            ASSERT_TRUE(filair::rehydrateGlsl(parsed.view, 0u, opts, glsl));
            std::string_view const sv(glsl.data(), glsl.size());
            EXPECT_EQ(sv.rfind(target.promotedHeader, 0), 0u);
            EXPECT_EQ(sv.find("local_size_"), std::string_view::npos);
        }
    }

    // Subcase B: Compute shader reading gl_GlobalInvocationID.
    {
        BufferInterfaceBlock ssbo = BufferInterfaceBlock::Builder()
                .name("OutBuf")
                .target(BufferInterfaceBlock::Target::SSBO)
                .alignment(BufferInterfaceBlock::Alignment::std430)
                .add({{ "values", 4, UniformType::FLOAT4, Precision::HIGH }})
                .build();
        MaterialBuilder builder;
        builder.name("uir_compute_gid")
                .materialDomain(MaterialDomain::COMPUTE)
                .groupSize({ 4, 2, 1 })
                .buffer(std::move(ssbo))
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::VULKAN)
                .useUniversalIr(true, false)
                .material(R"(
                    void compute() {
                        uint idx = gl_GlobalInvocationID.x & 3u;
                        outBuf.values[idx] = vec4(float(idx), 0.0, 0.0, 1.0);
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/false, parsed);
        ASSERT_EQ(parsed.view.entryCount(), 1u);
        EXPECT_EQ(parsed.view.entry(0u).stage, 2u);

        for (filair::SpecConstMode mode : {
                filair::SpecConstMode::FOLD_AND_PRUNE,
                filair::SpecConstMode::NATIVE }) {
            filair::RehydrateOptions opts{};
            opts.specMode = mode;
            uint32_t gs[3] = { 0u, 0u, 0u };
            ASSERT_TRUE(parsed.view.getComputeGroupSize(0u, opts, gs));
            EXPECT_EQ(gs[0], 4u);
            EXPECT_EQ(gs[1], 2u);
            EXPECT_EQ(gs[2], 1u);

            std::vector<uint32_t> spv;
            ASSERT_TRUE(filair::rehydrateSpirv(parsed.view, 0u, opts, spv));
            std::string log, disasm;
            EXPECT_TRUE(validateSpirv(spv, log)) << log;
            ASSERT_TRUE(disassembleSpirv(spv, disasm));
            EXPECT_NE(disasm.find("LocalSize 4 2 1"), std::string::npos);
            EXPECT_NE(disasm.find("GlobalInvocationId"), std::string::npos);

            filair::TextBuffer msl;
            msl.assign("stale");
            EXPECT_FALSE(filair::rehydrateMsl(parsed.view, 0u, opts, msl));
            EXPECT_TRUE(msl.empty());
        }

        // UirToGlsl does not support compute built-ins in irVersion = 1 -> returns false on all 4.
        for (GlslTarget const& target : kAllGlslTargets) {
            filair::RehydrateOptions opts{};
            opts.forceDesktopGlsl = target.forceDesktop;
            opts.es310 = target.es310;
            filair::TextBuffer glsl;
            glsl.assign("stale");
            EXPECT_FALSE(filair::rehydrateGlsl(parsed.view, 0u, opts, glsl));
            EXPECT_TRUE(glsl.empty());
        }
    }
}

TEST_F(UirEncoderTest, EiffChunkAlignmentAllResiduesAndParse) {
    // Produce a real encoded MAT_UIR + MAT_UIRS payload so UirPackageView::parse() runs on each.
    std::string const minFs = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %f1 = OpConstant %f32 1.0
        %c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
        %main = OpFunction %void None %fn
        %bb = OpLabel
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )";
    EncodedUirPackage enc{};
    std::string err;
    ASSERT_TRUE(encodeSingleSpirv(minFs, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE, enc, err,
            /*emitMetalSideband=*/true, filair::API_METAL)) << err;
    ASSERT_FALSE(enc.uirBytes.empty());
    ASSERT_GE(enc.sidebandBytes.size(), 4u);
    ASSERT_EQ(enc.sidebandBytes[0], 1u); // profileCount = 1 (non-zero first byte)

    auto flattenAligned = [](filamat::ChunkContainer const& writer,
            std::vector<uint64_t>& storage, size_t& outSize) -> uint8_t* {
        outSize = writer.getSize();
        storage.assign((outSize + 7u) / 8u, 0xAAAAAAAAAAAAAAAAull);
        auto* raw = reinterpret_cast<uint8_t*>(storage.data());
        Flattener flattener(raw);
        EXPECT_EQ(writer.flatten(flattener), outSize);
        return raw;
    };

    // Standalone MAT_UIRS: 12-byte chunk header places payload start at offset 12 == 4 (mod 8).
    // Alignment 4 MUST write 0 leading zero pad bytes (not 4).
    {
        filamat::ChunkContainer writer;
        writer.push<MaterialUirSidebandChunk>(std::vector<uint8_t>(enc.sidebandBytes));
        std::vector<uint64_t> storage;
        size_t totalSize = 0u;
        uint8_t* const buf = flattenAligned(writer, storage, totalSize);

        filaflat::ChunkContainer reader(buf, totalSize);
        ASSERT_TRUE(reader.parse());
        filaflat::ChunkContainer::ChunkDesc desc{};
        ASSERT_TRUE(reader.hasChunk(ChunkType::MaterialUirSideband, &desc));
        size_t const startOff = static_cast<size_t>(desc.start - buf);
        EXPECT_EQ(startOff, 12u);
        EXPECT_EQ(startOff % 8u, 4u);
        EXPECT_EQ(desc.size, enc.sidebandBytes.size());
        EXPECT_EQ(std::memcmp(desc.start, enc.sidebandBytes.data(), enc.sidebandBytes.size()), 0);
    }

    // Full residue sweep k = 0..7: MAT_NAME (12 + k + 1) + next header (12) => offset = 25 + k.
    // Covers every residue 0..7 (mod 8); k == 3 hits offset 28 == 4 (mod 8).
    for (size_t k = 0u; k < 8u; ++k) {
        std::string const spacer(k, 'x');
        size_t const expectedStart = 25u + k;

        filamat::ChunkContainer uirWriter;
        uirWriter.emplace<const char*>(ChunkType::MaterialName, spacer.c_str());
        uirWriter.push<MaterialUirChunk>(std::vector<uint8_t>(enc.uirBytes));
        std::vector<uint64_t> uirStorage;
        size_t uirTotal = 0u;
        uint8_t* const uirBuf = flattenAligned(uirWriter, uirStorage, uirTotal);

        filaflat::ChunkContainer uirReader(uirBuf, uirTotal);
        ASSERT_TRUE(uirReader.parse());
        filaflat::ChunkContainer::ChunkDesc uirDesc{};
        ASSERT_TRUE(uirReader.hasChunk(ChunkType::MaterialUir, &uirDesc));
        size_t const uirStart = static_cast<size_t>(uirDesc.start - uirBuf);
        size_t const expectedUirPad = (8u - (expectedStart % 8u)) % 8u;
        EXPECT_EQ(uirStart, expectedStart);
        EXPECT_EQ((uirStart + expectedUirPad) % 8u, 0u);
        EXPECT_EQ(uirDesc.size, expectedUirPad + enc.uirBytes.size());
        for (size_t i = 0u; i < expectedUirPad; ++i) {
            EXPECT_EQ(uirDesc.start[i], 0u);
        }
        EXPECT_EQ(std::memcmp(uirDesc.start + expectedUirPad,
                enc.uirBytes.data(), enc.uirBytes.size()), 0);

        filamat::ChunkContainer sbWriter;
        sbWriter.emplace<const char*>(ChunkType::MaterialName, spacer.c_str());
        sbWriter.push<MaterialUirSidebandChunk>(std::vector<uint8_t>(enc.sidebandBytes));
        std::vector<uint64_t> sbStorage;
        size_t sbTotal = 0u;
        uint8_t* const sbBuf = flattenAligned(sbWriter, sbStorage, sbTotal);

        filaflat::ChunkContainer sbReader(sbBuf, sbTotal);
        ASSERT_TRUE(sbReader.parse());
        filaflat::ChunkContainer::ChunkDesc sbDesc{};
        ASSERT_TRUE(sbReader.hasChunk(ChunkType::MaterialUirSideband, &sbDesc));
        size_t const sbStart = static_cast<size_t>(sbDesc.start - sbBuf);
        size_t const expectedSbPad = (4u - (expectedStart % 4u)) % 4u;
        EXPECT_EQ(sbStart, expectedStart);
        EXPECT_EQ((sbStart + expectedSbPad) % 4u, 0u);
        EXPECT_LE(expectedSbPad, 3u);
        EXPECT_EQ(sbDesc.size, expectedSbPad + enc.sidebandBytes.size());
        if (k == 3u) {
            EXPECT_EQ(sbStart, 28u);
            EXPECT_EQ(sbStart % 8u, 4u);
            EXPECT_EQ(expectedSbPad, 0u);
        }
        for (size_t i = 0u; i < expectedSbPad; ++i) {
            EXPECT_EQ(sbDesc.start[i], 0u);
        }
        EXPECT_EQ(std::memcmp(sbDesc.start + expectedSbPad,
                enc.sidebandBytes.data(), enc.sidebandBytes.size()), 0);

        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(uirDesc.start, uirDesc.size, sbDesc.start, sbDesc.size))
                << "parse failed at residue k=" << k;
        EXPECT_EQ(view.mslProfileCount(), 1u);
    }
}

TEST_F(UirEncoderTest, DynamicClipControlFieldResolution) {
    // 1. Dynamically compute clipControl field index from UibGenerator::getPerViewUib().
    auto const& perViewFields = UibGenerator::getPerViewUib().getFieldInfoList();
    int expectedFieldIdx = -1;
    for (size_t i = 0u; i < perViewFields.size(); ++i) {
        if (std::string_view(perViewFields[i].name.c_str()) == "clipControl") {
            expectedFieldIdx = static_cast<int>(i);
            break;
        }
    }
    ASSERT_GE(expectedFieldIdx, 0);

    MaterialBuilder builder;
    builder.name("uir_clip_ctrl")
            .shading(Shading::UNLIT)
            .platform(MaterialBuilder::Platform::MOBILE)
            .targetApi(MaterialBuilder::TargetApi::VULKAN)
            .variantFilter(kFilterAll)
            .useUniversalIr(true, false)
            .material(R"(
                void material(inout MaterialInputs material) {
                    prepareMaterial(material);
                    material.baseColor = vec4(1.0);
                }
            )");
    Package const pkg = builder.build(*mJs);
    ParsedUirChunks parsed;
    extractAndVerifyUirChunks(pkg, /*expectSideband=*/false, parsed);
    int32_t const vsIdx = parsed.view.findEntry(1u, 0u, 0u);
    ASSERT_GE(vsIdx, 0);
    IrScanSummary const realScan = scanEntryIr(parsed.view, static_cast<uint32_t>(vsIdx));
    EXPECT_FALSE(realScan.streamDesync);
    ASSERT_FALSE(realScan.clipFixups.empty());
    for (auto const& cf : realScan.clipFixups) {
        ASSERT_GT(cf.uboGlobIdxPlus1, 0u);
        uint16_t const uboGlobId = static_cast<uint16_t>(cf.uboGlobIdxPlus1 - 1u);
        filair::GlobalRecord const& gr = parsed.view.global(uboGlobId);
        EXPECT_EQ(gr.setOrBuiltIn, 0u);
        EXPECT_EQ(gr.bindingOrLoc, 0u);
        EXPECT_EQ(cf.vecFieldIdx, static_cast<uint32_t>(expectedFieldIdx));
    }

    // 2. Synthetic shifted clipControl field index = 3 on both shared (0,0) and local (2,5) UBOs.
    auto checkSynthetic = [&](uint32_t setIdx, uint32_t bindIdx, uint32_t expectedUboGlobPlus1) {
        std::string const spv =
                "OpCapability Shader\n"
                "OpMemoryModel Logical GLSL450\n"
                "OpEntryPoint Vertex %main \"main\" %pos_in %gl_PerVertex\n"
                "OpName %fixup \"filament_uirClipSpaceFixup\"\n"
                "OpName %ubo_var \"u\"\n"
                "OpMemberDecorate %pv_t 0 BuiltIn Position\n"
                "OpDecorate %pv_t Block\n"
                "OpDecorate %pos_in Location 0\n"
                "OpMemberDecorate %ubo_t 0 Offset 0\n"
                "OpMemberDecorate %ubo_t 1 Offset 16\n"
                "OpMemberDecorate %ubo_t 2 Offset 32\n"
                "OpMemberDecorate %ubo_t 3 Offset 48\n"
                "OpDecorate %ubo_t Block\n"
                "OpDecorate %ubo_var DescriptorSet " + std::to_string(setIdx) + "\n"
                "OpDecorate %ubo_var Binding " + std::to_string(bindIdx) + "\n"
                "%void = OpTypeVoid\n"
                "%fn_main = OpTypeFunction %void\n"
                "%f32 = OpTypeFloat 32\n"
                "%i32 = OpTypeInt 32 1\n"
                "%v2 = OpTypeVector %f32 2\n"
                "%v4 = OpTypeVector %f32 4\n"
                "%fn_fix = OpTypeFunction %v4 %v4 %v2\n"
                "%pv_t = OpTypeStruct %v4\n"
                "%ptr_pv = OpTypePointer Output %pv_t\n"
                "%ptr_pv_f = OpTypePointer Output %v4\n"
                "%ptr_in = OpTypePointer Input %v4\n"
                "%ubo_t = OpTypeStruct %v4 %v4 %v4 %v2\n"
                "%ptr_ubo = OpTypePointer Uniform %ubo_t\n"
                "%ptr_ubo_v2 = OpTypePointer Uniform %v2\n"
                "%gl_PerVertex = OpVariable %ptr_pv Output\n"
                "%pos_in = OpVariable %ptr_in Input\n"
                "%ubo_var = OpVariable %ptr_ubo Uniform\n"
                "%i0 = OpConstant %i32 0\n"
                "%i3 = OpConstant %i32 3\n"
                "%fixup = OpFunction %v4 None %fn_fix\n"
                "%p = OpFunctionParameter %v4\n"
                "%cc = OpFunctionParameter %v2\n"
                "%fbb = OpLabel\n"
                "%py = OpCompositeExtract %f32 %p 1\n"
                "%ny = OpFNegate %f32 %py\n"
                "%r = OpCompositeInsert %v4 %ny %p 1\n"
                "OpReturnValue %r\n"
                "OpFunctionEnd\n"
                "%main = OpFunction %void None %fn_main\n"
                "%mbb = OpLabel\n"
                "%pos = OpLoad %v4 %pos_in\n"
                "%cc_ptr = OpAccessChain %ptr_ubo_v2 %ubo_var %i3\n"
                "%cc_val = OpLoad %v2 %cc_ptr\n"
                "%fixed = OpFunctionCall %v4 %fixup %pos %cc_val\n"
                "%out_ptr = OpAccessChain %ptr_pv_f %gl_PerVertex %i0\n"
                "OpStore %out_ptr %fixed\n"
                "OpReturn\n"
                "OpFunctionEnd\n";

        EncodedUirPackage enc{};
        std::string err;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::VERTEX,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err,
                false, filair::API_OPENGL | filair::API_VULKAN)) << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        IrScanSummary const scan = scanEntryIr(view, 0u);
        EXPECT_FALSE(scan.streamDesync);
        ASSERT_EQ(scan.clipFixups.size(), 1u);
        EXPECT_EQ(scan.clipFixups[0].uboGlobIdxPlus1, expectedUboGlobPlus1);
        uint16_t const uboGlob = static_cast<uint16_t>(scan.clipFixups[0].uboGlobIdxPlus1 - 1u);
        filair::GlobalRecord const& uboRec = view.global(uboGlob);
        EXPECT_EQ(uboRec.storageClass, static_cast<uint8_t>(spv::StorageClass::Uniform));
        EXPECT_EQ(uboRec.setOrBuiltIn, setIdx);
        EXPECT_EQ(uboRec.bindingOrLoc, bindIdx);
        EXPECT_EQ(scan.clipFixups[0].vecFieldIdx, 3u);

        filair::RehydrateOptions ro{};
        filair::TextBuffer glsl;
        ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, ro, glsl));
        std::string_view const glslSv(glsl.data(), glsl.size());
        EXPECT_NE(glslSv.find("_f3.x"), std::string_view::npos) << glslSv;
        EXPECT_NE(glslSv.find("_f3.y"), std::string_view::npos) << glslSv;

        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, ro, reSpv));
        std::string valLog;
        EXPECT_TRUE(validateSpirv(reSpv, valLog)) << valLog;
    };

    checkSynthetic(0u, 0u, 18u); // shared FrameUniforms slot 17 -> +1 = 18
    checkSynthetic(2u, 5u, 66u); // Input loc 0 takes slot 64; local UBO (2,5) takes 65 -> +1 = 66
}

TEST_F(UirEncoderTest, DebugOptimizationPreservationAndLodBias) {
    char const* const kSurfaceCode = R"(
        void material(inout MaterialInputs material) {
            prepareMaterial(material);
            vec4 a = texture(materialParams_albedo, getUV0());
            vec4 b = vec4(0.25, 0.5, 0.75, 1.0);
            vec4 c = a + b;
            material.baseColor = c * vec4(0.5);
        }
    )";

    auto makeSurfaceFl0 = [&](MaterialBuilder::Optimization opt) {
        PeekableMaterialBuilder b;
        b.name("uir_fl0_debug")
                .shading(Shading::UNLIT)
                .featureLevel(FeatureLevel::FEATURE_LEVEL_0)
                .require(VertexAttribute::UV0)
                .parameter("albedo", SamplerType::SAMPLER_2D)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::VULKAN)
                .variantFilter(kFilterAll)
                .optimization(opt)
                .useUniversalIr(true, false)
                .material(kSurfaceCode);
        return b;
    };

    Package const pkgNone = makeSurfaceFl0(MaterialBuilder::Optimization::NONE).build(*mJs);
    Package const pkgPerf = makeSurfaceFl0(MaterialBuilder::Optimization::PERFORMANCE).build(*mJs);
    ParsedUirChunks parsedNone, parsedPerf;
    extractAndVerifyUirChunks(pkgNone, false, parsedNone);
    extractAndVerifyUirChunks(pkgPerf, false, parsedPerf);

    auto const bytesNone = copyChunkBytes(parsedNone.uirDesc);
    auto const bytesPerf = copyChunkBytes(parsedPerf.uirDesc);
    EXPECT_NE(bytesNone, bytesPerf);

    int32_t const fsNone = parsedNone.view.findEntry(1u, 0u, 1u);
    int32_t const fsPerf = parsedPerf.view.findEntry(1u, 0u, 1u);
    ASSERT_GE(fsNone, 0);
    ASSERT_GE(fsPerf, 0);
    uint16_t const localsNone = parsedNone.view.func(
            parsedNone.view.entry(static_cast<uint32_t>(fsNone)).rootFuncId).localVarCount;
    uint16_t const localsPerf = parsedPerf.view.func(
            parsedPerf.view.entry(static_cast<uint32_t>(fsPerf)).rootFuncId).localVarCount;
    EXPECT_GT(localsNone, localsPerf);

    // peek() re-entry preserves optimization(NONE), and subsequent optimization() updates it.
    PeekableMaterialBuilder::PropertyList props{};
    props[size_t(MaterialBuilder::Property::BASE_COLOR)] = true;
    PeekableMaterialBuilder::CodeGenParams const cgParams{
        ShaderModel::MOBILE,
        MaterialBuilder::TargetApi::OPENGL,
        MaterialBuilder::TargetLanguage::GLSL,
        FeatureLevel::FEATURE_LEVEL_0
    };
    {
        PeekableMaterialBuilder b = makeSurfaceFl0(MaterialBuilder::Optimization::NONE);
        std::string const peeked = b.peek(ShaderStage::FRAGMENT, cgParams, props);
        EXPECT_FALSE(peeked.empty());
        Package const pkgAfterPeek = b.build(*mJs);
        ParsedUirChunks parsedAfterPeek;
        extractAndVerifyUirChunks(pkgAfterPeek, false, parsedAfterPeek);
        EXPECT_EQ(copyChunkBytes(parsedAfterPeek.uirDesc), bytesNone);
    }
    {
        PeekableMaterialBuilder b = makeSurfaceFl0(MaterialBuilder::Optimization::NONE);
        (void) b.peek(ShaderStage::FRAGMENT, cgParams, props);
        b.optimization(MaterialBuilder::Optimization::PERFORMANCE);
        Package const pkgUpdated = b.build(*mJs);
        ParsedUirChunks parsedUpdated;
        extractAndVerifyUirChunks(pkgUpdated, false, parsedUpdated);
        EXPECT_EQ(copyChunkBytes(parsedUpdated.uirDesc), bytesPerf);
    }

    // Rehydrated -g UIR retains biased implicit-LOD sample in SPIR-V and GLSL.
    {
        filair::RehydrateOptions ro{};
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(
                parsedNone.view, static_cast<uint32_t>(fsNone), ro, reSpv));
        std::string valLog, disasm;
        EXPECT_TRUE(validateSpirv(reSpv, valLog)) << valLog;
        ASSERT_TRUE(disassembleSpirv(reSpv, disasm));
        size_t const samplePos = disasm.find("OpImageSampleImplicitLod");
        ASSERT_NE(samplePos, std::string::npos) << disasm;
        size_t const lineEnd = disasm.find('\n', samplePos);
        std::string_view const line = std::string_view(disasm).substr(
                samplePos, lineEnd - samplePos);
        EXPECT_NE(line.find("Bias"), std::string_view::npos) << line;

        filair::TextBuffer glsl;
        ASSERT_TRUE(filair::rehydrateGlsl(
                parsedNone.view, static_cast<uint32_t>(fsNone), ro, glsl));
        std::string_view const glslSv(glsl.data(), glsl.size());
        EXPECT_EQ(countFirstCallArgs(glslSv, "texture"), 3) << glslSv;

        int32_t const vsNone = parsedNone.view.findEntry(1u, 0u, 0u);
        ASSERT_GE(vsNone, 0);
        filair::TextBuffer vsGlsl;
        ASSERT_TRUE(filair::rehydrateGlsl(
                parsedNone.view, static_cast<uint32_t>(vsNone), ro, vsGlsl));
        EXPECT_TRUE(linkGlslPair(
                std::string_view(vsGlsl.data(), vsGlsl.size()), glslSv, 300));
    }

    // -g surface material with Metal sideband also rehydrates cleanly to MSL without undeclared _g.
    {
        PeekableMaterialBuilder b = makeSurfaceFl0(MaterialBuilder::Optimization::NONE);
        b.targetApi(MaterialBuilder::TargetApi::VULKAN | MaterialBuilder::TargetApi::METAL);
        Package const pkgMtl = b.build(*mJs);
        ParsedUirChunks parsedMtl;
        extractAndVerifyUirChunks(pkgMtl, /*expectSideband=*/true, parsedMtl);
        for (uint8_t const st : { uint8_t(0u), uint8_t(1u) }) {
            int32_t const idx = parsedMtl.view.findEntry(1u, 0u, st);
            ASSERT_GE(idx, 0);
            filair::TextBuffer mslBuf;
            ASSERT_TRUE(filair::rehydrateMsl(parsedMtl.view, static_cast<uint32_t>(idx),
                    filair::RehydrateOptions{}, mslBuf));
            std::string_view const mslSv(mslBuf.data(), mslBuf.size());
            EXPECT_EQ(mslSv.find("_g"), std::string_view::npos) << mslSv;
        }
    }

    // Raw pre-strip SPIR-V from compileToRawSpirv() carries OpName %filament_lodBias + Bias.
    {
        MaterialInfo info{};
        info.shading = Shading::UNLIT;
        info.featureLevel = FeatureLevel::FEATURE_LEVEL_0;
        info.requiredAttributes.set(VertexAttribute::UV0);
        info.sib = SamplerInterfaceBlock::Builder()
                .name("materialParams")
                .stageFlags(ShaderStageFlags::FRAGMENT)
                .add("albedo", 0u, SamplerType::SAMPLER_2D, SamplerFormat::FLOAT,
                        Precision::MEDIUM)
                .build();
        MaterialBuilder::VariableList vars{};
        MaterialBuilder::OutputList outs{};
        MaterialBuilder::PreprocessorDefineList defs{};
        MaterialBuilder::ConstantList consts{};
        MaterialBuilder::PushConstantList pushes{};
        ShaderGenerator const sg(props, vars, outs, defs, consts, pushes,
                utils::CString(kSurfaceCode), 0u, utils::CString(""), 0u,
                MaterialDomain::SURFACE);
        std::string const rawGlsl = sg.createSurfaceFragmentProgram(
                ShaderModel::MOBILE, MaterialBuilder::TargetApi::VULKAN,
                MaterialBuilder::TargetLanguage::SPIRV, FeatureLevel::FEATURE_LEVEL_0,
                info, Variant{}, Interpolation::SMOOTH, kFilterAll, 1u,
                /*universalIr=*/true);
        ASSERT_FALSE(rawGlsl.empty());

        GLSLPostProcessor const post(MaterialBuilder::Optimization::NONE,
                MaterialBuilder::Workarounds::NONE, 0u);
        GLSLPostProcessor::Config cfg{};
        cfg.variant = Variant{};
        cfg.variantFilter = kFilterAll;
        cfg.targetApi = MaterialBuilder::TargetApi::VULKAN;
        cfg.targetLanguage = MaterialBuilder::TargetLanguage::SPIRV;
        cfg.workarounds = MaterialBuilder::Workarounds::NONE;
        cfg.shaderType = ShaderStage::FRAGMENT;
        cfg.shaderModel = ShaderModel::MOBILE;
        cfg.featureLevel = FeatureLevel::FEATURE_LEVEL_0;
        cfg.domain = MaterialDomain::SURFACE;
        cfg.materialInfo = &info;

        SpirvBlob rawSpv;
        ASSERT_TRUE(post.compileToRawSpirv(rawGlsl, cfg, rawSpv));
        std::string rawDisasm;
        ASSERT_TRUE(disassembleSpirv(rawSpv, rawDisasm, SPV_BINARY_TO_TEXT_OPTION_NO_HEADER));
        EXPECT_NE(rawDisasm.find("OpName"), std::string::npos);
        EXPECT_NE(rawDisasm.find("\"filament_lodBias\""), std::string::npos);
        size_t const samplePos = rawDisasm.find("OpImageSampleImplicitLod");
        ASSERT_NE(samplePos, std::string::npos);
        size_t const lineEnd = rawDisasm.find('\n', samplePos);
        EXPECT_NE(std::string_view(rawDisasm).substr(samplePos, lineEnd - samplePos).find("Bias"),
                std::string_view::npos);
    }

    // POST_PROCESS + enableFramebufferFetch() preserves optimization(NONE) across prepare/peek.
    {
        auto makePpFb = [](MaterialBuilder::Optimization opt) {
            PeekableMaterialBuilder b;
            b.name("uir_pp_fbfetch_debug")
                    .materialDomain(MaterialDomain::POST_PROCESS)
                    .subpass(SubpassType::SUBPASS_INPUT, SamplerFormat::FLOAT,
                            MaterialBuilder::ParameterPrecision::MEDIUM, "colorBuffer")
                    .output(MaterialBuilder::VariableQualifier::OUT,
                            MaterialBuilder::OutputTarget::COLOR,
                            MaterialBuilder::Precision::DEFAULT,
                            MaterialBuilder::OutputType::FLOAT4, "dummy", 0)
                    .output(MaterialBuilder::VariableQualifier::OUT,
                            MaterialBuilder::OutputTarget::COLOR,
                            MaterialBuilder::Precision::DEFAULT,
                            MaterialBuilder::OutputType::FLOAT4, "outColor", 1)
                    .enableFramebufferFetch()
                    .platform(MaterialBuilder::Platform::MOBILE)
                    .targetApi(MaterialBuilder::TargetApi::VULKAN)
                    .optimization(opt)
                    .useUniversalIr(true, false)
                    .material(R"(
                        void postProcess(inout PostProcessInputs postProcess) {
                            vec4 x = subpassLoad(materialParams_colorBuffer);
                            vec4 y = x + vec4(0.1);
                            postProcess.outColor = y * vec4(0.5);
                        }
                    )");
            return b;
        };
        Package const ppNone = makePpFb(MaterialBuilder::Optimization::NONE).build(*mJs);
        Package const ppPerf = makePpFb(MaterialBuilder::Optimization::PERFORMANCE).build(*mJs);
        ParsedUirChunks pNone, pPerf;
        extractAndVerifyUirChunks(ppNone, false, pNone);
        extractAndVerifyUirChunks(ppPerf, false, pPerf);
        EXPECT_NE(copyChunkBytes(pNone.uirDesc), copyChunkBytes(pPerf.uirDesc));

        int32_t const idxN = pNone.view.findEntry(1u, 0u, 1u);
        int32_t const idxP = pPerf.view.findEntry(1u, 0u, 1u);
        ASSERT_GE(idxN, 0);
        ASSERT_GE(idxP, 0);
        EXPECT_GT(pNone.view.func(pNone.view.entry(static_cast<uint32_t>(idxN)).rootFuncId)
                          .localVarCount,
                  pPerf.view.func(pPerf.view.entry(static_cast<uint32_t>(idxP)).rootFuncId)
                          .localVarCount);

        PeekableMaterialBuilder ppPeek = makePpFb(MaterialBuilder::Optimization::NONE);
        PeekableMaterialBuilder::PropertyList emptyProps{};
        PeekableMaterialBuilder::CodeGenParams const ppParams{
            ShaderModel::MOBILE,
            MaterialBuilder::TargetApi::VULKAN,
            MaterialBuilder::TargetLanguage::SPIRV,
            FeatureLevel::FEATURE_LEVEL_1
        };
        (void) ppPeek.peek(ShaderStage::FRAGMENT, ppParams, emptyProps);
        Package const ppAfter = ppPeek.build(*mJs);
        ParsedUirChunks pAfter;
        extractAndVerifyUirChunks(ppAfter, false, pAfter);
        EXPECT_EQ(copyChunkBytes(pAfter.uirDesc), copyChunkBytes(pNone.uirDesc));
    }

    // Isolated legacy OPENGL + enableFramebufferFetch() dual-mode check (Advisory #1).
    resetGlslang();
    {
        MaterialBuilder b;
        b.name("uir_pp_fbfetch_gl_iso")
                .materialDomain(MaterialDomain::POST_PROCESS)
                .subpass(SubpassType::SUBPASS_INPUT, SamplerFormat::FLOAT,
                        MaterialBuilder::ParameterPrecision::MEDIUM, "colorBuffer")
                .output(MaterialBuilder::VariableQualifier::OUT,
                        MaterialBuilder::OutputTarget::COLOR,
                        MaterialBuilder::Precision::DEFAULT,
                        MaterialBuilder::OutputType::FLOAT4, "dummy", 0)
                .output(MaterialBuilder::VariableQualifier::OUT,
                        MaterialBuilder::OutputTarget::COLOR,
                        MaterialBuilder::Precision::DEFAULT,
                        MaterialBuilder::OutputType::FLOAT4, "outColor", 1)
                .enableFramebufferFetch()
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::OPENGL)
                .optimization(MaterialBuilder::Optimization::NONE)
                .useUniversalIr(true, true)
                .material(R"(
                    void postProcess(inout PostProcessInputs postProcess) {
                        postProcess.outColor = subpassLoad(materialParams_colorBuffer);
                    }
                )");
        Package const pkg = b.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, false, parsed);
    }
    resetGlslang();
}

TEST_F(UirEncoderTest, ExtendedAndEscapedArrayStrideEncoding) {
    auto checkFixedArrayStride = [&](uint32_t stride, bool expectEscaped, bool expectHighByte) {
        std::string const spv =
                "OpCapability Shader\n"
                "OpMemoryModel Logical GLSL450\n"
                "OpEntryPoint Fragment %main \"main\" %out %idx_in\n"
                "OpExecutionMode %main OriginUpperLeft\n"
                "OpDecorate %out Location 0\n"
                "OpDecorate %idx_in Location 1\n"
                "OpDecorate %idx_in Flat\n"
                "OpDecorate %arr ArrayStride " + std::to_string(stride) + "\n"
                "OpMemberDecorate %blk 0 Offset 0\n"
                "OpDecorate %blk Block\n"
                "OpDecorate %ubo DescriptorSet 2\n"
                "OpDecorate %ubo Binding 0\n"
                "%void = OpTypeVoid\n"
                "%fn = OpTypeFunction %void\n"
                "%f32 = OpTypeFloat 32\n"
                "%i32 = OpTypeInt 32 1\n"
                "%u32 = OpTypeInt 32 0\n"
                "%v4 = OpTypeVector %f32 4\n"
                "%u2 = OpConstant %u32 2\n"
                "%i0 = OpConstant %i32 0\n"
                "%arr = OpTypeArray %f32 %u2\n"
                "%blk = OpTypeStruct %arr\n"
                "%ptr_u = OpTypePointer Uniform %blk\n"
                "%ptr_uf = OpTypePointer Uniform %f32\n"
                "%ptr_o = OpTypePointer Output %v4\n"
                "%ptr_i = OpTypePointer Input %i32\n"
                "%ubo = OpVariable %ptr_u Uniform\n"
                "%out = OpVariable %ptr_o Output\n"
                "%idx_in = OpVariable %ptr_i Input\n"
                "%main = OpFunction %void None %fn\n"
                "%bb = OpLabel\n"
                "%idx = OpLoad %i32 %idx_in\n"
                "%ep = OpAccessChain %ptr_uf %ubo %i0 %idx\n"
                "%val = OpLoad %f32 %ep\n"
                "%vec = OpCompositeConstruct %v4 %val %val %val %val\n"
                "OpStore %out %vec\n"
                "OpReturn\n"
                "OpFunctionEnd\n";
        EncodedUirPackage enc{};
        std::string err;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err))
                << "stride=" << stride << " err=" << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));

        bool found = false;
        for (uint32_t tid = filair::kMaterialTypeBase; tid < view.typeCount(); ++tid) {
            auto const id = static_cast<uint16_t>(tid);
            if (!view.isTypePresent(id)) {
                continue;
            }
            filair::TypeRecord const& tr = view.type(id);
            if (static_cast<filair::TypeKind>(tr.kind) == filair::TypeKind::Array) {
                found = true;
                EXPECT_EQ(view.arrayStride(tr), stride);
                if (expectEscaped) {
                    EXPECT_NE(tr.flags & filair::TF_ARRAY_STRIDE_LIT32, 0u)
                            << "stride=" << stride;
                    EXPECT_EQ(view.constLiteral32(tr.arrayStrideRaw16()), stride);
                } else {
                    EXPECT_EQ(tr.flags & filair::TF_ARRAY_STRIDE_LIT32, 0u)
                            << "stride=" << stride;
                    EXPECT_EQ(tr.widthOrDim != 0u, expectHighByte) << "stride=" << stride;
                    EXPECT_EQ(tr.arrayStrideRaw16(), stride / 4u);
                }
            }
        }
        EXPECT_TRUE(found) << "no Array TypeRecord for stride=" << stride;

        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        std::string log, disasm;
        EXPECT_TRUE(validateSpirv(reSpv, log)) << "stride=" << stride << "\n" << log;
        ASSERT_TRUE(disassembleSpirv(reSpv, disasm));
        EXPECT_NE(disasm.find("ArrayStride " + std::to_string(stride)), std::string::npos)
                << disasm;
    };

    // Inline-8 (<= 1020, 4B-aligned).
    checkFixedArrayStride(16u, false, false);
    checkFixedArrayStride(1020u, false, false);
    // Inline-16 (1024..262140, 4B-aligned).
    checkFixedArrayStride(1024u, false, true);
    checkFixedArrayStride(2048u, false, true);
    checkFixedArrayStride(filair::kMaxInlineArrayStride, false, true);
    // Escaped (> 262140 up to kMaxArrayStrideBytes = 16 MiB).
    checkFixedArrayStride(262144u, true, false);
    checkFixedArrayStride(filair::kMaxArrayStrideBytes, true, false);

    // Escaped non-4B-aligned stride (6 bytes on Int16).
    {
        std::string const spv = R"(
            OpCapability Shader
            OpCapability Int16
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out %idx_in
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %idx_in Location 1
            OpDecorate %idx_in Flat
            OpDecorate %arr ArrayStride 6
            OpMemberDecorate %blk 0 Offset 0
            OpDecorate %blk Block
            OpDecorate %ubo DescriptorSet 2
            OpDecorate %ubo Binding 0
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %i16 = OpTypeInt 16 1
            %i32 = OpTypeInt 32 1
            %u32 = OpTypeInt 32 0
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %u2 = OpConstant %u32 2
            %i0 = OpConstant %i32 0
            %arr = OpTypeArray %i16 %u2
            %blk = OpTypeStruct %arr
            %ptr_u = OpTypePointer Uniform %blk
            %ptr_u16 = OpTypePointer Uniform %i16
            %ptr_o = OpTypePointer Output %v4
            %ptr_i = OpTypePointer Input %i32
            %ubo = OpVariable %ptr_u Uniform
            %out = OpVariable %ptr_o Output
            %idx_in = OpVariable %ptr_i Input
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %idx = OpLoad %i32 %idx_in
            %ep = OpAccessChain %ptr_u16 %ubo %i0 %idx
            %v16 = OpLoad %i16 %ep
            %vf = OpConvertSToF %f32 %v16
            %vec = OpCompositeConstruct %v4 %vf %vf %vf %vf
            OpStore %out %vec
            OpReturn
            OpFunctionEnd
        )";
        EncodedUirPackage enc{};
        std::string err;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err)) << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        bool found = false;
        for (uint32_t tid = filair::kMaterialTypeBase; tid < view.typeCount(); ++tid) {
            filair::TypeRecord const& tr = view.type(static_cast<uint16_t>(tid));
            if (static_cast<filair::TypeKind>(tr.kind) == filair::TypeKind::Array) {
                found = true;
                EXPECT_NE(tr.flags & filair::TF_ARRAY_STRIDE_LIT32, 0u);
                EXPECT_EQ(view.constLiteral32(tr.arrayStrideRaw16()), 6u);
                EXPECT_EQ(view.arrayStride(tr), 6u);
            }
        }
        EXPECT_TRUE(found);
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        std::string log, disasm;
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
        ASSERT_TRUE(disassembleSpirv(reSpv, disasm));
        EXPECT_NE(disasm.find("ArrayStride 6"), std::string::npos);
    }

    // OpTypeRuntimeArray inline (<= 65535) and escaped (> 65535).
    auto checkRuntimeArrayStride = [&](uint32_t stride, bool expectEscaped) {
        std::string const spv =
                "OpCapability Shader\n"
                "OpExtension \"SPV_KHR_storage_buffer_storage_class\"\n"
                "OpMemoryModel Logical GLSL450\n"
                "OpEntryPoint GLCompute %main \"main\"\n"
                "OpExecutionMode %main LocalSize 1 1 1\n"
                "OpDecorate %rta ArrayStride " + std::to_string(stride) + "\n"
                "OpMemberDecorate %blk 0 Offset 0\n"
                "OpDecorate %blk Block\n"
                "OpDecorate %ssbo DescriptorSet 2\n"
                "OpDecorate %ssbo Binding 0\n"
                "%void = OpTypeVoid\n"
                "%fn = OpTypeFunction %void\n"
                "%f32 = OpTypeFloat 32\n"
                "%i32 = OpTypeInt 32 1\n"
                "%i0 = OpConstant %i32 0\n"
                "%f1 = OpConstant %f32 1.0\n"
                "%rta = OpTypeRuntimeArray %f32\n"
                "%blk = OpTypeStruct %rta\n"
                "%ptr_s = OpTypePointer StorageBuffer %blk\n"
                "%ptr_sf = OpTypePointer StorageBuffer %f32\n"
                "%ssbo = OpVariable %ptr_s StorageBuffer\n"
                "%main = OpFunction %void None %fn\n"
                "%bb = OpLabel\n"
                "%ep = OpAccessChain %ptr_sf %ssbo %i0 %i0\n"
                "OpStore %ep %f1\n"
                "OpReturn\n"
                "OpFunctionEnd\n";
        EncodedUirPackage enc{};
        std::string err;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::COMPUTE,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err))
                << "rta stride=" << stride << " err=" << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        bool found = false;
        for (uint32_t tid = filair::kMaterialTypeBase; tid < view.typeCount(); ++tid) {
            filair::TypeRecord const& tr = view.type(static_cast<uint16_t>(tid));
            if (static_cast<filair::TypeKind>(tr.kind) == filair::TypeKind::RuntimeArray) {
                found = true;
                EXPECT_EQ(view.arrayStride(tr), stride);
                if (expectEscaped) {
                    EXPECT_NE(tr.flags & filair::TF_ARRAY_STRIDE_LIT32, 0u);
                    EXPECT_EQ(tr.countOrNameId, 0u);
                    EXPECT_EQ(view.constLiteral32(tr.arrayStrideRaw16()), stride);
                } else {
                    EXPECT_EQ(tr.flags & filair::TF_ARRAY_STRIDE_LIT32, 0u);
                    EXPECT_EQ(tr.countOrNameId, stride);
                }
            }
        }
        EXPECT_TRUE(found);
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        std::string log, disasm;
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
        ASSERT_TRUE(disassembleSpirv(reSpv, disasm));
        EXPECT_NE(disasm.find("ArrayStride " + std::to_string(stride)), std::string::npos);
    };
    checkRuntimeArrayStride(16u, false);
    checkRuntimeArrayStride(65535u, false);
    checkRuntimeArrayStride(65540u, true);
    checkRuntimeArrayStride(131072u, true);
}

TEST_F(UirEncoderTest, ByteForByteDeterminismAndDefaultOffIdentity) {
    auto buildUnlit = [&](std::optional<bool> useUir) {
        MaterialBuilder b;
        b.name("uir_det")
                .shading(Shading::UNLIT)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::ALL)
                .variantFilter(kFilterAll)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = vec4(0.3, 0.4, 0.5, 1.0);
                    }
                )");
        if (useUir.has_value()) {
            b.useUniversalIr(*useUir, true);
        }
        return b.build(*mJs);
    };

    // Determinism with useUniversalIr(true, true).
    Package const uirA = buildUnlit(true);
    Package const uirB = buildUnlit(true);
    ParsedUirChunks pA, pB;
    extractAndVerifyUirChunks(uirA, true, pA);
    extractAndVerifyUirChunks(uirB, true, pB);
    EXPECT_EQ(copyPackageBytes(uirA), copyPackageBytes(uirB));
    EXPECT_EQ(copyChunkBytes(pA.uirDesc), copyChunkBytes(pB.uirDesc));
    EXPECT_EQ(copyChunkBytes(pA.sidebandDesc), copyChunkBytes(pB.sidebandDesc));

    // Default unset vs explicit useUniversalIr(false): zero UIR chunks and byte-identical output.
    Package const defPkg = buildUnlit(std::nullopt);
    Package const offPkg = buildUnlit(false);
    ASSERT_TRUE(defPkg.isValid());
    ASSERT_TRUE(offPkg.isValid());
    EXPECT_EQ(copyPackageBytes(defPkg), copyPackageBytes(offPkg));

    filaflat::ChunkContainer cc(offPkg.getData(), offPkg.getSize());
    ASSERT_TRUE(cc.parse());
    EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialUir));
    EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialUirSideband));
    EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialGlsl));
    EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialSpirv));
    EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialMetal));
}

TEST_F(UirEncoderTest, EmitLegacyTrueVsFalseAndWebGpuRetention) {
    char const* const kMat = R"(
        void material(inout MaterialInputs material) {
            prepareMaterial(material);
            material.baseColor = vec4(1.0, 0.5, 0.25, 1.0);
        }
    )";

    auto buildCase = [&](MaterialBuilder::TargetApi apis, FeatureLevel fl,
            bool includeEssl1, bool emitLegacy) {
        MaterialBuilder b;
        b.name("uir_legacy_matrix")
                .shading(Shading::UNLIT)
                .featureLevel(fl)
                .includeEssl1(includeEssl1)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(apis)
                .variantFilter(kFilterAll)
                .useUniversalIr(true, emitLegacy)
                .material(kMat);
        return b.build(*mJs);
    };

    // 1. emitLegacy = true, ALL (FL1): emits both legacy chunks and MAT_UIR + MAT_UIRS.
    {
        Package const pkg = buildCase(
                MaterialBuilder::TargetApi::ALL, FeatureLevel::FEATURE_LEVEL_1, false, true);
        ASSERT_TRUE(pkg.isValid());
        filaflat::ChunkContainer cc(pkg.getData(), pkg.getSize());
        ASSERT_TRUE(cc.parse());
        EXPECT_TRUE(cc.hasChunk(ChunkType::DictionaryText));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialGlsl));
        EXPECT_TRUE(cc.hasChunk(ChunkType::DictionarySpirv));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialSpirv));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialMetal));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialUir));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialUirSideband));
    }

    // 2. emitLegacy = true, OPENGL | VULKAN (FL1): omits MAT_METL & MAT_UIRS.
    {
        Package const pkg = buildCase(
                MaterialBuilder::TargetApi::OPENGL | MaterialBuilder::TargetApi::VULKAN,
                FeatureLevel::FEATURE_LEVEL_1, false, true);
        ASSERT_TRUE(pkg.isValid());
        filaflat::ChunkContainer cc(pkg.getData(), pkg.getSize());
        ASSERT_TRUE(cc.parse());
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialGlsl));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialSpirv));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialMetal));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialUir));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialUirSideband));
    }

    // 3. emitLegacy = false, ALL (FL1): skips DIC_TEXT/MAT_GLSL/MAT_SPIR/MAT_METL; keeps UIR+UIRS.
    {
        Package const pkg = buildCase(
                MaterialBuilder::TargetApi::ALL, FeatureLevel::FEATURE_LEVEL_1, false, false);
        ASSERT_TRUE(pkg.isValid());
        filaflat::ChunkContainer cc(pkg.getData(), pkg.getSize());
        ASSERT_TRUE(cc.parse());
        EXPECT_FALSE(cc.hasChunk(ChunkType::DictionaryText));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialGlsl));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialEssl1));
        EXPECT_FALSE(cc.hasChunk(ChunkType::DictionarySpirv));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialSpirv));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialMetal));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialUir));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialUirSideband));
    }

    // 4. emitLegacy = false, OPENGL | VULKAN (FL1): omits MAT_UIRS and DIC_TEXT.
    {
        Package const pkg = buildCase(
                MaterialBuilder::TargetApi::OPENGL | MaterialBuilder::TargetApi::VULKAN,
                FeatureLevel::FEATURE_LEVEL_1, false, false);
        ASSERT_TRUE(pkg.isValid());
        filaflat::ChunkContainer cc(pkg.getData(), pkg.getSize());
        ASSERT_TRUE(cc.parse());
        EXPECT_FALSE(cc.hasChunk(ChunkType::DictionaryText));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialGlsl));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialSpirv));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialMetal));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialUir));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialUirSideband));
    }

    // 5. emitLegacy = false, OPENGL + MOBILE + FL0 + includeEssl1(true): retains MAT_ESS1+DIC_TEXT.
    {
        Package const pkg = buildCase(
                MaterialBuilder::TargetApi::OPENGL, FeatureLevel::FEATURE_LEVEL_0, true, false);
        ASSERT_TRUE(pkg.isValid());
        filaflat::ChunkContainer cc(pkg.getData(), pkg.getSize());
        ASSERT_TRUE(cc.parse());
        EXPECT_TRUE(cc.hasChunk(ChunkType::DictionaryText));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialEssl1));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialGlsl));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialSpirv));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialMetal));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialUir));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialUirSideband));
    }

    // 6. emitLegacy = false, OPENGL + MOBILE + FL0 + includeEssl1(false): drops MAT_ESS1+DIC_TEXT.
    {
        Package const pkg = buildCase(
                MaterialBuilder::TargetApi::OPENGL, FeatureLevel::FEATURE_LEVEL_0, false, false);
        ASSERT_TRUE(pkg.isValid());
        filaflat::ChunkContainer cc(pkg.getData(), pkg.getSize());
        ASSERT_TRUE(cc.parse());
        EXPECT_FALSE(cc.hasChunk(ChunkType::DictionaryText));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialEssl1));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialUir));
    }

    // 7. TargetApi::WEBGPU retained under emitLegacy = false (and deprecation warning still fires).
    {
#if !defined(FILAMENT_USE_ABSEIL_LOGGING)
        ScopedLogCapture warnCap(utils::slog.w);
        ScopedLogCapture errCap(utils::slog.e);
#endif
        MaterialBuilder b;
        b.name("uir_webgpu_ret")
                .shading(Shading::UNLIT)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::WEBGPU)
                .variantFilter(kFilterAll)
                .useUniversalIr(true, false)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                    #ifdef TARGET_WEBGPU_ENVIRONMENT
                        material.baseColor = vec4(0.0, 1.0, 0.0, 1.0);
                    #else
                        material.baseColor = vec4(1.0, 0.0, 0.0, 1.0);
                    #endif
                    }
                )");
        Package const pkg = b.build(*mJs);
#if defined(FILAMENT_SUPPORTS_WEBGPU)
        ASSERT_TRUE(pkg.isValid());
        filaflat::ChunkContainer cc(pkg.getData(), pkg.getSize());
        ASSERT_TRUE(cc.parse());
        EXPECT_TRUE(cc.hasChunk(ChunkType::DictionaryText));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialWgsl));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialGlsl));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialSpirv));
        EXPECT_FALSE(cc.hasChunk(ChunkType::MaterialMetal));
        EXPECT_TRUE(cc.hasChunk(ChunkType::MaterialUir));
#else
        EXPECT_FALSE(pkg.isValid());
#if !defined(FILAMENT_USE_ABSEIL_LOGGING)
        EXPECT_NE(errCap.str().find("FILAMENT_SUPPORTS_WEBGPU"), std::string::npos)
                << errCap.str();
#endif
#endif
#if !defined(FILAMENT_USE_ABSEIL_LOGGING)
        EXPECT_EQ(countOccurrences(warnCap.str(), "TARGET_WEBGPU_ENVIRONMENT"), 1u)
                << warnCap.str();
#endif
    }
}

// ============================================================================
// Group 3 — Fail-loud negative tests
// ============================================================================

TEST_F(UirEncoderTest, RejectInvalidSpecIds) {
    auto makeSpecBool = [](std::string const& decorLine) {
        return "OpCapability Shader\n"
               "OpMemoryModel Logical GLSL450\n"
               "OpEntryPoint Fragment %main \"main\" %out\n"
               "OpExecutionMode %main OriginUpperLeft\n"
               "OpDecorate %out Location 0\n" +
               decorLine +
               "%void = OpTypeVoid\n"
               "%fn = OpTypeFunction %void\n"
               "%bool = OpTypeBool\n"
               "%f32 = OpTypeFloat 32\n"
               "%v4 = OpTypeVector %f32 4\n"
               "%ptr_o = OpTypePointer Output %v4\n"
               "%out = OpVariable %ptr_o Output\n"
               "%sc = OpSpecConstantFalse %bool\n"
               "%f0 = OpConstant %f32 0.0\n"
               "%f1 = OpConstant %f32 1.0\n"
               "%main = OpFunction %void None %fn\n"
               "%bb = OpLabel\n"
               "%sel = OpSelect %f32 %sc %f1 %f0\n"
               "%vec = OpCompositeConstruct %v4 %sel %sel %sel %f1\n"
               "OpStore %out %vec\n"
               "OpReturn\n"
               "OpFunctionEnd\n";
    };

    expectEncodeFailure(makeSpecBool("OpDecorate %sc SpecId 2032\n"), ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE,
            "SpecId 2032 is in reserved intrinsic range [2032, 2046]");
    expectEncodeFailure(makeSpecBool("OpDecorate %sc SpecId 2040\n"), ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE,
            "SpecId 2040 is in reserved intrinsic range [2032, 2046]");
    expectEncodeFailure(makeSpecBool("OpDecorate %sc SpecId 2044\n"), ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE,
            "SpecId 2044 is in reserved intrinsic range [2032, 2046]");
    expectEncodeFailure(makeSpecBool(""), ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE,
            "specialization constant is missing required SpecId decoration");
    expectEncodeFailure(makeSpecBool("OpDecorate %sc SpecId 65536\n"), ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE,
            "SpecId 65536 exceeds uint16_t");
    expectEncodeFailure(makeSpecBool("OpDecorate %sc SpecId 70000\n"), ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE,
            "SpecId 70000 exceeds uint16_t");

    // Non-bool intrinsic SpecId 2045 must also fail.
    std::string const nonBool2045 = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %sc SpecId 2045
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %u32 = OpTypeInt 32 0
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %sc = OpSpecConstant %u32 0
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %f = OpConvertUToF %f32 %sc
        %v = OpCompositeConstruct %v4 %f %f %f %f
        OpStore %out %v
        OpReturn
        OpFunctionEnd
    )";
    expectEncodeFailure(nonBool2045, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE,
            "intrinsic SpecId 2045 must be a boolean specialization constant");
}

TEST_F(UirEncoderTest, RejectSurvivingFunctionCallsAndAcceptTrivialKillHelpers) {
    // 1. DontInline helper rejected in both -O and -g, naming the callee.
    std::string const dontInlineSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpName %foo "foo"
        OpDecorate %out Location 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %f1 = OpConstant %f32 1.0
        %c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
        %foo = OpFunction %void DontInline %fn
        %fbb = OpLabel
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
        %main = OpFunction %void None %fn
        %mbb = OpLabel
        %call = OpFunctionCall %void %foo
        OpReturn
        OpFunctionEnd
    )";
    expectEncodeFailure(dontInlineSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE, "DontInline function");
    expectEncodeFailure(dontInlineSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE, "('foo', DontInline function)");

    // 2. Un-inlinable self-recursive helper rejected in both -O and -g.
    std::string const recSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %cond_in
        OpExecutionMode %main OriginUpperLeft
        OpName %rec "rec"
        OpDecorate %out Location 0
        OpDecorate %cond_in Location 1
        OpDecorate %cond_in Flat
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %i32 = OpTypeInt 32 1
        %bool = OpTypeBool
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %i32
        %out = OpVariable %ptr_o Output
        %cond_in = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %f1 = OpConstant %f32 1.0
        %c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
        %rec = OpFunction %void None %fn
        %rbb = OpLabel
        %v = OpLoad %i32 %cond_in
        %c = OpSGreaterThan %bool %v %i0
        OpSelectionMerge %rm None
        OpBranchConditional %c %rt %rm
        %rt = OpLabel
        %rc = OpFunctionCall %void %rec
        OpBranch %rm
        %rm = OpLabel
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
        %main = OpFunction %void None %fn
        %mbb = OpLabel
        %mc = OpFunctionCall %void %rec
        OpReturn
        OpFunctionEnd
    )";
    expectEncodeFailure(recSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE, "unsupported surviving OpFunctionCall");
    expectEncodeFailure(recSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE, "'rec'");

    // 3. DontInline { OpKill } helper must still be rejected.
    std::string const dontInlineKillSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %kill_fn = OpFunction %void DontInline %fn
        %kbb = OpLabel
        OpKill
        OpFunctionEnd
        %main = OpFunction %void None %fn
        %mbb = OpLabel
        %c = OpFunctionCall %void %kill_fn
        OpReturn
        OpFunctionEnd
    )";
    expectEncodeFailure(dontInlineKillSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE, "DontInline function");

    // 4. Positive -g: trivial single-block { OpKill } and { OpTerminateInvocation } helpers
    //    lower to IrOp::StmtDiscard in fragment shaders.
    auto checkTrivialDiscardHelper = [](bool useTerminate) {
        std::string const ext = useTerminate
                ? "OpExtension \"SPV_KHR_terminate_invocation\"\n"
                : "";
        std::string const termOp = useTerminate ? "OpTerminateInvocation\n" : "OpKill\n";
        std::string const spv =
                "OpCapability Shader\n" + ext +
                "OpMemoryModel Logical GLSL450\n"
                "OpEntryPoint Fragment %main \"main\" %out %in_f\n"
                "OpExecutionMode %main OriginUpperLeft\n"
                "OpDecorate %out Location 0\n"
                "OpDecorate %in_f Location 1\n"
                "%void = OpTypeVoid\n"
                "%fn = OpTypeFunction %void\n"
                "%bool = OpTypeBool\n"
                "%f32 = OpTypeFloat 32\n"
                "%v4 = OpTypeVector %f32 4\n"
                "%ptr_o = OpTypePointer Output %v4\n"
                "%ptr_i = OpTypePointer Input %f32\n"
                "%out = OpVariable %ptr_o Output\n"
                "%in_f = OpVariable %ptr_i Input\n"
                "%f0 = OpConstant %f32 0.0\n"
                "%f1 = OpConstant %f32 1.0\n"
                "%c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1\n"
                "%kill_fn = OpFunction %void None %fn\n"
                "%kbb = OpLabel\n" + termOp +
                "OpFunctionEnd\n"
                "%main = OpFunction %void None %fn\n"
                "%mbb = OpLabel\n"
                "%x = OpLoad %f32 %in_f\n"
                "%c = OpFOrdLessThan %bool %x %f0\n"
                "OpSelectionMerge %merge None\n"
                "OpBranchConditional %c %then %merge\n"
                "%then = OpLabel\n"
                "%kc = OpFunctionCall %void %kill_fn\n"
                "OpBranch %merge\n"
                "%merge = OpLabel\n"
                "OpStore %out %c4\n"
                "OpReturn\n"
                "OpFunctionEnd\n";
        EncodedUirPackage enc{};
        std::string err;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::NONE, enc, err,
                false, filair::API_OPENGL | filair::API_VULKAN)) << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        IrScanSummary const scan = scanEntryIr(view, 0u);
        EXPECT_FALSE(scan.streamDesync);
        EXPECT_GE(scan.discardCount, 1u);

        filair::RehydrateOptions ro{};
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, ro, reSpv));
        std::string valLog;
        EXPECT_TRUE(validateSpirv(reSpv, valLog)) << valLog;
        filair::TextBuffer glsl;
        ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, ro, glsl));
        EXPECT_NE(std::string_view(glsl.data(), glsl.size()).find("discard;"),
                std::string_view::npos);
    };
    checkTrivialDiscardHelper(false);
    checkTrivialDiscardHelper(true);
}

TEST_F(UirEncoderTest, RejectReservedComputeOpcodes34To40) {
    // 34: OpImageWrite
    expectEncodeFailure(R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint GLCompute %main "main"
        OpExecutionMode %main LocalSize 1 1 1
        OpDecorate %img DescriptorSet 2
        OpDecorate %img Binding 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %i32 = OpTypeInt 32 1
        %iv2 = OpTypeVector %i32 2
        %v4 = OpTypeVector %f32 4
        %img_t = OpTypeImage %f32 2D 0 0 0 2 Rgba32f
        %ptr = OpTypePointer UniformConstant %img_t
        %img = OpVariable %ptr UniformConstant
        %i0 = OpConstant %i32 0
        %c2 = OpConstantComposite %iv2 %i0 %i0
        %f1 = OpConstant %f32 1.0
        %c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %ld = OpLoad %img_t %img
        OpImageWrite %ld %c2 %c4
        OpReturn
        OpFunctionEnd
    )", ShaderStage::COMPUTE, MaterialBuilder::Optimization::PERFORMANCE,
            "StmtImageStore(34) is not implemented");

    // 35: OpControlBarrier
    expectEncodeFailure(R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint GLCompute %main "main"
        OpExecutionMode %main LocalSize 1 1 1
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %u32 = OpTypeInt 32 0
        %u2 = OpConstant %u32 2
        %u264 = OpConstant %u32 264
        %main = OpFunction %void None %fn
        %bb = OpLabel
        OpControlBarrier %u2 %u2 %u264
        OpReturn
        OpFunctionEnd
    )", ShaderStage::COMPUTE, MaterialBuilder::Optimization::PERFORMANCE,
            "StmtControlBarrier(35) is not implemented");

    // 36: OpMemoryBarrier
    expectEncodeFailure(R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint GLCompute %main "main"
        OpExecutionMode %main LocalSize 1 1 1
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %u32 = OpTypeInt 32 0
        %u1 = OpConstant %u32 1
        %u72 = OpConstant %u32 72
        %main = OpFunction %void None %fn
        %bb = OpLabel
        OpMemoryBarrier %u1 %u72
        OpReturn
        OpFunctionEnd
    )", ShaderStage::COMPUTE, MaterialBuilder::Optimization::PERFORMANCE,
            "StmtMemoryBarrier(36) is not implemented");

    // 37: OpAtomicIAdd on SSBO
    expectEncodeFailure(R"(
        OpCapability Shader
        OpExtension "SPV_KHR_storage_buffer_storage_class"
        OpMemoryModel Logical GLSL450
        OpEntryPoint GLCompute %main "main"
        OpExecutionMode %main LocalSize 1 1 1
        OpMemberDecorate %blk 0 Offset 0
        OpDecorate %blk Block
        OpDecorate %ssbo DescriptorSet 2
        OpDecorate %ssbo Binding 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %u32 = OpTypeInt 32 0
        %i32 = OpTypeInt 32 1
        %blk = OpTypeStruct %u32
        %ptr_b = OpTypePointer StorageBuffer %blk
        %ptr_u = OpTypePointer StorageBuffer %u32
        %ssbo = OpVariable %ptr_b StorageBuffer
        %i0 = OpConstant %i32 0
        %u0 = OpConstant %u32 0
        %u1 = OpConstant %u32 1
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %ep = OpAccessChain %ptr_u %ssbo %i0
        %old = OpAtomicIAdd %u32 %ep %u1 %u0 %u1
        OpReturn
        OpFunctionEnd
    )", ShaderStage::COMPUTE, MaterialBuilder::Optimization::PERFORMANCE,
            "ExprAtomicChainGlobal(37)/ExprAtomicImage(38) is not implemented");

    // 38: OpImageTexelPointer + OpAtomicIAdd (OpImageTexelPointer rejected first in body scan).
    expectEncodeFailure(R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint GLCompute %main "main"
        OpExecutionMode %main LocalSize 1 1 1
        OpDecorate %img DescriptorSet 2
        OpDecorate %img Binding 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %u32 = OpTypeInt 32 0
        %i32 = OpTypeInt 32 1
        %iv2 = OpTypeVector %i32 2
        %img_t = OpTypeImage %u32 2D 0 0 0 2 R32ui
        %ptr_img = OpTypePointer UniformConstant %img_t
        %ptr_tex = OpTypePointer Image %u32
        %img = OpVariable %ptr_img UniformConstant
        %i0 = OpConstant %i32 0
        %u0 = OpConstant %u32 0
        %u1 = OpConstant %u32 1
        %c2 = OpConstantComposite %iv2 %i0 %i0
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %tp = OpImageTexelPointer %ptr_tex %img %c2 %i0
        %old = OpAtomicIAdd %u32 %tp %u1 %u0 %u1
        OpReturn
        OpFunctionEnd
    )", ShaderStage::COMPUTE, MaterialBuilder::Optimization::PERFORMANCE,
            "OpImageTexelPointer(60)");

    // 39: OpArrayLength
    expectEncodeFailure(R"(
        OpCapability Shader
        OpExtension "SPV_KHR_storage_buffer_storage_class"
        OpMemoryModel Logical GLSL450
        OpEntryPoint GLCompute %main "main"
        OpExecutionMode %main LocalSize 1 1 1
        OpDecorate %rta ArrayStride 4
        OpMemberDecorate %blk 0 Offset 0
        OpMemberDecorate %blk 1 Offset 4
        OpDecorate %blk Block
        OpDecorate %ssbo DescriptorSet 2
        OpDecorate %ssbo Binding 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %u32 = OpTypeInt 32 0
        %i32 = OpTypeInt 32 1
        %rta = OpTypeRuntimeArray %u32
        %blk = OpTypeStruct %u32 %rta
        %ptr_b = OpTypePointer StorageBuffer %blk
        %ptr_u = OpTypePointer StorageBuffer %u32
        %ssbo = OpVariable %ptr_b StorageBuffer
        %i0 = OpConstant %i32 0
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %len = OpArrayLength %u32 %ssbo 1
        %ep = OpAccessChain %ptr_u %ssbo %i0
        OpStore %ep %len
        OpReturn
        OpFunctionEnd
    )", ShaderStage::COMPUTE, MaterialBuilder::Optimization::PERFORMANCE,
            "ExprArrayLength(39) is not implemented");

    // 40: Subgroup op (OpGroupNonUniformElect requires GroupNonUniform cap 61, caught in Phase 1b).
    expectEncodeFailure(R"(
        OpCapability Shader
        OpCapability GroupNonUniform
        OpMemoryModel Logical GLSL450
        OpEntryPoint GLCompute %main "main"
        OpExecutionMode %main LocalSize 1 1 1
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %u32 = OpTypeInt 32 0
        %u3 = OpConstant %u32 3
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %el = OpGroupNonUniformElect %bool %u3
        OpReturn
        OpFunctionEnd
    )", ShaderStage::COMPUTE, MaterialBuilder::Optimization::PERFORMANCE,
            "unsupported SPIR-V capability (61)");
}

TEST_F(UirEncoderTest, RejectUnsupportedSpecConstOps) {
    // Scalar OpQuantizeToF16 rejected by isSupportedSpecOp.
    expectEncodeFailure(R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %sc SpecId 100
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %sc = OpSpecConstant %f32 1.5
        %q = OpSpecConstantOp %f32 QuantizeToF16 %sc
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %v = OpCompositeConstruct %v4 %q %q %q %q
        OpStore %out %v
        OpReturn
        OpFunctionEnd
    )", ShaderStage::FRAGMENT, MaterialBuilder::Optimization::PERFORMANCE,
            "unsupported OpSpecConstantOp sub-opcode OpQuantizeToF16(116) with arity 1");

    // Scalar OpCompositeExtract rejected by isSupportedSpecOp.
    expectEncodeFailure(R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %sc SpecId 101
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %i32 = OpTypeInt 32 1
        %iv2 = OpTypeVector %i32 2
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %sc = OpSpecConstant %i32 3
        %i0 = OpConstant %i32 0
        %comp = OpSpecConstantComposite %iv2 %sc %i0
        %ext = OpSpecConstantOp %i32 CompositeExtract %comp 0
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %f = OpConvertSToF %f32 %ext
        %v = OpCompositeConstruct %v4 %f %f %f %f
        OpStore %out %v
        OpReturn
        OpFunctionEnd
    )", ShaderStage::FRAGMENT, MaterialBuilder::Optimization::PERFORMANCE,
            "unsupported OpSpecConstantOp sub-opcode OpCompositeExtract(81) with arity 2");

    // Vector OpSpecConstantOp rejected.
    expectEncodeFailure(R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %sc SpecId 102
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %i32 = OpTypeInt 32 1
        %iv2 = OpTypeVector %i32 2
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %sc = OpSpecConstant %i32 1
        %cv = OpSpecConstantComposite %iv2 %sc %sc
        %sum = OpSpecConstantOp %iv2 IAdd %cv %cv
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %e0 = OpCompositeExtract %i32 %sum 0
        %f = OpConvertSToF %f32 %e0
        %v = OpCompositeConstruct %v4 %f %f %f %f
        OpStore %out %v
        OpReturn
        OpFunctionEnd
    )", ShaderStage::FRAGMENT, MaterialBuilder::Optimization::PERFORMANCE,
            "OpSpecConstantOp result must be a scalar type");
}

TEST_F(UirEncoderTest, RejectArrayStrideOver16MiB) {
    expectEncodeFailure(R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %idx_in
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %idx_in Location 1
        OpDecorate %idx_in Flat
        OpDecorate %arr ArrayStride 16777220
        OpMemberDecorate %blk 0 Offset 0
        OpDecorate %blk Block
        OpDecorate %ubo DescriptorSet 2
        OpDecorate %ubo Binding 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %i32 = OpTypeInt 32 1
        %u32 = OpTypeInt 32 0
        %v4 = OpTypeVector %f32 4
        %u2 = OpConstant %u32 2
        %i0 = OpConstant %i32 0
        %arr = OpTypeArray %f32 %u2
        %blk = OpTypeStruct %arr
        %ptr_u = OpTypePointer Uniform %blk
        %ptr_uf = OpTypePointer Uniform %f32
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %i32
        %ubo = OpVariable %ptr_u Uniform
        %out = OpVariable %ptr_o Output
        %idx_in = OpVariable %ptr_i Input
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %idx = OpLoad %i32 %idx_in
        %ep = OpAccessChain %ptr_uf %ubo %i0 %idx
        %v = OpLoad %f32 %ep
        %c4 = OpCompositeConstruct %v4 %v %v %v %v
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )", ShaderStage::FRAGMENT, MaterialBuilder::Optimization::PERFORMANCE,
            "ArrayStride 16777220 is outside valid range [1, 16777216]");

    expectEncodeFailure(R"(
        OpCapability Shader
        OpExtension "SPV_KHR_storage_buffer_storage_class"
        OpMemoryModel Logical GLSL450
        OpEntryPoint GLCompute %main "main"
        OpExecutionMode %main LocalSize 1 1 1
        OpDecorate %rta ArrayStride 16777220
        OpMemberDecorate %blk 0 Offset 0
        OpDecorate %blk Block
        OpDecorate %ssbo DescriptorSet 2
        OpDecorate %ssbo Binding 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %i32 = OpTypeInt 32 1
        %i0 = OpConstant %i32 0
        %f1 = OpConstant %f32 1.0
        %rta = OpTypeRuntimeArray %f32
        %blk = OpTypeStruct %rta
        %ptr_s = OpTypePointer StorageBuffer %blk
        %ptr_sf = OpTypePointer StorageBuffer %f32
        %ssbo = OpVariable %ptr_s StorageBuffer
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %ep = OpAccessChain %ptr_sf %ssbo %i0 %i0
        OpStore %ep %f1
        OpReturn
        OpFunctionEnd
    )", ShaderStage::COMPUTE, MaterialBuilder::Optimization::PERFORMANCE,
            "ArrayStride 16777220 is outside valid range [1, 16777216]");
}

TEST_F(UirEncoderTest, RejectUnsupportedDecorateMemberDecorateAndCapability) {
    // Unknown/unsupported OpDecorate (NoContraction = 42).
    std::string const badDec = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        OpDecorate %sum NoContraction
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %f32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_i Input
        %f1 = OpConstant %f32 1.0
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %x = OpLoad %f32 %in_f
        %sum = OpFAdd %f32 %x %f1
        %v = OpCompositeConstruct %v4 %sum %sum %sum %sum
        OpStore %out %v
        OpReturn
        OpFunctionEnd
    )";
    expectEncodeFailure(badDec, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE,
            "unsupported OpDecorate decoration (42)");
    expectEncodeFailure(badDec, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE,
            "unsupported OpDecorate decoration (42)");

    // Unknown/unsupported OpMemberDecorate (NoPerspective = 13).
    expectEncodeFailure(R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_blk
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_blk Location 1
        OpDecorate %blk Block
        OpMemberDecorate %blk 0 NoPerspective
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %i32 = OpTypeInt 32 1
        %v4 = OpTypeVector %f32 4
        %blk = OpTypeStruct %v4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %blk
        %ptr_iv = OpTypePointer Input %v4
        %out = OpVariable %ptr_o Output
        %in_blk = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %ep = OpAccessChain %ptr_iv %in_blk %i0
        %v = OpLoad %v4 %ep
        OpStore %out %v
        OpReturn
        OpFunctionEnd
    )", ShaderStage::FRAGMENT, MaterialBuilder::Optimization::PERFORMANCE,
            "unsupported OpMemberDecorate decoration (13) on member 0");

    // Unknown/unsupported OpCapability (CullDistance = 33).
    expectEncodeFailure(R"(
        OpCapability Shader
        OpCapability CullDistance
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %f1 = OpConstant %f32 1.0
        %c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
        %main = OpFunction %void None %fn
        %bb = OpLabel
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )", ShaderStage::FRAGMENT, MaterialBuilder::Optimization::PERFORMANCE,
            "unsupported SPIR-V capability (33)");

    // Malformed unknown numeric capability word rejected cleanly during pre-validation.
    {
        std::vector<uint32_t> bin;
        std::string log;
        ASSERT_TRUE(assembleSpirv(R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main"
            OpExecutionMode %main OriginUpperLeft
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %main = OpFunction %void None %fn
            %bb = OpLabel
            OpReturn
            OpFunctionEnd
        )", bin, log)) << log;
        // Word 5 is OpCapability (2 words): overwrite operand with unknown ID 99999.
        ASSERT_GT(bin.size(), 6u);
        bin[6] = 99999u;
        MaterialInfo info{};
        InputEntry entry{};
        entry.stage = ShaderStage::FRAGMENT;
        entry.spirv = std::move(bin);
        EncodeOptions opts{};
        opts.targetApiMask = filair::API_VULKAN;
        EncodedUirPackage out{};
        std::string err;
        EXPECT_FALSE(encodeMaterialToUir(info, { std::move(entry) }, opts, out, err));
        EXPECT_NE(err.find("input SPIR-V 1.3 validation failed"), std::string::npos) << err;
    }
}

TEST_F(UirEncoderTest, RejectUnsupportedVariableInitializers) {
    // Module-scope Output OpVariable initializer (survives both -O and -g).
    std::string const modInitSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %f1 = OpConstant %f32 1.0
        %c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
        %out = OpVariable %ptr_o Output %c4
        %main = OpFunction %void None %fn
        %bb = OpLabel
        OpReturn
        OpFunctionEnd
    )";
    expectEncodeFailure(modInitSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE,
            "module-scope OpVariable initializers are not supported");
    expectEncodeFailure(modInitSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE,
            "module-scope OpVariable initializers are not supported");

    // Function-scope scalar initializer under -g.
    std::string const fnScalarInitSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_f = OpTypePointer Function %f32
        %out = OpVariable %ptr_o Output
        %f1 = OpConstant %f32 1.0
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %loc = OpVariable %ptr_f Function %f1
        %v = OpLoad %f32 %loc
        %c4 = OpCompositeConstruct %v4 %v %v %v %v
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )";
    expectEncodeFailure(fnScalarInitSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE,
            "function-scope OpVariable initializers are not supported");

    // Function-scope dynamically-indexed array initializer kept live under -O.
    std::string const fnArrInitSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %idx_in
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %idx_in Location 1
        OpDecorate %idx_in Flat
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %i32 = OpTypeInt 32 1
        %u32 = OpTypeInt 32 0
        %v4 = OpTypeVector %f32 4
        %u2 = OpConstant %u32 2
        %arr = OpTypeArray %f32 %u2
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %i32
        %ptr_fa = OpTypePointer Function %arr
        %ptr_ff = OpTypePointer Function %f32
        %out = OpVariable %ptr_o Output
        %idx_in = OpVariable %ptr_i Input
        %f1 = OpConstant %f32 1.0
        %f2 = OpConstant %f32 2.0
        %init = OpConstantComposite %arr %f1 %f2
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %loc = OpVariable %ptr_fa Function %init
        %idx = OpLoad %i32 %idx_in
        %ep = OpAccessChain %ptr_ff %loc %idx
        %v = OpLoad %f32 %ep
        %c4 = OpCompositeConstruct %v4 %v %v %v %v
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )";
    expectEncodeFailure(fnArrInitSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE,
            "function-scope OpVariable initializers are not supported");
}

#if !defined(FILAMENT_USE_ABSEIL_LOGGING)
TEST_F(UirEncoderTest, WarnDeprecatedTargetEnvironmentMacros) {
    constexpr std::array<char const*, 6> kAllSixMacros = {{
        "TARGET_OPENGL_ENVIRONMENT",
        "TARGET_GLES_ENVIRONMENT",
        "TARGET_GL_ENVIRONMENT",
        "TARGET_VULKAN_ENVIRONMENT",
        "TARGET_METAL_ENVIRONMENT",
        "TARGET_WEBGPU_ENVIRONMENT",
    }};

    std::string const vertCode = R"(
        void materialVertex(inout MaterialVertexInputs material) {
        #if defined(TARGET_OPENGL_ENVIRONMENT) || defined(TARGET_GLES_ENVIRONMENT) || \
            defined(TARGET_GL_ENVIRONMENT)
            float tmp = 1.0;
        #endif
        }
    )";
    std::string const fragCode = R"(
        void material(inout MaterialInputs material) {
            prepareMaterial(material);
        #if defined(TARGET_OPENGL_ENVIRONMENT) || defined(TARGET_GLES_ENVIRONMENT) || \
            defined(TARGET_GL_ENVIRONMENT) || defined(TARGET_VULKAN_ENVIRONMENT) || \
            defined(TARGET_METAL_ENVIRONMENT) || defined(TARGET_WEBGPU_ENVIRONMENT) || \
            defined(TARGET_VULKAN_ENVIRONMENT)
            material.baseColor = vec4(0.0, 1.0, 0.0, 1.0);
        #else
            material.baseColor = vec4(1.0);
        #endif
        }
    )";

    // All 6 macros referenced (with duplicates across VS & FS): warn once each even with
    // emitLegacy = false.
    {
        ScopedLogCapture warnCap(utils::slog.w);
        MaterialBuilder b;
        b.name("uir_warn_all6")
                .shading(Shading::UNLIT)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::VULKAN)
                .variantFilter(kFilterAll)
                .useUniversalIr(true, false)
                .materialVertex(vertCode.c_str())
                .material(fragCode.c_str());
        Package const pkg = b.build(*mJs);
        ASSERT_TRUE(pkg.isValid());
        std::string const warnings = warnCap.str();
        for (char const* macro : kAllSixMacros) {
            EXPECT_EQ(countOccurrences(warnings, macro), 1u)
                    << "macro=" << macro << "\nwarnings:\n" << warnings;
        }
    }

    // Identifier-boundary check: prefix/suffix substrings must NOT trigger warnings.
    {
        ScopedLogCapture warnCap(utils::slog.w);
        MaterialBuilder b;
        b.name("uir_warn_boundary")
                .shading(Shading::UNLIT)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::VULKAN)
                .variantFilter(kFilterAll)
                .useUniversalIr(true, false)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                    #if defined(MY_TARGET_OPENGL_ENVIRONMENT) || \
                        defined(TARGET_OPENGL_ENVIRONMENT_2) || \
                        defined(X_TARGET_GLES_ENVIRONMENT) || \
                        defined(TARGET_GL_ENVIRONMENT_EXT) || \
                        defined(TARGET_VULKAN_ENVIRONMENTA) || \
                        defined(CUSTOM_TARGET_METAL_ENVIRONMENT) || \
                        defined(TARGET_WEBGPU_ENVIRONMENT_1)
                        material.baseColor = vec4(0.0);
                    #else
                        material.baseColor = vec4(1.0);
                    #endif
                    }
                )");
        Package const pkg = b.build(*mJs);
        ASSERT_TRUE(pkg.isValid());
        EXPECT_EQ(warnCap.str().find("references deprecated macro"), std::string::npos)
                << warnCap.str();
    }

    // useUniversalIr(false) must emit zero deprecation warnings.
    {
        ScopedLogCapture warnCap(utils::slog.w);
        MaterialBuilder b;
        b.name("uir_warn_off")
                .shading(Shading::UNLIT)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::VULKAN)
                .variantFilter(kFilterAll)
                .useUniversalIr(false)
                .materialVertex(vertCode.c_str())
                .material(fragCode.c_str());
        Package const pkg = b.build(*mJs);
        ASSERT_TRUE(pkg.isValid());
        EXPECT_EQ(warnCap.str().find("references deprecated macro"), std::string::npos)
                << warnCap.str();
    }
}
#endif

TEST_F(UirEncoderTest, RejectSidebandAndEntryPointLimits) {
    // 1. DescriptorSet 4 with emitMetalSideband = true (and set 16 without sideband).
    auto makeUboSetSpv = [](uint32_t setIdx) {
        return "OpCapability Shader\n"
               "OpMemoryModel Logical GLSL450\n"
               "OpEntryPoint Fragment %main \"main\" %out\n"
               "OpExecutionMode %main OriginUpperLeft\n"
               "OpDecorate %out Location 0\n"
               "OpMemberDecorate %blk 0 Offset 0\n"
               "OpDecorate %blk Block\n"
               "OpDecorate %ubo DescriptorSet " + std::to_string(setIdx) + "\n"
               "OpDecorate %ubo Binding 0\n"
               "%void = OpTypeVoid\n"
               "%fn = OpTypeFunction %void\n"
               "%f32 = OpTypeFloat 32\n"
               "%i32 = OpTypeInt 32 1\n"
               "%v4 = OpTypeVector %f32 4\n"
               "%blk = OpTypeStruct %v4\n"
               "%ptr_u = OpTypePointer Uniform %blk\n"
               "%ptr_uv = OpTypePointer Uniform %v4\n"
               "%ptr_o = OpTypePointer Output %v4\n"
               "%ubo = OpVariable %ptr_u Uniform\n"
               "%out = OpVariable %ptr_o Output\n"
               "%i0 = OpConstant %i32 0\n"
               "%main = OpFunction %void None %fn\n"
               "%bb = OpLabel\n"
               "%ep = OpAccessChain %ptr_uv %ubo %i0\n"
               "%v = OpLoad %v4 %ep\n"
               "OpStore %out %v\n"
               "OpReturn\n"
               "OpFunctionEnd\n";
    };
    expectEncodeFailure(makeUboSetSpv(4u), ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE,
            "DescriptorSet 4 exceeds Metal limit (3) when emitMetalSideband is true",
            /*emitMetalSideband=*/true, filair::API_METAL);
    expectEncodeFailure(makeUboSetSpv(16u), ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE,
            "DescriptorSet 16 exceeds 4-bit limit (15)",
            /*emitMetalSideband=*/false, filair::API_VULKAN);

    std::string const minVsSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Vertex %main "main" %gl_PerVertex
        OpMemberDecorate %pv 0 BuiltIn Position
        OpDecorate %pv Block
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %i32 = OpTypeInt 32 1
        %v4 = OpTypeVector %f32 4
        %pv = OpTypeStruct %v4
        %ptr_pv = OpTypePointer Output %pv
        %ptr_pvf = OpTypePointer Output %v4
        %gl_PerVertex = OpVariable %ptr_pv Output
        %i0 = OpConstant %i32 0
        %f0 = OpConstant %f32 0.0
        %c4 = OpConstantComposite %v4 %f0 %f0 %f0 %f0
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %ep = OpAccessChain %ptr_pvf %gl_PerVertex %i0
        OpStore %ep %c4
        OpReturn
        OpFunctionEnd
    )";

    // 2. dynCounter > 3 (4 DYNAMIC_OFFSET uniform buffers).
    {
        DescriptorSets sets{};
        sets[0] = DescriptorSetInfo::with_capacity(4u);
        for (uint8_t b = 0u; b < 4u; ++b) {
            DescriptorSetLayoutDescriptor d{};
            d.type = DescriptorType::UNIFORM_BUFFER;
            d.stageFlags = ShaderStageFlags::VERTEX;
            d.binding = b;
            d.flags = DescriptorFlags::DYNAMIC_OFFSET;
            sets[0].emplace_back(utils::CString("DynUbo"), d, std::nullopt);
        }
        expectEncodeFailure(minVsSpv, ShaderStage::VERTEX,
                MaterialBuilder::Optimization::PERFORMANCE,
                "Metal dynamic-offset buffer count (4) exceeds 2-bit stageMask limit (3)",
                /*emitMetalSideband=*/true, filair::API_METAL, std::move(sets));
    }

    // 3. > 16 unique Metal sideband profiles (17 entries with distinct descriptor bindings).
    {
        std::vector<uint32_t> bin;
        std::string log;
        ASSERT_TRUE(assembleSpirv(minVsSpv, bin, log)) << log;
        std::vector<InputEntry> entries;
        entries.reserve(17u);
        for (uint8_t i = 0u; i < 17u; ++i) {
            InputEntry e{};
            e.model = ShaderModel::MOBILE;
            e.variant = Variant(i);
            e.stage = ShaderStage::VERTEX;
            e.spirv = bin;
            e.metalDescriptors[0] = DescriptorSetInfo::with_capacity(1u);
            DescriptorSetLayoutDescriptor d{};
            d.type = DescriptorType::UNIFORM_BUFFER;
            d.stageFlags = ShaderStageFlags::VERTEX;
            d.binding = i;
            e.metalDescriptors[0].emplace_back(utils::CString("U"), d, std::nullopt);
            entries.push_back(std::move(e));
        }
        MaterialInfo info{};
        EncodeOptions opts{};
        opts.targetApiMask = filair::API_METAL;
        opts.emitMetalSideband = true;
        EncodedUirPackage out{};
        std::string err;
        EXPECT_FALSE(encodeMaterialToUir(info, entries, opts, out, err));
        EXPECT_TRUE(out.uirBytes.empty());
        EXPECT_TRUE(out.sidebandBytes.empty());
        EXPECT_NE(err.find("unique Metal sideband profile count exceeds 4-bit limit (16)"),
                std::string::npos) << err;
    }

    // 4. 0 entry points (OpCapability Linkage passes spirv-val 1.3 to reach
    //    validateSingleEntryPoint).
    expectEncodeFailure(R"(
        OpCapability Shader
        OpCapability Linkage
        OpMemoryModel Logical GLSL450
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %helper = OpFunction %void None %fn
        %bb = OpLabel
        OpReturn
        OpFunctionEnd
    )", ShaderStage::VERTEX, MaterialBuilder::Optimization::PERFORMANCE,
            "expected exactly 1 OpEntryPoint, found 0");

    // 5. 2 entry points.
    expectEncodeFailure(R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Vertex %m1 "main1"
        OpEntryPoint Vertex %m2 "main2"
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %m1 = OpFunction %void None %fn
        %b1 = OpLabel
        OpReturn
        OpFunctionEnd
        %m2 = OpFunction %void None %fn
        %b2 = OpLabel
        OpReturn
        OpFunctionEnd
    )", ShaderStage::VERTEX, MaterialBuilder::Optimization::PERFORMANCE,
            "expected exactly 1 OpEntryPoint, found 2");
}

// ============================================================================
// Group 4 — CalleeMergeReturnPass, DualPrecisionPass, & tricky IR opcodes
// ============================================================================

TEST_F(UirEncoderTest, CalleeMergeReturnPassMergesCalleeWithoutWrappingMain) {
    auto extractFuncBody = [](std::string const& disasm, std::string const& name) -> std::string {
        size_t const start = disasm.find(name + " = OpFunction ");
        if (start == std::string::npos) {
            return {};
        }
        size_t const end = disasm.find("OpFunctionEnd", start);
        if (end == std::string::npos) {
            return {};
        }
        return disasm.substr(start, end - start);
    };

    std::string const spvWithKept = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f
        OpExecutionMode %main OriginUpperLeft
        OpName %main "main"
        OpName %helper "helper"
        OpName %kept "kept"
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        %void = OpTypeVoid
        %fn_main = OpTypeFunction %void
        %bool = OpTypeBool
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %fn_h = OpTypeFunction %f32 %f32
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %f32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_i Input
        %f0 = OpConstant %f32 0.0
        %f1 = OpConstant %f32 1.0
        %f2 = OpConstant %f32 2.0
        %helper = OpFunction %f32 None %fn_h
        %x = OpFunctionParameter %f32
        %h_entry = OpLabel
        %hc = OpFOrdGreaterThan %bool %x %f0
        OpSelectionMerge %h_merge None
        OpBranchConditional %hc %h_then %h_merge
        %h_then = OpLabel
        OpReturnValue %f1
        %h_merge = OpLabel
        OpReturnValue %f2
        OpFunctionEnd
        %kept = OpFunction %f32 DontInline %fn_h
        %kx = OpFunctionParameter %f32
        %k_entry = OpLabel
        %kc = OpFOrdGreaterThan %bool %kx %f0
        OpSelectionMerge %k_merge None
        OpBranchConditional %kc %k_then %k_merge
        %k_then = OpLabel
        OpReturnValue %f1
        %k_merge = OpLabel
        OpReturnValue %f2
        OpFunctionEnd
        %main = OpFunction %void None %fn_main
        %m_entry = OpLabel
        %v = OpLoad %f32 %in_f
        %r1 = OpFunctionCall %f32 %helper %v
        %r2 = OpFunctionCall %f32 %kept %r1
        %c4 = OpCompositeConstruct %v4 %r2 %r2 %r2 %r2
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )";

    std::vector<uint32_t> spv;
    std::string log;
    ASSERT_TRUE(assembleSpirv(spvWithKept, spv, log)) << log;
    ASSERT_TRUE(validateSpirv(spv, log)) << log;

    bool changed = false;
    bool hasLoop = true;
    std::string err;
    ASSERT_TRUE(runCalleeMergeReturnPass(spv, changed, hasLoop, err)) << err;
    EXPECT_TRUE(changed);
    EXPECT_FALSE(hasLoop);
    EXPECT_TRUE(err.empty());
    ASSERT_TRUE(validateSpirv(spv, log)) << log;

    std::string disasm;
    ASSERT_TRUE(disassembleSpirv(spv, disasm));
    std::string const helperBody = extractFuncBody(disasm, "%helper");
    std::string const keptBody = extractFuncBody(disasm, "%kept");
    std::string const mainBody = extractFuncBody(disasm, "%main");
    ASSERT_FALSE(helperBody.empty());
    ASSERT_FALSE(keptBody.empty());
    ASSERT_FALSE(mainBody.empty());

    EXPECT_EQ(countOccurrences(helperBody, "OpReturnValue"), 1u) << helperBody;
    EXPECT_EQ(countOccurrences(keptBody, "OpReturnValue"), 2u) << keptBody;
    EXPECT_EQ(countOccurrences(mainBody, "OpLabel"), 1u) << mainBody;
    EXPECT_EQ(countOccurrences(mainBody, "OpSwitch"), 0u) << mainBody;
    EXPECT_EQ(countOccurrences(mainBody, "OpLoopMerge"), 0u) << mainBody;

    // Encode multi-return callee end-to-end via UirEncoder: no switch/loop wrapper in main().
    std::string const spvEncodable = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        %void = OpTypeVoid
        %fn_main = OpTypeFunction %void
        %bool = OpTypeBool
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %fn_h = OpTypeFunction %f32 %f32
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %f32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_i Input
        %f0 = OpConstant %f32 0.0
        %f1 = OpConstant %f32 1.0
        %f2 = OpConstant %f32 2.0
        %helper = OpFunction %f32 None %fn_h
        %x = OpFunctionParameter %f32
        %h_entry = OpLabel
        %hc = OpFOrdGreaterThan %bool %x %f0
        OpSelectionMerge %h_merge None
        OpBranchConditional %hc %h_then %h_merge
        %h_then = OpLabel
        OpReturnValue %f1
        %h_merge = OpLabel
        OpReturnValue %f2
        OpFunctionEnd
        %main = OpFunction %void None %fn_main
        %m_entry = OpLabel
        %v = OpLoad %f32 %in_f
        %r = OpFunctionCall %f32 %helper %v
        %c4 = OpCompositeConstruct %v4 %r %r %r %r
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )";
    EncodedUirPackage enc{};
    ASSERT_TRUE(encodeSingleSpirv(spvEncodable, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE, enc, err)) << err;
    filair::UirPackageView view;
    ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
    IrScanSummary const scan = scanEntryIr(view, 0u);
    EXPECT_FALSE(scan.streamDesync);
    EXPECT_EQ(scan.rootSwitchCount, 0u);
    EXPECT_EQ(scan.rootLoopCount, 0u);
    std::vector<uint32_t> reSpv;
    ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
    EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
}

TEST_F(UirEncoderTest, CalleeMergeReturnPassLoopFallbackAndExemption) {
    // 1. Callee with early return inside OpLoopMerge -> sets outHasLoopMultiReturnCallee = true,
    //    leaves SPIR-V byte-identical, and still succeeds end-to-end via UirEncoder fallback.
    std::string const loopEarlyRet = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_n
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_n Location 1
        OpDecorate %in_n Flat
        %void = OpTypeVoid
        %fn_main = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %fn_h = OpTypeFunction %f32 %i32
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %i32
        %out = OpVariable %ptr_o Output
        %in_n = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %i1 = OpConstant %i32 1
        %i4 = OpConstant %i32 4
        %f1 = OpConstant %f32 1.0
        %f2 = OpConstant %f32 2.0
        %helper = OpFunction %f32 None %fn_h
        %n = OpFunctionParameter %i32
        %entry = OpLabel
        OpBranch %hdr
        %hdr = OpLabel
        %iv = OpPhi %i32 %i0 %entry %inext %cont
        %lt = OpSLessThan %bool %iv %i4
        OpLoopMerge %lmerge %cont None
        OpBranchConditional %lt %body %lmerge
        %body = OpLabel
        %eq = OpIEqual %bool %iv %n
        OpSelectionMerge %smerge None
        OpBranchConditional %eq %early %smerge
        %early = OpLabel
        OpReturnValue %f1
        %smerge = OpLabel
        OpBranch %cont
        %cont = OpLabel
        %inext = OpIAdd %i32 %iv %i1
        OpBranch %hdr
        %lmerge = OpLabel
        OpReturnValue %f2
        OpFunctionEnd
        %main = OpFunction %void None %fn_main
        %mbb = OpLabel
        %nv = OpLoad %i32 %in_n
        %rv = OpFunctionCall %f32 %helper %nv
        %c4 = OpCompositeConstruct %v4 %rv %rv %rv %rv
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )";
    std::vector<uint32_t> spv;
    std::string log, err;
    ASSERT_TRUE(assembleSpirv(loopEarlyRet, spv, log)) << log;
    ASSERT_TRUE(validateSpirv(spv, log)) << log;
    std::vector<uint32_t> const orig = spv;

    bool changed = true;
    bool hasLoop = false;
    ASSERT_TRUE(runCalleeMergeReturnPass(spv, changed, hasLoop, err)) << err;
    EXPECT_FALSE(changed);
    EXPECT_TRUE(hasLoop);
    EXPECT_TRUE(err.empty());
    EXPECT_EQ(spv, orig);

    EncodedUirPackage enc{};
    ASSERT_TRUE(encodeSingleSpirv(loopEarlyRet, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE, enc, err)) << err;
    filair::UirPackageView view;
    ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
    std::vector<uint32_t> reSpv;
    ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
    EXPECT_TRUE(validateSpirv(reSpv, log)) << log;

    // 2. Single-return-at-tail callee containing a loop (break only) -> exempt (hasLoop == false).
    std::string const loopTailOnly = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_n
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_n Location 1
        OpDecorate %in_n Flat
        %void = OpTypeVoid
        %fn_main = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %fn_h = OpTypeFunction %f32 %i32
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %i32
        %out = OpVariable %ptr_o Output
        %in_n = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %i1 = OpConstant %i32 1
        %i4 = OpConstant %i32 4
        %f1 = OpConstant %f32 1.0
        %helper = OpFunction %f32 None %fn_h
        %n = OpFunctionParameter %i32
        %entry = OpLabel
        OpBranch %hdr
        %hdr = OpLabel
        %iv = OpPhi %i32 %i0 %entry %inext %cont
        %lt = OpSLessThan %bool %iv %i4
        OpLoopMerge %lmerge %cont None
        OpBranchConditional %lt %body %lmerge
        %body = OpLabel
        %eq = OpIEqual %bool %iv %n
        OpSelectionMerge %smerge None
        OpBranchConditional %eq %lmerge %smerge
        %smerge = OpLabel
        OpBranch %cont
        %cont = OpLabel
        %inext = OpIAdd %i32 %iv %i1
        OpBranch %hdr
        %lmerge = OpLabel
        OpReturnValue %f1
        OpFunctionEnd
        %main = OpFunction %void None %fn_main
        %mbb = OpLabel
        %nv = OpLoad %i32 %in_n
        %rv = OpFunctionCall %f32 %helper %nv
        %c4 = OpCompositeConstruct %v4 %rv %rv %rv %rv
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )";
    ASSERT_TRUE(assembleSpirv(loopTailOnly, spv, log)) << log;
    ASSERT_TRUE(validateSpirv(spv, log)) << log;
    std::vector<uint32_t> const origTail = spv;
    ASSERT_TRUE(runCalleeMergeReturnPass(spv, changed, hasLoop, err)) << err;
    EXPECT_FALSE(changed);
    EXPECT_FALSE(hasLoop);
    EXPECT_EQ(spv, origTail);

    // 3. Empty SPIR-V fails loudly.
    std::vector<uint32_t> emptySpv;
    changed = true;
    hasLoop = true;
    EXPECT_FALSE(runCalleeMergeReturnPass(emptySpv, changed, hasLoop, err));
    EXPECT_FALSE(changed);
    EXPECT_FALSE(hasLoop);
    EXPECT_FALSE(err.empty());
}

TEST_F(UirEncoderTest, CalleeMergeReturnPassPredsDedupAndDecorateCloning) {
    // %retShared has 3 CFG incoming edges from 2 unique preds: %entry (default & case 0) and %b1
    // (case 1). Case 2 is an early return %retEarly so %callee is multi-return and non-canonical.
    // %r is a non-OpPhi OpFAdd inside %retShared with direct RelaxedPrecision and group
    // NoContraction. %callee itself is decorated RelaxedPrecision to verify retVar/load copying.
    std::string const spvText = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %sel_in
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %sel_in Location 1
        OpDecorate %sel_in Flat
        OpDecorate %callee RelaxedPrecision
        OpDecorate %r RelaxedPrecision
        OpDecorate %grp NoContraction
        %grp = OpDecorationGroup
        OpGroupDecorate %grp %r
        %void = OpTypeVoid
        %fn_main = OpTypeFunction %void
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %fn_c = OpTypeFunction %f32 %i32
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %i32
        %out = OpVariable %ptr_o Output
        %sel_in = OpVariable %ptr_i Input
        %f1 = OpConstant %f32 1.0
        %f2 = OpConstant %f32 2.0
        %f3 = OpConstant %f32 3.0
        %f4 = OpConstant %f32 4.0
        %callee = OpFunction %f32 None %fn_c
        %sel = OpFunctionParameter %i32
        %entry = OpLabel
        OpSelectionMerge %retShared None
        OpSwitch %sel %retShared 0 %retShared 1 %b1 2 %retEarly
        %b1 = OpLabel
        %v1 = OpFMul %f32 %f2 %f3
        OpBranch %retShared
        %retEarly = OpLabel
        OpReturnValue %f4
        %retShared = OpLabel
        %p = OpPhi %f32 %f1 %entry %v1 %b1
        %r = OpFAdd %f32 %p %f1
        OpReturnValue %r
        OpFunctionEnd
        %main = OpFunction %void None %fn_main
        %mbb = OpLabel
        %s = OpLoad %i32 %sel_in
        %rv = OpFunctionCall %f32 %callee %s
        %c4 = OpCompositeConstruct %v4 %rv %rv %rv %rv
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )";

    std::vector<uint32_t> spv;
    std::string log, err;
    ASSERT_TRUE(assembleSpirv(spvText, spv, log)) << log;
    ASSERT_TRUE(validateSpirv(spv, log)) << log;

    bool changed = false;
    bool hasLoop = true;
    ASSERT_TRUE(runCalleeMergeReturnPass(spv, changed, hasLoop, err)) << err;
    EXPECT_TRUE(changed);
    EXPECT_FALSE(hasLoop);
    EXPECT_TRUE(err.empty());
    ASSERT_TRUE(validateSpirv(spv, log)) << log;

    std::string disasm;
    ASSERT_TRUE(disassembleSpirv(spv, disasm, SPV_BINARY_TO_TEXT_OPTION_NO_HEADER));

    // Parse lines to collect result IDs of OpFAdd, Function OpVariable, and exit OpLoad in callee.
    std::vector<std::string> faddIds;
    std::vector<std::string> fnVarIds;
    std::vector<std::string> loadIds;
    std::set<std::string> relaxedIds;
    std::string groupDecorateLine;

    size_t pos = 0u;
    while (pos < disasm.size()) {
        size_t next = disasm.find('\n', pos);
        if (next == std::string::npos) {
            next = disasm.size();
        }
        std::string_view line(disasm.data() + pos, next - pos);
        pos = next + 1u;
        while (!line.empty() && line.front() == ' ') {
            line.remove_prefix(1u);
        }
        if (line.rfind("OpDecorate ", 0) == 0 &&
            line.find(" RelaxedPrecision") != std::string_view::npos) {
            size_t const idStart = 11u;
            size_t const idEnd = line.find(' ', idStart);
            relaxedIds.emplace(line.substr(idStart, idEnd - idStart));
        } else if (line.rfind("OpGroupDecorate ", 0) == 0) {
            groupDecorateLine = std::string(line);
        } else if (line.find(" = OpFAdd ") != std::string_view::npos) {
            faddIds.emplace_back(line.substr(0u, line.find(' ')));
        } else if (line.find(" = OpVariable ") != std::string_view::npos &&
                   line.find(" Function") != std::string_view::npos) {
            fnVarIds.emplace_back(line.substr(0u, line.find(' ')));
        } else if (line.find(" = OpLoad ") != std::string_view::npos) {
            loadIds.emplace_back(line.substr(0u, line.find(' ')));
        }
    }

    // Duplicate %entry edges (default + case 0) deduplicated -> exactly 2 OpFAdd (not 3).
    ASSERT_EQ(faddIds.size(), 2u) << disasm;
    for (std::string const& id : faddIds) {
        EXPECT_EQ(relaxedIds.count(id), 1u) << "missing RelaxedPrecision on " << id << "\n"
                << disasm;
        EXPECT_NE(groupDecorateLine.find(id), std::string::npos)
                << "missing " << id << " in " << groupDecorateLine << "\n" << disasm;
    }

    // Synthesized Function-scope return variable and exit-block OpLoad inherit RelaxedPrecision.
    ASSERT_EQ(fnVarIds.size(), 1u) << disasm;
    EXPECT_EQ(relaxedIds.count(fnVarIds[0]), 1u) << disasm;
    bool foundRelaxedRetLoad = false;
    for (std::string const& lid : loadIds) {
        if (relaxedIds.count(lid) == 1u) {
            foundRelaxedRetLoad = true;
        }
    }
    EXPECT_TRUE(foundRelaxedRetLoad) << disasm;
}

TEST_F(UirEncoderTest, DualPrecisionPassExtInstImportIdCheck) {
    // Opcode helper table sanity checks.
    EXPECT_TRUE(isGlsl450HalfArithOp(GLSLstd450FAbs));
    EXPECT_FALSE(isGlsl450HalfArithOp(GLSLstd450SSign));
    EXPECT_FALSE(isGlsl450HalfArithOp(GLSLstd450IMix));
    EXPECT_FALSE(isGlsl450HalfArithOp(GLSLstd450UnpackHalf2x16));

    // %1 = GLSL.std.450, %2 = NonSemantic.TestExt.
    // %40 = NonSemantic op 4 (matches GLSLstd450FAbs), RelaxedPrecision -> NOT in halfIds.
    // %41 = NonSemantic op 62 (matches UnpackHalf2x16), relaxed user -> NOT promoted.
    // %43 = GLSL.std.450 op 4 (FAbs), RelaxedPrecision -> IN halfIds.
    std::string const spvText = R"(
        OpCapability Shader
        OpExtension "SPV_KHR_non_semantic_info"
        %1 = OpExtInstImport "GLSL.std.450"
        %2 = OpExtInstImport "NonSemantic.TestExt"
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %10 "main" %20 %21 %22
        OpExecutionMode %10 OriginUpperLeft
        OpDecorate %20 Location 0
        OpDecorate %21 Location 1
        OpDecorate %22 Location 2
        OpDecorate %22 Flat
        OpDecorate %40 RelaxedPrecision
        OpDecorate %42 RelaxedPrecision
        OpDecorate %43 RelaxedPrecision
        %3 = OpTypeVoid
        %4 = OpTypeFunction %3
        %5 = OpTypeFloat 32
        %6 = OpTypeInt 32 0
        %7 = OpTypeVector %5 2
        %8 = OpTypeVector %5 4
        %11 = OpTypePointer Output %8
        %12 = OpTypePointer Input %5
        %13 = OpTypePointer Input %6
        %20 = OpVariable %11 Output
        %21 = OpVariable %12 Input
        %22 = OpVariable %13 Input
        %25 = OpConstant %5 1.0
        %26 = OpConstantComposite %7 %25 %25
        %10 = OpFunction %3 None %4
        %30 = OpLabel
        %31 = OpLoad %5 %21
        %32 = OpLoad %6 %22
        %40 = OpExtInst %5 %2 4 %31
        %41 = OpExtInst %7 %2 62 %32
        %42 = OpFAdd %7 %41 %26
        %43 = OpExtInst %5 %1 FAbs %31
        %44 = OpCompositeExtract %5 %42 0
        %45 = OpCompositeConstruct %8 %40 %43 %44 %25
        OpStore %20 %45
        OpReturn
        OpFunctionEnd
    )";
    std::vector<uint32_t> spv;
    std::string log, err;
    ASSERT_TRUE(assembleSpirv(spvText, spv, log, SPV_TEXT_TO_BINARY_OPTION_PRESERVE_NUMERIC_IDS))
            << log;

    DualPrecisionInfo info{};
    ASSERT_TRUE(computeStageBPrecision(spv, info, err)) << err;
    EXPECT_TRUE(info.isGlsl450Import(1u));
    EXPECT_FALSE(info.isGlsl450Import(2u));
    EXPECT_EQ(info.glsl450ImportId, 1u);
    EXPECT_EQ(info.glsl450ImportIds.size(), 1u);

    EXPECT_EQ(info.decoratedRelaxed.count(40u), 1u);
    EXPECT_EQ(info.closedRelaxed.count(40u), 1u);
    EXPECT_EQ(info.halfIds.count(40u), 0u);
    EXPECT_EQ(info.precOf(40u), filair::PrecisionClass::RelaxedKeep32OnMsl);

    EXPECT_EQ(info.halfIds.count(41u), 0u);
    EXPECT_EQ(info.stats.promotedUnpackHalf2x16Count, 0u);

    EXPECT_EQ(info.halfIds.count(43u), 1u);
    EXPECT_EQ(info.precOf(43u), filair::PrecisionClass::RelaxedHalf16);

    // Two distinct GLSL.std.450 imports (%1 and %2): both recognized.
    std::string const multiImport = R"(
        OpCapability Shader
        %1 = OpExtInstImport "GLSL.std.450"
        %2 = OpExtInstImport "GLSL.std.450"
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %10 "main" %20 %21
        OpExecutionMode %10 OriginUpperLeft
        OpDecorate %20 Location 0
        OpDecorate %21 Location 1
        OpDecorate %40 RelaxedPrecision
        %3 = OpTypeVoid
        %4 = OpTypeFunction %3
        %5 = OpTypeFloat 32
        %6 = OpTypeVector %5 4
        %11 = OpTypePointer Output %6
        %12 = OpTypePointer Input %5
        %20 = OpVariable %11 Output
        %21 = OpVariable %12 Input
        %10 = OpFunction %3 None %4
        %30 = OpLabel
        %31 = OpLoad %5 %21
        %40 = OpExtInst %5 %2 FAbs %31
        %41 = OpCompositeConstruct %6 %40 %40 %40 %40
        OpStore %20 %41
        OpReturn
        OpFunctionEnd
    )";
    ASSERT_TRUE(assembleSpirv(multiImport, spv, log,
            SPV_TEXT_TO_BINARY_OPTION_PRESERVE_NUMERIC_IDS)) << log;
    ASSERT_TRUE(validateSpirv(spv, log)) << log;
    DualPrecisionInfo multiInfo{};
    ASSERT_TRUE(computeStageBPrecision(spv, multiInfo, err)) << err;
    EXPECT_EQ(multiInfo.glsl450ImportIds.size(), 2u);
    EXPECT_EQ(multiInfo.glsl450ImportId, 1u);
    EXPECT_TRUE(multiInfo.isGlsl450Import(1u));
    EXPECT_TRUE(multiInfo.isGlsl450Import(2u));
    EXPECT_EQ(multiInfo.precOf(40u), filair::PrecisionClass::RelaxedHalf16);
}

TEST_F(UirEncoderTest, DualPrecisionPassUnpackHalf2x16Rules) {
    // %41 (u1): undecorated + OpName + relaxed OpFAdd user -> PROMOTED (RelaxedHalf16).
    // %42 (u2): highp OpFAdd user -> NOT promoted (High32).
    // %43 (u3): decorated RelaxedPrecision, void OpStore user -> NOT promoted (RelaxedKeep32OnMsl).
    // %44 (u4): relaxed OpImageSampleExplicitLod coord user -> NOT promoted.
    // %45 (u5): relaxed OpFAdd user demoted by unsafe const 65505.0 -> NOT promoted.
    // %46 (u6): zero semantic users (OpName only) -> NOT promoted.
    std::string const spvText = R"(
        OpCapability Shader
        %1 = OpExtInstImport "GLSL.std.450"
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %10 "main" %20 %21 %22
        OpExecutionMode %10 OriginUpperLeft
        OpName %41 "u1_promoted"
        OpName %46 "u6_unused"
        OpDecorate %20 Location 0
        OpDecorate %21 Location 1
        OpDecorate %22 Location 2
        OpDecorate %22 Flat
        OpDecorate %23 DescriptorSet 2
        OpDecorate %23 Binding 0
        OpDecorate %43 RelaxedPrecision
        OpDecorate %51 RelaxedPrecision
        OpDecorate %54 RelaxedPrecision
        OpDecorate %55 RelaxedPrecision
        %3 = OpTypeVoid
        %4 = OpTypeFunction %3
        %5 = OpTypeFloat 32
        %6 = OpTypeInt 32 0
        %7 = OpTypeVector %5 2
        %8 = OpTypeVector %5 4
        %9 = OpTypeImage %5 2D 0 0 0 1 Unknown
        %14 = OpTypeSampledImage %9
        %11 = OpTypePointer Output %8
        %15 = OpTypePointer Output %7
        %12 = OpTypePointer Input %6
        %13 = OpTypePointer UniformConstant %14
        %20 = OpVariable %11 Output
        %21 = OpVariable %15 Output
        %22 = OpVariable %12 Input
        %23 = OpVariable %13 UniformConstant
        %25 = OpConstant %5 0.0
        %26 = OpConstant %5 1.0
        %27 = OpConstant %5 65505.0
        %28 = OpConstantComposite %7 %26 %26
        %29 = OpConstantComposite %7 %27 %27
        %10 = OpFunction %3 None %4
        %30 = OpLabel
        %31 = OpLoad %6 %22
        %32 = OpLoad %14 %23
        %41 = OpExtInst %7 %1 UnpackHalf2x16 %31
        %51 = OpFAdd %7 %41 %28
        %42 = OpExtInst %7 %1 UnpackHalf2x16 %31
        %52 = OpFAdd %7 %42 %28
        %43 = OpExtInst %7 %1 UnpackHalf2x16 %31
        OpStore %21 %43
        %44 = OpExtInst %7 %1 UnpackHalf2x16 %31
        %54 = OpImageSampleExplicitLod %8 %32 %44 Lod %25
        %45 = OpExtInst %7 %1 UnpackHalf2x16 %31
        %55 = OpFAdd %7 %45 %29
        %46 = OpExtInst %7 %1 UnpackHalf2x16 %31
        %60 = OpCompositeExtract %5 %51 0
        %61 = OpCompositeExtract %5 %52 0
        %62 = OpCompositeExtract %5 %54 0
        %63 = OpCompositeExtract %5 %55 0
        %64 = OpCompositeConstruct %8 %60 %61 %62 %63
        OpStore %20 %64
        OpReturn
        OpFunctionEnd
    )";
    std::vector<uint32_t> spv;
    std::string log, err;
    ASSERT_TRUE(assembleSpirv(spvText, spv, log, SPV_TEXT_TO_BINARY_OPTION_PRESERVE_NUMERIC_IDS))
            << log;
    ASSERT_TRUE(validateSpirv(spv, log)) << log;

    DualPrecisionInfo info{};
    ASSERT_TRUE(computeStageBPrecision(spv, info, err)) << err;
    EXPECT_EQ(info.stats.promotedUnpackHalf2x16Count, 1u);
    EXPECT_EQ(info.halfIds.count(41u), 1u);
    EXPECT_EQ(info.precOf(41u), filair::PrecisionClass::RelaxedHalf16);

    EXPECT_EQ(info.halfIds.count(42u), 0u);
    EXPECT_EQ(info.precOf(42u), filair::PrecisionClass::High32);

    EXPECT_EQ(info.halfIds.count(43u), 0u);
    EXPECT_EQ(info.precOf(43u), filair::PrecisionClass::RelaxedKeep32OnMsl);

    EXPECT_EQ(info.halfIds.count(44u), 0u);
    EXPECT_EQ(info.halfIds.count(45u), 0u);
    EXPECT_EQ(info.halfIds.count(46u), 0u);
}

TEST_F(UirEncoderTest, DualPrecisionPassHalfFloatLiteralSafetyAndStats) {
    EXPECT_FLOAT_EQ(kMaxHalfFinite, 65504.0f);

    // Safe literals & bit patterns.
    EXPECT_TRUE(isHalfFloatLiteralSafe(0.0f));
    EXPECT_TRUE(isHalfFloatLiteralSafe(-0.0f));
    EXPECT_TRUE(isHalfFloatLiteralSafe(65504.0f));
    EXPECT_TRUE(isHalfFloatLiteralSafe(-65504.0f));
    EXPECT_TRUE(isHalfFloatBitsSafe(0x00000001u)); // min subnormal
    EXPECT_TRUE(isHalfFloatBitsSafe(0x477FE000u)); // +65504.0f
    EXPECT_TRUE(isHalfFloatBitsSafe(0xC77FE000u)); // -65504.0f
    EXPECT_TRUE(isHalfFloatBitsSafe(0x7F800000u)); // +inf
    EXPECT_TRUE(isHalfFloatBitsSafe(0xFF800000u)); // -inf
    EXPECT_TRUE(isHalfFloatBitsSafe(0x7FC00000u)); // qNaN
    EXPECT_TRUE(isHalfFloatBitsSafe(0x7F800001u)); // sNaN

    // Unsafe finite |f| > 65504.0f literals & bit patterns.
    EXPECT_FALSE(isHalfFloatBitsSafe(0x477FE001u)); // +65504.00390625f
    EXPECT_FALSE(isHalfFloatBitsSafe(0xC77FE001u)); // -65504.00390625f
    EXPECT_FALSE(isHalfFloatLiteralSafe(65505.0f));
    EXPECT_FALSE(isHalfFloatLiteralSafe(-70000.0f));
    EXPECT_FALSE(isHalfFloatLiteralSafe(FLT_MAX));
    EXPECT_FALSE(isHalfFloatLiteralSafe(-FLT_MAX));
    EXPECT_FALSE(isHalfFloatBitsSafe(0x7F7FFFFFu));
    EXPECT_FALSE(isHalfFloatBitsSafe(0xFF7FFFFFu));

    // Module-level precision classification + full DualPrecisionStats audit.
    // Constants: %25=65504.0 (safe), %26=65505.0 (unsafe), %27=-70000.0 (unsafe),
    //            %28=vec2(65504,65505) (unsafe), %29=SpecConstant 1.0 (unsafe).
    // Body instructions (9 total, excluding OpLabel):
    //   %31 OpLoad, %40 okAdd (half), %41 badAdd (demoted f32), %42 badNeg (demoted f32),
    //   %43 badCmp (demoted bool), %44 okCmp (halfCompare), %45 deadComp (zero-user f32),
    //   OpStore, OpReturn.
    std::string const spvText = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %10 "main" %20 %21
        OpExecutionMode %10 OriginUpperLeft
        OpDecorate %20 Location 0
        OpDecorate %21 Location 1
        OpDecorate %29 SpecId 100
        OpDecorate %40 RelaxedPrecision
        OpDecorate %41 RelaxedPrecision
        OpDecorate %42 RelaxedPrecision
        OpDecorate %43 RelaxedPrecision
        OpDecorate %44 RelaxedPrecision
        %3 = OpTypeVoid
        %4 = OpTypeFunction %3
        %5 = OpTypeFloat 32
        %6 = OpTypeBool
        %7 = OpTypeVector %5 2
        %11 = OpTypePointer Output %5
        %12 = OpTypePointer Input %5
        %20 = OpVariable %11 Output
        %21 = OpVariable %12 Input
        %25 = OpConstant %5 65504.0
        %26 = OpConstant %5 65505.0
        %27 = OpConstant %5 -70000.0
        %28 = OpConstantComposite %7 %25 %26
        %29 = OpSpecConstant %5 1.0
        %10 = OpFunction %3 None %4
        %30 = OpLabel
        %31 = OpLoad %5 %21
        %40 = OpFAdd %5 %31 %25
        %41 = OpFAdd %5 %31 %26
        %42 = OpFMul %5 %31 %27
        %43 = OpFOrdLessThan %6 %31 %26
        %44 = OpFOrdLessThan %6 %31 %25
        %45 = OpCompositeConstruct %7 %31 %31
        OpStore %20 %40
        OpReturn
        OpFunctionEnd
    )";
    std::vector<uint32_t> spv;
    std::string log, err;
    ASSERT_TRUE(assembleSpirv(spvText, spv, log, SPV_TEXT_TO_BINARY_OPTION_PRESERVE_NUMERIC_IDS))
            << log;
    ASSERT_TRUE(validateSpirv(spv, log)) << log;

    DualPrecisionInfo info{};
    ASSERT_TRUE(computeStageBPrecision(spv, info, err)) << err;

    EXPECT_FALSE(info.isUnsafeHalfConst(25u));
    EXPECT_TRUE(info.isUnsafeHalfConst(26u));
    EXPECT_TRUE(info.isUnsafeHalfConst(27u));
    EXPECT_TRUE(info.isUnsafeHalfConst(28u));
    EXPECT_TRUE(info.isUnsafeHalfConst(29u));

    EXPECT_EQ(info.precOf(40u), filair::PrecisionClass::RelaxedHalf16);
    EXPECT_EQ(info.precOf(41u), filair::PrecisionClass::RelaxedKeep32OnMsl);
    EXPECT_EQ(info.closedRelaxed.count(41u), 0u);
    EXPECT_EQ(info.precOf(42u), filair::PrecisionClass::RelaxedKeep32OnMsl);
    EXPECT_EQ(info.closedRelaxed.count(42u), 0u);
    EXPECT_EQ(info.closedRelaxed.count(43u), 0u);
    EXPECT_EQ(info.closedRelaxed.count(44u), 1u);
    EXPECT_EQ(info.halfIds.count(44u), 0u);

    EXPECT_EQ(info.stats.totalInstCount, 9u);
    EXPECT_EQ(info.stats.unsafeHalfConstCount, 4u);
    EXPECT_EQ(info.stats.demotedUnsafeConstOpCount, 3u);
    EXPECT_EQ(info.stats.halfOpCountAll, 1u);
    EXPECT_EQ(info.stats.halfOpCountNoFConvert, 1u);
    EXPECT_EQ(info.stats.float32OpCount, 3u);
    EXPECT_EQ(info.stats.explicit16OpCount, 0u);
    EXPECT_EQ(info.stats.promotedUnpackHalf2x16Count, 0u);
    EXPECT_EQ(info.stats.relaxedFConvertCount, 0u);
    EXPECT_EQ(info.stats.relaxedFConvertToCopyCount, 0u);
    EXPECT_EQ(info.stats.halfCompareCount, 1u);
    EXPECT_EQ(info.stats.zeroUserClosureSkippedCount, 1u);
}

TEST_F(UirEncoderTest, TrickyOpcodeStmtLoopBodyHasContinue) {
    // 1. Loop with nested `if (cond) continue;` and non-empty continue block -> bit 1 (2u) set.
    std::string const loopWithContinue = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_n %in_skip
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_n Location 1
        OpDecorate %in_n Flat
        OpDecorate %in_skip Location 2
        OpDecorate %in_skip Flat
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %i32
        %ptr_ff = OpTypePointer Function %f32
        %out = OpVariable %ptr_o Output
        %in_n = OpVariable %ptr_i Input
        %in_skip = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %i1 = OpConstant %i32 1
        %f0 = OpConstant %f32 0.0
        %f1 = OpConstant %f32 1.0
        %main = OpFunction %void None %fn
        %entry = OpLabel
        %acc = OpVariable %ptr_ff Function
        OpStore %acc %f0
        %n = OpLoad %i32 %in_n
        %skip = OpLoad %i32 %in_skip
        OpBranch %hdr
        %hdr = OpLabel
        %iv = OpPhi %i32 %i0 %entry %inext %cont
        %lt = OpSLessThan %bool %iv %n
        OpLoopMerge %lmerge %cont None
        OpBranchConditional %lt %body %lmerge
        %body = OpLabel
        %eq = OpIEqual %bool %iv %skip
        OpSelectionMerge %smerge None
        OpBranchConditional %eq %cont %smerge
        %smerge = OpLabel
        %cur = OpLoad %f32 %acc
        %add = OpFAdd %f32 %cur %f1
        OpStore %acc %add
        OpBranch %cont
        %cont = OpLabel
        %inext = OpIAdd %i32 %iv %i1
        OpBranch %hdr
        %lmerge = OpLabel
        %res = OpLoad %f32 %acc
        %c4 = OpCompositeConstruct %v4 %res %res %res %res
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )";

    // 2. Simple loop without nested `continue` -> bit 1 (2u) clear.
    std::string const loopNoContinue = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_n
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_n Location 1
        OpDecorate %in_n Flat
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %i32
        %ptr_ff = OpTypePointer Function %f32
        %out = OpVariable %ptr_o Output
        %in_n = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %i1 = OpConstant %i32 1
        %f0 = OpConstant %f32 0.0
        %f1 = OpConstant %f32 1.0
        %main = OpFunction %void None %fn
        %entry = OpLabel
        %acc = OpVariable %ptr_ff Function
        OpStore %acc %f0
        %n = OpLoad %i32 %in_n
        OpBranch %hdr
        %hdr = OpLabel
        %iv = OpPhi %i32 %i0 %entry %inext %cont
        %lt = OpSLessThan %bool %iv %n
        OpLoopMerge %lmerge %cont None
        OpBranchConditional %lt %body %lmerge
        %body = OpLabel
        %cur = OpLoad %f32 %acc
        %add = OpFAdd %f32 %cur %f1
        OpStore %acc %add
        OpBranch %cont
        %cont = OpLabel
        %inext = OpIAdd %i32 %iv %i1
        OpBranch %hdr
        %lmerge = OpLabel
        %res = OpLoad %f32 %acc
        %c4 = OpCompositeConstruct %v4 %res %res %res %res
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )";

    auto checkLoop = [](std::string const& spv, bool expectContinueBit) {
        EncodedUirPackage enc{};
        std::string err, log;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::NONE, enc, err,
                false, filair::API_OPENGL | filair::API_VULKAN)) << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        IrScanSummary const scan = scanEntryIr(view, 0u);
        EXPECT_FALSE(scan.streamDesync);
        ASSERT_EQ(scan.loops.size(), 1u);
        EXPECT_EQ((scan.loops[0].flags & 0x02u) != 0u, expectContinueBit)
                << "flags=0x" << std::hex << scan.loops[0].flags;
        filair::RehydrateOptions ro{};
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, ro, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
        filair::TextBuffer glsl;
        EXPECT_TRUE(filair::rehydrateGlsl(view, 0u, ro, glsl));
    };
    checkLoop(loopWithContinue, true);
    checkLoop(loopNoContinue, false);
}

TEST_F(UirEncoderTest, TrickyOpcodePackUnpackFeatureFlags) {
    auto checkFlags = [](std::string const& bodyInst, std::string const& outExpr,
            uint32_t expectHalfBit, uint32_t expect4x8Bit) {
        std::string const spv =
                "OpCapability Shader\n"
                "%ext = OpExtInstImport \"GLSL.std.450\"\n"
                "OpMemoryModel Logical GLSL450\n"
                "OpEntryPoint Fragment %main \"main\" %out %in_u %in_v\n"
                "OpExecutionMode %main OriginUpperLeft\n"
                "OpDecorate %out Location 0\n"
                "OpDecorate %in_u Location 1\n"
                "OpDecorate %in_u Flat\n"
                "OpDecorate %in_v Location 2\n"
                "%void = OpTypeVoid\n"
                "%fn = OpTypeFunction %void\n"
                "%u32 = OpTypeInt 32 0\n"
                "%f32 = OpTypeFloat 32\n"
                "%v2 = OpTypeVector %f32 2\n"
                "%v4 = OpTypeVector %f32 4\n"
                "%ptr_o = OpTypePointer Output %v4\n"
                "%ptr_u = OpTypePointer Input %u32\n"
                "%ptr_v = OpTypePointer Input %v4\n"
                "%out = OpVariable %ptr_o Output\n"
                "%in_u = OpVariable %ptr_u Input\n"
                "%in_v = OpVariable %ptr_v Input\n"
                "%f0 = OpConstant %f32 0.0\n"
                "%main = OpFunction %void None %fn\n"
                "%bb = OpLabel\n"
                "%u = OpLoad %u32 %in_u\n"
                "%v = OpLoad %v4 %in_v\n"
                "%vxy = OpVectorShuffle %v2 %v %v 0 1\n" +
                bodyInst + "\n" +
                outExpr + "\n"
                "OpStore %out %res\n"
                "OpReturn\n"
                "OpFunctionEnd\n";
        EncodedUirPackage enc{};
        std::string err, log;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err)) << bodyInst << ": " << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        uint32_t const ff = view.entry(0u).featureFlags;
        EXPECT_EQ(ff & filair::FEAT_USES_PACK_HALF2X16, expectHalfBit) << bodyInst;
        EXPECT_EQ(ff & filair::FEAT_USES_PACK_4X8, expect4x8Bit) << bodyInst;
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << bodyInst << ":\n" << log;
    };

    std::string const packToV4 = "%pf = OpConvertUToF %f32 %pk\n"
                                 "%res = OpCompositeConstruct %v4 %pf %pf %pf %pf";
    std::string const v2ToV4 = "%x = OpCompositeExtract %f32 %up 0\n"
                               "%y = OpCompositeExtract %f32 %up 1\n"
                               "%res = OpCompositeConstruct %v4 %x %y %f0 %f0";

    // Half2x16 (58 / 62).
    checkFlags("%pk = OpExtInst %u32 %ext PackHalf2x16 %vxy", packToV4,
            filair::FEAT_USES_PACK_HALF2X16, 0u);
    checkFlags("%up = OpExtInst %v2 %ext UnpackHalf2x16 %u", v2ToV4,
            filair::FEAT_USES_PACK_HALF2X16, 0u);
    // 4x8 (54 / 55 / 63 / 64).
    checkFlags("%pk = OpExtInst %u32 %ext PackSnorm4x8 %v", packToV4,
            0u, filair::FEAT_USES_PACK_4X8);
    checkFlags("%pk = OpExtInst %u32 %ext PackUnorm4x8 %v", packToV4,
            0u, filair::FEAT_USES_PACK_4X8);
    checkFlags("%res = OpExtInst %v4 %ext UnpackSnorm4x8 %u", "",
            0u, filair::FEAT_USES_PACK_4X8);
    checkFlags("%res = OpExtInst %v4 %ext UnpackUnorm4x8 %u", "",
            0u, filair::FEAT_USES_PACK_4X8);
    // Neither.
    checkFlags("", "%res = OpCopyObject %v4 %v", 0u, 0u);
}

TEST_F(UirEncoderTest, TrickyOpcodeDrefGatherQuerySamplesShuffleUndefAndImageRead) {
    // 1. OpImageDrefGather -> FEAT_USES_DEPTH_CAST | FEAT_USES_TEX_GATHER + ExprTexOp.
    {
        std::string const spv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out %uv_in
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %uv_in Location 1
            OpDecorate %samp DescriptorSet 2
            OpDecorate %samp Binding 0
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %f32 = OpTypeFloat 32
            %v2 = OpTypeVector %f32 2
            %v4 = OpTypeVector %f32 4
            %img = OpTypeImage %f32 2D 1 0 0 1 Unknown
            %simg = OpTypeSampledImage %img
            %ptr_s = OpTypePointer UniformConstant %simg
            %ptr_o = OpTypePointer Output %v4
            %ptr_i = OpTypePointer Input %v2
            %samp = OpVariable %ptr_s UniformConstant
            %out = OpVariable %ptr_o Output
            %uv_in = OpVariable %ptr_i Input
            %dref = OpConstant %f32 0.5
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %s = OpLoad %simg %samp
            %uv = OpLoad %v2 %uv_in
            %g = OpImageDrefGather %v4 %s %uv %dref
            OpStore %out %g
            OpReturn
            OpFunctionEnd
        )";
        EncodedUirPackage enc{};
        std::string err, log;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err)) << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        uint32_t const ff = view.entry(0u).featureFlags;
        EXPECT_NE(ff & filair::FEAT_USES_DEPTH_CAST, 0u);
        EXPECT_NE(ff & filair::FEAT_USES_TEX_GATHER, 0u);
        IrScanSummary const scan = scanEntryIr(view, 0u);
        EXPECT_FALSE(scan.streamDesync);
        ASSERT_EQ(scan.texOps.size(), 1u);
        EXPECT_EQ(scan.texOps[0].spvImgOp, static_cast<uint32_t>(spv::Op::OpImageDrefGather));
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
    }

    // 2. OpImageQuerySamples -> FEAT_USES_IMAGE_QUERY + ExprImageQuery.
    {
        std::string const spv = R"(
            OpCapability Shader
            OpCapability ImageQuery
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %samp DescriptorSet 2
            OpDecorate %samp Binding 0
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %u32 = OpTypeInt 32 0
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %img = OpTypeImage %f32 2D 0 0 1 1 Unknown
            %simg = OpTypeSampledImage %img
            %ptr_s = OpTypePointer UniformConstant %simg
            %ptr_o = OpTypePointer Output %v4
            %samp = OpVariable %ptr_s UniformConstant
            %out = OpVariable %ptr_o Output
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %s = OpLoad %simg %samp
            %im = OpImage %img %s
            %cnt = OpImageQuerySamples %u32 %im
            %f = OpConvertUToF %f32 %cnt
            %c4 = OpCompositeConstruct %v4 %f %f %f %f
            OpStore %out %c4
            OpReturn
            OpFunctionEnd
        )";
        EncodedUirPackage enc{};
        std::string err, log;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err)) << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        EXPECT_NE(view.entry(0u).featureFlags & filair::FEAT_USES_IMAGE_QUERY, 0u);
        IrScanSummary const scan = scanEntryIr(view, 0u);
        EXPECT_FALSE(scan.streamDesync);
        ASSERT_EQ(scan.imageQueries.size(), 1u);
        EXPECT_EQ(scan.imageQueries[0].spvQueryOp,
                static_cast<uint32_t>(spv::Op::OpImageQuerySamples));
        EXPECT_EQ(scan.imageQueries[0].hasLod, 0u);
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
    }

    // 3. OpVectorShuffle with undef lane 0xFFFFFFFF forces 2-vec unpacked form (bit 0x20 == 0),
    //    contrasted with regular same-vec shuffle (bit 0x20 != 0).
    auto checkShuffle = [](char const* lanesStr, bool expectSameVecBit) {
        std::string const spv =
                "OpCapability Shader\n"
                "OpMemoryModel Logical GLSL450\n"
                "OpEntryPoint Fragment %main \"main\" %out %in_a\n"
                "OpExecutionMode %main OriginUpperLeft\n"
                "OpDecorate %out Location 0\n"
                "OpDecorate %in_a Location 1\n"
                "%void = OpTypeVoid\n"
                "%fn = OpTypeFunction %void\n"
                "%f32 = OpTypeFloat 32\n"
                "%v4 = OpTypeVector %f32 4\n"
                "%ptr_o = OpTypePointer Output %v4\n"
                "%ptr_i = OpTypePointer Input %v4\n"
                "%out = OpVariable %ptr_o Output\n"
                "%in_a = OpVariable %ptr_i Input\n"
                "%main = OpFunction %void None %fn\n"
                "%bb = OpLabel\n"
                "%a = OpLoad %v4 %in_a\n"
                "%s = OpVectorShuffle %v4 %a %a " + std::string(lanesStr) + "\n"
                "OpStore %out %s\n"
                "OpReturn\n"
                "OpFunctionEnd\n";
        EncodedUirPackage enc{};
        std::string err, log;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::NONE, enc, err)) << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        IrScanSummary const scan = scanEntryIr(view, 0u);
        EXPECT_FALSE(scan.streamDesync);
        ASSERT_EQ(scan.swizzles.size(), 1u);
        EXPECT_EQ((scan.swizzles[0].lf & 0x20u) != 0u, expectSameVecBit);
        EXPECT_EQ(scan.swizzles[0].lf & 0x07u, 4u);
        if (!expectSameVecBit) {
            std::vector<uint32_t> const expected{ 0u, 0xFFFFFFFFu, 2u, 1u };
            EXPECT_EQ(scan.swizzles[0].lanes, expected);
        }
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
    };
    checkShuffle("0 4294967295 2 1", false);
    checkShuffle("0 1 2 1", true);

    // 4. OpImageRead FEAT_USES_SUBPASS specificity: SubpassData only (not storage / sampled).
    // (a) SubpassData -> FEAT_USES_SUBPASS set, FEAT_USES_STORAGE_IMAGE clear.
    {
        std::string const spv = R"(
            OpCapability Shader
            OpCapability InputAttachment
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %sp DescriptorSet 2
            OpDecorate %sp Binding 0
            OpDecorate %sp InputAttachmentIndex 0
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %i32 = OpTypeInt 32 1
            %iv2 = OpTypeVector %i32 2
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %img = OpTypeImage %f32 SubpassData 0 0 0 2 Unknown
            %ptr_s = OpTypePointer UniformConstant %img
            %ptr_o = OpTypePointer Output %v4
            %sp = OpVariable %ptr_s UniformConstant
            %out = OpVariable %ptr_o Output
            %i0 = OpConstant %i32 0
            %c2 = OpConstantComposite %iv2 %i0 %i0
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %im = OpLoad %img %sp
            %val = OpImageRead %v4 %im %c2
            OpStore %out %val
            OpReturn
            OpFunctionEnd
        )";
        EncodedUirPackage enc{};
        std::string err, log;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err)) << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        uint32_t const ff = view.entry(0u).featureFlags;
        EXPECT_NE(ff & filair::FEAT_USES_SUBPASS, 0u);
        EXPECT_EQ(ff & filair::FEAT_USES_STORAGE_IMAGE, 0u);
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
    }

    // (b) Storage image OpImageRead (NO InputAttachment cap!) -> FEAT_USES_SUBPASS clear,
    //     FEAT_USES_STORAGE_IMAGE set.
    {
        std::string const spv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %st DescriptorSet 2
            OpDecorate %st Binding 0
            OpDecorate %st NonWritable
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %i32 = OpTypeInt 32 1
            %iv2 = OpTypeVector %i32 2
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %img = OpTypeImage %f32 2D 0 0 0 2 Rgba32f
            %ptr_s = OpTypePointer UniformConstant %img
            %ptr_o = OpTypePointer Output %v4
            %st = OpVariable %ptr_s UniformConstant
            %out = OpVariable %ptr_o Output
            %i0 = OpConstant %i32 0
            %c2 = OpConstantComposite %iv2 %i0 %i0
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %im = OpLoad %img %st
            %val = OpImageRead %v4 %im %c2
            OpStore %out %val
            OpReturn
            OpFunctionEnd
        )";
        EncodedUirPackage enc{};
        std::string err, log;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err)) << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        uint32_t const ff = view.entry(0u).featureFlags;
        EXPECT_EQ(ff & filair::FEAT_USES_SUBPASS, 0u);
        EXPECT_NE(ff & filair::FEAT_USES_STORAGE_IMAGE, 0u);
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
    }

    // (c) Sampled image OpImageFetch (NO InputAttachment cap!) -> both flags clear.
    {
        std::string const spv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %samp DescriptorSet 2
            OpDecorate %samp Binding 0
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %i32 = OpTypeInt 32 1
            %iv2 = OpTypeVector %i32 2
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %img = OpTypeImage %f32 2D 0 0 0 1 Unknown
            %simg = OpTypeSampledImage %img
            %ptr_s = OpTypePointer UniformConstant %simg
            %ptr_o = OpTypePointer Output %v4
            %samp = OpVariable %ptr_s UniformConstant
            %out = OpVariable %ptr_o Output
            %i0 = OpConstant %i32 0
            %c2 = OpConstantComposite %iv2 %i0 %i0
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %s = OpLoad %simg %samp
            %im = OpImage %img %s
            %val = OpImageFetch %v4 %im %c2 Lod %i0
            OpStore %out %val
            OpReturn
            OpFunctionEnd
        )";
        EncodedUirPackage enc{};
        std::string err, log;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err)) << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        uint32_t const ff = view.entry(0u).featureFlags;
        EXPECT_EQ(ff & filair::FEAT_USES_SUBPASS, 0u);
        EXPECT_EQ(ff & filair::FEAT_USES_STORAGE_IMAGE, 0u);
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
    }
}

TEST_F(UirEncoderTest, PrivateGlobalOpInBoundsAccessChainRoundTrip) {
    // PrivateToLocalPass skips OpInBoundsAccessChain uses; surviving StorageClass::Private array
    // globals must set FEAT_USES_UNSAFE_ARRAY and declare cleanly in GLSL (module scope) and MSL
    // (inside main0) under both -O and -g.
    static char const* const kSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpName %out "outColor"
        OpDecorate %out Location 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %i32 = OpTypeInt 32 1
        %u32 = OpTypeInt 32 0
        %v4 = OpTypeVector %f32 4
        %u2 = OpConstant %u32 2
        %arr = OpTypeArray %f32 %u2
        %ptr_priv_arr = OpTypePointer Private %arr
        %ptr_priv_f32 = OpTypePointer Private %f32
        %ptr_out_v4 = OpTypePointer Output %v4
        %priv = OpVariable %ptr_priv_arr Private
        %out = OpVariable %ptr_out_v4 Output
        %i0 = OpConstant %i32 0
        %f1 = OpConstant %f32 1.0
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %elPtr = OpInBoundsAccessChain %ptr_priv_f32 %priv %i0
        OpStore %elPtr %f1
        %val = OpLoad %f32 %elPtr
        %res = OpCompositeConstruct %v4 %val %val %val %val
        OpStore %out %res
        OpReturn
        OpFunctionEnd
    )";

    for (MaterialBuilder::Optimization const opt : {
            MaterialBuilder::Optimization::PERFORMANCE,
            MaterialBuilder::Optimization::NONE }) {
        EncodedUirPackage enc{};
        std::string err, valLog;
        ASSERT_TRUE(encodeSingleSpirv(kSpv, ShaderStage::FRAGMENT, opt, enc, err)) << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));
        ASSERT_EQ(view.entryCount(), 1u);
        EXPECT_NE(view.entry(0u).featureFlags & filair::FEAT_USES_UNSAFE_ARRAY, 0u);

        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, valLog)) << valLog;

        filair::TextBuffer glslBuf;
        ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, filair::RehydrateOptions{}, glslBuf));
        std::string_view const glslSv(glslBuf.data(), glslBuf.size());
        size_t const mainGlsl = glslSv.find("void main()");
        ASSERT_NE(mainGlsl, std::string_view::npos) << glslSv;
        EXPECT_NE(glslSv.substr(0u, mainGlsl).find("_g"), std::string_view::npos) << glslSv;

        {
            glslang::TShader fs(EShLangFragment);
            filamat::GLSLangCleaner const cleaner;
            std::string const fsCopy(glslSv);
            char const* fsPtr = fsCopy.c_str();
            fs.setStrings(&fsPtr, 1);
            EXPECT_TRUE(fs.parse(&DefaultTBuiltInResource, 300, false, EShMsgDefault))
                    << fs.getInfoLog() << "\n" << fsCopy;
        }

        filair::TextBuffer mslBuf;
        ASSERT_TRUE(filair::rehydrateMsl(view, 0u, filair::RehydrateOptions{}, mslBuf));
        std::string_view const mslSv(mslBuf.data(), mslBuf.size());
        size_t const mainMsl = mslSv.find("main0(");
        ASSERT_NE(mainMsl, std::string_view::npos) << mslSv;
        size_t const bodyOpen = mslSv.find('{', mainMsl);
        ASSERT_NE(bodyOpen, std::string_view::npos) << mslSv;
        EXPECT_EQ(mslSv.substr(0u, mainMsl).find("_g"), std::string_view::npos) << mslSv;
        EXPECT_NE(mslSv.substr(bodyOpen).find("spvUnsafeArray<float, 2> _g"),
                std::string_view::npos) << mslSv;
        EXPECT_NE(mslSv.substr(bodyOpen).find(" = {};"), std::string_view::npos) << mslSv;
    }
}

TEST_F(UirEncoderTest, DualModelSameNamedBlockRehydrateMslNoRedefinition) {
    // Platform::ALL interns distinct mobile (mediump) and desktop (highp) FrameUniforms and
    // MaterialParams TypeRecords; each rehydrated MSL entry must emit each block struct once.
    MaterialBuilder builder;
    builder.name("uir_dual_model_blocks")
            .shading(Shading::UNLIT)
            .parameter("tint", UniformType::FLOAT4, MaterialBuilder::ParameterPrecision::DEFAULT)
            .platform(MaterialBuilder::Platform::ALL)
            .targetApi(MaterialBuilder::TargetApi::VULKAN | MaterialBuilder::TargetApi::METAL)
            .variantFilter(kFilterAll)
            .useUniversalIr(true, false)
            .material(R"(
                void material(inout MaterialInputs material) {
                    prepareMaterial(material);
                    material.baseColor = materialParams.tint * getUserTime().x;
                }
            )");
    Package const pkg = builder.build(*mJs);
    ParsedUirChunks parsed;
    extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
    ASSERT_GE(parsed.view.entryCount(), 4u);

    uint32_t sawFrameUniforms = 0u;
    uint32_t sawMaterialParams = 0u;
    for (uint32_t e = 0u; e < parsed.view.entryCount(); ++e) {
        filair::TextBuffer mslBuf;
        ASSERT_TRUE(filair::rehydrateMsl(
                parsed.view, e, filair::RehydrateOptions{}, mslBuf)) << "entry=" << e;
        std::string_view const mslSv(mslBuf.data(), mslBuf.size());
        size_t const fuCnt = countOccurrences(mslSv, "struct alignas(16) FrameUniforms {");
        size_t const mpCnt = countOccurrences(mslSv, "struct alignas(16) MaterialParams {");
        EXPECT_LE(fuCnt, 1u) << "entry=" << e << "\n" << mslSv;
        EXPECT_LE(mpCnt, 1u) << "entry=" << e << "\n" << mslSv;
        sawFrameUniforms += (fuCnt == 1u) ? 1u : 0u;
        sawMaterialParams += (mpCnt == 1u) ? 1u : 0u;
    }
    EXPECT_GT(sawFrameUniforms, 0u);
    EXPECT_GT(sawMaterialParams, 0u);
}

TEST_F(UirEncoderTest, InputAttachmentUnnamedDoesNotStealUboAbiName) {
    // An unnamed subpassInput at (set=2, binding=0, InputAttachmentIndex=0) coexisting with a
    // named MaterialParams UBO at (set=2, binding=0) must not steal "materialParams" via reverse
    // descNames fallback, and the UBO must retain "materialParams".
    static char const* const kSpv = R"(
        OpCapability Shader
        OpCapability InputAttachment
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpName %MaterialParams "MaterialParams"
        OpName %ubo "materialParams"
        OpDecorate %MaterialParams Block
        OpMemberDecorate %MaterialParams 0 Offset 0
        OpDecorate %ubo DescriptorSet 2
        OpDecorate %ubo Binding 0
        OpDecorate %ia DescriptorSet 2
        OpDecorate %ia Binding 0
        OpDecorate %ia InputAttachmentIndex 0
        OpDecorate %out Location 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %i32 = OpTypeInt 32 1
        %v4 = OpTypeVector %f32 4
        %iv2 = OpTypeVector %i32 2
        %MaterialParams = OpTypeStruct %f32
        %ptr_u = OpTypePointer Uniform %MaterialParams
        %ptr_uf = OpTypePointer Uniform %f32
        %img = OpTypeImage %f32 SubpassData 0 0 0 2 Unknown
        %ptr_ia = OpTypePointer UniformConstant %img
        %ptr_o = OpTypePointer Output %v4
        %ubo = OpVariable %ptr_u Uniform
        %ia = OpVariable %ptr_ia UniformConstant
        %out = OpVariable %ptr_o Output
        %i0 = OpConstant %i32 0
        %c0 = OpConstantComposite %iv2 %i0 %i0
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %im = OpLoad %img %ia
        %col = OpImageRead %v4 %im %c0
        %p0 = OpAccessChain %ptr_uf %ubo %i0
        %s = OpLoad %f32 %p0
        %res = OpVectorTimesScalar %v4 %col %s
        OpStore %out %res
        OpReturn
        OpFunctionEnd
    )";

    EncodedUirPackage enc{};
    std::string err;
    ASSERT_TRUE(encodeSingleSpirv(kSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE, enc, err)) << err;
    filair::UirPackageView view;
    ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));

    bool sawUbo = false;
    bool sawIa = false;
    filair::EntryRecord const& e0 = view.entry(0u);
    for (uint32_t i = 0u; i < e0.ifaceCount; ++i) {
        filair::GlobalRecord const& gr = view.global(view.ifaceGlobalId(e0.ifaceStart + i));
        auto const sc = static_cast<spv::StorageClass>(gr.storageClass);
        if (sc == spv::StorageClass::Uniform) {
            sawUbo = true;
            EXPECT_STREQ(view.getString(gr.abiNameStrId), "materialParams");
        } else if ((gr.flags & filair::GF_HAS_INPUT_ATT) != 0u) {
            sawIa = true;
            EXPECT_EQ(gr.abiNameStrId, 0u);
        }
    }
    EXPECT_TRUE(sawUbo);
    EXPECT_TRUE(sawIa);

    filair::TextBuffer glslBuf;
    ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, filair::RehydrateOptions{}, glslBuf));
    glslang::TShader fs(EShLangFragment);
    filamat::GLSLangCleaner const cleaner;
    std::string const fsCopy(glslBuf.data(), glslBuf.size());
    char const* fsPtr = fsCopy.c_str();
    fs.setStrings(&fsPtr, 1);
    EXPECT_TRUE(fs.parse(&DefaultTBuiltInResource, 300, false, EShMsgDefault))
            << fs.getInfoLog() << "\n" << fsCopy;
}

TEST_F(UirEncoderTest, MetalSidebandMultisampleSamplerKinds) {
    // 1. SAMPLER_2D + multisample=true (mirroring resolveDepth.mat) encodes kind=8 (texture2d_ms).
    {
        MaterialBuilder builder;
        builder.name("uir_pp_ms2d")
                .materialDomain(MaterialDomain::POST_PROCESS)
                .parameter("depth", SamplerType::SAMPLER_2D, SamplerFormat::FLOAT,
                        MaterialBuilder::ParameterPrecision::HIGH,
                        /*filterable=*/false, /*multisample=*/true)
                .output(MaterialBuilder::VariableQualifier::OUT,
                        MaterialBuilder::OutputTarget::COLOR,
                        MaterialBuilder::Precision::DEFAULT,
                        MaterialBuilder::OutputType::FLOAT4, "outColor", 0)
                .platform(MaterialBuilder::Platform::ALL)
                .targetApi(MaterialBuilder::TargetApi::VULKAN |
                           MaterialBuilder::TargetApi::METAL)
                .useUniversalIr(true, false)
                .material(R"(
                    void postProcess(inout PostProcessInputs postProcess) {
                        vec4 d = texelFetch(materialParams_depth, ivec2(0, 0), 0);
                        postProcess.outColor = d;
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);

        bool foundMs2d = false;
        for (uint32_t i = 0u; i < parsed.view.mslDescCount(); ++i) {
            filair::MslSidebandDesc const& sd = parsed.view.mslDescs()[i];
            if (std::string_view(parsed.view.getString(sd.nameStrId)) == "materialParams_depth") {
                foundMs2d = true;
                EXPECT_EQ(sd.kindAndFlags & 0x1Fu, 8u);
                EXPECT_EQ((sd.kindAndFlags >> 5u) & 0x3u, 0u);
            }
        }
        EXPECT_TRUE(foundMs2d);

        int32_t const fsIdx = parsed.view.findEntry(1u, 0u, 1u);
        ASSERT_GE(fsIdx, 0);
        filair::TextBuffer mslBuf;
        ASSERT_TRUE(filair::rehydrateMsl(parsed.view, static_cast<uint32_t>(fsIdx),
                filair::RehydrateOptions{}, mslBuf));
        std::string_view const mslSv(mslBuf.data(), mslBuf.size());
        EXPECT_NE(mslSv.find("texture2d_ms<float> materialParams_depth [[id(2)]];"),
                std::string_view::npos) << mslSv;
        EXPECT_EQ(mslSv.find("texture2d<float> materialParams_depth"),
                std::string_view::npos) << mslSv;
    }

    // 2. SAMPLER_2D_ARRAY + multisample=true encodes kind=9 (texture2d_ms_array<int/uint/float>).
    static char const* const kMinFragSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %f1 = OpConstant %f32 1.0
        %c1 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
        %main = OpFunction %void None %fn
        %bb = OpLabel
        OpStore %out %c1
        OpReturn
        OpFunctionEnd
    )";

    auto makeMsDescSet = [](DescriptorType dt, SamplerType st, SamplerFormat fmt,
            char const* name) {
        DescriptorSets sets{};
        size_t const perMat = static_cast<size_t>(DescriptorSetBindingPoints::PER_MATERIAL);
        sets[perMat] = DescriptorSetInfo::with_capacity(1u);
        DescriptorSetLayoutDescriptor layout{};
        layout.type = dt;
        layout.stageFlags = ShaderStageFlags::FRAGMENT;
        layout.binding = 1u;
        layout.flags = DescriptorFlags::NONE;
        layout.count = 0u;
        SamplerInterfaceBlock::SamplerInfo si{};
        si.name = utils::CString(name);
        si.binding = 1u;
        si.type = st;
        si.format = fmt;
        si.precision = Precision::HIGH;
        si.multisample = true;
        sets[perMat].emplace_back(utils::CString(name), layout, si);
        return sets;
    };

    auto makeMsArrayFragSpv = [](char const* extraTypes, char const* elemType,
            char const* fetchVecType, char const* convertOp) {
        std::string spv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %tex DescriptorSet 2
            OpDecorate %tex Binding 1
            OpDecorate %out Location 0
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %f32 = OpTypeFloat 32
            %i32 = OpTypeInt 32 1
            %v4f = OpTypeVector %f32 4
            %iv3 = OpTypeVector %i32 3
        )";
        spv += extraTypes;
        spv += "\n%img = OpTypeImage ";
        spv += elemType;
        spv += R"( 2D 0 1 1 1 Unknown
            %simg = OpTypeSampledImage %img
            %ptr_s = OpTypePointer UniformConstant %simg
            %ptr_o = OpTypePointer Output %v4f
            %tex = OpVariable %ptr_s UniformConstant
            %out = OpVariable %ptr_o Output
            %i0 = OpConstant %i32 0
            %c3 = OpConstantComposite %iv3 %i0 %i0 %i0
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %s = OpLoad %simg %tex
            %im = OpImage %img %s
            %raw = OpImageFetch )";
        spv += fetchVecType;
        spv += " %im %c3 Sample %i0\n";
        spv += convertOp;
        spv += R"(
            OpStore %out %res
            OpReturn
            OpFunctionEnd
        )";
        return spv;
    };

    struct MsArrCase {
        DescriptorType dt;
        SamplerFormat fmt;
        uint32_t fmtCode;
        char const* extraTypes;
        char const* elemType;
        char const* fetchVecType;
        char const* convertOp;
        char const* expectedMsl;
    };
    MsArrCase const msArrCases[] = {
        { DescriptorType::SAMPLER_2D_ARRAY_FLOAT, SamplerFormat::FLOAT, 0u,
          "", "%f32", "%v4f", "%res = OpCopyObject %v4f %raw",
          "texture2d_ms_array<float> materialParams_msArr [[id(2)]];" },
        { DescriptorType::SAMPLER_2D_ARRAY_INT, SamplerFormat::INT, 1u,
          "%v4i = OpTypeVector %i32 4", "%i32", "%v4i", "%res = OpConvertSToF %v4f %raw",
          "texture2d_ms_array<int> materialParams_msArr [[id(2)]];" },
        { DescriptorType::SAMPLER_2D_ARRAY_UINT, SamplerFormat::UINT, 2u,
          "%u32 = OpTypeInt 32 0\n%v4u = OpTypeVector %u32 4", "%u32", "%v4u",
          "%res = OpConvertUToF %v4f %raw",
          "texture2d_ms_array<uint> materialParams_msArr [[id(2)]];" },
    };
    for (MsArrCase const& tc : msArrCases) {
        EncodedUirPackage enc{};
        std::string err;
        DescriptorSets descs = makeMsDescSet(tc.dt,
                SamplerType::SAMPLER_2D_ARRAY, tc.fmt, "materialParams_msArr");
        std::string const spv = makeMsArrayFragSpv(
                tc.extraTypes, tc.elemType, tc.fetchVecType, tc.convertOp);
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err,
                /*emitMetalSideband=*/true, filair::API_VULKAN | filair::API_METAL,
                std::move(descs))) << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size(),
                enc.sidebandBytes.data(), enc.sidebandBytes.size()));
        ASSERT_EQ(view.mslDescCount(), 1u);
        filair::MslSidebandDesc const& sd = view.mslDescs()[0];
        EXPECT_EQ(sd.kindAndFlags & 0x1Fu, 9u);
        EXPECT_EQ((sd.kindAndFlags >> 5u) & 0x3u, tc.fmtCode);

        filair::TextBuffer mslBuf;
        ASSERT_TRUE(filair::rehydrateMsl(view, 0u, filair::RehydrateOptions{}, mslBuf));
        std::string_view const mslSv(mslBuf.data(), mslBuf.size());
        EXPECT_NE(mslSv.find(tc.expectedMsl), std::string_view::npos) << mslSv;
    }

    // 3. Invalid multisample shadow sampler and unsupported multisample 3D kind must fail loudly.
    expectEncodeFailure(kMinFragSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE, "multisample shadow",
            /*emitMetalSideband=*/true, filair::API_VULKAN | filair::API_METAL,
            makeMsDescSet(DescriptorType::SAMPLER_2D_DEPTH, SamplerType::SAMPLER_2D,
                    SamplerFormat::SHADOW, "materialParams_msShadow"));
    expectEncodeFailure(kMinFragSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE, "unsupported multisample",
            /*emitMetalSideband=*/true, filair::API_VULKAN | filair::API_METAL,
            makeMsDescSet(DescriptorType::SAMPLER_3D_FLOAT, SamplerType::SAMPLER_3D,
                    SamplerFormat::FLOAT, "materialParams_ms3d"));
}

TEST_F(UirEncoderTest, FoldCompositeExtractAcrossRelaxedPrecisionAndBlockOtherDecs) {
    // 1. RelaxedPrecision OpCompositeExtract from an un-decorated OpCompositeConstruct %Struct
    //    must fold directly to its source operand, eliminating the dead struct and avoiding
    //    spurious ExprWidthCast ping-pong.
    {
        std::string const spv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out %in_f
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %out RelaxedPrecision
            OpDecorate %in_f Location 1
            OpDecorate %in_f RelaxedPrecision
            OpDecorate %a RelaxedPrecision
            OpDecorate %b RelaxedPrecision
            OpDecorate %ex RelaxedPrecision
            OpDecorate %v RelaxedPrecision
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %st = OpTypeStruct %f32 %f32
            %ptr_o = OpTypePointer Output %v4
            %ptr_i = OpTypePointer Input %f32
            %out = OpVariable %ptr_o Output
            %in_f = OpVariable %ptr_i Input
            %f1 = OpConstant %f32 1.0
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %a = OpLoad %f32 %in_f
            %b = OpFAdd %f32 %a %f1
            %s = OpCompositeConstruct %st %a %b
            %ex = OpCompositeExtract %f32 %s 1
            %v = OpCompositeConstruct %v4 %ex %ex %ex %ex
            OpStore %out %v
            OpReturn
            OpFunctionEnd
        )";
        std::string const directSpv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out %in_f
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %out RelaxedPrecision
            OpDecorate %in_f Location 1
            OpDecorate %in_f RelaxedPrecision
            OpDecorate %a RelaxedPrecision
            OpDecorate %b RelaxedPrecision
            OpDecorate %v RelaxedPrecision
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %ptr_o = OpTypePointer Output %v4
            %ptr_i = OpTypePointer Input %f32
            %out = OpVariable %ptr_o Output
            %in_f = OpVariable %ptr_i Input
            %f1 = OpConstant %f32 1.0
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %a = OpLoad %f32 %in_f
            %b = OpFAdd %f32 %a %f1
            %v = OpCompositeConstruct %v4 %b %b %b %b
            OpStore %out %v
            OpReturn
            OpFunctionEnd
        )";
        EncodedUirPackage enc{}, encDirect{};
        std::string err, log;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err,
                /*emitMetalSideband=*/true,
                filair::API_OPENGL | filair::API_VULKAN | filair::API_METAL)) << err;
        ASSERT_TRUE(encodeSingleSpirv(directSpv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, encDirect, err,
                /*emitMetalSideband=*/true,
                filair::API_OPENGL | filair::API_VULKAN | filair::API_METAL)) << err;
        // Struct construct+extract folds away completely: zero extra ExprWidthCasts and
        // byte-for-byte identical MAT_UIR output vs the direct shader.
        EXPECT_EQ(enc.stats.totalWidthCasts, encDirect.stats.totalWidthCasts);
        EXPECT_EQ(enc.uirBytes, encDirect.uirBytes);

        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size(),
                enc.sidebandBytes.data(), enc.sidebandBytes.size()));
        for (uint32_t tid = filair::kSharedTypeBase; tid < view.typeCount(); ++tid) {
            uint16_t const id = static_cast<uint16_t>(tid);
            if (!view.isTypePresent(id)) {
                continue;
            }
            EXPECT_NE(filair::TypeKind(view.type(id).kind), filair::TypeKind::Struct)
                    << "temporary non-block struct survived in SEC_TYPES at tid=" << tid;
        }
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
        filair::TextBuffer glsl, msl;
        ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, filair::RehydrateOptions{}, glsl));
        ASSERT_TRUE(filair::rehydrateMsl(view, 0u, filair::RehydrateOptions{}, msl));
    }

    // 2. Non-RelaxedPrecision decoration (NoContraction) on OpCompositeExtract must still block
    //    folding so Stage A does not silently erase the unsupported decoration before Phase 1b.
    expectEncodeFailure(R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        OpDecorate %ex NoContraction
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %st = OpTypeStruct %f32 %f32
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %f32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_i Input
        %f1 = OpConstant %f32 1.0
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %a = OpLoad %f32 %in_f
        %b = OpFAdd %f32 %a %f1
        %s = OpCompositeConstruct %st %a %b
        %ex = OpCompositeExtract %f32 %s 1
        %v = OpCompositeConstruct %v4 %ex %ex %ex %ex
        OpStore %out %v
        OpReturn
        OpFunctionEnd
    )", ShaderStage::FRAGMENT, MaterialBuilder::Optimization::PERFORMANCE,
            "unsupported OpDecorate decoration (42)");

    // 3. Standalone OpCopyObject retains subset safety: RelaxedPrecision copy of a highp value is
    //    preserved (not folded away into a highp consumer), an undecorated copy of a
    //    RelaxedPrecision value folds cleanly, and NoContraction on OpCopyObject is still blocked.
    {
        std::string const copySpv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out %in_f
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %in_f Location 1
            OpDecorate %cp RelaxedPrecision
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %ptr_o = OpTypePointer Output %v4
            %ptr_i = OpTypePointer Input %f32
            %out = OpVariable %ptr_o Output
            %in_f = OpVariable %ptr_i Input
            %f1 = OpConstant %f32 1.0
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %a = OpLoad %f32 %in_f
            %cp = OpCopyObject %f32 %a
            %sum = OpFAdd %f32 %cp %f1
            %v = OpCompositeConstruct %v4 %sum %sum %sum %sum
            OpStore %out %v
            OpReturn
            OpFunctionEnd
        )";
        std::string const directHighpSpv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out %in_f
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %in_f Location 1
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %ptr_o = OpTypePointer Output %v4
            %ptr_i = OpTypePointer Input %f32
            %out = OpVariable %ptr_o Output
            %in_f = OpVariable %ptr_i Input
            %f1 = OpConstant %f32 1.0
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %a = OpLoad %f32 %in_f
            %sum = OpFAdd %f32 %a %f1
            %v = OpCompositeConstruct %v4 %sum %sum %sum %sum
            OpStore %out %v
            OpReturn
            OpFunctionEnd
        )";
        EncodedUirPackage enc{}, encDirect{};
        std::string err, log;
        ASSERT_TRUE(encodeSingleSpirv(copySpv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, enc, err,
                /*emitMetalSideband=*/true,
                filair::API_OPENGL | filair::API_VULKAN | filair::API_METAL)) << err;
        ASSERT_TRUE(encodeSingleSpirv(directHighpSpv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, encDirect, err,
                /*emitMetalSideband=*/true,
                filair::API_OPENGL | filair::API_VULKAN | filair::API_METAL)) << err;
        // RelaxedPrecision OpCopyObject survives folding: narrows highp load and widens back for
        // the highp OpFAdd (2 width casts vs 0 when the copy is absent).
        EXPECT_EQ(enc.stats.totalWidthCasts, 2u);
        EXPECT_EQ(encDirect.stats.totalWidthCasts, 0u);
        EXPECT_NE(enc.uirBytes, encDirect.uirBytes);

        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size(),
                enc.sidebandBytes.data(), enc.sidebandBytes.size()));
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
        filair::TextBuffer msl;
        ASSERT_TRUE(filair::rehydrateMsl(view, 0u, filair::RehydrateOptions{}, msl));
    }
    {
        std::string const copyHighpOfRelaxedSpv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out %in_f
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %in_f Location 1
            OpDecorate %in_f RelaxedPrecision
            OpDecorate %a RelaxedPrecision
            OpDecorate %b RelaxedPrecision
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %ptr_o = OpTypePointer Output %v4
            %ptr_i = OpTypePointer Input %f32
            %out = OpVariable %ptr_o Output
            %in_f = OpVariable %ptr_i Input
            %f2 = OpConstant %f32 2.0
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %a = OpLoad %f32 %in_f
            %b = OpFAdd %f32 %a %f2
            %cp = OpCopyObject %f32 %b
            %prod = OpFMul %f32 %cp %cp
            %v = OpCompositeConstruct %v4 %prod %prod %prod %prod
            OpStore %out %v
            OpReturn
            OpFunctionEnd
        )";
        std::string const directHighpOfRelaxedSpv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out %in_f
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %in_f Location 1
            OpDecorate %in_f RelaxedPrecision
            OpDecorate %a RelaxedPrecision
            OpDecorate %b RelaxedPrecision
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %ptr_o = OpTypePointer Output %v4
            %ptr_i = OpTypePointer Input %f32
            %out = OpVariable %ptr_o Output
            %in_f = OpVariable %ptr_i Input
            %f2 = OpConstant %f32 2.0
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %a = OpLoad %f32 %in_f
            %b = OpFAdd %f32 %a %f2
            %prod = OpFMul %f32 %b %b
            %v = OpCompositeConstruct %v4 %prod %prod %prod %prod
            OpStore %out %v
            OpReturn
            OpFunctionEnd
        )";
        EncodedUirPackage encFold{}, encDirect{};
        std::string err, log;
        ASSERT_TRUE(encodeSingleSpirv(copyHighpOfRelaxedSpv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, encFold, err,
                /*emitMetalSideband=*/true,
                filair::API_OPENGL | filair::API_VULKAN | filair::API_METAL)) << err;
        ASSERT_TRUE(encodeSingleSpirv(directHighpOfRelaxedSpv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::PERFORMANCE, encDirect, err,
                /*emitMetalSideband=*/true,
                filair::API_OPENGL | filair::API_VULKAN | filair::API_METAL)) << err;
        // Undecorated OpCopyObject of a RelaxedPrecision value folds identically to direct use
        // while preserving highp widening at the undecorated OpFMul consumer.
        EXPECT_EQ(encFold.stats.totalWidthCasts, encDirect.stats.totalWidthCasts);
        EXPECT_GT(encFold.stats.totalWidthCasts, 0u);
        EXPECT_EQ(encFold.uirBytes, encDirect.uirBytes);

        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(encFold.uirBytes.data(), encFold.uirBytes.size(),
                encFold.sidebandBytes.data(), encFold.sidebandBytes.size()));
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
        filair::TextBuffer msl;
        ASSERT_TRUE(filair::rehydrateMsl(view, 0u, filair::RehydrateOptions{}, msl));
    }
    expectEncodeFailure(R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        OpDecorate %cp NoContraction
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %f32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_i Input
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %a = OpLoad %f32 %in_f
        %cp = OpCopyObject %f32 %a
        %v = OpCompositeConstruct %v4 %cp %cp %cp %cp
        OpStore %out %v
        OpReturn
        OpFunctionEnd
    )", ShaderStage::FRAGMENT, MaterialBuilder::Optimization::PERFORMANCE,
            "unsupported OpDecorate decoration (42)");
}

TEST_F(UirEncoderTest, CollapseScalarNullAndUndefToBuiltinConstants) {
    // Use Optimization::NONE so Stage A does not fold away OpConstantNull / OpUndef operands.
    std::string const spv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f %in_i %in_u
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        OpDecorate %in_i Location 2
        OpDecorate %in_i Flat
        OpDecorate %in_u Location 3
        OpDecorate %in_u Flat
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %u32 = OpTypeInt 32 0
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_f = OpTypePointer Input %f32
        %ptr_i = OpTypePointer Input %i32
        %ptr_u = OpTypePointer Input %u32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_f Input
        %in_i = OpVariable %ptr_i Input
        %in_u = OpVariable %ptr_u Input
        %nb = OpConstantNull %bool
        %ni = OpConstantNull %i32
        %nu = OpConstantNull %u32
        %nf = OpConstantNull %f32
        %ub = OpUndef %bool
        %ui = OpUndef %i32
        %uu = OpUndef %u32
        %uf = OpUndef %f32
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %lf = OpLoad %f32 %in_f
        %li = OpLoad %i32 %in_i
        %lu = OpLoad %u32 %in_u
        %f_a = OpFAdd %f32 %lf %nf
        %f_b = OpFAdd %f32 %f_a %uf
        %i_a = OpIAdd %i32 %li %ni
        %i_b = OpIAdd %i32 %i_a %ui
        %i_f = OpConvertSToF %f32 %i_b
        %u_a = OpIAdd %u32 %lu %nu
        %u_b = OpIAdd %u32 %u_a %uu
        %u_f = OpConvertUToF %f32 %u_b
        %s_a = OpSelect %f32 %nb %f_b %i_f
        %s_b = OpSelect %f32 %ub %s_a %u_f
        %res = OpCompositeConstruct %v4 %f_b %i_f %u_f %s_b
        OpStore %out %res
        OpReturn
        OpFunctionEnd
    )";

    EncodedUirPackage enc{};
    std::string err, log;
    ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE, enc, err)) << err;

    filair::UirPackageView view;
    ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));

    // Zero stored scalar ConstKind::Null records in SEC_CONSTS.
    for (uint32_t cid = filair::kBuiltinConstCount; cid < view.constCount(); ++cid) {
        filair::ConstRecord const& cr = view.constant(static_cast<uint16_t>(cid));
        if (filair::ConstKind(cr.kind) == filair::ConstKind::Null) {
            EXPECT_NE(cr.typeId, filair::TYPE_BOOL);
            EXPECT_NE(cr.typeId, filair::TYPE_INT);
            EXPECT_NE(cr.typeId, filair::TYPE_UINT);
            EXPECT_NE(cr.typeId, filair::TYPE_FLOAT);
        }
    }

    IrScanSummary const scan = scanEntryIr(view, 0u);
    ASSERT_FALSE(scan.streamDesync);
    std::set<uint16_t> const seenConsts(scan.constIds.begin(), scan.constIds.end());
    EXPECT_NE(seenConsts.count(filair::CONST_FALSE), 0u);
    EXPECT_NE(seenConsts.count(filair::CONST_I0), 0u);
    EXPECT_NE(seenConsts.count(filair::CONST_U0), 0u);
    EXPECT_NE(seenConsts.count(filair::CONST_F0), 0u);

    std::vector<uint32_t> reSpv;
    ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
    EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
    filair::TextBuffer glsl;
    ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, filair::RehydrateOptions{}, glsl));
}

TEST_F(UirEncoderTest, ReachabilityPrunesDeadPointersAndStructsWhileValidatingAllTypes) {
    // 1. Even under Optimization::NONE (no Stage A DCE), intermediate OpAccessChain pointers
    //    and unreferenced non-block OpTypeStructs must be excluded from SEC_TYPES.
    {
        std::string const spv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %blk Block
            OpMemberDecorate %blk 0 Offset 0
            OpMemberDecorate %blk 1 Offset 16
            OpDecorate %ubo DescriptorSet 2
            OpDecorate %ubo Binding 0
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %f32 = OpTypeFloat 32
            %i32 = OpTypeInt 32 1
            %v4 = OpTypeVector %f32 4
            %blk = OpTypeStruct %f32 %v4
            %dead_st = OpTypeStruct %f32 %i32 %v4
            %ptr_dead = OpTypePointer Function %dead_st
            %ptr_u = OpTypePointer Uniform %blk
            %ptr_uf = OpTypePointer Uniform %f32
            %ptr_uv4 = OpTypePointer Uniform %v4
            %ptr_o = OpTypePointer Output %v4
            %ubo = OpVariable %ptr_u Uniform
            %out = OpVariable %ptr_o Output
            %i0 = OpConstant %i32 0
            %i1 = OpConstant %i32 1
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %p0 = OpAccessChain %ptr_uf %ubo %i0
            %p1 = OpAccessChain %ptr_uv4 %ubo %i1
            %s0 = OpLoad %f32 %p0
            %v1 = OpLoad %v4 %p1
            %vs = OpCompositeConstruct %v4 %s0 %s0 %s0 %s0
            %res = OpFAdd %v4 %v1 %vs
            OpStore %out %res
            OpReturn
            OpFunctionEnd
        )";
        EncodedUirPackage enc{};
        std::string err, log;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::NONE, enc, err)) << err;

        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));

        uint32_t blockStructCount = 0u;
        uint32_t nonBlockStructCount = 0u;
        uint32_t uniformPtrToBlockCount = 0u;
        uint32_t uniformPtrToScalarOrVecCount = 0u;
        uint32_t funcPtrCount = 0u;
        for (uint32_t tid = filair::kSharedTypeBase; tid < view.typeCount(); ++tid) {
            uint16_t const id = static_cast<uint16_t>(tid);
            if (!view.isTypePresent(id)) {
                continue;
            }
            filair::TypeRecord const& tr = view.type(id);
            if (filair::TypeKind(tr.kind) == filair::TypeKind::Struct) {
                if ((tr.flags & filair::TF_IS_BLOCK) != 0u) {
                    ++blockStructCount;
                } else {
                    ++nonBlockStructCount;
                }
            } else if (filair::TypeKind(tr.kind) == filair::TypeKind::Pointer) {
                if (tr.widthOrDim == uint8_t(spv::StorageClass::Uniform)) {
                    if (tr.subTypeId == filair::TYPE_FLOAT || tr.subTypeId == filair::TYPE_VEC4) {
                        ++uniformPtrToScalarOrVecCount;
                    } else if (view.isTypePresent(tr.subTypeId) &&
                            filair::TypeKind(view.type(tr.subTypeId).kind) ==
                                    filair::TypeKind::Struct) {
                        ++uniformPtrToBlockCount;
                    }
                } else if (tr.widthOrDim == uint8_t(spv::StorageClass::Function)) {
                    ++funcPtrCount;
                }
            }
        }
        EXPECT_EQ(blockStructCount, 1u);
        EXPECT_EQ(nonBlockStructCount, 0u);
        EXPECT_EQ(uniformPtrToBlockCount, 1u);
        EXPECT_EQ(uniformPtrToScalarOrVecCount, 0u);
        EXPECT_EQ(funcPtrCount, 0u);

        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
        filair::TextBuffer glsl;
        ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, filair::RehydrateOptions{}, glsl));
    }

    // 2. Unreferenced malformed types (e.g., 256-member dead OpTypeStruct) must STILL fail loudly
    //    during upfront module validation under Optimization::NONE.
    {
        std::string members;
        for (uint32_t i = 0u; i < 256u; ++i) {
            members += " %f32";
        }
        std::string const badDeadStructSpv =
                "OpCapability Shader\n"
                "OpMemoryModel Logical GLSL450\n"
                "OpEntryPoint Fragment %main \"main\" %out\n"
                "OpExecutionMode %main OriginUpperLeft\n"
                "OpDecorate %out Location 0\n"
                "%void = OpTypeVoid\n"
                "%fn = OpTypeFunction %void\n"
                "%f32 = OpTypeFloat 32\n"
                "%v4 = OpTypeVector %f32 4\n"
                "%big = OpTypeStruct" + members + "\n"
                "%ptr_big = OpTypePointer Function %big\n"
                "%ptr_o = OpTypePointer Output %v4\n"
                "%out = OpVariable %ptr_o Output\n"
                "%f1 = OpConstant %f32 1.0\n"
                "%c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1\n"
                "%main = OpFunction %void None %fn\n"
                "%bb = OpLabel\n"
                "OpStore %out %c4\n"
                "OpReturn\n"
                "OpFunctionEnd\n";
        // Under Optimization::NONE, Stage A does not strip dead module-scope types, so this
        // directly exercises buildEntryPools upfront validation on an unreferenced dead struct
        // and pointer even though reachability prunes dead types from SEC_TYPES.
        expectEncodeFailure(badDeadStructSpv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::NONE,
                "struct member count (256) exceeds uint8_t limit (255)");
    }
}

TEST_F(UirEncoderTest, OptimizedCanonicalFirstUseLocalRenumbering) {
    // Construct a fragment shader with 3 distinct-typed locals allocated in reverse phase order:
    //   - Phase 1 (OpVariable): dynamically indexed vec4 local, touched LAST (after %m1).
    //   - Phase 2 (OpPhi):      vec3 phi across %t1/%f1_bb, touched SECOND.
    //   - Phase 2 (OpPhi):      vec2 phi across %t0/%f0_bb, touched FIRST!
    // Under PERFORMANCE, bijective canonical first-use renumbering reorders them to
    // [vec2, vec3, vec4]; under NONE (-g), debug allocation order keeps vec4 at index 0.
    std::string const spv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f %in_i
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        OpDecorate %in_i Location 2
        OpDecorate %in_i Flat
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v2 = OpTypeVector %f32 2
        %v3 = OpTypeVector %f32 3
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_f = OpTypePointer Input %f32
        %ptr_i = OpTypePointer Input %i32
        %ptr_fv4 = OpTypePointer Function %v4
        %ptr_ff = OpTypePointer Function %f32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_f Input
        %in_i = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %i1 = OpConstant %i32 1
        %f0 = OpConstant %f32 0.0
        %f1 = OpConstant %f32 1.0
        %f2 = OpConstant %f32 2.0
        %v2_0 = OpConstantComposite %v2 %f0 %f0
        %v3_0 = OpConstantComposite %v3 %f0 %f0 %f0
        %v4_0 = OpConstantComposite %v4 %f0 %f0 %f0 %f0
        %main = OpFunction %void None %fn
        %entry = OpLabel
        %lv4 = OpVariable %ptr_fv4 Function
        %x = OpLoad %f32 %in_f
        %idx = OpLoad %i32 %in_i
        %c0 = OpSLessThan %bool %idx %i0
        OpSelectionMerge %m0 None
        OpBranchConditional %c0 %t0 %f0_bb
        %t0 = OpLabel
        %x1 = OpFAdd %f32 %x %f1
        %p_v2 = OpCompositeConstruct %v2 %x1 %x
        OpBranch %m0
        %f0_bb = OpLabel
        %p_v2_alt = OpCompositeConstruct %v2 %x %x
        OpBranch %m0
        %m0 = OpLabel
        %phi_v2 = OpPhi %v2 %p_v2 %t0 %p_v2_alt %f0_bb
        %c1 = OpSLessThan %bool %idx %i1
        OpSelectionMerge %m1 None
        OpBranchConditional %c1 %t1 %f1_bb
        %t1 = OpLabel
        %e0 = OpCompositeExtract %f32 %phi_v2 0
        %a3 = OpCompositeConstruct %v3 %e0 %f1 %f2
        OpBranch %m1
        %f1_bb = OpLabel
        %e1 = OpCompositeExtract %f32 %phi_v2 1
        %b3 = OpCompositeConstruct %v3 %f2 %e1 %f1
        OpBranch %m1
        %m1 = OpLabel
        %phi_v3 = OpPhi %v3 %a3 %t1 %b3 %f1_bb
        OpStore %lv4 %v4_0
        %elemPtr = OpAccessChain %ptr_ff %lv4 %idx
        %v3x = OpCompositeExtract %f32 %phi_v3 0
        OpStore %elemPtr %v3x
        %lv4_val = OpLoad %v4 %lv4
        %v3y = OpCompositeExtract %f32 %phi_v3 1
        %v3z = OpCompositeExtract %f32 %phi_v3 2
        %v2x = OpCompositeExtract %f32 %phi_v2 0
        %v2y = OpCompositeExtract %f32 %phi_v2 1
        %tail = OpCompositeConstruct %v4 %v2x %v2y %v3y %v3z
        %final_v = OpFAdd %v4 %lv4_val %tail
        OpStore %out %final_v
        OpReturn
        OpFunctionEnd
    )";

    EncodedUirPackage encPerf1{}, encPerf2{}, encNone{};
    std::string err, log;
    ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE, encPerf1, err,
            /*emitMetalSideband=*/true,
            filair::API_OPENGL | filair::API_VULKAN | filair::API_METAL)) << err;
    ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE, encPerf2, err,
            /*emitMetalSideband=*/true,
            filair::API_OPENGL | filair::API_VULKAN | filair::API_METAL)) << err;
    EXPECT_EQ(encPerf1.uirBytes, encPerf2.uirBytes);

    ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE, encNone, err)) << err;

    filair::UirPackageView viewPerf, viewNone;
    ASSERT_TRUE(viewPerf.parse(encPerf1.uirBytes.data(), encPerf1.uirBytes.size(),
            encPerf1.sidebandBytes.data(), encPerf1.sidebandBytes.size()));
    ASSERT_TRUE(viewNone.parse(encNone.uirBytes.data(), encNone.uirBytes.size()));

    filair::FuncRecord const& fnPerf = viewPerf.func(viewPerf.entry(0u).rootFuncId);
    filair::FuncRecord const& fnNone = viewNone.func(viewNone.entry(0u).rootFuncId);
    ASSERT_GE(fnPerf.localVarCount, 3u);
    ASSERT_GE(fnNone.localVarCount, 3u);
    EXPECT_EQ(fnPerf.localVarCount, fnNone.localVarCount);

    // Under -g (NONE), OpVariable (vec4) remains at local index 0 (allocation order).
    EXPECT_EQ(viewNone.localVar(fnNone.localVarStart).valueTypeId, filair::TYPE_VEC4);

    // Under PERFORMANCE, canonical first-use ordering places the first-touched vec2 phi local
    // before the second-touched vec3 phi local, and both before the last-touched vec4 OpVariable.
    int32_t posVec2 = -1;
    int32_t posVec3 = -1;
    int32_t posVec4 = -1;
    for (uint16_t i = 0u; i < fnPerf.localVarCount; ++i) {
        uint16_t const vt = viewPerf.localVar(uint32_t(fnPerf.localVarStart) + i).valueTypeId;
        if (vt == filair::TYPE_VEC2 && posVec2 < 0) posVec2 = int32_t(i);
        if (vt == filair::TYPE_VEC3 && posVec3 < 0) posVec3 = int32_t(i);
        if (vt == filair::TYPE_VEC4 && posVec4 < 0) posVec4 = int32_t(i);
    }
    ASSERT_GE(posVec2, 0);
    ASSERT_GE(posVec3, 0);
    ASSERT_GE(posVec4, 0);
    EXPECT_LT(posVec2, posVec3);
    EXPECT_LT(posVec3, posVec4);

    // Round-trip SPIR-V, GLSL (ESSL 300 & GL 410), and MSL validity after renumbering.
    std::vector<uint32_t> reSpv;
    ASSERT_TRUE(filair::rehydrateSpirv(viewPerf, 0u, filair::RehydrateOptions{}, reSpv));
    EXPECT_TRUE(validateSpirv(reSpv, log)) << log;

    filair::RehydrateOptions glsl300{};
    filair::RehydrateOptions glsl410{};
    glsl410.forceDesktopGlsl = true;
    filair::TextBuffer glslBuf300, glslBuf410, mslBuf;
    ASSERT_TRUE(filair::rehydrateGlsl(viewPerf, 0u, glsl300, glslBuf300));
    ASSERT_TRUE(filair::rehydrateGlsl(viewPerf, 0u, glsl410, glslBuf410));
    ASSERT_TRUE(filair::rehydrateMsl(viewPerf, 0u, filair::RehydrateOptions{}, mslBuf));
}

TEST_F(UirEncoderTest, UnusedAndDeadBranchedFunctionScopeOpUndef) {
    auto verifyPrunedAndValid = [&](std::string const& spv,
            MaterialBuilder::Optimization opt, bool expectNoStructs) {
        std::vector<uint32_t> inBin;
        std::string err, log;
        ASSERT_TRUE(assembleSpirv(spv, inBin, log)) << log;
        ASSERT_TRUE(validateSpirv(inBin, log)) << log;

        EncodedUirPackage enc{};
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT, opt, enc, err)) << err;

        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size()));

        for (uint32_t cid = filair::kBuiltinConstCount; cid < view.constCount(); ++cid) {
            filair::ConstRecord const& cr = view.constant(static_cast<uint16_t>(cid));
            EXPECT_NE(filair::ConstKind(cr.kind), filair::ConstKind::Null)
                    << "unexpected OpUndef/Null constant leaked into SEC_CONSTS at cid=" << cid;
        }
        if (expectNoStructs) {
            for (uint32_t tid = filair::kSharedTypeBase; tid < view.typeCount(); ++tid) {
                uint16_t const id = static_cast<uint16_t>(tid);
                if (!view.isTypePresent(id)) {
                    continue;
                }
                EXPECT_NE(filair::TypeKind(view.type(id).kind), filair::TypeKind::Struct)
                        << "dead OpUndef struct leaked into SEC_TYPES at tid=" << tid;
            }
        }

        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
        filair::TextBuffer glsl;
        ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, filair::RehydrateOptions{}, glsl));
    };

    // (a) Unused function-scope OpUndef (scalar float, vec4, and struct) succeeds under both
    //     NONE and PREPROCESSOR while keeping composite OpUndef and dead struct pruned.
    {
        std::string const unusedSpv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %i32 = OpTypeInt 32 1
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %dead_st = OpTypeStruct %f32 %i32
            %ptr_o = OpTypePointer Output %v4
            %out = OpVariable %ptr_o Output
            %f1 = OpConstant %f32 1.0
            %c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %dead_f = OpUndef %f32
            %dead_v4 = OpUndef %v4
            %dead_s = OpUndef %dead_st
            OpStore %out %c4
            OpReturn
            OpFunctionEnd
        )";
        verifyPrunedAndValid(unusedSpv, MaterialBuilder::Optimization::NONE, true);
        verifyPrunedAndValid(unusedSpv, MaterialBuilder::Optimization::PREPROCESSOR, true);
    }

    // (b) Originally live function-scope OpUndef (including non-builtin struct type so the
    //     ConstKind::Null check is non-vacuous) whose sole user lies in a statically-false
    //     branch removed by DeadBranchElimPass succeeds and stays pruned under NONE.
    {
        std::string const deadBranchSpv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %bool = OpTypeBool
            %i32 = OpTypeInt 32 1
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %dead_st = OpTypeStruct %f32 %i32
            %ptr_o = OpTypePointer Output %v4
            %out = OpVariable %ptr_o Output
            %false = OpConstantFalse %bool
            %f1 = OpConstant %f32 1.0
            %c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
            %main = OpFunction %void None %fn
            %entry = OpLabel
            %u_f = OpUndef %f32
            %u_v4 = OpUndef %v4
            %u_st = OpUndef %dead_st
            OpSelectionMerge %merge None
            OpBranchConditional %false %dead_bb %merge
            %dead_bb = OpLabel
            %u_sf = OpCompositeExtract %f32 %u_st 0
            %dead_splat = OpCompositeConstruct %v4 %u_f %u_sf %u_f %u_f
            %dead_sum = OpFAdd %v4 %u_v4 %dead_splat
            OpStore %out %dead_sum
            OpBranch %merge
            %merge = OpLabel
            OpStore %out %c4
            OpReturn
            OpFunctionEnd
        )";
        verifyPrunedAndValid(deadBranchSpv, MaterialBuilder::Optimization::NONE, true);
    }

    // (c) Dead function-scope OpUndef (scalar and non-builtin struct) inside an inlined helper
    //     callee succeeds and stays pruned under NONE.
    {
        std::string const inlinedCalleeSpv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out %in_f
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %in_f Location 1
            %void = OpTypeVoid
            %fn_main = OpTypeFunction %void
            %i32 = OpTypeInt 32 1
            %f32 = OpTypeFloat 32
            %dead_st = OpTypeStruct %f32 %i32
            %fn_helper = OpTypeFunction %f32 %f32
            %v4 = OpTypeVector %f32 4
            %ptr_o = OpTypePointer Output %v4
            %ptr_i = OpTypePointer Input %f32
            %out = OpVariable %ptr_o Output
            %in_f = OpVariable %ptr_i Input
            %f1 = OpConstant %f32 1.0
            %helper = OpFunction %f32 None %fn_helper
            %px = OpFunctionParameter %f32
            %h_bb = OpLabel
            %callee_dead = OpUndef %f32
            %callee_dead_st = OpUndef %dead_st
            %h_res = OpFAdd %f32 %px %f1
            OpReturnValue %h_res
            OpFunctionEnd
            %main = OpFunction %void None %fn_main
            %bb = OpLabel
            %x = OpLoad %f32 %in_f
            %r = OpFunctionCall %f32 %helper %x
            %v = OpCompositeConstruct %v4 %r %r %r %r
            OpStore %out %v
            OpReturn
            OpFunctionEnd
        )";
        verifyPrunedAndValid(inlinedCalleeSpv, MaterialBuilder::Optimization::NONE, true);
    }

    // (d) Malformed dead function-scope OpUndef (pointer type) still fails loudly via upfront
    //     validation under NONE.
    expectEncodeFailure(R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_ff = OpTypePointer Function %f32
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %f1 = OpConstant %f32 1.0
        %c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %bad_undef = OpUndef %ptr_ff
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )", ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "OpConstantNull/OpUndef is not supported for opaque/pointer/runtime-array/void types");

    // (e) Unused function-scope OpUndef (including non-builtin ivec4 and struct types so the
    //     ConstKind::Null check is non-vacuous) annotated with OpName and OpDecorate
    //     RelaxedPrecision. OpName is stripped earlier in Stage A by StripDebugInfoPass, so
    //     OpDecorate RelaxedPrecision is the surviving non-block metadata user inspected during
    //     entry encoding; all dead OpUndef constants stay pruned from SEC_CONSTS under NONE.
    {
        std::string const metaUserSpv = R"(
            OpCapability Shader
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out
            OpExecutionMode %main OriginUpperLeft
            OpName %dead_f "unused_scalar_undef"
            OpName %dead_v4 "unused_vec4_undef"
            OpName %dead_iv4 "unused_ivec4_undef"
            OpName %dead_s "unused_struct_undef"
            OpDecorate %out Location 0
            OpDecorate %dead_f RelaxedPrecision
            OpDecorate %dead_v4 RelaxedPrecision
            OpDecorate %dead_iv4 RelaxedPrecision
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %i32 = OpTypeInt 32 1
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %iv4 = OpTypeVector %i32 4
            %dead_st = OpTypeStruct %f32 %i32
            %ptr_o = OpTypePointer Output %v4
            %out = OpVariable %ptr_o Output
            %f1 = OpConstant %f32 1.0
            %c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %dead_f = OpUndef %f32
            %dead_v4 = OpUndef %v4
            %dead_iv4 = OpUndef %iv4
            %dead_s = OpUndef %dead_st
            OpStore %out %c4
            OpReturn
            OpFunctionEnd
        )";
        verifyPrunedAndValid(metaUserSpv, MaterialBuilder::Optimization::NONE, true);
    }
}

TEST_F(UirEncoderTest, LoopContinueKillHelpersHoistedAndValid) {
    auto verifyAllBackends = [](std::string const& spv, MaterialBuilder::Optimization opt,
            char const* label) {
        std::vector<uint32_t> inBin;
        std::string log, err;
        ASSERT_TRUE(assembleSpirv(spv, inBin, log)) << label << ": " << log;
        ASSERT_TRUE(validateSpirv(inBin, log)) << label << " input invalid: " << log;

        EncodedUirPackage enc{};
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT, opt, enc, err,
                /*emitMetalSideband=*/true,
                filair::API_OPENGL | filair::API_VULKAN | filair::API_METAL))
                << label << ": " << err;

        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size(),
                enc.sidebandBytes.data(), enc.sidebandBytes.size())) << label;

        for (filair::SpecConstMode mode :
                { filair::SpecConstMode::FOLD_AND_PRUNE, filair::SpecConstMode::NATIVE }) {
            filair::RehydrateOptions opts{};
            opts.specMode = mode;
            std::vector<uint32_t> reSpv;
            ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, opts, reSpv)) << label;
            EXPECT_TRUE(validateSpirv(reSpv, log)) << label << " spirv-val: " << log;
        }

        filair::RehydrateOptions glslEs{};
        filair::RehydrateOptions glslDk{};
        glslDk.forceDesktopGlsl = true;
        filair::TextBuffer esBuf, dkBuf, mslBuf;
        ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, glslEs, esBuf)) << label;
        ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, glslDk, dkBuf)) << label;
        ASSERT_TRUE(filair::rehydrateMsl(view, 0u, filair::RehydrateOptions{}, mslBuf)) << label;
    };

    // 1. Unconditional { OpKill } helper called inside loop continue across all 4 opt modes.
    std::string const uncondKillSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %f32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %i1 = OpConstant %i32 1
        %i2 = OpConstant %i32 2
        %f0 = OpConstant %f32 0.0
        %f1 = OpConstant %f32 1.0
        %kill_fn = OpFunction %void None %fn
        %k_bb = OpLabel
        OpKill
        OpFunctionEnd
        %main = OpFunction %void None %fn
        %entry = OpLabel
        %t = OpLoad %f32 %in_f
        OpBranch %hdr
        %hdr = OpLabel
        %i = OpPhi %i32 %i0 %entry %inext %cont
        %cmp = OpSLessThan %bool %i %i2
        OpLoopMerge %merge %cont None
        OpBranchConditional %cmp %body %merge
        %body = OpLabel
        %brk = OpFOrdGreaterThan %bool %t %f0
        OpSelectionMerge %bm None
        OpBranchConditional %brk %merge %bm
        %bm = OpLabel
        OpBranch %cont
        %cont = OpLabel
        %kc = OpFunctionCall %void %kill_fn
        %inext = OpIAdd %i32 %i %i1
        OpBranch %hdr
        %merge = OpLabel
        %res = OpCompositeConstruct %v4 %t %f1 %f0 %f1
        OpStore %out %res
        OpReturn
        OpFunctionEnd
    )";
    for (MaterialBuilder::Optimization opt : {
            MaterialBuilder::Optimization::NONE,
            MaterialBuilder::Optimization::PREPROCESSOR,
            MaterialBuilder::Optimization::PERFORMANCE,
            MaterialBuilder::Optimization::SIZE }) {
        verifyAllBackends(uncondKillSpv, opt, "uncond_kill_in_cont");
    }

    // 2. Unconditional { OpTerminateInvocation } helper in loop continue (NONE & PERFORMANCE).
    std::string const termKillSpv = R"(
        OpCapability Shader
        OpExtension "SPV_KHR_terminate_invocation"
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %f32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %i1 = OpConstant %i32 1
        %i2 = OpConstant %i32 2
        %f0 = OpConstant %f32 0.0
        %f1 = OpConstant %f32 1.0
        %term_fn = OpFunction %void None %fn
        %t_bb = OpLabel
        OpTerminateInvocation
        OpFunctionEnd
        %main = OpFunction %void None %fn
        %entry = OpLabel
        %t = OpLoad %f32 %in_f
        OpBranch %hdr
        %hdr = OpLabel
        %i = OpPhi %i32 %i0 %entry %inext %cont
        %cmp = OpSLessThan %bool %i %i2
        OpLoopMerge %merge %cont None
        OpBranchConditional %cmp %body %merge
        %body = OpLabel
        %brk = OpFOrdGreaterThan %bool %t %f0
        OpSelectionMerge %bm None
        OpBranchConditional %brk %merge %bm
        %bm = OpLabel
        OpBranch %cont
        %cont = OpLabel
        %tc = OpFunctionCall %void %term_fn
        %inext = OpIAdd %i32 %i %i1
        OpBranch %hdr
        %merge = OpLabel
        %res = OpCompositeConstruct %v4 %t %f1 %f0 %f1
        OpStore %out %res
        OpReturn
        OpFunctionEnd
    )";
    verifyAllBackends(termKillSpv, MaterialBuilder::Optimization::NONE, "term_in_cont_none");
    verifyAllBackends(termKillSpv, MaterialBuilder::Optimization::PERFORMANCE, "term_in_cont_perf");

    // 3. Conditional if, both-branch if/else, switch, and body-continue + kill helper in lCont.
    std::string const condKillSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %f32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %i1 = OpConstant %i32 1
        %i3 = OpConstant %i32 3
        %f0 = OpConstant %f32 0.0
        %f1 = OpConstant %f32 1.0
        %kill_fn = OpFunction %void None %fn
        %k_bb = OpLabel
        OpKill
        OpFunctionEnd
        %main = OpFunction %void None %fn
        %entry = OpLabel
        %t = OpLoad %f32 %in_f
        OpBranch %hdr
        %hdr = OpLabel
        %i = OpPhi %i32 %i0 %entry %inext %cm
        %cmp = OpSLessThan %bool %i %i3
        OpLoopMerge %merge %cont None
        OpBranchConditional %cmp %body %merge
        %body = OpLabel
        %do_cont = OpIEqual %bool %i %i1
        OpSelectionMerge %bm None
        OpBranchConditional %do_cont %cont %bm
        %bm = OpLabel
        OpBranch %cont
        %cont = OpLabel
        %c = OpFOrdLessThan %bool %t %f0
        OpSelectionMerge %cm None
        OpBranchConditional %c %ck %cm
        %ck = OpLabel
        %kc = OpFunctionCall %void %kill_fn
        OpBranch %cm
        %cm = OpLabel
        %inext = OpIAdd %i32 %i %i1
        OpBranch %hdr
        %merge = OpLabel
        %res = OpCompositeConstruct %v4 %t %f1 %f0 %f1
        OpStore %out %res
        OpReturn
        OpFunctionEnd
    )";
    verifyAllBackends(condKillSpv, MaterialBuilder::Optimization::NONE, "cond_kill_cont_none");
    verifyAllBackends(condKillSpv, MaterialBuilder::Optimization::PERFORMANCE,
            "cond_kill_cont_perf");

    std::string const bothKillSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %f32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %i1 = OpConstant %i32 1
        %i2 = OpConstant %i32 2
        %f0 = OpConstant %f32 0.0
        %f1 = OpConstant %f32 1.0
        %kill_fn = OpFunction %void None %fn
        %k_bb = OpLabel
        OpKill
        OpFunctionEnd
        %main = OpFunction %void None %fn
        %entry = OpLabel
        %t = OpLoad %f32 %in_f
        OpBranch %hdr
        %hdr = OpLabel
        %i = OpPhi %i32 %i0 %entry %inext %cm
        %cmp = OpSLessThan %bool %i %i2
        OpLoopMerge %merge %cont None
        OpBranchConditional %cmp %body %merge
        %body = OpLabel
        %brk = OpFOrdGreaterThan %bool %t %f1
        OpSelectionMerge %bm None
        OpBranchConditional %brk %merge %bm
        %bm = OpLabel
        OpBranch %cont
        %cont = OpLabel
        %c = OpFOrdLessThan %bool %t %f0
        OpSelectionMerge %cm None
        OpBranchConditional %c %kt %kf
        %kt = OpLabel
        %kc1 = OpFunctionCall %void %kill_fn
        OpBranch %cm
        %kf = OpLabel
        %kc2 = OpFunctionCall %void %kill_fn
        OpBranch %cm
        %cm = OpLabel
        %inext = OpIAdd %i32 %i %i1
        OpBranch %hdr
        %merge = OpLabel
        %res = OpCompositeConstruct %v4 %t %f1 %f0 %f1
        OpStore %out %res
        OpReturn
        OpFunctionEnd
    )";
    verifyAllBackends(bothKillSpv, MaterialBuilder::Optimization::NONE, "both_kill_cont_none");
    verifyAllBackends(bothKillSpv, MaterialBuilder::Optimization::PERFORMANCE,
            "both_kill_cont_perf");

    std::string const switchKillSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_i
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_i Location 1
        OpDecorate %in_i Flat
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %i32
        %out = OpVariable %ptr_o Output
        %in_i = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %i1 = OpConstant %i32 1
        %i2 = OpConstant %i32 2
        %f1 = OpConstant %f32 1.0
        %c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
        %kill_fn = OpFunction %void None %fn
        %k_bb = OpLabel
        OpKill
        OpFunctionEnd
        %main = OpFunction %void None %fn
        %entry = OpLabel
        %sel = OpLoad %i32 %in_i
        OpBranch %hdr
        %hdr = OpLabel
        %i = OpPhi %i32 %i0 %entry %inext %sm
        %cmp = OpSLessThan %bool %i %i2
        OpLoopMerge %merge %cont None
        OpBranchConditional %cmp %cont %merge
        %cont = OpLabel
        OpSelectionMerge %sm None
        OpSwitch %sel %sm 0 %c0 1 %sm
        %c0 = OpLabel
        %kc = OpFunctionCall %void %kill_fn
        OpBranch %sm
        %sm = OpLabel
        %inext = OpIAdd %i32 %i %i1
        OpBranch %hdr
        %merge = OpLabel
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )";
    verifyAllBackends(switchKillSpv, MaterialBuilder::Optimization::NONE, "sw_kill_cont_none");
    verifyAllBackends(switchKillSpv, MaterialBuilder::Optimization::PERFORMANCE,
            "sw_kill_cont_perf");

    // 4. Nested loop body calling kill helper inside outer loop's continue construct (F1d).
    std::string const nestedLoopKillSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %f32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %i1 = OpConstant %i32 1
        %i2 = OpConstant %i32 2
        %f0 = OpConstant %f32 0.0
        %f1 = OpConstant %f32 1.0
        %kill_fn = OpFunction %void None %fn
        %k_bb = OpLabel
        OpKill
        OpFunctionEnd
        %main = OpFunction %void None %fn
        %entry = OpLabel
        %t = OpLoad %f32 %in_f
        OpBranch %ohdr
        %ohdr = OpLabel
        %i = OpPhi %i32 %i0 %entry %inext %imerge
        %ocmp = OpSLessThan %bool %i %i2
        OpLoopMerge %omerge %ocont None
        OpBranchConditional %ocmp %obody %omerge
        %obody = OpLabel
        OpBranch %ocont
        %ocont = OpLabel
        OpBranch %ihdr
        %ihdr = OpLabel
        %j = OpPhi %i32 %i0 %ocont %jnext %icont
        %icmp = OpSLessThan %bool %j %i2
        OpLoopMerge %imerge %icont None
        OpBranchConditional %icmp %ibody %imerge
        %ibody = OpLabel
        %c = OpFOrdLessThan %bool %t %f0
        OpSelectionMerge %ibm None
        OpBranchConditional %c %ibk %ibm
        %ibk = OpLabel
        %kc = OpFunctionCall %void %kill_fn
        OpBranch %ibm
        %ibm = OpLabel
        OpBranch %icont
        %icont = OpLabel
        %jnext = OpIAdd %i32 %j %i1
        OpBranch %ihdr
        %imerge = OpLabel
        %inext = OpIAdd %i32 %i %i1
        OpBranch %ohdr
        %omerge = OpLabel
        %res = OpCompositeConstruct %v4 %t %f1 %f0 %f1
        OpStore %out %res
        OpReturn
        OpFunctionEnd
    )";
    verifyAllBackends(nestedLoopKillSpv, MaterialBuilder::Optimization::NONE,
            "nested_loop_kill_in_outer_cont_none");
    verifyAllBackends(nestedLoopKillSpv, MaterialBuilder::Optimization::PERFORMANCE,
            "nested_loop_kill_in_outer_cont_perf");

    // 5. Positive control: discard directly inside loop body remains valid without hoisting.
    std::string const bodyDiscardSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %f32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_i Input
        %i0 = OpConstant %i32 0
        %i1 = OpConstant %i32 1
        %i2 = OpConstant %i32 2
        %f0 = OpConstant %f32 0.0
        %f1 = OpConstant %f32 1.0
        %main = OpFunction %void None %fn
        %entry = OpLabel
        %t = OpLoad %f32 %in_f
        OpBranch %hdr
        %hdr = OpLabel
        %i = OpPhi %i32 %i0 %entry %inext %cont
        %cmp = OpSLessThan %bool %i %i2
        OpLoopMerge %merge %cont None
        OpBranchConditional %cmp %body %merge
        %body = OpLabel
        %c = OpFOrdLessThan %bool %t %f0
        OpSelectionMerge %bm None
        OpBranchConditional %c %bk %bm
        %bk = OpLabel
        OpKill
        %bm = OpLabel
        OpBranch %cont
        %cont = OpLabel
        %inext = OpIAdd %i32 %i %i1
        OpBranch %hdr
        %merge = OpLabel
        %res = OpCompositeConstruct %v4 %t %f1 %f0 %f1
        OpStore %out %res
        OpReturn
        OpFunctionEnd
    )";
    verifyAllBackends(bodyDiscardSpv, MaterialBuilder::Optimization::NONE, "body_discard_none");
    verifyAllBackends(bodyDiscardSpv, MaterialBuilder::Optimization::PERFORMANCE,
            "body_discard_perf");
}

TEST_F(UirEncoderTest, DoWhileLoopsAndEndToEndMaterialRoundTrip) {
    auto verifyAllBackends = [](std::string const& spv, MaterialBuilder::Optimization opt,
            char const* label) {
        std::vector<uint32_t> inBin;
        std::string log, err;
        ASSERT_TRUE(assembleSpirv(spv, inBin, log)) << label << ": " << log;
        ASSERT_TRUE(validateSpirv(inBin, log)) << label << " input invalid: " << log;

        EncodedUirPackage enc{};
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT, opt, enc, err,
                /*emitMetalSideband=*/true,
                filair::API_OPENGL | filair::API_VULKAN | filair::API_METAL))
                << label << ": " << err;

        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size(),
                enc.sidebandBytes.data(), enc.sidebandBytes.size())) << label;

        for (filair::SpecConstMode mode :
                { filair::SpecConstMode::FOLD_AND_PRUNE, filair::SpecConstMode::NATIVE }) {
            filair::RehydrateOptions opts{};
            opts.specMode = mode;
            std::vector<uint32_t> reSpv;
            ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, opts, reSpv)) << label;
            EXPECT_TRUE(validateSpirv(reSpv, log)) << label << " spirv-val: " << log;
        }

        filair::RehydrateOptions glslEs{};
        filair::RehydrateOptions glslDk{};
        glslDk.forceDesktopGlsl = true;
        filair::TextBuffer esBuf, dkBuf, mslBuf;
        ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, glslEs, esBuf)) << label;
        ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, glslDk, dkBuf)) << label;
        ASSERT_TRUE(filair::rehydrateMsl(view, 0u, filair::RehydrateOptions{}, mslBuf)) << label;
    };

    // 1. do-while with break + OpPhi in merge from BOTH body break block and lCont,
    //    loop-carried OpPhi read post-loop, and single-use local load in body read in lCont.
    std::string const doWhilePhiSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_i = OpTypePointer Input %f32
        %ptr_ff = OpTypePointer Function %f32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_i Input
        %f0 = OpConstant %f32 0.0
        %f1 = OpConstant %f32 1.0
        %f5 = OpConstant %f32 5.0
        %f9 = OpConstant %f32 9.0
        %main = OpFunction %void None %fn
        %entry = OpLabel
        %scratch = OpVariable %ptr_ff Function
        OpStore %scratch %f0
        %lim = OpLoad %f32 %in_f
        OpBranch %hdr
        %hdr = OpLabel
        %acc = OpPhi %f32 %f0 %entry %next %cont
        OpLoopMerge %merge %cont None
        OpBranch %body
        %body = OpLabel
        %snap = OpLoad %f32 %scratch
        %next = OpFAdd %f32 %acc %f1
        OpStore %scratch %next
        %brk = OpFOrdGreaterThan %bool %next %f5
        OpSelectionMerge %bm None
        OpBranchConditional %brk %brk_bb %bm
        %brk_bb = OpLabel
        OpBranch %merge
        %bm = OpLabel
        OpBranch %cont
        %cont = OpLabel
        %keep = OpFOrdLessThan %bool %snap %lim
        OpBranchConditional %keep %hdr %merge
        %merge = OpLabel
        %mphi = OpPhi %f32 %f9 %brk_bb %next %cont
        %res = OpCompositeConstruct %v4 %mphi %acc %lim %f1
        OpStore %out %res
        OpReturn
        OpFunctionEnd
    )";
    for (MaterialBuilder::Optimization opt : {
            MaterialBuilder::Optimization::NONE,
            MaterialBuilder::Optimization::PREPROCESSOR,
            MaterialBuilder::Optimization::PERFORMANCE,
            MaterialBuilder::Optimization::SIZE }) {
        verifyAllBackends(doWhilePhiSpv, opt, "dowhile_phi_break");
    }

    // 2. Reversed polarity do-while (OpBranchConditional %c %merge %hdr) nested inside a switch.
    std::string const doWhileRevPolInSwitchSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out %in_f %in_i
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %in_f Location 1
        OpDecorate %in_i Location 2
        OpDecorate %in_i Flat
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %bool = OpTypeBool
        %i32 = OpTypeInt 32 1
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %ptr_o = OpTypePointer Output %v4
        %ptr_f = OpTypePointer Input %f32
        %ptr_i = OpTypePointer Input %i32
        %out = OpVariable %ptr_o Output
        %in_f = OpVariable %ptr_f Input
        %in_i = OpVariable %ptr_i Input
        %f0 = OpConstant %f32 0.0
        %f1 = OpConstant %f32 1.0
        %main = OpFunction %void None %fn
        %entry = OpLabel
        %lim = OpLoad %f32 %in_f
        %sel = OpLoad %i32 %in_i
        OpSelectionMerge %sw_merge None
        OpSwitch %sel %sw_merge 0 %sw_c0
        %sw_c0 = OpLabel
        OpBranch %hdr
        %hdr = OpLabel
        %acc = OpPhi %f32 %f0 %sw_c0 %next %cont
        OpLoopMerge %lmerge %cont None
        OpBranch %body
        %body = OpLabel
        %next = OpFAdd %f32 %acc %f1
        OpBranch %cont
        %cont = OpLabel
        %done = OpFOrdGreaterThanEqual %bool %next %lim
        OpBranchConditional %done %lmerge %hdr
        %lmerge = OpLabel
        OpBranch %sw_merge
        %sw_merge = OpLabel
        %final_a = OpPhi %f32 %f0 %entry %next %lmerge
        %res = OpCompositeConstruct %v4 %final_a %lim %f0 %f1
        OpStore %out %res
        OpReturn
        OpFunctionEnd
    )";
    for (MaterialBuilder::Optimization opt : {
            MaterialBuilder::Optimization::NONE,
            MaterialBuilder::Optimization::PREPROCESSOR,
            MaterialBuilder::Optimization::PERFORMANCE,
            MaterialBuilder::Optimization::SIZE }) {
        verifyAllBackends(doWhileRevPolInSwitchSpv, opt, "dowhile_rev_pol_switch");
    }

    // 3. End-to-end MaterialBuilder test: GLSL do-while (with if/else & continue) + for-loop
    //    increment calling kill helper across NONE and PERFORMANCE.
    char const* const glslMatSrc = R"(
        float maybeKill(float x) {
            if (x < 0.0) {
                discard;
            }
            return x + 0.25;
        }
        void material(inout MaterialInputs material) {
            prepareMaterial(material);
            float acc = 0.0;
            int i = 0;
            do {
                ++i;
                if (i == 2) {
                    continue;
                }
                if (float(i) > 1.0) {
                    acc += 0.5;
                } else {
                    acc += 0.25;
                }
            } while (float(i) < materialParams.threshold);
            for (int j = 0; j < 2; acc += maybeKill(materialParams.threshold), ++j) {
                if (materialParams.threshold > 4.0) {
                    break;
                }
            }
            material.baseColor = vec4(acc, 0.0, 0.0, 1.0);
        }
    )";
    UserVariantFilterMask const filter = kFilterAll;
    for (MaterialBuilder::Optimization opt : {
            MaterialBuilder::Optimization::NONE,
            MaterialBuilder::Optimization::PERFORMANCE }) {
        MaterialBuilder builder;
        builder.name("uir_dowhile_and_kill_cont")
                .shading(Shading::UNLIT)
                .parameter("threshold", MaterialBuilder::UniformType::FLOAT)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::ALL)
                .optimization(opt)
                .variantFilter(filter)
                .useUniversalIr(true, false)
                .material(glslMatSrc);
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);
        ASSERT_GT(parsed.view.entryCount(), 0u);
        for (uint32_t e = 0u; e < parsed.view.entryCount(); ++e) {
            for (filair::SpecConstMode mode :
                    { filair::SpecConstMode::FOLD_AND_PRUNE, filair::SpecConstMode::NATIVE }) {
                filair::RehydrateOptions ropts{};
                ropts.specMode = mode;
                std::vector<uint32_t> reSpv;
                std::string log;
                ASSERT_TRUE(filair::rehydrateSpirv(parsed.view, e, ropts, reSpv)) << "entry=" << e;
                EXPECT_TRUE(validateSpirv(reSpv, log)) << "entry=" << e << ": " << log;
            }
            filair::TextBuffer glslEs, glslDk, msl;
            filair::RehydrateOptions dkOpts{};
            dkOpts.forceDesktopGlsl = true;
            ASSERT_TRUE(filair::rehydrateGlsl(parsed.view, e, filair::RehydrateOptions{}, glslEs));
            ASSERT_TRUE(filair::rehydrateGlsl(parsed.view, e, dkOpts, glslDk));
            ASSERT_TRUE(filair::rehydrateMsl(parsed.view, e, filair::RehydrateOptions{}, msl));
        }
    }
}

TEST_F(UirEncoderTest, RejectRecursiveNonNullableCompositeUndefAndNull) {
    char const* const kNullErr =
            "OpConstantNull/OpUndef is not supported for opaque/pointer/runtime-array/void types";

    // 1. Live function-scope OpUndef of Block struct containing OpTypeRuntimeArray (all 4 modes).
    std::string const liveFnRtaSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %rta ArrayStride 4
        OpMemberDecorate %ssbo 0 Offset 0
        OpMemberDecorate %ssbo 1 Offset 4
        OpDecorate %ssbo Block
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %rta = OpTypeRuntimeArray %f32
        %ssbo = OpTypeStruct %f32 %rta
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %u = OpUndef %ssbo
        %x = OpCompositeExtract %f32 %u 0
        %v = OpCompositeConstruct %v4 %x %x %x %x
        OpStore %out %v
        OpReturn
        OpFunctionEnd
    )";
    for (MaterialBuilder::Optimization opt : {
            MaterialBuilder::Optimization::NONE,
            MaterialBuilder::Optimization::PREPROCESSOR,
            MaterialBuilder::Optimization::PERFORMANCE,
            MaterialBuilder::Optimization::SIZE }) {
        expectEncodeFailure(liveFnRtaSpv, ShaderStage::FRAGMENT, opt, kNullErr);
    }

    // 2. Dead function-scope OpUndef of Block struct containing OpTypeRuntimeArray (NONE).
    std::string const deadFnRtaSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %rta ArrayStride 4
        OpMemberDecorate %ssbo 0 Offset 0
        OpMemberDecorate %ssbo 1 Offset 4
        OpDecorate %ssbo Block
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %rta = OpTypeRuntimeArray %f32
        %ssbo = OpTypeStruct %f32 %rta
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %f1 = OpConstant %f32 1.0
        %c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %u = OpUndef %ssbo
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )";
    expectEncodeFailure(deadFnRtaSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE, kNullErr);

    // 3. Module-scope OpUndef of Block struct containing OpTypeRuntimeArray (NONE & PERFORMANCE).
    std::string const modRtaSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %rta ArrayStride 4
        OpMemberDecorate %ssbo 0 Offset 0
        OpMemberDecorate %ssbo 1 Offset 4
        OpDecorate %ssbo Block
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %rta = OpTypeRuntimeArray %f32
        %ssbo = OpTypeStruct %f32 %rta
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %u = OpUndef %ssbo
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %x = OpCompositeExtract %f32 %u 0
        %v = OpCompositeConstruct %v4 %x %x %x %x
        OpStore %out %v
        OpReturn
        OpFunctionEnd
    )";
    expectEncodeFailure(modRtaSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE, kNullErr);
    expectEncodeFailure(modRtaSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE, kNullErr);

    // 4. OpCopyObject wrapping OpUndef of struct containing OpTypeRuntimeArray.
    std::string const copyObjRtaSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %rta ArrayStride 4
        OpMemberDecorate %ssbo 0 Offset 0
        OpMemberDecorate %ssbo 1 Offset 4
        OpDecorate %ssbo Block
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %rta = OpTypeRuntimeArray %f32
        %ssbo = OpTypeStruct %f32 %rta
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %u = OpUndef %ssbo
        %c = OpCopyObject %ssbo %u
        %x = OpCompositeExtract %f32 %c 0
        %v = OpCompositeConstruct %v4 %x %x %x %x
        OpStore %out %v
        OpReturn
        OpFunctionEnd
    )";
    expectEncodeFailure(copyObjRtaSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE, kNullErr);
    expectEncodeFailure(copyObjRtaSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE, kNullErr);

    // 5. Nested Struct-in-Struct containing OpTypeRuntimeArray.
    std::string const nestedRtaSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %rta ArrayStride 4
        OpMemberDecorate %inner 0 Offset 0
        OpDecorate %inner Block
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %rta = OpTypeRuntimeArray %f32
        %inner = OpTypeStruct %rta
        %outer = OpTypeStruct %f32 %inner
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %u = OpUndef %outer
        %x = OpCompositeExtract %f32 %u 0
        %v = OpCompositeConstruct %v4 %x %x %x %x
        OpStore %out %v
        OpReturn
        OpFunctionEnd
    )";
    expectEncodeFailure(nestedRtaSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE, kNullErr);
    expectEncodeFailure(nestedRtaSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::PERFORMANCE, kNullErr);

    // 6. Array-of-Struct containing OpTypeRuntimeArray (direct encoder check).
    std::string const arrOfRtaStructSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        OpDecorate %rta ArrayStride 4
        OpMemberDecorate %inner 0 Offset 0
        OpDecorate %inner Block
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %u32 = OpTypeInt 32 0
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %u2 = OpConstant %u32 2
        %rta = OpTypeRuntimeArray %f32
        %inner = OpTypeStruct %rta
        %arr = OpTypeArray %inner %u2
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %f1 = OpConstant %f32 1.0
        %c4 = OpConstantComposite %v4 %f1 %f1 %f1 %f1
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %u = OpUndef %arr
        OpStore %out %c4
        OpReturn
        OpFunctionEnd
    )";
    expectEncodeFailure(arrOfRtaStructSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE, kNullErr);

    // 7. Positive controls: empty OpTypeStruct and nested Struct with fixed float[2] remain valid.
    std::string const validNullCompositesSpv = R"(
        OpCapability Shader
        OpMemoryModel Logical GLSL450
        OpEntryPoint Fragment %main "main" %out
        OpExecutionMode %main OriginUpperLeft
        OpDecorate %out Location 0
        %void = OpTypeVoid
        %fn = OpTypeFunction %void
        %u32 = OpTypeInt 32 0
        %f32 = OpTypeFloat 32
        %v4 = OpTypeVector %f32 4
        %u2 = OpConstant %u32 2
        %arr2 = OpTypeArray %f32 %u2
        %empty_st = OpTypeStruct
        %inner_st = OpTypeStruct %arr2
        %outer_st = OpTypeStruct %f32 %inner_st
        %ptr_o = OpTypePointer Output %v4
        %out = OpVariable %ptr_o Output
        %null_empty = OpConstantNull %empty_st
        %null_outer = OpConstantNull %outer_st
        %main = OpFunction %void None %fn
        %bb = OpLabel
        %e_copy = OpCopyObject %empty_st %null_empty
        %x = OpCompositeExtract %f32 %null_outer 1 0 0
        %v = OpCompositeConstruct %v4 %x %x %x %x
        OpStore %out %v
        OpReturn
        OpFunctionEnd
    )";
    std::vector<uint32_t> inBin;
    std::string log, err;
    ASSERT_TRUE(assembleSpirv(validNullCompositesSpv, inBin, log)) << log;
    ASSERT_TRUE(validateSpirv(inBin, log)) << log;
    EncodedUirPackage enc{};
    ASSERT_TRUE(encodeSingleSpirv(validNullCompositesSpv, ShaderStage::FRAGMENT,
            MaterialBuilder::Optimization::NONE, enc, err, /*emitMetalSideband=*/true,
            filair::API_OPENGL | filair::API_VULKAN | filair::API_METAL)) << err;
    filair::UirPackageView view;
    ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size(),
            enc.sidebandBytes.data(), enc.sidebandBytes.size()));
    for (filair::SpecConstMode mode :
            { filair::SpecConstMode::FOLD_AND_PRUNE, filair::SpecConstMode::NATIVE }) {
        filair::RehydrateOptions opts{};
        opts.specMode = mode;
        std::vector<uint32_t> reSpv;
        ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, opts, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
    }
    filair::TextBuffer glsl, msl;
    ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, filair::RehydrateOptions{}, glsl));
    ASSERT_TRUE(filair::rehydrateMsl(view, 0u, filair::RehydrateOptions{}, msl));
}

TEST_F(UirEncoderTest, ValidateSpecConstArrayLengthDefaults) {
    auto makeSpecArrSpv = [](char const* cap, char const* dec, char const* lenDecls) {
        std::string s = "OpCapability Shader\n";
        s += cap;
        s += R"(
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out %in_i
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %in_i Location 1
            OpDecorate %in_i Flat
        )";
        s += dec;
        s += R"(
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %bool = OpTypeBool
            %i32 = OpTypeInt 32 1
            %u32 = OpTypeInt 32 0
            %f32 = OpTypeFloat 32
            %v4 = OpTypeVector %f32 4
            %ptr_o = OpTypePointer Output %v4
            %ptr_i = OpTypePointer Input %i32
            %out = OpVariable %ptr_o Output
            %in_i = OpVariable %ptr_i Input
            %i0 = OpConstant %i32 0
            %i1 = OpConstant %i32 1
            %i4 = OpConstant %i32 4
            %im1 = OpConstant %i32 -1
            %imin = OpConstant %i32 -2147483648
            %u0 = OpConstant %u32 0
            %u1 = OpConstant %u32 1
            %f0 = OpConstant %f32 0.0
            %f1 = OpConstant %f32 1.0
        )";
        s += lenDecls;
        s += R"(
            %arr = OpTypeArray %f32 %len
            %ptr_fa = OpTypePointer Function %arr
            %ptr_ff = OpTypePointer Function %f32
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %la = OpVariable %ptr_fa Function
            %idx = OpLoad %i32 %in_i
            %ep0 = OpAccessChain %ptr_ff %la %i0
            OpStore %ep0 %f1
            %ep = OpAccessChain %ptr_ff %la %idx
            %val = OpLoad %f32 %ep
            %v = OpCompositeConstruct %v4 %val %val %val %val
            OpStore %out %v
            OpReturn
            OpFunctionEnd
        )";
        return s;
    };

    // Negative 32-bit SpecOp / SpecScalar cases.
    expectEncodeFailure(makeSpecArrSpv("", "OpDecorate %sc SpecId 70\n",
            "%sc = OpSpecConstant %i32 4\n%len = OpSpecConstantOp %i32 SDiv %sc %i0\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "signed division by zero");
    expectEncodeFailure(makeSpecArrSpv("", "OpDecorate %sc SpecId 70\n",
            "%sc = OpSpecConstant %i32 4\n%len = OpSpecConstantOp %i32 SDiv %sc %i0\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::PERFORMANCE,
            "signed division by zero");
    expectEncodeFailure(makeSpecArrSpv("", "OpDecorate %sc SpecId 70\n",
            "%sc = OpSpecConstant %u32 4\n%len = OpSpecConstantOp %u32 UDiv %sc %u0\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "unsigned division by zero");
    expectEncodeFailure(makeSpecArrSpv("", "OpDecorate %sc SpecId 70\n",
            "%sc = OpSpecConstant %i32 4\n%len = OpSpecConstantOp %i32 SRem %sc %i0\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "signed remainder by zero");
    expectEncodeFailure(makeSpecArrSpv("", "OpDecorate %sc SpecId 70\n",
            "%sc = OpSpecConstant %i32 4\n%len = OpSpecConstantOp %i32 SMod %sc %i0\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "signed modulo by zero");
    expectEncodeFailure(makeSpecArrSpv("", "OpDecorate %sc SpecId 70\n",
            "%sc = OpSpecConstant %u32 4\n%len = OpSpecConstantOp %u32 UMod %sc %u0\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "unsigned modulo by zero");
    expectEncodeFailure(makeSpecArrSpv("", "OpDecorate %sc SpecId 70\n",
            "%sc = OpSpecConstant %i32 -2147483648\n%len = OpSpecConstantOp %i32 SDiv %sc %im1\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "array length specialization constant default must be >= 1");
    expectEncodeFailure(makeSpecArrSpv("", "OpDecorate %sc SpecId 70\n",
            "%sc = OpSpecConstant %i32 4\n%len = OpSpecConstantOp %i32 ISub %sc %sc\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "array length specialization constant default must be >= 1");
    expectEncodeFailure(makeSpecArrSpv("", "OpDecorate %len SpecId 70\n",
            "%len = OpSpecConstant %i32 -1\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "array length specialization constant default must be >= 1");
    expectEncodeFailure(makeSpecArrSpv("", "OpDecorate %len SpecId 70\n",
            "%len = OpSpecConstant %i32 0\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "array length specialization constant default must be >= 1");
    expectEncodeFailure(makeSpecArrSpv("", "OpDecorate %len SpecId 70\n",
            "%len = OpSpecConstant %u32 0\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "array length specialization constant default must be >= 1");

    // Negative 16-bit SpecScalar and SpecOp cases.
    expectEncodeFailure(makeSpecArrSpv("OpCapability Int16\n", "OpDecorate %len SpecId 70\n",
            "%i16 = OpTypeInt 16 1\n%len = OpSpecConstant %i16 0\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "array length specialization constant default must be >= 1");
    expectEncodeFailure(makeSpecArrSpv("OpCapability Int16\n", "OpDecorate %len SpecId 70\n",
            "%i16 = OpTypeInt 16 1\n%len = OpSpecConstant %i16 -1\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "array length specialization constant default must be >= 1");
    expectEncodeFailure(makeSpecArrSpv("OpCapability Int16\n", "OpDecorate %len SpecId 70\n",
            "%u16 = OpTypeInt 16 0\n%len = OpSpecConstant %u16 0\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "array length specialization constant default must be >= 1");
    expectEncodeFailure(makeSpecArrSpv("OpCapability Int16\n", "OpDecorate %sc16 SpecId 70\n",
            "%i16 = OpTypeInt 16 1\n%i0_16 = OpConstant %i16 0\n"
            "%sc16 = OpSpecConstant %i16 4\n%len = OpSpecConstantOp %i16 SDiv %sc16 %i0_16\n"),
            ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
            "unsupported 16-bit OpSpecConstantOp array length");

    // Positive controls: 16-bit SpecScalar 4, 32-bit SpecOp IAdd, and untaken Select div/0.
    auto verifyValidSpecArr = [](std::string const& spv, char const* label) {
        std::vector<uint32_t> inBin;
        std::string log, err;
        ASSERT_TRUE(assembleSpirv(spv, inBin, log)) << label << ": " << log;
        ASSERT_TRUE(validateSpirv(inBin, log)) << label << " input invalid: " << log;
        EncodedUirPackage enc{};
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::NONE, enc, err, /*emitMetalSideband=*/true,
                filair::API_OPENGL | filair::API_VULKAN | filair::API_METAL))
                << label << ": " << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size(),
                enc.sidebandBytes.data(), enc.sidebandBytes.size())) << label;
        for (filair::SpecConstMode mode :
                { filair::SpecConstMode::FOLD_AND_PRUNE, filair::SpecConstMode::NATIVE }) {
            filair::RehydrateOptions opts{};
            opts.specMode = mode;
            std::vector<uint32_t> reSpv;
            ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, opts, reSpv)) << label;
            EXPECT_TRUE(validateSpirv(reSpv, log)) << label << " spirv-val: " << log;
        }
        filair::TextBuffer glsl, msl;
        ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, filair::RehydrateOptions{}, glsl)) << label;
        ASSERT_TRUE(filair::rehydrateMsl(view, 0u, filair::RehydrateOptions{}, msl)) << label;
    };
    verifyValidSpecArr(makeSpecArrSpv("OpCapability Int16\n", "OpDecorate %len SpecId 70\n",
            "%i16 = OpTypeInt 16 1\n%len = OpSpecConstant %i16 4\n"), "spec_i16_4");
    verifyValidSpecArr(makeSpecArrSpv("", "OpDecorate %sc SpecId 70\n",
            "%sc = OpSpecConstant %u32 3\n%len = OpSpecConstantOp %u32 IAdd %sc %u1\n"),
            "spec_u32_iadd");
    verifyValidSpecArr(makeSpecArrSpv("",
            "OpDecorate %sb SpecId 70\nOpDecorate %sc SpecId 71\n",
            "%sb = OpSpecConstantTrue %bool\n%sc = OpSpecConstant %i32 4\n"
            "%d0 = OpSpecConstantOp %i32 SDiv %sc %i0\n"
            "%len = OpSpecConstantOp %i32 Select %sb %i4 %d0\n"),
            "spec_select_untaken_div0");
}

TEST_F(UirEncoderTest, PostProcessFloat3OutputWidenedToFloat4) {
    // 1. POST_PROCESS OutputType::FLOAT3 under canonical universal IR must widen to float4
    //    for Metal/WebGPU attachment compatibility while validating on SPIR-V and GLSL.
    for (MaterialBuilder::Optimization opt : {
            MaterialBuilder::Optimization::NONE,
            MaterialBuilder::Optimization::PERFORMANCE }) {
        MaterialBuilder builder;
        builder.name("uir_pp_float3_widen")
                .materialDomain(MaterialDomain::POST_PROCESS)
                .output(MaterialBuilder::VariableQualifier::OUT,
                        MaterialBuilder::OutputTarget::COLOR,
                        MaterialBuilder::Precision::HIGH,
                        MaterialBuilder::OutputType::FLOAT3, "customRgb", 0)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::OPENGL |
                           MaterialBuilder::TargetApi::VULKAN |
                           MaterialBuilder::TargetApi::METAL)
                .optimization(opt)
                .useUniversalIr(true, false)
                .material(R"(
                    void postProcess(inout PostProcessInputs postProcess) {
                        postProcess.customRgb = vec3(0.25, 0.5, 0.75);
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/true, parsed);

        uint8_t const ppOpaque = static_cast<uint8_t>(PostProcessVariant::OPAQUE);
        int32_t const vsIdx = parsed.view.findEntry(1u, ppOpaque, 0u);
        int32_t const fsIdx = parsed.view.findEntry(1u, ppOpaque, 1u);
        ASSERT_GE(vsIdx, 0);
        ASSERT_GE(fsIdx, 0);

        for (filair::SpecConstMode mode :
                { filair::SpecConstMode::FOLD_AND_PRUNE, filair::SpecConstMode::NATIVE }) {
            filair::RehydrateOptions ropts{};
            ropts.specMode = mode;
            std::vector<uint32_t> reSpv;
            std::string log;
            ASSERT_TRUE(filair::rehydrateSpirv(
                    parsed.view, static_cast<uint32_t>(fsIdx), ropts, reSpv));
            EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
        }

        filair::TextBuffer vsEs, fsEs, vsDk, fsDk, fsMsl;
        filair::RehydrateOptions esOpts{};
        filair::RehydrateOptions dkOpts{};
        dkOpts.forceDesktopGlsl = true;
        ASSERT_TRUE(filair::rehydrateGlsl(
                parsed.view, static_cast<uint32_t>(vsIdx), esOpts, vsEs));
        ASSERT_TRUE(filair::rehydrateGlsl(
                parsed.view, static_cast<uint32_t>(fsIdx), esOpts, fsEs));
        ASSERT_TRUE(filair::rehydrateGlsl(
                parsed.view, static_cast<uint32_t>(vsIdx), dkOpts, vsDk));
        ASSERT_TRUE(filair::rehydrateGlsl(
                parsed.view, static_cast<uint32_t>(fsIdx), dkOpts, fsDk));
        EXPECT_TRUE(linkGlslPair(
                std::string_view(vsEs.data(), vsEs.size()),
                std::string_view(fsEs.data(), fsEs.size()), 300));
        EXPECT_TRUE(linkGlslPair(
                std::string_view(vsDk.data(), vsDk.size()),
                std::string_view(fsDk.data(), fsDk.size()), 410));

        ASSERT_TRUE(filair::rehydrateMsl(
                parsed.view, static_cast<uint32_t>(fsIdx), filair::RehydrateOptions{}, fsMsl));
        std::string_view const mslView(fsMsl.data(), fsMsl.size());
        EXPECT_NE(mslView.find("float4 output_customRgb [[color(0)]]"), std::string_view::npos)
                << mslView;
        EXPECT_EQ(mslView.find("float3 output_customRgb"), std::string_view::npos) << mslView;
    }

    // 2. Legacy (useUniversalIr(false)) OpenGL/Vulkan post-process output stays un-widened (vec3).
    {
        MaterialBuilder builder;
        builder.name("legacy_pp_float3")
                .materialDomain(MaterialDomain::POST_PROCESS)
                .output(MaterialBuilder::VariableQualifier::OUT,
                        MaterialBuilder::OutputTarget::COLOR,
                        MaterialBuilder::Precision::HIGH,
                        MaterialBuilder::OutputType::FLOAT3, "customRgb", 0)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::OPENGL)
                .optimization(MaterialBuilder::Optimization::NONE)
                .useUniversalIr(false)
                .material(R"(
                    void postProcess(inout PostProcessInputs postProcess) {
                        postProcess.customRgb = vec3(0.25, 0.5, 0.75);
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ASSERT_TRUE(pkg.isValid());
        std::string_view const raw(
                reinterpret_cast<char const*>(pkg.getData()), pkg.getSize());
        EXPECT_NE(raw.find("out highp vec3 output_customRgb;"), std::string_view::npos);
        EXPECT_EQ(raw.find("out highp vec4 output_customRgb;"), std::string_view::npos);
    }

    // 3. SURFACE domain custom OutputType::FLOAT3 is NOT widened (surface_main.fs omits
    //    FRAG_OUTPUT_SWIZZLE0), so OpenGL/Vulkan universal IR compilation remains intact.
    {
        MaterialBuilder builder;
        builder.name("uir_surface_float3_gl")
                .shading(Shading::UNLIT)
                .output(MaterialBuilder::VariableQualifier::OUT,
                        MaterialBuilder::OutputTarget::COLOR,
                        MaterialBuilder::Precision::MEDIUM,
                        MaterialBuilder::OutputType::FLOAT3, "customRgb", 0)
                .platform(MaterialBuilder::Platform::MOBILE)
                .targetApi(MaterialBuilder::TargetApi::OPENGL |
                           MaterialBuilder::TargetApi::VULKAN)
                .variantFilter(kFilterAll)
                .useUniversalIr(true, false)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.customRgb = vec3(0.1, 0.2, 0.3);
                    }
                )");
        Package const pkg = builder.build(*mJs);
        ParsedUirChunks parsed;
        extractAndVerifyUirChunks(pkg, /*expectSideband=*/false, parsed);
        int32_t const fsIdx = parsed.view.findEntry(1u, 0u, 1u);
        ASSERT_GE(fsIdx, 0);
        std::vector<uint32_t> reSpv;
        std::string log;
        ASSERT_TRUE(filair::rehydrateSpirv(
                parsed.view, static_cast<uint32_t>(fsIdx), filair::RehydrateOptions{}, reSpv));
        EXPECT_TRUE(validateSpirv(reSpv, log)) << log;
        filair::TextBuffer fsGlsl;
        ASSERT_TRUE(filair::rehydrateGlsl(
                parsed.view, static_cast<uint32_t>(fsIdx), filair::RehydrateOptions{}, fsGlsl));
    }
}

TEST_F(UirEncoderTest, RejectUnsupportedSubpassDataImageVariants) {
    auto makeSubpassSpv = [](char const* sampTy, char const* vecTy, uint32_t depth,
            uint32_t arrayed, uint32_t ms, char const* readOperands) {
        std::string s = R"(
            OpCapability Shader
            OpCapability InputAttachment
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %sp DescriptorSet 2
            OpDecorate %sp Binding 0
            OpDecorate %sp InputAttachmentIndex 0
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %i32 = OpTypeInt 32 1
            %u32 = OpTypeInt 32 0
            %f32 = OpTypeFloat 32
            %iv2 = OpTypeVector %i32 2
            %v4f = OpTypeVector %f32 4
            %v4i = OpTypeVector %i32 4
            %v4u = OpTypeVector %u32 4
        )";
        s += "%img = OpTypeImage " + std::string(sampTy) + " SubpassData " +
                std::to_string(depth) + " " + std::to_string(arrayed) + " " +
                std::to_string(ms) + " 2 Unknown\n";
        s += "%ptr_s = OpTypePointer UniformConstant %img\n";
        s += "%ptr_o = OpTypePointer Output " + std::string(vecTy) + "\n";
        s += R"(
            %sp = OpVariable %ptr_s UniformConstant
            %out = OpVariable %ptr_o Output
            %i0 = OpConstant %i32 0
            %i2 = OpConstant %i32 2
            %c2 = OpConstantComposite %iv2 %i0 %i0
            %main = OpFunction %void None %fn
            %bb = OpLabel
            %im = OpLoad %img %sp
        )";
        s += "%val = OpImageRead " + std::string(vecTy) + " %im %c2" +
                std::string(readOperands) + "\n";
        s += R"(
            OpStore %out %val
            OpReturn
            OpFunctionEnd
        )";
        return s;
    };

    auto assertValidInputSpirv = [](std::string const& spvText, char const* label) {
        std::vector<uint32_t> bin;
        std::string log;
        ASSERT_TRUE(assembleSpirv(spvText, bin, log)) << label << ": " << log;
        ASSERT_TRUE(validateSpirv(bin, log)) << label << ": " << log;
    };

    char const* const kSubpassRejectMsg =
            "SubpassData OpTypeImage does not support multisampled";

    // 1. Valid SPIR-V 1.3 float subpassInputMS rejected under both NONE and PERFORMANCE.
    {
        std::string const spv = makeSubpassSpv("%f32", "%v4f", 0u, 0u, 1u, " Sample %i2");
        assertValidInputSpirv(spv, "subpassInputMS");
        expectEncodeFailure(spv, ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
                kSubpassRejectMsg);
        expectEncodeFailure(spv, ShaderStage::FRAGMENT, MaterialBuilder::Optimization::PERFORMANCE,
                kSubpassRejectMsg);
    }

    // 2. Valid SPIR-V 1.3 signed integer isubpassInputMS rejected under NONE.
    {
        std::string const spv = makeSubpassSpv("%i32", "%v4i", 0u, 0u, 1u, " Sample %i0");
        assertValidInputSpirv(spv, "isubpassInputMS");
        expectEncodeFailure(spv, ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
                kSubpassRejectMsg);
    }

    // 3. Valid SPIR-V 1.3 unsigned integer usubpassInputMS rejected under NONE.
    {
        std::string const spv = makeSubpassSpv("%u32", "%v4u", 0u, 0u, 1u, " Sample %i0");
        assertValidInputSpirv(spv, "usubpassInputMS");
        expectEncodeFailure(spv, ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
                kSubpassRejectMsg);
    }

    // 4. Raw SPIR-V SubpassData with depth=1 or depth=2 rejected loudly with cleared outputs.
    //    (depth=2 is rejected earlier by the generic OpTypeImage qualifier check.)
    {
        std::string const spvDepth1 = makeSubpassSpv("%f32", "%v4f", 1u, 0u, 0u, "");
        expectEncodeFailure(spvDepth1, ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
                kSubpassRejectMsg);

        std::string const spvDepth2 = makeSubpassSpv("%f32", "%v4f", 2u, 0u, 0u, "");
        expectEncodeFailure(spvDepth2, ShaderStage::FRAGMENT, MaterialBuilder::Optimization::NONE,
                "unsupported OpTypeImage dim/depth/arrayed/ms/sampled qualifier");
    }

    // 5. SubpassData with arrayed=1 rejected loudly with cleared outputs (omit OpImageRead so
    //    SPIR-V 1.3 input validation reaches mapType()'s arrayed check).
    {
        std::string const spvArrayedDecl = R"(
            OpCapability Shader
            OpCapability InputAttachment
            OpMemoryModel Logical GLSL450
            OpEntryPoint Fragment %main "main" %out
            OpExecutionMode %main OriginUpperLeft
            OpDecorate %out Location 0
            OpDecorate %sp DescriptorSet 2
            OpDecorate %sp Binding 0
            OpDecorate %sp InputAttachmentIndex 0
            %void = OpTypeVoid
            %fn = OpTypeFunction %void
            %f32 = OpTypeFloat 32
            %v4f = OpTypeVector %f32 4
            %img = OpTypeImage %f32 SubpassData 0 1 0 2 Unknown
            %ptr_s = OpTypePointer UniformConstant %img
            %ptr_o = OpTypePointer Output %v4f
            %sp = OpVariable %ptr_s UniformConstant
            %out = OpVariable %ptr_o Output
            %z = OpConstantNull %v4f
            %main = OpFunction %void None %fn
            %bb = OpLabel
            OpStore %out %z
            OpReturn
            OpFunctionEnd
        )";
        expectEncodeFailure(spvArrayedDecl, ShaderStage::FRAGMENT,
                MaterialBuilder::Optimization::NONE, kSubpassRejectMsg);
    }

    // 6. Positive controls: single-sample float/int/uint SubpassData encode and rehydrate cleanly.
    auto checkSingleSampleSubpass = [&](char const* sampTy, char const* vecTy,
            MaterialBuilder::Optimization opt, char const* expectedGlslSampler,
            char const* expectedMslType, char const* label) {
        std::string const spv = makeSubpassSpv(sampTy, vecTy, 0u, 0u, 0u, "");
        assertValidInputSpirv(spv, label);
        EncodedUirPackage enc{};
        std::string err;
        ASSERT_TRUE(encodeSingleSpirv(spv, ShaderStage::FRAGMENT, opt, enc, err))
                << label << ": " << err;
        filair::UirPackageView view;
        ASSERT_TRUE(view.parse(enc.uirBytes.data(), enc.uirBytes.size())) << label;
        for (filair::SpecConstMode mode :
                { filair::SpecConstMode::FOLD_AND_PRUNE, filair::SpecConstMode::NATIVE }) {
            filair::RehydrateOptions ropts{};
            ropts.specMode = mode;
            std::vector<uint32_t> reSpv;
            std::string log;
            ASSERT_TRUE(filair::rehydrateSpirv(view, 0u, ropts, reSpv)) << label;
            EXPECT_TRUE(validateSpirv(reSpv, log)) << label << ": " << log;
        }
        filair::TextBuffer glslEs, glslDk, msl;
        filair::RehydrateOptions esOpts{};
        filair::RehydrateOptions dkOpts{};
        dkOpts.forceDesktopGlsl = true;
        ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, esOpts, glslEs)) << label;
        ASSERT_TRUE(filair::rehydrateGlsl(view, 0u, dkOpts, glslDk)) << label;
        ASSERT_TRUE(filair::rehydrateMsl(view, 0u, filair::RehydrateOptions{}, msl)) << label;
        EXPECT_NE(std::string_view(glslEs.data(), glslEs.size()).find(expectedGlslSampler),
                std::string_view::npos) << label << ": " << glslEs.c_str();
        EXPECT_NE(std::string_view(glslDk.data(), glslDk.size()).find(expectedGlslSampler),
                std::string_view::npos) << label << ": " << glslDk.c_str();
        std::string_view const mslView(msl.data(), msl.size());
        EXPECT_NE(mslView.find(expectedMslType), std::string_view::npos)
                << label << ": " << mslView;
        EXPECT_NE(mslView.find("[[color(0)]]"), std::string_view::npos)
                << label << ": " << mslView;
    };

    checkSingleSampleSubpass("%f32", "%v4f", MaterialBuilder::Optimization::NONE,
            "sampler2D", "float4 ", "subpassInput_none");
    checkSingleSampleSubpass("%f32", "%v4f", MaterialBuilder::Optimization::PERFORMANCE,
            "sampler2D", "float4 ", "subpassInput_perf");
    checkSingleSampleSubpass("%i32", "%v4i", MaterialBuilder::Optimization::NONE,
            "isampler2D", "int4 ", "isubpassInput_none");
    checkSingleSampleSubpass("%u32", "%v4u", MaterialBuilder::Optimization::NONE,
            "usampler2D", "uint4 ", "usubpassInput_none");
}

} // namespace
