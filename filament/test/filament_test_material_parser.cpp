/*
 * Copyright (C) 2020 The Android Open Source Project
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

#include "filament_test_resources.h"
#include "MaterialParser.h"

#include <private/filament/SamplerInterfaceBlock.h>
#include <private/filament/Variant.h>

#include <filament/MaterialChunkType.h>
#include <filament/MaterialEnums.h>

#include <filamat/MaterialBuilder.h>
#include <filamat/Package.h>

#include <filaflat/ChunkContainer.h>
#include <filaflat/MaterialChunk.h>

#include <backend/DriverEnums.h>
#include <backend/Program.h>

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#include <filair/Format.h>
#endif
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#include <filair/Reader.h>
#endif
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#include <filair/Rehydrate.h>
#endif

#include <utils/CString.h>
#include <utils/FixedCapacityVector.h>
#include <utils/JobSystem.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <utility>
#include <vector>

using namespace filament;

// This test checks that a material compiled with an older version of matc can still be parsed.
// If this test is failing, it probably means that MATERIAL_VERSION needs to be incremented.
// After doing so, to fix the test, run filament/test/update_test_material.sh.
// This will re-compile the test material with the current version of matc.
// To verify, rebuild and re-run test_material_parser (this test suite).
TEST(MaterialParser, Parse) {
    MaterialParser parser({ backend::ShaderLanguage::ESSL3 },
            FILAMENT_TEST_RESOURCES_TEST_MATERIAL_DATA, FILAMENT_TEST_RESOURCES_TEST_MATERIAL_SIZE);
    MaterialParser::ParseResult materialOk = parser.parse();

    EXPECT_TRUE(materialOk == MaterialParser::ParseResult::SUCCESS) <<
            "Material filament/test/test_material.filamat could not be parsed by MaterialParser." << std::endl <<
            "Does MATERIAL_VERSION need to be updated?" << std::endl <<
            "See instructions in filament_test_material_parser.cpp" << std::endl;
}

TEST(MaterialParser, RejectOOBDescriptorBindings) {
    // 1 descriptor: name = "u_sampler\0", type = 1, binding = MAX_DESCRIPTOR_COUNT (64) -> OOB!
    std::vector<uint8_t> buffer = {
        1,                                                  // descriptorCount
        'u', '_', 's', 'a', 'm', 'p', 'l', 'e', 'r', '\0',  // name
        1,                                                  // type
        static_cast<uint8_t>(backend::MAX_DESCRIPTOR_COUNT) // binding (64 -> invalid)
    };

    filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
    MaterialParser::DescriptorBindingsContainer container;
    EXPECT_FALSE(ChunkDescriptorBindingsInfo::unflatten(unflattener, &container));
}

TEST(MaterialParser, AcceptValidDescriptorBindings) {
    // 1 descriptor: name = "u_sampler\0", type = 1, binding = MAX_DESCRIPTOR_COUNT - 1 (63) ->
    // Valid!
    std::vector<uint8_t> buffer = {
        1,                                                      // descriptorCount
        'u', '_', 's', 'a', 'm', 'p', 'l', 'e', 'r', '\0',      // name
        1,                                                      // type
        static_cast<uint8_t>(backend::MAX_DESCRIPTOR_COUNT - 1) // binding (63 -> valid)
    };

    filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
    MaterialParser::DescriptorBindingsContainer container;
    EXPECT_TRUE(ChunkDescriptorBindingsInfo::unflatten(unflattener, &container));
}

TEST(MaterialParser, RejectOOBDescriptorSetLayout) {
    // 1 descriptor: type = 0, stageFlags = 1, binding = 64 (OOB), flags = 0, count = 0 (uint16_t)
    std::vector<uint8_t> buffer = {
        1,                                                   // descriptorCount
        0,                                                   // type
        1,                                                   // stageFlags
        static_cast<uint8_t>(backend::MAX_DESCRIPTOR_COUNT), // binding (64 -> invalid)
        0,                                                   // flags
        0, 0                                                 // count (uint16_t)
    };

    filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
    MaterialParser::DescriptorSetLayoutContainer container;
    EXPECT_FALSE(ChunkDescriptorSetLayoutInfo::unflatten(unflattener, &container));
}

TEST(MaterialParser, AcceptValidDescriptorSetLayout) {
    // 1 descriptor: type = 0, stageFlags = 1, binding = 63 (valid), flags = 0, count = 0 (uint16_t)
    std::vector<uint8_t> buffer = {
        1,                                                       // descriptorCount
        0,                                                       // type
        1,                                                       // stageFlags
        static_cast<uint8_t>(backend::MAX_DESCRIPTOR_COUNT - 1), // binding (63 -> valid)
        0,                                                       // flags
        0, 0                                                     // count (uint16_t)
    };

    filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
    MaterialParser::DescriptorSetLayoutContainer container;
    EXPECT_TRUE(ChunkDescriptorSetLayoutInfo::unflatten(unflattener, &container));
}

namespace {
constexpr uint8_t UBO = static_cast<uint8_t>(backend::DescriptorType::UNIFORM_BUFFER);
constexpr uint8_t SAMPLER = static_cast<uint8_t>(backend::DescriptorType::SAMPLER_2D_FLOAT);
constexpr uint8_t DYNAMIC = static_cast<uint8_t>(backend::DescriptorFlags::DYNAMIC_OFFSET);
} // namespace

TEST(MaterialParser, RejectDuplicateBindingDescriptorBindings) {
    std::vector<uint8_t> buffer = {
        2,                                  // descriptorCount
        'u', '_', 't', '0', '\0',           // name
        SAMPLER, 1,                         // type, binding
        'u', '_', 't', '1', '\0',           // name
        SAMPLER, 1,                         // same binding again
    };

    filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
    MaterialParser::DescriptorBindingsContainer container;
    EXPECT_FALSE(ChunkDescriptorBindingsInfo::unflatten(unflattener, &container));
}

TEST(MaterialParser, RejectDuplicateBindingDescriptorSetLayout) {
    std::vector<uint8_t> buffer = {
        2,                          // descriptorCount
        SAMPLER, 1, 1, 0, 0, 0,     // type, stageFlags, binding, flags, count (uint16_t)
        SAMPLER, 1, 1, 0, 0, 0,     // same binding again
    };

    filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
    MaterialParser::DescriptorSetLayoutContainer container;
    EXPECT_FALSE(ChunkDescriptorSetLayoutInfo::unflatten(unflattener, &container));
}

TEST(MaterialParser, RejectMultipleDynamicOffsetsDescriptorSetLayout) {
    std::vector<uint8_t> buffer = {
        2,                          // descriptorCount
        UBO, 1, 0, DYNAMIC, 0, 0,   // type, stageFlags, binding, flags, count (uint16_t)
        UBO, 1, 1, DYNAMIC, 0, 0,
    };

    filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
    MaterialParser::DescriptorSetLayoutContainer container;
    EXPECT_FALSE(ChunkDescriptorSetLayoutInfo::unflatten(unflattener, &container));
}

TEST(MaterialParser, AcceptSingleDynamicOffsetDescriptorSetLayout) {
    // Same shape as MaterialDescriptorSetLayoutChunk::flatten() in filamat.
    std::vector<uint8_t> buffer = {
        2,                          // descriptorCount
        UBO, 1, 0, DYNAMIC, 0, 0,   // type, stageFlags, binding, flags, count (uint16_t)
        SAMPLER, 1, 1, 0, 0, 0,
    };

    filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
    MaterialParser::DescriptorSetLayoutContainer container;
    EXPECT_TRUE(ChunkDescriptorSetLayoutInfo::unflatten(unflattener, &container));
    EXPECT_EQ(container.descriptors.size(), 2u);
}

TEST(MaterialParser, TestMaterialDescriptorSetLayoutIsValid) {
    MaterialParser parser({ backend::ShaderLanguage::ESSL3 },
            FILAMENT_TEST_RESOURCES_TEST_MATERIAL_DATA, FILAMENT_TEST_RESOURCES_TEST_MATERIAL_SIZE);
    ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);

    MaterialParser::DescriptorSetLayoutContainer container;
    EXPECT_TRUE(parser.getDescriptorSetLayout(&container));
}

namespace {
struct RawSibField {
    const char* name;
    uint8_t binding;
    uint8_t type;
    uint8_t format;
    uint8_t precision;
    uint8_t filterable;
    uint8_t multisample;
};

std::vector<uint8_t> makeSibBuffer(const char* blockName, uint64_t const numFields,
        std::initializer_list<RawSibField> const fields) {
    std::vector<uint8_t> buffer;
    auto const appendStr = [&buffer](const char* s) {
        while (*s) {
            buffer.push_back(uint8_t(*s++));
        }
        buffer.push_back(0);
    };
    appendStr(blockName);
    for (size_t i = 0; i < sizeof(uint64_t); i++) {
        buffer.push_back(uint8_t(numFields >> (8 * i)));
    }
    for (auto const& f : fields) {
        appendStr(f.name);
        buffer.push_back(f.binding);
        buffer.push_back(f.type);
        buffer.push_back(f.format);
        buffer.push_back(f.precision);
        buffer.push_back(f.filterable);
        buffer.push_back(f.multisample);
        appendStr("");
    }
    return buffer;
}

std::vector<uint8_t> makeSibBuffer(uint64_t const numFields,
        std::initializer_list<RawSibField> const fields) {
    return makeSibBuffer("MaterialParams", numFields, fields);
}
} // namespace

TEST(MaterialParser, RejectOOBSamplerInterfaceBlock) {
    constexpr uint8_t kType2D = uint8_t(backend::SamplerType::SAMPLER_2D);
    constexpr uint8_t kFormatFloat = uint8_t(backend::SamplerFormat::FLOAT);
    constexpr uint8_t kPrecDefault = uint8_t(backend::Precision::DEFAULT);

    for (uint8_t const badBinding : { uint8_t(backend::MAX_DESCRIPTOR_COUNT), uint8_t(200) }) {
        std::vector<uint8_t> const buffer = makeSibBuffer(1, {
            { "tex", badBinding, kType2D, kFormatFloat, kPrecDefault, 1, 0 },
        });
        filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
        SamplerInterfaceBlock sib;
        EXPECT_FALSE(ChunkSamplerInterfaceBlock::unflatten(unflattener, &sib))
                << "binding=" << +badBinding;
    }
}

TEST(MaterialParser, RejectDuplicateBindingSamplerInterfaceBlock) {
    constexpr uint8_t kType2D = uint8_t(backend::SamplerType::SAMPLER_2D);
    constexpr uint8_t kFormatFloat = uint8_t(backend::SamplerFormat::FLOAT);
    constexpr uint8_t kPrecDefault = uint8_t(backend::Precision::DEFAULT);

    std::vector<uint8_t> const buffer = makeSibBuffer(2, {
        { "t0", 1, kType2D, kFormatFloat, kPrecDefault, 1, 0 },
        { "t1", 1, kType2D, kFormatFloat, kPrecDefault, 1, 0 },
    });
    filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
    SamplerInterfaceBlock sib;
    EXPECT_FALSE(ChunkSamplerInterfaceBlock::unflatten(unflattener, &sib));
}

TEST(MaterialParser, RejectTooManyFieldsSamplerInterfaceBlock) {
    constexpr uint8_t kType2D = uint8_t(backend::SamplerType::SAMPLER_2D);
    constexpr uint8_t kFormatFloat = uint8_t(backend::SamplerFormat::FLOAT);
    constexpr uint8_t kPrecDefault = uint8_t(backend::Precision::DEFAULT);

    std::vector<uint8_t> const buffer = makeSibBuffer(backend::MAX_DESCRIPTOR_COUNT + 1, {
        { "t0", 1, kType2D, kFormatFloat, kPrecDefault, 1, 0 },
    });
    filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
    SamplerInterfaceBlock sib;
    EXPECT_FALSE(ChunkSamplerInterfaceBlock::unflatten(unflattener, &sib));
    EXPECT_EQ(unflattener.getCursor(),
            buffer.data() + sizeof("MaterialParams") + sizeof(uint64_t));
}

TEST(MaterialParser, RejectEmptyNameSamplerInterfaceBlock) {
    constexpr uint8_t kType2D = uint8_t(backend::SamplerType::SAMPLER_2D);
    constexpr uint8_t kFormatFloat = uint8_t(backend::SamplerFormat::FLOAT);
    constexpr uint8_t kPrecDefault = uint8_t(backend::Precision::DEFAULT);

    {
        std::vector<uint8_t> const buffer = makeSibBuffer("", 1, {
            { "tex", 1, kType2D, kFormatFloat, kPrecDefault, 1, 0 },
        });
        filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
        SamplerInterfaceBlock sib;
        EXPECT_FALSE(ChunkSamplerInterfaceBlock::unflatten(unflattener, &sib));
    }
    {
        std::vector<uint8_t> const buffer = makeSibBuffer("MaterialParams", 1, {
            { "", 1, kType2D, kFormatFloat, kPrecDefault, 1, 0 },
        });
        filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
        SamplerInterfaceBlock sib;
        EXPECT_FALSE(ChunkSamplerInterfaceBlock::unflatten(unflattener, &sib));
    }
}

TEST(MaterialParser, RejectInvalidSamplerInterfaceBlockEnums) {
    constexpr uint8_t kType2D = uint8_t(backend::SamplerType::SAMPLER_2D);
    constexpr uint8_t kType3D = uint8_t(backend::SamplerType::SAMPLER_3D);
    constexpr uint8_t kTypeExt = uint8_t(backend::SamplerType::SAMPLER_EXTERNAL);
    constexpr uint8_t kFormatInt = uint8_t(backend::SamplerFormat::INT);
    constexpr uint8_t kFormatFloat = uint8_t(backend::SamplerFormat::FLOAT);
    constexpr uint8_t kFormatShadow = uint8_t(backend::SamplerFormat::SHADOW);
    constexpr uint8_t kPrecDefault = uint8_t(backend::Precision::DEFAULT);

    RawSibField const cases[] = {
        { "badType", 1, 99, kFormatFloat, kPrecDefault, 1, 0 },
        { "badFormat", 1, kType2D, 99, kPrecDefault, 1, 0 },
        { "badPrecision", 1, kType2D, kFormatFloat, 99, 1, 0 },
        { "extInt", 1, kTypeExt, kFormatInt, kPrecDefault, 0, 0 },
        { "shadow3D", 1, kType3D, kFormatShadow, kPrecDefault, 1, 0 },
    };
    for (auto const& field : cases) {
        std::vector<uint8_t> const buffer = makeSibBuffer(1, { field });
        filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
        SamplerInterfaceBlock sib;
        EXPECT_FALSE(ChunkSamplerInterfaceBlock::unflatten(unflattener, &sib)) << field.name;
    }
}

TEST(MaterialParser, AcceptValidSamplerInterfaceBlock) {
    std::vector<uint8_t> const buffer = makeSibBuffer(1, {
        { "tex", uint8_t(backend::MAX_DESCRIPTOR_COUNT - 1),
          uint8_t(backend::SamplerType::SAMPLER_2D),
          uint8_t(backend::SamplerFormat::FLOAT),
          uint8_t(backend::Precision::DEFAULT), 1, 0 },
    });
    filaflat::Unflattener unflattener(buffer.data(), buffer.data() + buffer.size());
    SamplerInterfaceBlock sib;
    EXPECT_TRUE(ChunkSamplerInterfaceBlock::unflatten(unflattener, &sib));
    ASSERT_EQ(sib.getSize(), 1u);
    EXPECT_EQ(sib.getSamplerInfo("tex")->binding, backend::MAX_DESCRIPTOR_COUNT - 1);
}

TEST(MaterialParser, TestMaterialSamplerInterfaceBlockIsValid) {
    MaterialParser parser({ backend::ShaderLanguage::ESSL3 },
            FILAMENT_TEST_RESOURCES_TEST_MATERIAL_DATA, FILAMENT_TEST_RESOURCES_TEST_MATERIAL_SIZE);
    ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);

    SamplerInterfaceBlock sib;
    EXPECT_TRUE(parser.getSIB(&sib));
}

namespace {
// A package holding only a MAT_BLFN chunk, laid out as ChunkContainer::parseChunk() reads it.
std::vector<uint8_t> makeBlendFunctionPackage(uint32_t const blendFunctions) {
    std::vector<uint8_t> package;
    auto const append = [&package](uint64_t const v, size_t const size) {
        for (size_t i = 0; i < size; i++) {
            package.push_back(uint8_t(v >> (8 * i)));
        }
    };
    append(filamat::MaterialBlendFunction, sizeof(uint64_t));
    append(sizeof(uint32_t), sizeof(uint32_t));
    append(blendFunctions, sizeof(uint32_t));
    return package;
}
} // namespace

TEST(MaterialParser, RejectOutOfRangeCustomBlendFunction) {
    // 11 is the first value past SRC_ALPHA_SATURATE, 15 is the largest that fits 4 bits.
    for (uint32_t const blendFunctions : { 0x0000000Bu, 0x0F0F0F0Fu }) {
        std::vector<uint8_t> const package = makeBlendFunctionPackage(blendFunctions);
        MaterialParser parser({ backend::ShaderLanguage::ESSL3 }, package.data(), package.size());
        // No shader chunks, but the chunk container is still parsed.
        EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_MISSING_BACKEND);

        std::array<backend::BlendFunction, 4> functions{};
        EXPECT_FALSE(parser.getCustomBlendFunction(&functions)) << std::hex << blendFunctions;
    }
}

TEST(MaterialParser, AcceptValidCustomBlendFunction) {
    std::vector<uint8_t> const package = makeBlendFunctionPackage(0x0A070601);
    MaterialParser parser({ backend::ShaderLanguage::ESSL3 }, package.data(), package.size());
    EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_MISSING_BACKEND);

    std::array<backend::BlendFunction, 4> functions{};
    ASSERT_TRUE(parser.getCustomBlendFunction(&functions));
    EXPECT_EQ(functions[0], backend::BlendFunction::SRC_ALPHA_SATURATE);
    EXPECT_EQ(functions[1], backend::BlendFunction::ONE_MINUS_SRC_ALPHA);
    EXPECT_EQ(functions[2], backend::BlendFunction::SRC_ALPHA);
    EXPECT_EQ(functions[3], backend::BlendFunction::ONE);
}

TEST(MaterialParser, EmptyMaterialSourceFrame) {
    auto const makeMaterialSourcePackage = [](std::vector<uint8_t> const& zstdPayload) {
        std::vector<uint8_t> package;
        auto const append = [&package](uint64_t const v, size_t const size) {
            for (size_t i = 0; i < size; i++) {
                package.push_back(uint8_t(v >> (8 * i)));
            }
        };
        append(filamat::MaterialSource, sizeof(uint64_t));
        append(sizeof(uint64_t) + zstdPayload.size(), sizeof(uint32_t));
        append(zstdPayload.size(), sizeof(uint64_t));
        package.insert(package.end(), zstdPayload.begin(), zstdPayload.end());
        return package;
    };

    // Valid 9-byte Zstd frame encoding 0 decompressed bytes (`zstd --no-check` of "").
    std::vector<uint8_t> const validEmptyZstdFrame = {
        0x28, 0xB5, 0x2F, 0xFD, 0x20, 0x00, 0x01, 0x00, 0x00
    };
    {
        std::vector<uint8_t> const package = makeMaterialSourcePackage(validEmptyZstdFrame);
        MaterialParser parser({ backend::ShaderLanguage::ESSL3 }, package.data(), package.size());
        EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_MISSING_BACKEND);

        utils::CString source("non-empty");
        ASSERT_TRUE(parser.getSourceShader(&source));
        EXPECT_TRUE(source.empty());
    }

    // Corrupt 0-byte Zstd frame (declares 0 content bytes in header, invalid block header).
    std::vector<uint8_t> const corruptEmptyZstdFrame = {
        0x28, 0xB5, 0x2F, 0xFD, 0x20, 0x00, 0xFF, 0xFF, 0xFF
    };
    {
        std::vector<uint8_t> const package = makeMaterialSourcePackage(corruptEmptyZstdFrame);
        MaterialParser parser({ backend::ShaderLanguage::ESSL3 }, package.data(), package.size());
        EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_MISSING_BACKEND);

        utils::CString source;
        EXPECT_FALSE(parser.getSourceShader(&source));
    }
}

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
namespace {

constexpr const char* kRedFrag = R"(
    void material(inout MaterialInputs material) {
        prepareMaterial(material);
        material.baseColor = vec4(1.0, 0.0, 0.0, 1.0);
    }
)";

constexpr const char* kGreenFrag = R"(
    void material(inout MaterialInputs material) {
        prepareMaterial(material);
        material.baseColor = vec4(0.0, 1.0, 0.0, 1.0);
    }
)";

struct AlignedPackage {
    std::vector<uint8_t> storage;
    size_t offset = 0;
    size_t size = 0;

    static AlignedPackage from(const void* src, size_t const len, size_t const misalign = 0) {
        AlignedPackage out;
        out.storage.resize(len + 16u);
        uintptr_t const base = reinterpret_cast<uintptr_t>(out.storage.data());
        size_t const alignPad = (8u - (base % 8u)) % 8u;
        out.offset = alignPad + misalign;
        out.size = len;
        if (len > 0) {
            std::memcpy(out.storage.data() + out.offset, src, len);
        }
        return out;
    }

    uint8_t* data() noexcept { return storage.data() + offset; }
    const uint8_t* data() const noexcept { return storage.data() + offset; }
};

bool findUirHeaderOffset(const uint8_t* pkg, size_t const pkgSize,
        size_t& outChunkOff, size_t& outChunkSize, size_t& outHdrOff) {
    filaflat::ChunkContainer cc(pkg, pkgSize);
    if (!cc.parse()) {
        return false;
    }
    filaflat::ChunkContainer::ChunkDesc desc{};
    if (!cc.hasChunk(filamat::ChunkType::MaterialUir, &desc)) {
        return false;
    }
    filair::UirPackageView view;
    if (!view.parse(desc.start, desc.size)) {
        return false;
    }
    outChunkOff = size_t(desc.start - pkg);
    outChunkSize = desc.size;
    outHdrOff = size_t(reinterpret_cast<const uint8_t*>(view.header()) - pkg);
    return true;
}

void appendEiffChunk(std::vector<uint8_t>& out, filamat::ChunkType const type,
        const uint8_t* payload, size_t const size) {
    uint64_t const tag = static_cast<uint64_t>(type);
    uint32_t const len = static_cast<uint32_t>(size);
    size_t const oldSize = out.size();
    out.resize(oldSize + sizeof(tag) + sizeof(len) + size);
    std::memcpy(out.data() + oldSize, &tag, sizeof(tag));
    std::memcpy(out.data() + oldSize + sizeof(tag), &len, sizeof(len));
    if (size > 0) {
        std::memcpy(out.data() + oldSize + sizeof(tag) + sizeof(len), payload, size);
    }
}

std::vector<uint8_t> rewritePackageReplacingChunk(const uint8_t* src, size_t const srcSize,
        filamat::ChunkType const targetType, const uint8_t* newPayload, size_t const newSize,
        bool const keepTarget) {
    std::vector<uint8_t> out;
    out.reserve(srcSize);
    size_t pos = 0;
    while (pos + sizeof(uint64_t) + sizeof(uint32_t) <= srcSize) {
        uint64_t rawTag = 0;
        uint32_t chunkSize = 0;
        std::memcpy(&rawTag, src + pos, sizeof(rawTag));
        std::memcpy(&chunkSize, src + pos + sizeof(rawTag), sizeof(chunkSize));
        size_t const payloadPos = pos + sizeof(rawTag) + sizeof(chunkSize);
        if (payloadPos + chunkSize > srcSize) {
            break;
        }
        auto const type = static_cast<filamat::ChunkType>(rawTag);
        if (type == targetType) {
            if (keepTarget) {
                appendEiffChunk(out, type, newPayload, newSize);
            }
        } else {
            appendEiffChunk(out, type, src + payloadPos, chunkSize);
        }
        pos = payloadPos + chunkSize;
    }
    return out;
}

std::vector<uint8_t> rewritePackageReplacingUir(const uint8_t* src, size_t const srcSize,
        const uint8_t* newUirPayload, size_t const newUirSize, bool const keepUir) {
    return rewritePackageReplacingChunk(src, srcSize, filamat::ChunkType::MaterialUir,
            newUirPayload, newUirSize, keepUir);
}

class MaterialParserUirTest : public ::testing::Test {
protected:
    void SetUp() override {
        mJs = std::make_unique<utils::JobSystem>();
        mJs->adopt();
        filamat::MaterialBuilder::init();
    }

    void TearDown() override {
        filamat::MaterialBuilder::shutdown();
        mJs->emancipate();
        mJs.reset();
    }

    filamat::Package buildSurfaceMaterial(
            const char* name,
            const char* fragmentCode,
            filamat::MaterialBuilder::TargetApi const apis,
            bool const emitLegacy,
            filamat::MaterialBuilder::Platform const platform =
                    filamat::MaterialBuilder::Platform::MOBILE,
            backend::FeatureLevel const featureLevel = backend::FeatureLevel::FEATURE_LEVEL_1,
            bool const includeEssl1 = false) {
        filamat::MaterialBuilder builder;
        builder.name(name)
               .material(fragmentCode)
               .shading(filamat::MaterialBuilder::Shading::UNLIT)
               .variantFilter(static_cast<UserVariantFilterMask>(UserVariantFilterBit::ALL))
               .platform(platform)
               .targetApi(apis)
               .featureLevel(featureLevel)
               .includeEssl1(includeEssl1)
               .useUniversalIr(true, emitLegacy);
        return builder.build(*mJs);
    }

    std::unique_ptr<utils::JobSystem> mJs;
};

} // namespace

TEST_F(MaterialParserUirTest, UirZeroCopyRodataAndLanguageSelection) {
    using TargetApi = filamat::MaterialBuilder::TargetApi;
    filamat::Package const uirOnlyPkg = buildSurfaceMaterial(
            "UirZeroCopyMat", kRedFrag, TargetApi::OPENGL | TargetApi::VULKAN,
            /*emitLegacy=*/false);
    ASSERT_TRUE(uirOnlyPkg.isValid());

    AlignedPackage const aligned = AlignedPackage::from(
            uirOnlyPkg.getData(), uirOnlyPkg.getSize(), /*misalign=*/0);
    ASSERT_EQ(reinterpret_cast<uintptr_t>(aligned.data()) % 8u, 0u);

    size_t chunkOff = 0, chunkSize = 0, uirHdrOff = 0;
    ASSERT_TRUE(findUirHeaderOffset(aligned.data(), aligned.size,
            chunkOff, chunkSize, uirHdrOff));
#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_SPIRV)
    const auto* expectedHdr =
            reinterpret_cast<const filair::UirHeader*>(aligned.data() + uirHdrOff);
#endif

    // Guarded null/zero-size buffer handling.
    {
        MaterialParser nullParser({ backend::ShaderLanguage::ESSL3 }, nullptr, 0, false);
        EXPECT_FALSE(nullParser.parseChunkContainer());
        EXPECT_EQ(nullParser.parse(), MaterialParser::ParseResult::ERROR_OTHER);
        EXPECT_FALSE(nullParser.hasUniversalIr());

        MaterialParser zeroParser({ backend::ShaderLanguage::ESSL3 }, aligned.data(), 0, false);
        EXPECT_FALSE(zeroParser.parseChunkContainer());
        EXPECT_EQ(zeroParser.parse(), MaterialParser::ParseResult::ERROR_OTHER);
        EXPECT_FALSE(zeroParser.hasUniversalIr());
    }

#if defined(FILAIR_ENABLE_GLSL)
    // 1a. 8-byte-aligned .rodata zero-copy for ESSL3 + double-parse idempotency.
    {
        MaterialParser parser({ backend::ShaderLanguage::ESSL3 },
                aligned.data(), aligned.size, /*copyPayload=*/false);
        ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
        EXPECT_TRUE(parser.hasUniversalIr());
        EXPECT_EQ(parser.getShaderLanguage(), backend::ShaderLanguage::ESSL3);
        EXPECT_TRUE(parser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));
        EXPECT_TRUE(parser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::FRAGMENT));
        EXPECT_FALSE(parser.hasShader(backend::ShaderModel::DESKTOP, Variant(0),
                backend::ShaderStage::VERTEX));

        filaflat::ShaderContent legacyBlob;
        EXPECT_FALSE(parser.getShader(legacyBlob, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));

        backend::Program::StageIrRef vsIr;
        backend::Program::StageIrRef fsIr;
        ASSERT_TRUE(parser.getShaderIr(vsIr, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));
        ASSERT_TRUE(parser.getShaderIr(fsIr, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::FRAGMENT));
        ASSERT_TRUE(bool(vsIr));
        ASSERT_TRUE(bool(fsIr));
        EXPECT_EQ(vsIr.package->header(), expectedHdr);
        EXPECT_EQ(fsIr.package->header(), expectedHdr);
        EXPECT_EQ(vsIr.package.get(), fsIr.package.get());
        EXPECT_NE(vsIr.contentHash64, 0u);
        EXPECT_NE(fsIr.contentHash64, 0u);
        EXPECT_NE(vsIr.contentHash64, fsIr.contentHash64);

        // Second parse() must be an idempotent no-op without UAF.
        ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
        backend::Program::StageIrRef vsIr2;
        ASSERT_TRUE(parser.getShaderIr(vsIr2, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));
        EXPECT_EQ(vsIr2.package->header(), expectedHdr);
        EXPECT_EQ(vsIr2.contentHash64, vsIr.contentHash64);
    }
#endif

#if defined(FILAIR_ENABLE_SPIRV)
    // 1a (cont). 8-byte-aligned .rodata zero-copy for SPIRV.
    {
        MaterialParser parser({ backend::ShaderLanguage::SPIRV },
                aligned.data(), aligned.size, /*copyPayload=*/false);
        ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
        EXPECT_TRUE(parser.hasUniversalIr());
        EXPECT_EQ(parser.getShaderLanguage(), backend::ShaderLanguage::SPIRV);

        filaflat::ShaderContent legacyBlob;
        EXPECT_FALSE(parser.getShader(legacyBlob, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));

        backend::Program::StageIrRef vsIr;
        ASSERT_TRUE(parser.getShaderIr(vsIr, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));
        ASSERT_TRUE(bool(vsIr));
        EXPECT_EQ(vsIr.package->header(), expectedHdr);
        EXPECT_NE(vsIr.contentHash64, 0u);
        ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
    }
#endif

    // 1b. Non-UIR languages must never select MAT_UIR, even if header advertises Metal/WebGPU.
    {
        AlignedPackage patched = AlignedPackage::from(
                uirOnlyPkg.getData(), uirOnlyPkg.getSize(), /*misalign=*/0);
        auto* hdr = reinterpret_cast<filair::UirHeader*>(patched.data() + uirHdrOff);
        hdr->supportedApiMask = uint16_t(hdr->supportedApiMask |
                filair::API_METAL | filair::API_WEBGPU);

        for (backend::ShaderLanguage const lang : {
                backend::ShaderLanguage::ESSL1,
                backend::ShaderLanguage::MSL,
                backend::ShaderLanguage::METAL_LIBRARY,
                backend::ShaderLanguage::WGSL }) {
            MaterialParser parser({ lang }, patched.data(), patched.size, /*copyPayload=*/false);
            EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_MISSING_BACKEND);
            EXPECT_FALSE(parser.hasUniversalIr());
        }
    }

    // 1c. Hybrid package with ESSL1 & MSL legacy chunks alongside MAT_UIR.
    {
        filamat::Package const hybridPkg = buildSurfaceMaterial(
                "UirHybridLangMat", kRedFrag,
                TargetApi::OPENGL | TargetApi::VULKAN | TargetApi::METAL,
                /*emitLegacy=*/true,
                filamat::MaterialBuilder::Platform::ALL,
                backend::FeatureLevel::FEATURE_LEVEL_0,
                /*includeEssl1=*/true);
        ASSERT_TRUE(hybridPkg.isValid());
        AlignedPackage const hybridAligned = AlignedPackage::from(
                hybridPkg.getData(), hybridPkg.getSize(), /*misalign=*/0);

#if defined(FILAIR_ENABLE_GLSL)
        {
            MaterialParser parser({ backend::ShaderLanguage::ESSL3 },
                    hybridAligned.data(), hybridAligned.size, /*copyPayload=*/false);
            ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
            EXPECT_TRUE(parser.hasUniversalIr());
            EXPECT_EQ(parser.getShaderLanguage(), backend::ShaderLanguage::ESSL3);
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            MaterialParser parser({ backend::ShaderLanguage::SPIRV },
                    hybridAligned.data(), hybridAligned.size, /*copyPayload=*/false);
            ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
            EXPECT_TRUE(parser.hasUniversalIr());
            EXPECT_EQ(parser.getShaderLanguage(), backend::ShaderLanguage::SPIRV);
        }
#endif
        for (backend::ShaderLanguage const legacyLang : {
                backend::ShaderLanguage::ESSL1,
                backend::ShaderLanguage::MSL }) {
            MaterialParser parser({ legacyLang },
                    hybridAligned.data(), hybridAligned.size, /*copyPayload=*/false);
            ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
            EXPECT_FALSE(parser.hasUniversalIr());
            EXPECT_EQ(parser.getShaderLanguage(), legacyLang);
            EXPECT_TRUE(parser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::VERTEX));
            backend::Program::StageIrRef ir;
            EXPECT_FALSE(parser.getShaderIr(ir, backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::VERTEX));
            EXPECT_FALSE(bool(ir));
        }

        for (backend::ShaderLanguage const absentLang : {
                backend::ShaderLanguage::METAL_LIBRARY,
                backend::ShaderLanguage::WGSL }) {
            MaterialParser parser({ absentLang },
                    hybridAligned.data(), hybridAligned.size, /*copyPayload=*/false);
            EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_MISSING_BACKEND);
            EXPECT_FALSE(parser.hasUniversalIr());
        }
    }

#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_SPIRV)
    // 1d. Misaligned copyPayload = false falls back to aligned heap copy (offsets 1..7).
    {
#if defined(FILAIR_ENABLE_GLSL)
        backend::ShaderLanguage const misalignLang = backend::ShaderLanguage::ESSL3;
#else
        backend::ShaderLanguage const misalignLang = backend::ShaderLanguage::SPIRV;
#endif
        for (size_t misalign = 1; misalign < 8; ++misalign) {
            AlignedPackage misaligned = AlignedPackage::from(
                    uirOnlyPkg.getData(), uirOnlyPkg.getSize(), misalign);
            ASSERT_EQ(reinterpret_cast<uintptr_t>(misaligned.data()) % 8u, misalign);

            MaterialParser parser({ misalignLang },
                    misaligned.data(), misaligned.size, /*copyPayload=*/false);
            ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
            EXPECT_TRUE(parser.hasUniversalIr());

            backend::Program::StageIrRef vsIr;
            ASSERT_TRUE(parser.getShaderIr(vsIr, backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::VERTEX));
            ASSERT_TRUE(bool(vsIr));
            auto const* hdrBytes = reinterpret_cast<const uint8_t*>(vsIr.package->header());
            EXPECT_EQ(reinterpret_cast<uintptr_t>(hdrBytes) % 8u, 0u);
            EXPECT_TRUE(hdrBytes < misaligned.data() ||
                    hdrBytes >= misaligned.data() + misaligned.size);

            // Poison caller buffer to prove parser owns an independent aligned heap copy.
            std::memset(misaligned.data(), 0xDD, misaligned.size);
            filair::RehydrateOptions opts{};
#if defined(FILAIR_ENABLE_GLSL)
            filair::TextBuffer glsl;
            ASSERT_TRUE(filair::rehydrateGlsl(*vsIr.package, vsIr.entryIndex, opts, glsl));
            EXPECT_FALSE(glsl.empty());
#else
            std::vector<uint32_t> spirv;
            ASSERT_TRUE(filair::rehydrateSpirv(*vsIr.package, vsIr.entryIndex, opts, spirv));
            ASSERT_FALSE(spirv.empty());
            EXPECT_EQ(spirv[0], 0x07230203u);
#endif
        }
    }
#endif
}

TEST_F(MaterialParserUirTest, UirMaterialCacheProbeZeroCopyAndIdentity) {
    using TargetApi = filamat::MaterialBuilder::TargetApi;
    filamat::Package const pkg = buildSurfaceMaterial(
            "UirProbeMat", kRedFrag, TargetApi::OPENGL | TargetApi::VULKAN,
            /*emitLegacy=*/false);
    ASSERT_TRUE(pkg.isValid());

    AlignedPackage const aligned = AlignedPackage::from(pkg.getData(), pkg.getSize(), 0);

    // 2a. Language-less MaterialCache probe stays zero-copy and never triggers UIR parse.
    MaterialParser probeParser({}, aligned.data(), aligned.size, /*copyPayload=*/false);
    EXPECT_FALSE(probeParser.hasUniversalIr());
    EXPECT_EQ(probeParser.getShaderLanguage(), backend::ShaderLanguage::UNSPECIFIED);
    ASSERT_TRUE(probeParser.parseChunkContainer());
    EXPECT_FALSE(probeParser.hasUniversalIr());
    EXPECT_EQ(probeParser.getShaderLanguage(), backend::ShaderLanguage::UNSPECIFIED);

#if defined(FILAIR_ENABLE_GLSL)
    backend::ShaderLanguage const uirLang = backend::ShaderLanguage::ESSL3;
#elif defined(FILAIR_ENABLE_SPIRV)
    backend::ShaderLanguage const uirLang = backend::ShaderLanguage::SPIRV;
#endif

#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_SPIRV)
    // 2b. operator== and computeCrc32() remain intact before and after releaseOwnership().
    uint32_t const probeCrc = probeParser.computeCrc32();
    EXPECT_NE(probeCrc, 0u);

    MaterialParser parsedParser({ uirLang }, aligned.data(), aligned.size, /*copyPayload=*/true);
    EXPECT_EQ(parsedParser.computeCrc32(), probeCrc);
    EXPECT_TRUE(probeParser == parsedParser);

    ASSERT_EQ(parsedParser.parse(), MaterialParser::ParseResult::SUCCESS);
    EXPECT_TRUE(parsedParser.hasUniversalIr());
    EXPECT_TRUE(probeParser == parsedParser);
    // Double parse() on heap-owned UIR parser must remain idempotent with zero UAF.
    ASSERT_EQ(parsedParser.parse(), MaterialParser::ParseResult::SUCCESS);
    EXPECT_TRUE(probeParser == parsedParser);

    // Fresh parser calling computeCrc32() ONLY after parse() (after releaseOwnership()).
    MaterialParser freshParsed({ uirLang }, aligned.data(), aligned.size, /*copyPayload=*/true);
    ASSERT_EQ(freshParsed.parse(), MaterialParser::ParseResult::SUCCESS);
    EXPECT_TRUE(freshParsed.hasUniversalIr());
    EXPECT_EQ(freshParsed.computeCrc32(), probeCrc);
    EXPECT_TRUE(probeParser == freshParsed);

    // 2c. Direct zero-copy proof on misaligned probe via in-place mutation of MaterialName.
    AlignedPackage misaligned = AlignedPackage::from(pkg.getData(), pkg.getSize(), /*misalign=*/1);
    MaterialParser misalignedProbe({}, misaligned.data(), misaligned.size, /*copyPayload=*/false);
    ASSERT_TRUE(misalignedProbe.parseChunkContainer());

    utils::CString matName;
    ASSERT_TRUE(misalignedProbe.getName(&matName));
    EXPECT_STREQ(matName.c_str(), "UirProbeMat");
    EXPECT_TRUE(misalignedProbe == parsedParser);

    filaflat::ChunkContainer cc(misaligned.data(), misaligned.size);
    ASSERT_TRUE(cc.parse());
    filaflat::ChunkContainer::ChunkDesc nameDesc{};
    ASSERT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialName, &nameDesc));
    ASSERT_GT(nameDesc.size, 0u);
    size_t const nameOff = size_t(nameDesc.start - misaligned.data());
    ASSERT_EQ(misaligned.data()[nameOff], uint8_t('U'));
    misaligned.data()[nameOff] = uint8_t('Z');

    utils::CString mutatedName;
    ASSERT_TRUE(misalignedProbe.getName(&mutatedName));
    EXPECT_STREQ(mutatedName.c_str(), "ZirProbeMat");
    EXPECT_FALSE(misalignedProbe == parsedParser);
#endif
}

TEST_F(MaterialParserUirTest, UirFailClosedOnCorruptOrTruncatedChunkWithLegacyPresent) {
    using TargetApi = filamat::MaterialBuilder::TargetApi;
    filamat::Package const hybridPkg = buildSurfaceMaterial(
            "UirCorruptMat", kRedFrag,
            TargetApi::OPENGL | TargetApi::VULKAN | TargetApi::METAL,
            /*emitLegacy=*/true);
    ASSERT_TRUE(hybridPkg.isValid());

    AlignedPackage const aligned = AlignedPackage::from(
            hybridPkg.getData(), hybridPkg.getSize(), 0);
    {
        filaflat::ChunkContainer cc(aligned.data(), aligned.size);
        ASSERT_TRUE(cc.parse());
        ASSERT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialUir));
        ASSERT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialGlsl));
        ASSERT_TRUE(cc.hasChunk(filamat::ChunkType::DictionaryText));
        ASSERT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialSpirv));
        ASSERT_TRUE(cc.hasChunk(filamat::ChunkType::DictionarySpirv));
        ASSERT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialMetal));
    }

    // Sanity check: removing MAT_UIR proves legacy ESSL3 and SPIRV chunks are genuinely valid.
    {
        std::vector<uint8_t> const strippedBytes = rewritePackageReplacingUir(
                aligned.data(), aligned.size, nullptr, 0, /*keepUir=*/false);
        AlignedPackage const stripped = AlignedPackage::from(
                strippedBytes.data(), strippedBytes.size(), 0);
        for (backend::ShaderLanguage const lang : {
                backend::ShaderLanguage::ESSL3,
                backend::ShaderLanguage::SPIRV }) {
            MaterialParser parser({ lang }, stripped.data(), stripped.size, false);
            ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
            EXPECT_FALSE(parser.hasUniversalIr());
        }
    }

    size_t chunkOff = 0, chunkSize = 0, uirHdrOff = 0;
    ASSERT_TRUE(findUirHeaderOffset(aligned.data(), aligned.size,
            chunkOff, chunkSize, uirHdrOff));
    size_t const padBytes = uirHdrOff - chunkOff;

    auto const verifyFailClosed = [](const uint8_t* data, size_t const size) {
#if defined(FILAIR_ENABLE_GLSL)
        {
            MaterialParser parser({ backend::ShaderLanguage::ESSL3 }, data, size, false);
            EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_OTHER);
            EXPECT_FALSE(parser.hasUniversalIr());
        }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        {
            MaterialParser parser({ backend::ShaderLanguage::SPIRV }, data, size, false);
            EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_OTHER);
            EXPECT_FALSE(parser.hasUniversalIr());
        }
#endif
#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_SPIRV)
        {
            MaterialParser parser(
                    { backend::ShaderLanguage::ESSL3, backend::ShaderLanguage::SPIRV },
                    data, size, false);
            EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_OTHER);
            EXPECT_FALSE(parser.hasUniversalIr());
        }
#endif
        // Non-UIR language (MSL) never parses MAT_UIR and still succeeds via legacy MAT_METL.
        {
            MaterialParser parser({ backend::ShaderLanguage::MSL }, data, size, false);
            EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
            EXPECT_FALSE(parser.hasUniversalIr());
            EXPECT_EQ(parser.getShaderLanguage(), backend::ShaderLanguage::MSL);
        }
    };

    // 3a. Corrupt UirHeader::magic in-place.
    {
        AlignedPackage corrupt = AlignedPackage::from(
                aligned.data(), aligned.size, 0);
        corrupt.data()[uirHdrOff] ^= 0xFFu;
        verifyFailClosed(corrupt.data(), corrupt.size);
    }

    // 3b. Present 0-byte MAT_UIR chunk (catches getChunkRange vs hasChunk regression).
    {
        std::vector<uint8_t> const zeroUirBytes = rewritePackageReplacingUir(
                aligned.data(), aligned.size, nullptr, 0, /*keepUir=*/true);
        AlignedPackage const zeroUir = AlignedPackage::from(
                zeroUirBytes.data(), zeroUirBytes.size(), 0);
        verifyFailClosed(zeroUir.data(), zeroUir.size);
    }

    // 3c. Truncated MAT_UIR (< sizeof(UirHeader)).
    {
        size_t const truncLen = std::min<size_t>(chunkSize, 32u);
        std::vector<uint8_t> const truncBytes = rewritePackageReplacingUir(
                aligned.data(), aligned.size, aligned.data() + chunkOff, truncLen,
                /*keepUir=*/true);
        AlignedPackage const trunc = AlignedPackage::from(
                truncBytes.data(), truncBytes.size(), 0);
        verifyFailClosed(trunc.data(), trunc.size);
    }

    // 3d. Header-only MAT_UIR (valid magic/version, sections truncated).
    {
        size_t const headerOnlyLen = padBytes + sizeof(filair::UirHeader);
        ASSERT_LT(headerOnlyLen, chunkSize);
        std::vector<uint8_t> const truncBytes = rewritePackageReplacingUir(
                aligned.data(), aligned.size, aligned.data() + chunkOff, headerOnlyLen,
                /*keepUir=*/true);
        AlignedPackage const trunc = AlignedPackage::from(
                truncBytes.data(), truncBytes.size(), 0);
        verifyFailClosed(trunc.data(), trunc.size);
    }
}

TEST_F(MaterialParserUirTest, UirSupportedApiMaskAndUpperNibbleMslProfileBits) {
    using TargetApi = filamat::MaterialBuilder::TargetApi;

    // 4a. resolveDepth.mat-style UIR-only package targeting Vulkan only.
    {
        filamat::Package const vkOnlyPkg = buildSurfaceMaterial(
                "UirVkOnlyMat", kRedFrag, TargetApi::VULKAN, /*emitLegacy=*/false);
        ASSERT_TRUE(vkOnlyPkg.isValid());
        AlignedPackage const aligned = AlignedPackage::from(
                vkOnlyPkg.getData(), vkOnlyPkg.getSize(), 0);

        size_t chunkOff = 0, chunkSize = 0, uirHdrOff = 0;
        ASSERT_TRUE(findUirHeaderOffset(aligned.data(), aligned.size,
                chunkOff, chunkSize, uirHdrOff));
        auto const* hdr = reinterpret_cast<const filair::UirHeader*>(aligned.data() + uirHdrOff);
        EXPECT_EQ(hdr->supportedApiMask, filair::API_VULKAN);

        {
            MaterialParser glParser({ backend::ShaderLanguage::ESSL3 },
                    aligned.data(), aligned.size, false);
            EXPECT_EQ(glParser.parse(), MaterialParser::ParseResult::ERROR_MISSING_BACKEND);
            EXPECT_FALSE(glParser.hasUniversalIr());
        }
#if defined(FILAIR_ENABLE_SPIRV)
        {
            MaterialParser multiParser(
                    { backend::ShaderLanguage::ESSL3, backend::ShaderLanguage::SPIRV },
                    aligned.data(), aligned.size, false);
            ASSERT_EQ(multiParser.parse(), MaterialParser::ParseResult::SUCCESS);
            EXPECT_TRUE(multiParser.hasUniversalIr());
            EXPECT_EQ(multiParser.getShaderLanguage(), backend::ShaderLanguage::SPIRV);
            EXPECT_TRUE(multiParser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::VERTEX));
            EXPECT_TRUE(multiParser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::FRAGMENT));
            backend::Program::StageIrRef ir;
            EXPECT_TRUE(multiParser.getShaderIr(ir, backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::VERTEX));
            EXPECT_TRUE(bool(ir));
        }
#endif
    }

    // 4b. Hybrid MAT_UIR (API_VULKAN only) + legacy MAT_GLSL/DIC_TEXT.
    {
        filamat::Package const hybridPkg = buildSurfaceMaterial(
                "UirHybridMaskMat", kRedFrag, TargetApi::OPENGL | TargetApi::VULKAN,
                /*emitLegacy=*/true);
        ASSERT_TRUE(hybridPkg.isValid());
        AlignedPackage patched = AlignedPackage::from(
                hybridPkg.getData(), hybridPkg.getSize(), 0);

        size_t chunkOff = 0, chunkSize = 0, uirHdrOff = 0;
        ASSERT_TRUE(findUirHeaderOffset(patched.data(), patched.size,
                chunkOff, chunkSize, uirHdrOff));
        auto* hdr = reinterpret_cast<filair::UirHeader*>(patched.data() + uirHdrOff);
        hdr->supportedApiMask = filair::API_VULKAN;
        auto* entries = reinterpret_cast<filair::EntryRecord*>(
                patched.data() + uirHdrOff + hdr->sections[filair::SEC_ENTRIES].byteOffset);
        for (uint32_t i = 0; i < hdr->entryCount; ++i) {
            entries[i].supportedApiMask = uint8_t(filair::API_VULKAN);
        }

        {
            MaterialParser glParser({ backend::ShaderLanguage::ESSL3 },
                    patched.data(), patched.size, false);
            ASSERT_EQ(glParser.parse(), MaterialParser::ParseResult::SUCCESS);
            EXPECT_FALSE(glParser.hasUniversalIr());
            EXPECT_EQ(glParser.getShaderLanguage(), backend::ShaderLanguage::ESSL3);
            filaflat::ShaderContent blob;
            ASSERT_TRUE(glParser.getShader(blob, backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::VERTEX));
            EXPECT_FALSE(blob.empty());
        }
        {
            MaterialParser multiParser(
                    { backend::ShaderLanguage::ESSL3, backend::ShaderLanguage::SPIRV },
                    patched.data(), patched.size, false);
            ASSERT_EQ(multiParser.parse(), MaterialParser::ParseResult::SUCCESS);
            EXPECT_FALSE(multiParser.hasUniversalIr());
            EXPECT_EQ(multiParser.getShaderLanguage(), backend::ShaderLanguage::ESSL3);
        }
#if defined(FILAIR_ENABLE_SPIRV)
        {
            MaterialParser vkParser({ backend::ShaderLanguage::SPIRV },
                    patched.data(), patched.size, false);
            ASSERT_EQ(vkParser.parse(), MaterialParser::ParseResult::SUCCESS);
            EXPECT_TRUE(vkParser.hasUniversalIr());
            EXPECT_EQ(vkParser.getShaderLanguage(), backend::ShaderLanguage::SPIRV);
        }
#endif
    }

    // 4c. Per-entry supportedApiMask upper-nibble MSL profile bits (bits 4..7).
    {
        filamat::Package const uirPkg = buildSurfaceMaterial(
                "UirUpperNibbleMat", kRedFrag, TargetApi::OPENGL | TargetApi::VULKAN,
                /*emitLegacy=*/false);
        ASSERT_TRUE(uirPkg.isValid());
        AlignedPackage patched = AlignedPackage::from(
                uirPkg.getData(), uirPkg.getSize(), 0);

        size_t chunkOff = 0, chunkSize = 0, uirHdrOff = 0;
        ASSERT_TRUE(findUirHeaderOffset(patched.data(), patched.size,
                chunkOff, chunkSize, uirHdrOff));
        auto* hdr = reinterpret_cast<filair::UirHeader*>(patched.data() + uirHdrOff);
        auto* entries = reinterpret_cast<filair::EntryRecord*>(
                patched.data() + uirHdrOff + hdr->sections[filair::SEC_ENTRIES].byteOffset);

        bool patchedVs = false;
        bool patchedFs = false;
        for (uint32_t i = 0; i < hdr->entryCount; ++i) {
            if (entries[i].shaderModel == uint8_t(backend::ShaderModel::MOBILE) &&
                    entries[i].variant == 0u) {
                if (entries[i].stage == uint8_t(backend::ShaderStage::VERTEX)) {
                    entries[i].supportedApiMask = uint8_t((3u << 4u) | filair::API_VULKAN);
                    patchedVs = true;
                } else if (entries[i].stage == uint8_t(backend::ShaderStage::FRAGMENT)) {
                    entries[i].supportedApiMask = uint8_t((7u << 4u) | filair::API_OPENGL);
                    patchedFs = true;
                }
            }
        }
        ASSERT_TRUE(patchedVs);
        ASSERT_TRUE(patchedFs);

#if defined(FILAIR_ENABLE_SPIRV)
        {
            MaterialParser vkParser({ backend::ShaderLanguage::SPIRV },
                    patched.data(), patched.size, false);
            ASSERT_EQ(vkParser.parse(), MaterialParser::ParseResult::SUCCESS);
            EXPECT_TRUE(vkParser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::VERTEX));
            EXPECT_FALSE(vkParser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::FRAGMENT));

            backend::Program::StageIrRef ir;
            ASSERT_TRUE(vkParser.getShaderIr(ir, backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::VERTEX));
            ASSERT_TRUE(bool(ir));
            // Failed lookup must clear pre-populated outIr.
            EXPECT_FALSE(vkParser.getShaderIr(ir, backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::FRAGMENT));
            EXPECT_FALSE(bool(ir));
            EXPECT_EQ(ir.entryIndex, 0u);
            EXPECT_EQ(ir.contentHash64, 0u);
        }
#endif
#if defined(FILAIR_ENABLE_GLSL)
        {
            MaterialParser glParser({ backend::ShaderLanguage::ESSL3 },
                    patched.data(), patched.size, false);
            ASSERT_EQ(glParser.parse(), MaterialParser::ParseResult::SUCCESS);
            EXPECT_FALSE(glParser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::VERTEX));
            EXPECT_TRUE(glParser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::FRAGMENT));

            backend::Program::StageIrRef ir;
            EXPECT_FALSE(glParser.getShaderIr(ir, backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::VERTEX));
            EXPECT_FALSE(bool(ir));
            ASSERT_TRUE(glParser.getShaderIr(ir, backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::FRAGMENT));
            EXPECT_TRUE(bool(ir));
        }
#endif
    }
}

TEST_F(MaterialParserUirTest, UirContentHashNonCollisionAndAlignmentPaddingInvariance) {
    using TargetApi = filamat::MaterialBuilder::TargetApi;
    filamat::Package const pkgA = buildSurfaceMaterial(
            "SameName", kRedFrag, TargetApi::OPENGL | TargetApi::VULKAN,
            /*emitLegacy=*/false);
    filamat::Package const pkgB = buildSurfaceMaterial(
            "SameName", kGreenFrag, TargetApi::OPENGL | TargetApi::VULKAN,
            /*emitLegacy=*/false);
    ASSERT_TRUE(pkgA.isValid());
    ASSERT_TRUE(pkgB.isValid());

    AlignedPackage const alignedA = AlignedPackage::from(pkgA.getData(), pkgA.getSize(), 0);
    AlignedPackage const alignedB = AlignedPackage::from(pkgB.getData(), pkgB.getSize(), 0);

    std::vector<backend::ShaderLanguage> uirLangs;
#if defined(FILAIR_ENABLE_GLSL)
    uirLangs.push_back(backend::ShaderLanguage::ESSL3);
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    uirLangs.push_back(backend::ShaderLanguage::SPIRV);
#endif

    // 5a. Distinct-material Q1 hash non-collision & determinism.
    uint64_t expectedHashA_vs = 0;
    for (backend::ShaderLanguage const lang : uirLangs) {
        MaterialParser parserA({ lang }, alignedA.data(), alignedA.size, false);
        MaterialParser parserA2({ lang }, alignedA.data(), alignedA.size, true);
        MaterialParser parserB({ lang }, alignedB.data(), alignedB.size, false);
        ASSERT_EQ(parserA.parse(), MaterialParser::ParseResult::SUCCESS);
        ASSERT_EQ(parserA2.parse(), MaterialParser::ParseResult::SUCCESS);
        ASSERT_EQ(parserB.parse(), MaterialParser::ParseResult::SUCCESS);

        backend::Program::StageIrRef irA_vs, irA_fs, irA2_fs, irB_fs;
        ASSERT_TRUE(parserA.getShaderIr(irA_vs, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));
        ASSERT_TRUE(parserA.getShaderIr(irA_fs, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::FRAGMENT));
        ASSERT_TRUE(parserA2.getShaderIr(irA2_fs, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::FRAGMENT));
        ASSERT_TRUE(parserB.getShaderIr(irB_fs, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::FRAGMENT));

        filair::EntryRecord const& entryA = irA_fs.package->entry(irA_fs.entryIndex);
        filair::EntryRecord const& entryB = irB_fs.package->entry(irB_fs.entryIndex);
        EXPECT_EQ(irA_fs.entryIndex, irB_fs.entryIndex);
        EXPECT_EQ(irA_fs.package->func(entryA.rootFuncId).rootBlockId,
                irB_fs.package->func(entryB.rootFuncId).rootBlockId);

        EXPECT_NE(irA_fs.contentHash64, 0u);
        EXPECT_NE(irB_fs.contentHash64, 0u);
        EXPECT_NE(irA_fs.contentHash64, irB_fs.contentHash64);
        EXPECT_NE(irA_vs.contentHash64, irA_fs.contentHash64);
        EXPECT_EQ(irA_fs.contentHash64, irA2_fs.contentHash64);
        expectedHashA_vs = irA_vs.contentHash64;
    }

    // 5b. EIFF alignment padding invariance across pad = 0..7 bytes.
    if (!uirLangs.empty()) {
        size_t chunkOff = 0, chunkSize = 0, uirHdrOff = 0;
        ASSERT_TRUE(findUirHeaderOffset(alignedA.data(), alignedA.size,
                chunkOff, chunkSize, uirHdrOff));
        size_t const canonicalSize = (chunkOff + chunkSize) - uirHdrOff;
        const uint8_t* const canonicalPtr = alignedA.data() + uirHdrOff;

        backend::ShaderLanguage const lang = uirLangs.front();
        for (size_t pad = 0; pad < 8u; ++pad) {
            // Chunk 0 (MaterialName): 12B header + dummyLen bytes.
            // Chunk 1 (MaterialUir): 12B header -> payload starts at offset (24 + dummyLen).
            // With dummyLen = ((8 - pad) % 8) + 8, (payloadOff + pad) % 8 == 0.
            size_t const dummyLen = ((8u - pad) % 8u) + 8u;
            std::vector<uint8_t> dummyName(dummyLen, uint8_t('a'));
            dummyName.back() = 0u;

            std::vector<uint8_t> uirPayload(pad + canonicalSize, 0u);
            std::memcpy(uirPayload.data() + pad, canonicalPtr, canonicalSize);

            std::vector<uint8_t> synthBytes;
            appendEiffChunk(synthBytes, filamat::ChunkType::MaterialName,
                    dummyName.data(), dummyName.size());
            appendEiffChunk(synthBytes, filamat::ChunkType::MaterialUir,
                    uirPayload.data(), uirPayload.size());

            AlignedPackage const synth = AlignedPackage::from(
                    synthBytes.data(), synthBytes.size(), 0);
            ASSERT_EQ(reinterpret_cast<uintptr_t>(synth.data()) % 8u, 0u);

            filaflat::ChunkContainer cc(synth.data(), synth.size);
            ASSERT_TRUE(cc.parse());
            filaflat::ChunkContainer::ChunkDesc uirDesc{};
            ASSERT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialUir, &uirDesc));

            MaterialParser parser({ lang }, synth.data(), synth.size, /*copyPayload=*/false);
            ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
            backend::Program::StageIrRef ir;
            ASSERT_TRUE(parser.getShaderIr(ir, backend::ShaderModel::MOBILE, Variant(0),
                    backend::ShaderStage::VERTEX));
            ASSERT_TRUE(bool(ir));
            auto const* hdrBytes = reinterpret_cast<const uint8_t*>(ir.package->header());
            EXPECT_EQ(size_t(hdrBytes - uirDesc.start), pad);
            EXPECT_EQ(ir.contentHash64, expectedHashA_vs);
        }
    }
}

TEST_F(MaterialParserUirTest, UirStageIrRefOutlivesMaterialParserAndProgramMutualExclusion) {
    using TargetApi = filamat::MaterialBuilder::TargetApi;
    filamat::Package const pkg = buildSurfaceMaterial(
            "UirLifetimeMat", kRedFrag, TargetApi::OPENGL | TargetApi::VULKAN,
            /*emitLegacy=*/false);
    ASSERT_TRUE(pkg.isValid());

    backend::Program::StageIrRef glslVsIr;
    backend::Program::StageIrRef glslFsIr;
    backend::Program::StageIrRef spirvVsIr;
    backend::Program::StageIrRef spirvFsIr;
    backend::Program heldProgram;

    // 6a & 6b. Extract StageIrRefs from heap-copied parsers, exercise Program mutual exclusion,
    // then poison & destroy both source buffers and MaterialParser instances.
    {
        std::vector<uint8_t> tmp(pkg.getSize());
        std::memcpy(tmp.data(), pkg.getData(), pkg.getSize());

#if defined(FILAIR_ENABLE_GLSL)
        auto glParser = std::make_unique<MaterialParser>(
                utils::FixedCapacityVector<backend::ShaderLanguage>{
                        backend::ShaderLanguage::ESSL3 },
                tmp.data(), tmp.size(), /*copyPayload=*/true);
#endif
#if defined(FILAIR_ENABLE_SPIRV)
        auto vkParser = std::make_unique<MaterialParser>(
                utils::FixedCapacityVector<backend::ShaderLanguage>{
                        backend::ShaderLanguage::SPIRV },
                tmp.data(), tmp.size(), /*copyPayload=*/true);
#endif

        // Poison and destroy source vector before calling parse().
        std::memset(tmp.data(), 0xCC, tmp.size());
        tmp.clear();
        tmp.shrink_to_fit();

#if defined(FILAIR_ENABLE_GLSL)
        ASSERT_EQ(glParser->parse(), MaterialParser::ParseResult::SUCCESS);
        ASSERT_TRUE(glParser->getShaderIr(glslVsIr, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));
        ASSERT_TRUE(glParser->getShaderIr(glslFsIr, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::FRAGMENT));
        ASSERT_TRUE(bool(glslVsIr));
        ASSERT_TRUE(bool(glslFsIr));
        glParser.reset();
#endif

#if defined(FILAIR_ENABLE_SPIRV)
        ASSERT_EQ(vkParser->parse(), MaterialParser::ParseResult::SUCCESS);
        ASSERT_TRUE(vkParser->getShaderIr(spirvVsIr, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));
        ASSERT_TRUE(vkParser->getShaderIr(spirvFsIr, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::FRAGMENT));
        ASSERT_TRUE(bool(spirvVsIr));
        ASSERT_TRUE(bool(spirvFsIr));
        vkParser.reset();
#endif

#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_SPIRV)
        // 6a. Program::shader() (both overloads) <-> Program::shaderIr() mutual exclusion.
        {
#if defined(FILAIR_ENABLE_GLSL)
            backend::Program::StageIrRef const& primaryVsIr = glslVsIr;
            backend::Program::StageIrRef const& primaryFsIr = glslFsIr;
#else
            backend::Program::StageIrRef const& primaryVsIr = spirvVsIr;
            backend::Program::StageIrRef const& primaryFsIr = spirvFsIr;
#endif
            backend::Program p;
            EXPECT_FALSE(p.hasShaderIr());

            p.shaderIr(backend::ShaderStage::VERTEX, backend::Program::StageIrRef(primaryVsIr))
             .shaderIr(backend::ShaderStage::FRAGMENT, backend::Program::StageIrRef(primaryFsIr));
            EXPECT_TRUE(p.hasShaderIr());
            EXPECT_TRUE(bool(p.getShadersIr()[size_t(backend::ShaderStage::VERTEX)]));
            EXPECT_TRUE(bool(p.getShadersIr()[size_t(backend::ShaderStage::FRAGMENT)]));
            EXPECT_TRUE(p.getShadersSource()[size_t(backend::ShaderStage::VERTEX)].empty());
            EXPECT_TRUE(p.getShadersSource()[size_t(backend::ShaderStage::FRAGMENT)].empty());

            // Overload 1: shader(stage, data, size) clears VERTEX IR only.
            static constexpr char kDummyGlsl[] = "void main() {}";
            p.shader(backend::ShaderStage::VERTEX, kDummyGlsl, sizeof(kDummyGlsl));
            EXPECT_FALSE(bool(p.getShadersIr()[size_t(backend::ShaderStage::VERTEX)]));
            EXPECT_EQ(p.getShadersIr()[size_t(backend::ShaderStage::VERTEX)].entryIndex, 0u);
            EXPECT_EQ(p.getShadersIr()[size_t(backend::ShaderStage::VERTEX)].contentHash64, 0u);
            EXPECT_FALSE(p.getShadersSource()[size_t(backend::ShaderStage::VERTEX)].empty());
            EXPECT_TRUE(p.hasShaderIr());

            // Overload 2: shader(stage, ShaderBlob&&) clears FRAGMENT IR.
            backend::Program::ShaderBlob fragBlob(4);
            std::memset(fragBlob.data(), 0x41, fragBlob.size());
            p.shader(backend::ShaderStage::FRAGMENT, std::move(fragBlob));
            EXPECT_FALSE(bool(p.getShadersIr()[size_t(backend::ShaderStage::FRAGMENT)]));
            EXPECT_FALSE(p.getShadersSource()[size_t(backend::ShaderStage::FRAGMENT)].empty());
            EXPECT_FALSE(p.hasShaderIr());

            // Reverse direction: shaderIr() frees prior ShaderBlob capacity and restores IR.
            p.shaderIr(backend::ShaderStage::VERTEX, backend::Program::StageIrRef(primaryVsIr));
            EXPECT_TRUE(bool(p.getShadersIr()[size_t(backend::ShaderStage::VERTEX)]));
            EXPECT_TRUE(p.getShadersSource()[size_t(backend::ShaderStage::VERTEX)].empty());
            EXPECT_EQ(p.getShadersSource()[size_t(backend::ShaderStage::VERTEX)].capacity(), 0u);
            EXPECT_TRUE(p.hasShaderIr());

            // Null-package StageIrRef canonicalizes fields to zero and releases prior ShaderBlob.
            backend::Program::StageIrRef staleNull{ nullptr, 42u, 99u };
            p.shaderIr(backend::ShaderStage::FRAGMENT, std::move(staleNull));
            auto const& fragIr = p.getShadersIr()[size_t(backend::ShaderStage::FRAGMENT)];
            EXPECT_FALSE(bool(fragIr));
            EXPECT_EQ(fragIr.entryIndex, 0u);
            EXPECT_EQ(fragIr.contentHash64, 0u);
            EXPECT_TRUE(p.getShadersSource()[size_t(backend::ShaderStage::FRAGMENT)].empty());
            EXPECT_EQ(p.getShadersSource()[size_t(backend::ShaderStage::FRAGMENT)].capacity(), 0u);

            // ShaderStage::COMPUTE mutual exclusion, nullptr/0-size, and empty ShaderBlob.
            p.shaderIr(backend::ShaderStage::COMPUTE, backend::Program::StageIrRef(primaryVsIr));
            EXPECT_TRUE(bool(p.getShadersIr()[size_t(backend::ShaderStage::COMPUTE)]));
            p.shader(backend::ShaderStage::COMPUTE, nullptr, 0);
            EXPECT_FALSE(bool(p.getShadersIr()[size_t(backend::ShaderStage::COMPUTE)]));
            EXPECT_TRUE(p.getShadersSource()[size_t(backend::ShaderStage::COMPUTE)].empty());

            p.shaderIr(backend::ShaderStage::COMPUTE, backend::Program::StageIrRef(primaryVsIr));
            p.shader(backend::ShaderStage::COMPUTE, backend::Program::ShaderBlob{});
            EXPECT_FALSE(bool(p.getShadersIr()[size_t(backend::ShaderStage::COMPUTE)]));
            EXPECT_TRUE(p.getShadersSource()[size_t(backend::ShaderStage::COMPUTE)].empty());

            // Move constructor preserves StageIrRef ownership and pointer identity.
            auto const* expectedPkgPtr = primaryVsIr.package.get();
            backend::Program moved(std::move(p));
            EXPECT_TRUE(moved.hasShaderIr());
            EXPECT_EQ(moved.getShadersIr()[size_t(backend::ShaderStage::VERTEX)].package.get(),
                    expectedPkgPtr);

            heldProgram = std::move(moved);
        }
#endif
    }

    // Both source vector and MaterialParser instances are now destroyed.
#if defined(FILAIR_ENABLE_GLSL)
    {
        filair::RehydrateOptions opts{};
        filair::TextBuffer vsGlsl;
        filair::TextBuffer fsGlsl;
        ASSERT_TRUE(filair::rehydrateGlsl(*glslVsIr.package, glslVsIr.entryIndex, opts, vsGlsl));
        ASSERT_TRUE(filair::rehydrateGlsl(*glslFsIr.package, glslFsIr.entryIndex, opts, fsGlsl));
        EXPECT_FALSE(vsGlsl.empty());
        EXPECT_FALSE(fsGlsl.empty());

        // Drop standalone StageIrRefs so ONLY heldProgram retains the final shared_ptr ref.
        glslVsIr = {};
        glslFsIr = {};
        auto const& heldVs = heldProgram.getShadersIr()[size_t(backend::ShaderStage::VERTEX)];
        ASSERT_TRUE(bool(heldVs));
        filair::TextBuffer vsGlslFromProgram;
        ASSERT_TRUE(filair::rehydrateGlsl(
                *heldVs.package, heldVs.entryIndex, opts, vsGlslFromProgram));
        EXPECT_EQ(vsGlslFromProgram.size(), vsGlsl.size());
        EXPECT_EQ(std::memcmp(vsGlslFromProgram.data(), vsGlsl.data(), vsGlsl.size()), 0);
    }
#endif

#if defined(FILAIR_ENABLE_SPIRV)
    {
        filair::RehydrateOptions opts{};
        std::vector<uint32_t> vsSpirv;
        std::vector<uint32_t> fsSpirv;
        ASSERT_TRUE(filair::rehydrateSpirv(
                *spirvVsIr.package, spirvVsIr.entryIndex, opts, vsSpirv));
        ASSERT_TRUE(filair::rehydrateSpirv(
                *spirvFsIr.package, spirvFsIr.entryIndex, opts, fsSpirv));
        ASSERT_FALSE(vsSpirv.empty());
        ASSERT_FALSE(fsSpirv.empty());
        EXPECT_EQ(vsSpirv[0], 0x07230203u);
        EXPECT_EQ(fsSpirv[0], 0x07230203u);

#if !defined(FILAIR_ENABLE_GLSL)
        // Drop standalone StageIrRefs so ONLY heldProgram retains the final shared_ptr ref.
        spirvVsIr = {};
        spirvFsIr = {};
        auto const& heldVs = heldProgram.getShadersIr()[size_t(backend::ShaderStage::VERTEX)];
        ASSERT_TRUE(bool(heldVs));
        std::vector<uint32_t> vsSpirvFromProgram;
        ASSERT_TRUE(filair::rehydrateSpirv(
                *heldVs.package, heldVs.entryIndex, opts, vsSpirvFromProgram));
        EXPECT_EQ(vsSpirvFromProgram, vsSpirv);
#endif
    }
#endif
}

TEST(MaterialParser, EmptyAndNullBufferEqualityAndCrc32) {
    static constexpr uint8_t kValidBytes[24] = {
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
        0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10,
        0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
    };

    // Bug #1 regression: operator== must never pass nullptr (or 0 size) to memcmp.
    MaterialParser nullZeroA({ backend::ShaderLanguage::ESSL3 }, nullptr, 0, false);
    MaterialParser nullZeroB({ backend::ShaderLanguage::ESSL3 }, nullptr, 0, false);
    MaterialParser nullZeroCopied({ backend::ShaderLanguage::ESSL3 }, nullptr, 0, true);
    MaterialParser validZero({ backend::ShaderLanguage::ESSL3 }, kValidBytes, 0, false);
    MaterialParser nonEmpty({ backend::ShaderLanguage::ESSL3 }, kValidBytes, 16, false);
    MaterialParser nullNonZeroA({ backend::ShaderLanguage::ESSL3 }, nullptr, 16, false);
    MaterialParser nullNonZeroB({ backend::ShaderLanguage::ESSL3 }, nullptr, 16, false);

    EXPECT_TRUE(nullZeroA == nullZeroB);
    EXPECT_TRUE(nullZeroA == validZero);
    EXPECT_TRUE(validZero == nullZeroA);
    EXPECT_TRUE(nullZeroA == nullZeroCopied);
    EXPECT_FALSE(nullZeroA == nonEmpty);
    EXPECT_FALSE(nullNonZeroA == nonEmpty);
    EXPECT_FALSE(nonEmpty == nullNonZeroA);
    EXPECT_TRUE(nullNonZeroA == nullNonZeroB);

    // Bug #3 regression: computeCrc32() must return 0u cleanly for nullptr or size <= 16.
    EXPECT_EQ(nullZeroA.computeCrc32(), 0u);
    EXPECT_EQ(nullZeroCopied.computeCrc32(), 0u);
    EXPECT_EQ(validZero.computeCrc32(), 0u);
    EXPECT_EQ(nullNonZeroA.computeCrc32(), 0u);

    {
        MaterialParser oneByte({ backend::ShaderLanguage::ESSL3 }, kValidBytes, 1, false);
        EXPECT_EQ(oneByte.computeCrc32(), 0u);
    }
    {
        // Valid 12-byte EIFF chunk header (0-byte payload): parseChunkContainer() succeeds.
        std::vector<uint8_t> twelveBytes;
        appendEiffChunk(twelveBytes, filamat::ChunkType::MaterialName, nullptr, 0);
        ASSERT_EQ(twelveBytes.size(), 12u);
        MaterialParser p12({ backend::ShaderLanguage::ESSL3 },
                twelveBytes.data(), twelveBytes.size(), false);
        EXPECT_TRUE(p12.parseChunkContainer());
        EXPECT_EQ(p12.computeCrc32(), 0u);
    }
    {
        // Valid 16-byte EIFF chunk (size == crc32ChunkSize): parseChunkContainer() succeeds.
        std::vector<uint8_t> const sixteenBytes = makeBlendFunctionPackage(0x0A070601);
        ASSERT_EQ(sixteenBytes.size(), 16u);
        MaterialParser p16({ backend::ShaderLanguage::ESSL3 },
                sixteenBytes.data(), sixteenBytes.size(), false);
        EXPECT_TRUE(p16.parseChunkContainer());
        EXPECT_EQ(p16.computeCrc32(), 0u);
    }
    {
        // 17-byte buffer (size > crc32ChunkSize) computes a real deterministic CRC32.
        MaterialParser p17({ backend::ShaderLanguage::ESSL3 }, kValidBytes, 17, false);
        uint32_t const crcFirst = p17.computeCrc32();
        EXPECT_NE(crcFirst, 0u);
        EXPECT_EQ(p17.computeCrc32(), crcFirst);
    }
}

TEST_F(MaterialParserUirTest, LegacyRepeatedParseIdempotencyAndFailedRetry) {
    using TargetApi = filamat::MaterialBuilder::TargetApi;
    filamat::Package const hybridPkg = buildSurfaceMaterial(
            "LegacyRetryMat", kRedFrag,
            TargetApi::OPENGL | TargetApi::VULKAN | TargetApi::METAL,
            /*emitLegacy=*/true);
    ASSERT_TRUE(hybridPkg.isValid());

    std::vector<uint8_t> const legacyBytes = rewritePackageReplacingUir(
            static_cast<const uint8_t*>(hybridPkg.getData()), hybridPkg.getSize(),
            nullptr, 0, /*keepUir=*/false);
    AlignedPackage const legacyAligned = AlignedPackage::from(
            legacyBytes.data(), legacyBytes.size(), 0);

    // 1. Repeated parse() on valid legacy-only ESSL3, SPIRV, and MSL parsers must be idempotent.
    for (backend::ShaderLanguage const lang : {
            backend::ShaderLanguage::ESSL3,
            backend::ShaderLanguage::SPIRV,
            backend::ShaderLanguage::MSL }) {
        MaterialParser parser({ lang }, legacyAligned.data(), legacyAligned.size, false);
        ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
        EXPECT_FALSE(parser.hasUniversalIr());
        EXPECT_EQ(parser.getShaderLanguage(), lang);

        filaflat::ShaderContent shader1;
        ASSERT_TRUE(parser.getShader(shader1, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));
        EXPECT_FALSE(shader1.empty());

        ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
        EXPECT_EQ(parser.getShaderLanguage(), lang);

        filaflat::ShaderContent shader2;
        ASSERT_TRUE(parser.getShader(shader2, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));
        EXPECT_FALSE(shader2.empty());
        EXPECT_EQ(shader1, shader2);
    }

    // 2. Repeated parse() on valid DIC_TEXT + short corrupt MAT_GLSL must return ERROR_OTHER
    //    both times without PreconditionPanic or false SUCCESS.
    {
        static constexpr uint8_t kCorruptMatGlsl[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
        std::vector<uint8_t> const corruptBytes = rewritePackageReplacingChunk(
                legacyAligned.data(), legacyAligned.size, filamat::ChunkType::MaterialGlsl,
                kCorruptMatGlsl, sizeof(kCorruptMatGlsl), /*keepTarget=*/true);
        AlignedPackage const corrupt = AlignedPackage::from(
                corruptBytes.data(), corruptBytes.size(), 0);

        MaterialParser parser({ backend::ShaderLanguage::ESSL3 },
                corrupt.data(), corrupt.size, false);
        EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_OTHER);
        EXPECT_EQ(parser.getShaderLanguage(), backend::ShaderLanguage::UNSPECIFIED);
        EXPECT_FALSE(parser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));

        EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_OTHER);
        EXPECT_EQ(parser.getShaderLanguage(), backend::ShaderLanguage::UNSPECIFIED);
        EXPECT_FALSE(parser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));
    }

    // 3. Valid DIC_TEXT + partially valid MAT_GLSL (truncated mid-entry table after entry 0)
    //    must reset mMaterialChunk and mBlobDictionary so no partial state leaks and retry fails.
    {
        filaflat::ChunkContainer cc(legacyAligned.data(), legacyAligned.size);
        ASSERT_TRUE(cc.parse());
        filaflat::ChunkContainer::ChunkDesc matDesc{};
        ASSERT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialGlsl, &matDesc));
        // 8B string counts + 8B numShaders + 7B entry 0 + 3B truncated entry 1 = 26B.
        ASSERT_GT(matDesc.size, 26u);

        std::vector<uint8_t> const partialBytes = rewritePackageReplacingChunk(
                legacyAligned.data(), legacyAligned.size, filamat::ChunkType::MaterialGlsl,
                matDesc.start, 26u, /*keepTarget=*/true);
        AlignedPackage const partial = AlignedPackage::from(
                partialBytes.data(), partialBytes.size(), 0);

        MaterialParser parser({ backend::ShaderLanguage::ESSL3 },
                partial.data(), partial.size, false);
        EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_OTHER);
        EXPECT_EQ(parser.getShaderLanguage(), backend::ShaderLanguage::UNSPECIFIED);
        EXPECT_FALSE(parser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));
        EXPECT_FALSE(parser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::FRAGMENT));
        EXPECT_TRUE(parser.getMaterialChunk().getOffsets().empty());

        EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_OTHER);
        EXPECT_EQ(parser.getShaderLanguage(), backend::ShaderLanguage::UNSPECIFIED);
        EXPECT_TRUE(parser.getMaterialChunk().getOffsets().empty());
    }

    // 4. Valid MAT_GLSL + truncated DIC_TEXT (partially populates mBlobDictionary before failing)
    //    must cleanly return ERROR_OTHER on repeated parse() without PreconditionPanic.
    {
        static constexpr uint8_t kTruncDictText[] = {
            10, 0, 0, 0, // stringCount = 10
            'a', '\0', 'b', '\0', 'c' // truncated before 3rd NUL
        };
        std::vector<uint8_t> const badDictBytes = rewritePackageReplacingChunk(
                legacyAligned.data(), legacyAligned.size, filamat::ChunkType::DictionaryText,
                kTruncDictText, sizeof(kTruncDictText), /*keepTarget=*/true);
        AlignedPackage const badDict = AlignedPackage::from(
                badDictBytes.data(), badDictBytes.size(), 0);

        MaterialParser parser({ backend::ShaderLanguage::ESSL3 },
                badDict.data(), badDict.size, false);
        EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_OTHER);
        EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_OTHER);
        EXPECT_EQ(parser.getShaderLanguage(), backend::ShaderLanguage::UNSPECIFIED);
    }

    // 5. After a failed legacy parse() on a mutable non-owned buffer, fixing MAT_GLSL in-place
    //    allows a clean subsequent retry to succeed.
    {
        AlignedPackage mutablePkg = AlignedPackage::from(
                legacyBytes.data(), legacyBytes.size(), 0);
        filaflat::ChunkContainer cc(mutablePkg.data(), mutablePkg.size);
        ASSERT_TRUE(cc.parse());
        filaflat::ChunkContainer::ChunkDesc matDesc{};
        ASSERT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialGlsl, &matDesc));
        ASSERT_GE(matDesc.size, 16u);
        size_t const numShadersOff = size_t(matDesc.start - mutablePkg.data()) + 8u;

        // Zero numShaders (bytes 8..15 of MAT_GLSL) so MaterialChunk::initialize() fails after
        // setting mBase.
        uint8_t savedNumShaders[8];
        std::memcpy(savedNumShaders, mutablePkg.data() + numShadersOff, sizeof(savedNumShaders));
        std::memset(mutablePkg.data() + numShadersOff, 0, sizeof(savedNumShaders));

        MaterialParser parser({ backend::ShaderLanguage::ESSL3 },
                mutablePkg.data(), mutablePkg.size, /*copyPayload=*/false);
        EXPECT_EQ(parser.parse(), MaterialParser::ParseResult::ERROR_OTHER);
        EXPECT_EQ(parser.getShaderLanguage(), backend::ShaderLanguage::UNSPECIFIED);
        EXPECT_FALSE(parser.hasShader(backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));

        // Restore valid numShaders and retry parse().
        std::memcpy(mutablePkg.data() + numShadersOff, savedNumShaders, sizeof(savedNumShaders));
        ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
        EXPECT_EQ(parser.getShaderLanguage(), backend::ShaderLanguage::ESSL3);

        filaflat::ShaderContent shader;
        ASSERT_TRUE(parser.getShader(shader, backend::ShaderModel::MOBILE, Variant(0),
                backend::ShaderStage::VERTEX));
        EXPECT_FALSE(shader.empty());
    }
}
#endif // FILAMENT_SUPPORTS_UNIVERSAL_IR

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
