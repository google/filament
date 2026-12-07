/*
 * Copyright (C) 2017 The Android Open Source Project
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


#include "MaterialParser.h"

#include <private/filament/BufferInterfaceBlock.h>
#include <private/filament/ConstantInfo.h>
#include <private/filament/EngineEnums.h>
#include <private/filament/PushConstantInfo.h>
#include <private/filament/SamplerInterfaceBlock.h>
#include <private/filament/SubpassInfo.h>
#include <private/filament/Variant.h>

#include <filament/MaterialChunkType.h>

#include <filaflat/ChunkContainer.h>
#include <filaflat/DictionaryReader.h>
#include <filaflat/MaterialChunk.h>
#include <filaflat/Unflattener.h>

#include <backend/DriverEnums.h>
#include <backend/Program.h>

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#include <filair/Format.h>
#endif
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#include <filair/Reader.h>
#endif

#include <utils/bitset.h>
#include <utils/compiler.h>
#include <utils/CString.h>
#include <utils/debug.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Hash.h>

#include <zstd.h>

#include <array>
#include <atomic>
#include <limits>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

using namespace utils;
using namespace filament::backend;
using namespace filaflat;
using namespace filamat;

namespace filament {

constexpr std::pair<ChunkType, ChunkType> shaderLanguageToTags(ShaderLanguage const language) {
    switch (language) {
        case ShaderLanguage::ESSL3:
            return { MaterialGlsl, DictionaryText };
        case ShaderLanguage::ESSL1:
            return { MaterialEssl1, DictionaryText };
        case ShaderLanguage::MSL:
            return { MaterialMetal, DictionaryText };
        case ShaderLanguage::WGSL:
            return { MaterialWgsl, DictionaryText };
        case ShaderLanguage::SPIRV:
            return { MaterialSpirv, DictionarySpirv };
        case ShaderLanguage::METAL_LIBRARY:
            return { MaterialMetalLibrary, DictionaryMetalLibrary };
        case ShaderLanguage::UNSPECIFIED:
            return {};
    }
}

// ------------------------------------------------------------------------------------------------

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
static_assert(uint8_t(ShaderModel::MOBILE) == 1u,
        "ShaderModel::MOBILE must match filair::EntryRecord::shaderModel");
static_assert(uint8_t(ShaderModel::DESKTOP) == 2u,
        "ShaderModel::DESKTOP must match filair::EntryRecord::shaderModel");
static_assert(uint8_t(ShaderStage::VERTEX) == 0u,
        "ShaderStage::VERTEX must match filair::EntryRecord::stage");
static_assert(uint8_t(ShaderStage::FRAGMENT) == 1u,
        "ShaderStage::FRAGMENT must match filair::EntryRecord::stage");
static_assert(uint8_t(ShaderStage::COMPUTE) == 2u,
        "ShaderStage::COMPUTE must match filair::EntryRecord::stage");
static_assert(sizeof(Variant::type_t) == 1u,
        "Variant::type_t must fit in filair::EntryRecord::variant");

static uint16_t uirApiMaskForLanguage(ShaderLanguage const language) noexcept {
#if defined(FILAIR_ENABLE_GLSL)
    if (language == ShaderLanguage::ESSL3) {
        return filair::API_OPENGL;
    }
#endif
#if defined(FILAIR_ENABLE_SPIRV)
    if (language == ShaderLanguage::SPIRV) {
        return filair::API_VULKAN;
    }
#endif
    (void)language;
    return 0u;
}

static uint64_t fnv1a64(const uint8_t* data, size_t const size) noexcept {
    uint64_t hash = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) {
        hash ^= uint64_t(data[i]);
        hash *= 1099511628211ull;
    }
    return hash;
}

static uint64_t splitMix64(uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30u)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27u)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31u);
}

static uint64_t mix64(uint64_t const h, uint64_t const v) noexcept {
    return splitMix64(h ^ splitMix64(v));
}

struct MaterialParser::MaterialParserDetails::SharedUirPackage {
    void* data = nullptr;
    size_t size = 0;
    bool ownsBuffer = false;
    filair::UirPackageView view;
    uint64_t packageHash64 = 0;
    uint16_t activeApiMask = 0;

    SharedUirPackage(void* const data, size_t const size, bool const ownsBuffer,
            filair::UirPackageView const& view, uint64_t const packageHash64,
            uint16_t const activeApiMask) noexcept
            : data(data),
              size(size),
              ownsBuffer(ownsBuffer),
              view(view),
              packageHash64(packageHash64),
              activeApiMask(activeApiMask) {
    }

    ~SharedUirPackage() noexcept {
        if (ownsBuffer) {
            free(data);
        }
    }

    SharedUirPackage(SharedUirPackage const&) = delete;
    SharedUirPackage& operator=(SharedUirPackage const&) = delete;

    int32_t findEntry(ShaderModel const model, Variant const variant,
            ShaderStage const stage) const noexcept {
        int32_t const idx = view.findEntry(uint8_t(model), variant.key, uint8_t(stage));
        if (idx < 0) {
            return -1;
        }
        if ((view.entry(uint32_t(idx)).supportedApiMask & activeApiMask) == 0u) {
            return -1;
        }
        return idx;
    }
};
#endif

MaterialParser::MaterialParserDetails::MaterialParserDetails(
        FixedCapacityVector<ShaderLanguage> preferredLanguages, const void* data,
        size_t const size, bool const copyPayload)
    // Binary dictionary chunks (SPIR-V SMOL-V and MetalLibrary) pad blobs to 8-byte offsets
    // relative to the start of the package and expect 8-byte pointer alignment. Built-in resgen
    // packages are 8-byte aligned; fall back to an aligned heap copy if a caller supplies an
    // unaligned buffer while parsing shader chunks (keeping language-less cache probes zero-copy).
    : mManagedBuffer(data, size,
              copyPayload || (!preferredLanguages.empty() &&
                              reinterpret_cast<uintptr_t>(data) % 8u != 0u)),
      mChunkContainer(mManagedBuffer.data(), mManagedBuffer.size()),
      mPreferredLanguages(std::move(preferredLanguages)),
      mMaterialChunk(std::in_place, mChunkContainer) {
}

MaterialParser::MaterialParserDetails::~MaterialParserDetails() noexcept = default;

template<typename T>
UTILS_NOINLINE
bool MaterialParser::MaterialParserDetails::getFromSimpleChunk(
        ChunkType const type, T* value) const noexcept {
    ChunkContainer const& chunkContainer = mChunkContainer;
    ChunkContainer::ChunkDesc chunkDesc;
    if (chunkContainer.hasChunk(type, &chunkDesc)) {
        Unflattener unflattener(chunkDesc.start, chunkDesc.start + chunkDesc.size);
        return unflattener.read(value);
    }
    return false;
}

MaterialParser::MaterialParserDetails::ManagedBuffer::ManagedBuffer(
        const void* start, size_t const size, bool const copyPayload)
        : mStart(copyPayload ? malloc(size) : const_cast<void*>(start)),
          mSize(size),
          mOwnsBuffer(copyPayload) {
    if (copyPayload && size > 0) {
        memcpy(mStart, start, size);
    }
}

MaterialParser::MaterialParserDetails::ManagedBuffer::~ManagedBuffer() noexcept {
    if (mOwnsBuffer) {
        free(mStart);
    }
}

// ------------------------------------------------------------------------------------------------

bool MaterialParser::operator==(MaterialParser const& rhs) const noexcept {
    if (this == &rhs) {
        return true;
    }
    if (mImpl.mManagedBuffer.size() != rhs.mImpl.mManagedBuffer.size()) {
        return false;
    }
    if (mImpl.mManagedBuffer.size() == 0) {
        return true;
    }
    if (UTILS_UNLIKELY(mImpl.mManagedBuffer.data() == nullptr ||
            rhs.mImpl.mManagedBuffer.data() == nullptr)) {
        return mImpl.mManagedBuffer.data() == rhs.mImpl.mManagedBuffer.data();
    }
    std::optional<uint32_t> lhsCrc32 = getPrecomputedCrc32();
    if (lhsCrc32) {
        std::optional<uint32_t> rhsCrc32 = rhs.getPrecomputedCrc32();
        if (rhsCrc32 && *lhsCrc32 != *rhsCrc32) {
            return false;
        }
    }
    return !memcmp(mImpl.mManagedBuffer.data(), rhs.mImpl.mManagedBuffer.data(),
            mImpl.mManagedBuffer.size());
}

template<typename T>
bool MaterialParser::get(typename T::Container* container) const noexcept {
    auto [start, end] = mImpl.mChunkContainer.getChunkRange(T::tag);
    if (start == end) return false;
    Unflattener unflattener{ start, end };
    return T::unflatten(unflattener, container);
}

MaterialParser::MaterialParser(FixedCapacityVector<ShaderLanguage> preferredLanguages,
        const void* data, size_t const size, bool const copyPayload)
    : mImpl(std::move(preferredLanguages), data, size, copyPayload) {
}

MaterialParser::~MaterialParser() noexcept = default;

ChunkContainer& MaterialParser::getChunkContainer() noexcept {
    return mImpl.mChunkContainer;
}

ChunkContainer const& MaterialParser::getChunkContainer() const noexcept {
    return mImpl.mChunkContainer;
}

bool MaterialParser::parseChunkContainer() noexcept {
    if (UTILS_UNLIKELY(mImpl.mManagedBuffer.data() == nullptr ||
            mImpl.mManagedBuffer.size() == 0)) {
        return false;
    }
    return getChunkContainer().parse();
}

MaterialParser::ParseResult MaterialParser::parse() noexcept {
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
    if (mImpl.mUirPackage || mImpl.mChosenLanguage != ShaderLanguage::UNSPECIFIED) {
        return ParseResult::SUCCESS;
    }
#else
    if (mImpl.mChosenLanguage != ShaderLanguage::UNSPECIFIED) {
        return ParseResult::SUCCESS;
    }
#endif
    if (UTILS_UNLIKELY(mImpl.mManagedBuffer.data() == nullptr ||
            mImpl.mManagedBuffer.size() == 0)) {
        return ParseResult::ERROR_OTHER;
    }

    ChunkContainer& cc = getChunkContainer();
    if (UTILS_UNLIKELY(!cc.parse())) {
        return ParseResult::ERROR_OTHER;
    }

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
    ChunkContainer::ChunkDesc uirDesc{};
    bool const hasUirChunk = cc.hasChunk(ChunkType::MaterialUir, &uirDesc);
    bool uirParsed = false;
    filair::UirPackageView uirView;
#endif

    for (auto const language : mImpl.mPreferredLanguages) {
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
        uint16_t const apiBit = uirApiMaskForLanguage(language);
        if (apiBit != 0u && hasUirChunk) {
            if (!uirParsed) {
                if (UTILS_UNLIKELY(!uirView.parse(uirDesc.start, uirDesc.size))) {
                    return ParseResult::ERROR_OTHER;
                }
                uirParsed = true;
            }
            if ((uirView.header()->supportedApiMask & apiBit) != 0u) {
                const uint8_t* const headerPtr =
                        reinterpret_cast<const uint8_t*>(uirView.header());
                assert_invariant(headerPtr >= uirDesc.start &&
                        headerPtr <= uirDesc.start + uirDesc.size);
                size_t const alignedSize = uirDesc.size - size_t(headerPtr - uirDesc.start);
                uint64_t const packageHash64 = fnv1a64(headerPtr, alignedSize);

                auto pkg = std::make_shared<MaterialParserDetails::SharedUirPackage>(
                        mImpl.mManagedBuffer.data(),
                        mImpl.mManagedBuffer.size(),
                        /*ownsBuffer=*/false,
                        uirView,
                        packageHash64,
                        apiBit);
                pkg->ownsBuffer = mImpl.mManagedBuffer.releaseOwnership();
                mImpl.mUirPackage = std::move(pkg);
                mImpl.mChosenLanguage = language;
                return ParseResult::SUCCESS;
            }
        }
#endif

        if (language == ShaderLanguage::UNSPECIFIED) {
            continue;
        }
        const auto [matTag, dictTag] = shaderLanguageToTags(language);
        if (cc.hasChunk(matTag) && cc.hasChunk(dictTag)) {
            mImpl.mBlobDictionary = {};
            if (UTILS_UNLIKELY(!DictionaryReader::unflatten(
                    cc, dictTag, mImpl.mBlobDictionary))) {
                mImpl.mBlobDictionary = {};
                return ParseResult::ERROR_OTHER;
            }
            if (UTILS_UNLIKELY(!mImpl.mMaterialChunk->initialize(matTag))) {
                mImpl.mMaterialChunk.emplace(mImpl.mChunkContainer);
                mImpl.mBlobDictionary = {};
                return ParseResult::ERROR_OTHER;
            }
            mImpl.mChosenLanguage = language;
            return ParseResult::SUCCESS;
        }
    }

    return ParseResult::ERROR_MISSING_BACKEND;
}

uint32_t MaterialParser::computeCrc32() const noexcept {
    uint32_t crc32 = mCrc32.load(std::memory_order_relaxed);
    if (crc32) {
        return crc32;
    }

    const size_t size = mImpl.mManagedBuffer.size();
    const void* const payload = mImpl.mManagedBuffer.data();

    constexpr size_t crc32ChunkSize = sizeof(uint64_t) + sizeof(uint32_t) + sizeof(uint32_t);
    if (UTILS_UNLIKELY(payload == nullptr || size <= crc32ChunkSize)) {
        return 0u;
    }
    const size_t originalSize = size - crc32ChunkSize;

    std::vector<uint32_t> crc32Table;
    utils::hash::crc32GenerateTable(crc32Table);
    crc32 = utils::hash::crc32Update(0, payload, originalSize, crc32Table);
    mCrc32.store(crc32, std::memory_order_relaxed);
    return crc32;
}

std::optional<uint32_t> MaterialParser::getPrecomputedCrc32() const noexcept {
    uint32_t cachedCrc32 = mCrc32.load(std::memory_order_relaxed);
    if (cachedCrc32) {
        return cachedCrc32;
    }
    uint32_t parsedCrc32;
    if (getMaterialCrc32(&parsedCrc32)) {
        return parsedCrc32;
    }
    return std::nullopt;
}

ShaderLanguage MaterialParser::getShaderLanguage() const noexcept {
    return mImpl.mChosenLanguage;
}

// Accessors
bool MaterialParser::getMaterialVersion(uint32_t* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialVersion, value);
}

bool MaterialParser::getFeatureLevel(uint8_t* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialFeatureLevel, value);
}

bool MaterialParser::getName(CString* cstring) const noexcept {
   auto [start, end] = mImpl.mChunkContainer.getChunkRange(MaterialName);
    if (start == end) return false;
   Unflattener unflattener(start, end);
   return unflattener.read(cstring);
}

bool MaterialParser::getSourceShader(CString* cstring) const noexcept {
    auto [start, end] = mImpl.mChunkContainer.getChunkRange(MaterialSource);
    // Source material is optional, treat it as a success.
    if (start == end) return true;

    Unflattener unflattener(start, end);

    // First get the compressed blob.
    const char* compressed;
    size_t compressedSize = 0;
    if (!unflattener.read(&compressed, &compressedSize)) {
        return false;
    }

    // Get the bound and decompress it.
    unsigned long long const frameContentSize =
            ZSTD_getFrameContentSize(compressed, compressedSize);
    if (frameContentSize == ZSTD_CONTENTSIZE_ERROR ||
            frameContentSize == ZSTD_CONTENTSIZE_UNKNOWN) {
        return false;
    }
    // Reject implausibly large declared sizes to prevent unbounded allocation
    // from attacker-controlled .filamat files (decompression bomb).
    static constexpr size_t MAX_ZSTD_DECOMPRESSED_SIZE = 256u * 1024u * 1024u; // 256 MiB
    if (UTILS_UNLIKELY(frameContentSize > MAX_ZSTD_DECOMPRESSED_SIZE)) {
        return false;
    }
    size_t const decompressBound = static_cast<size_t>(frameContentSize);

    CString dst(decompressBound);
    char emptyDummy = 0;
    void* const dstBuffer = decompressBound > 0
            ? static_cast<void*>(dst.data())
            : static_cast<void*>(&emptyDummy);
    const size_t decompressed =
            ZSTD_decompress(
                    dstBuffer, decompressBound,
                    compressed, compressedSize);
    if (ZSTD_isError(decompressed) || decompressed != decompressBound) {
        return false;
    }
    *cstring = std::move(dst);

    return true;
}

bool MaterialParser::getUIB(BufferInterfaceBlock* container) const noexcept {
    return get<ChunkUniformInterfaceBlock>(container);
}

bool MaterialParser::getSIB(SamplerInterfaceBlock* container) const noexcept {
    return get<ChunkSamplerInterfaceBlock>(container);
}

bool MaterialParser::getSubpasses(SubpassInfo* container) const noexcept {
    return get<ChunkSubpassInterfaceBlock>(container);
}

bool MaterialParser::getShaderModels(uint32_t* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialShaderModels, value);
}

bool MaterialParser::getMaterialProperties(uint64_t* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialProperties, value);
}

bool MaterialParser::getBindingUniformInfo(BindingUniformInfoContainer* container) const noexcept {
    return get<ChunkBindingUniformInfo>(container);
}

bool MaterialParser::getAttributeInfo(AttributeInfoContainer* container) const noexcept {
    return get<ChunkAttributeInfo>(container);
}

bool MaterialParser::getDescriptorBindings(DescriptorBindingsContainer* container) const noexcept {
    return get<ChunkDescriptorBindingsInfo>(container);
}

bool MaterialParser::getDescriptorSetLayout(DescriptorSetLayoutContainer* container) const noexcept {
    return get<ChunkDescriptorSetLayoutInfo>(container);
}

bool MaterialParser::getConstants(FixedCapacityVector<MaterialConstant>* container) const noexcept {
    return get<ChunkMaterialConstants>(container);
}

bool MaterialParser::getPushConstants(CString* structVarName,
        FixedCapacityVector<MaterialPushConstant>* value) const noexcept {
    auto [start, end] = mImpl.mChunkContainer.getChunkRange(MaterialPushConstants);
    if (start == end) return false;
    Unflattener unflattener(start, end);
    return ChunkMaterialPushConstants::unflatten(unflattener, structVarName, value);
}

bool MaterialParser::getDepthWriteSet(bool* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialDepthWriteSet, value);
}

bool MaterialParser::getDepthWrite(bool* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialDepthWrite, value);
}

bool MaterialParser::getDoubleSidedSet(bool* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialDoubleSidedSet, value);
}

bool MaterialParser::getDoubleSided(bool* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialDoubleSided, value);
}

bool MaterialParser::getColorWrite(bool* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialColorWrite, value);
}

bool MaterialParser::getDepthTest(bool* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialDepthTest, value);
}

bool MaterialParser::getInstanced(bool* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialInstanced, value);
}

bool MaterialParser::getCullingMode(CullingMode* value) const noexcept {
    static_assert(sizeof(CullingMode) == sizeof(uint8_t),
            "CullingMode expected size is wrong");
    return mImpl.getFromSimpleChunk(MaterialCullingMode, reinterpret_cast<uint8_t*>(value));
}

bool MaterialParser::getTransparencyMode(TransparencyMode* value) const noexcept {
    static_assert(sizeof(TransparencyMode) == sizeof(uint8_t),
            "TransparencyMode expected size is wrong");
    return mImpl.getFromSimpleChunk(MaterialTransparencyMode,
            reinterpret_cast<uint8_t*>(value));
}

bool MaterialParser::getInterpolation(Interpolation* value) const noexcept {
    static_assert(sizeof(Interpolation) == sizeof(uint8_t),
            "Interpolation expected size is wrong");
    return mImpl.getFromSimpleChunk(MaterialInterpolation, reinterpret_cast<uint8_t*>(value));
}

bool MaterialParser::getVertexDomain(VertexDomain* value) const noexcept {
    static_assert(sizeof(VertexDomain) == sizeof(uint8_t),
            "VertexDomain expected size is wrong");
    return mImpl.getFromSimpleChunk(MaterialVertexDomain, reinterpret_cast<uint8_t*>(value));
}

bool MaterialParser::getMaterialVariantFilterMask(UserVariantFilterMask* value) const noexcept {
    static_assert(sizeof(UserVariantFilterMask) == sizeof(uint32_t),
            "UserVariantFilterMask expected size is wrong");
    return mImpl.getFromSimpleChunk(MaterialVariantFilterMask,
            reinterpret_cast<UserVariantFilterMask*>(value));
}

bool MaterialParser::getMaterialDomain(MaterialDomain* value) const noexcept {
    static_assert(sizeof(MaterialDomain) == sizeof(uint8_t),
            "MaterialDomain expected size is wrong");
    return mImpl.getFromSimpleChunk(ChunkType::MaterialDomain, reinterpret_cast<uint8_t*>(value));
}

bool MaterialParser::getBlendingMode(BlendingMode* value) const noexcept {
    static_assert(sizeof(BlendingMode) == sizeof(uint8_t),
            "BlendingMode expected size is wrong");
    return mImpl.getFromSimpleChunk(MaterialBlendingMode, reinterpret_cast<uint8_t*>(value));
}

bool MaterialParser::getCustomBlendFunction(std::array<BlendFunction, 4>* value) const noexcept {
    uint32_t blendFunctions = 0;
    bool const result =  mImpl.getFromSimpleChunk(MaterialBlendFunction, &blendFunctions);
    (*value)[0] = BlendFunction((blendFunctions >> 24) & 0xFF);
    (*value)[1] = BlendFunction((blendFunctions >> 16) & 0xFF);
    (*value)[2] = BlendFunction((blendFunctions >>  8) & 0xFF);
    (*value)[3] = BlendFunction((blendFunctions >>  0) & 0xFF);
    // RasterState keeps these in 4-bit fields, so values 11 to 15 would reach the backends.
    // Lists every enumerator so -Wswitch fails the build when BlendFunction grows.
    auto const isValid = [](BlendFunction const function) {
        switch (function) {
            case BlendFunction::ZERO:
            case BlendFunction::ONE:
            case BlendFunction::SRC_COLOR:
            case BlendFunction::ONE_MINUS_SRC_COLOR:
            case BlendFunction::DST_COLOR:
            case BlendFunction::ONE_MINUS_DST_COLOR:
            case BlendFunction::SRC_ALPHA:
            case BlendFunction::ONE_MINUS_SRC_ALPHA:
            case BlendFunction::DST_ALPHA:
            case BlendFunction::ONE_MINUS_DST_ALPHA:
            case BlendFunction::SRC_ALPHA_SATURATE:
                return true;
        }
        return false;
    };
    for (BlendFunction const function : *value) {
        if (!isValid(function)) {
            return false;
        }
    }
    return result;
}

bool MaterialParser::getMaskThreshold(float* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialMaskThreshold, value);
}

bool MaterialParser::getAlphaToCoverageSet(bool* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialAlphaToCoverageSet, value);
}

bool MaterialParser::getAlphaToCoverage(bool* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialAlphaToCoverage, value);
}

bool MaterialParser::hasShadowMultiplier(bool* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialShadowMultiplier, value);
}

bool MaterialParser::getShading(Shading* value) const noexcept {
    static_assert(sizeof(Shading) == sizeof(uint8_t),
            "Shading expected size is wrong");
    return mImpl.getFromSimpleChunk(MaterialShading, reinterpret_cast<uint8_t*>(value));
}

bool MaterialParser::hasCustomDepthShader(bool* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialHasCustomDepthShader, value);
}

bool MaterialParser::hasSpecularAntiAliasing(bool* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialSpecularAntiAliasing, value);
}

bool MaterialParser::getSpecularAntiAliasingVariance(float* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialSpecularAntiAliasingVariance, value);
}

bool MaterialParser::getSpecularAntiAliasingThreshold(float* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialSpecularAntiAliasingThreshold, value);
}

bool MaterialParser::getStereoscopicType(StereoscopicType* value) const noexcept {
    static_assert(sizeof(StereoscopicType) == sizeof(uint8_t),
            "StereoscopicType expected size is wrong");
    return mImpl.getFromSimpleChunk(MaterialStereoscopicType, reinterpret_cast<uint8_t*>(value));
}

bool MaterialParser::getMaterialCrc32(uint32_t* value) const noexcept {
    return mImpl.getFromSimpleChunk(MaterialCrc32, value);
}

bool MaterialParser::getRequiredAttributes(AttributeBitset* value) const noexcept {
    uint32_t rawAttributes = 0;
    if (!mImpl.getFromSimpleChunk(MaterialRequiredAttributes, &rawAttributes)) {
        return false;
    }
    *value = AttributeBitset();
    value->setValue(rawAttributes);
    return true;
}

bool MaterialParser::getRefractionMode(RefractionMode* value) const noexcept {
    static_assert(sizeof(RefractionMode) == sizeof(uint8_t),
            "Refraction expected size is wrong");
    return mImpl.getFromSimpleChunk(MaterialRefraction, (uint8_t*)value);
}

bool MaterialParser::getRefractionType(RefractionType* value) const noexcept {
    static_assert(sizeof(RefractionType) == sizeof(uint8_t),
            "RefractionType expected size is wrong");
    return mImpl.getFromSimpleChunk(MaterialRefractionType, (uint8_t*)value);
}

bool MaterialParser::getReflectionMode(ReflectionMode* value) const noexcept {
    static_assert(sizeof(ReflectionMode) == sizeof(uint8_t),
            "ReflectionMode expected size is wrong");
    return mImpl.getFromSimpleChunk(MaterialReflectionMode, (uint8_t*)value);
}

bool MaterialParser::hasUniversalIr() const noexcept {
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
    return mImpl.mUirPackage != nullptr;
#else
    return false;
#endif
}

bool MaterialParser::getShader(ShaderContent& shader,
        ShaderModel const shaderModel, Variant const variant,
        ShaderStage const stage) const noexcept {
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
    if (UTILS_UNLIKELY(mImpl.mUirPackage != nullptr)) {
        return false;
    }
#endif
    return mImpl.mMaterialChunk->getShader(shader,
            mImpl.mBlobDictionary, shaderModel, variant, stage);
}

bool MaterialParser::getShaderIr(Program::StageIrRef& outIr,
        ShaderModel const shaderModel, Variant const variant,
        ShaderStage const stage) const noexcept {
    outIr = {};
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
    if (!mImpl.mUirPackage) {
        return false;
    }
    MaterialParserDetails::SharedUirPackage const& pkg = *mImpl.mUirPackage;
    int32_t const idx = pkg.findEntry(shaderModel, variant, stage);
    if (idx < 0) {
        return false;
    }
    uint32_t const entryIndex = uint32_t(idx);
    filair::EntryRecord const& entry = pkg.view.entry(entryIndex);

    uint64_t hash = mix64(pkg.packageHash64, uint64_t(entryIndex));
    hash = mix64(hash, uint64_t(entry.contentHash32));
    hash = mix64(hash, uint64_t(pkg.view.func(entry.rootFuncId).contentHash32));

    outIr.package = std::shared_ptr<const filair::UirPackageView>(
            mImpl.mUirPackage, &pkg.view);
    outIr.entryIndex = entryIndex;
    outIr.contentHash64 = hash;
    return true;
#else
    (void)shaderModel;
    (void)variant;
    (void)stage;
    return false;
#endif
}

bool MaterialParser::hasShader(ShaderModel const model,
        Variant const variant, ShaderStage const stage) const noexcept {
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
    if (mImpl.mUirPackage) {
        return mImpl.mUirPackage->findEntry(model, variant, stage) >= 0;
    }
#endif
    return mImpl.mMaterialChunk->hasShader(model, variant, stage);
}

// ------------------------------------------------------------------------------------------------


namespace {

// The enum values below are read verbatim from the material file and must be validated before
// being cast, otherwise the rest of the engine ends up switching over a value that matches no
// case and silently doing nothing -- or worse, classifying it inconsistently (e.g.
// DescriptorSetLayoutDescriptor::isSampler() is a range test, not a switch).
//
// These are deliberately written as exhaustive switches with *no* `default` label: -Wswitch is
// an error in our clang builds, so adding an enumerator breaks the build here and forces an
// explicit decision about whether the new value may appear in a material file. Do not
// "simplify" them into a comparison against the last enumerator, and do not add a `default`.

constexpr bool isValidUniformType(uint8_t const value) noexcept {
    // note: casting an out-of-range value is well-defined, UniformType has a fixed underlying
    // type, so the switch below simply matches no case.
    switch (UniformType(value)) {
        case UniformType::BOOL:
        case UniformType::BOOL2:
        case UniformType::BOOL3:
        case UniformType::BOOL4:
        case UniformType::FLOAT:
        case UniformType::FLOAT2:
        case UniformType::FLOAT3:
        case UniformType::FLOAT4:
        case UniformType::INT:
        case UniformType::INT2:
        case UniformType::INT3:
        case UniformType::INT4:
        case UniformType::UINT:
        case UniformType::UINT2:
        case UniformType::UINT3:
        case UniformType::UINT4:
        case UniformType::MAT3:
        case UniformType::MAT4:
        case UniformType::STRUCT:
            return true;
    }
    return false;
}

constexpr bool isValidPrecision(uint8_t const value) noexcept {
    switch (Precision(value)) {
        case Precision::LOW:
        case Precision::MEDIUM:
        case Precision::HIGH:
        case Precision::DEFAULT:
            return true;
    }
    return false;
}

constexpr bool isValidSamplerType(uint8_t const value) noexcept {
    switch (SamplerType(value)) {
        case SamplerType::SAMPLER_2D:
        case SamplerType::SAMPLER_2D_ARRAY:
        case SamplerType::SAMPLER_CUBEMAP:
        case SamplerType::SAMPLER_EXTERNAL:
        case SamplerType::SAMPLER_3D:
        case SamplerType::SAMPLER_CUBEMAP_ARRAY:
            return true;
    }
    return false;
}

constexpr bool isValidSamplerFormat(uint8_t const value) noexcept {
    switch (SamplerFormat(value)) {
        case SamplerFormat::INT:
        case SamplerFormat::UINT:
        case SamplerFormat::FLOAT:
        case SamplerFormat::SHADOW:
            return true;
    }
    return false;
}

constexpr bool isValidSamplerTypeAndFormat(
        SamplerType const type, SamplerFormat const format) noexcept {
    switch (type) {
        case SamplerType::SAMPLER_2D:
        case SamplerType::SAMPLER_2D_ARRAY:
        case SamplerType::SAMPLER_CUBEMAP:
        case SamplerType::SAMPLER_CUBEMAP_ARRAY:
            return true;
        case SamplerType::SAMPLER_3D:
            return format != SamplerFormat::SHADOW;
        case SamplerType::SAMPLER_EXTERNAL:
            return format == SamplerFormat::FLOAT;
    }
    return false;
}

constexpr bool isValidDescriptorType(uint8_t const value) noexcept {
    switch (DescriptorType(value)) {
        case DescriptorType::SAMPLER_2D_FLOAT:
        case DescriptorType::SAMPLER_2D_INT:
        case DescriptorType::SAMPLER_2D_UINT:
        case DescriptorType::SAMPLER_2D_DEPTH:
        case DescriptorType::SAMPLER_2D_ARRAY_FLOAT:
        case DescriptorType::SAMPLER_2D_ARRAY_INT:
        case DescriptorType::SAMPLER_2D_ARRAY_UINT:
        case DescriptorType::SAMPLER_2D_ARRAY_DEPTH:
        case DescriptorType::SAMPLER_CUBE_FLOAT:
        case DescriptorType::SAMPLER_CUBE_INT:
        case DescriptorType::SAMPLER_CUBE_UINT:
        case DescriptorType::SAMPLER_CUBE_DEPTH:
        case DescriptorType::SAMPLER_CUBE_ARRAY_FLOAT:
        case DescriptorType::SAMPLER_CUBE_ARRAY_INT:
        case DescriptorType::SAMPLER_CUBE_ARRAY_UINT:
        case DescriptorType::SAMPLER_CUBE_ARRAY_DEPTH:
        case DescriptorType::SAMPLER_3D_FLOAT:
        case DescriptorType::SAMPLER_3D_INT:
        case DescriptorType::SAMPLER_3D_UINT:
        case DescriptorType::SAMPLER_2D_MS_FLOAT:
        case DescriptorType::SAMPLER_2D_MS_INT:
        case DescriptorType::SAMPLER_2D_MS_UINT:
        case DescriptorType::SAMPLER_2D_MS_ARRAY_FLOAT:
        case DescriptorType::SAMPLER_2D_MS_ARRAY_INT:
        case DescriptorType::SAMPLER_2D_MS_ARRAY_UINT:
        case DescriptorType::SAMPLER_EXTERNAL:
        case DescriptorType::UNIFORM_BUFFER:
        case DescriptorType::SHADER_STORAGE_BUFFER:
        case DescriptorType::INPUT_ATTACHMENT:
            return true;
    }
    return false;
}

} // anonymous namespace

bool ChunkUniformInterfaceBlock::unflatten(Unflattener& unflattener,
        BufferInterfaceBlock* uib) {

    BufferInterfaceBlock::Builder builder = BufferInterfaceBlock::Builder();

    CString name;
    if (!unflattener.read(&name)) {
        return false;
    }

    builder.name({ name.data(), name.size() });

    // Read number of fields.
    uint64_t numFields = 0;
    if (!unflattener.read(&numFields)) {
        return false;
    }
    // Field offsets are uint16_t words and every field takes at least one word.
    if (UTILS_UNLIKELY(numFields > UINT16_MAX)) {
        return false;
    }

    // Field offsets are uint16_t words and a std140 array element takes at least 4 words.
    static constexpr uint64_t MAX_FIELD_SIZE = UINT16_MAX / 4;

    for (uint64_t i = 0; i < numFields; i++) {
        CString fieldName;
        uint64_t fieldSize = 0;
        uint8_t fieldType = 0;
        uint8_t fieldPrecision = 0;
        uint8_t fieldAssociatedSampler = 0;

        if (!unflattener.read(&fieldName)) {
            return false;
        }

        if (!unflattener.read(&fieldSize)) {
            return false;
        }
        if (UTILS_UNLIKELY(fieldSize > MAX_FIELD_SIZE)) {
            return false;
        }

        if (!unflattener.read(&fieldType)) {
            return false;
        }
        // STRUCT needs a stride, which this chunk does not carry.
        if (UTILS_UNLIKELY(!isValidUniformType(fieldType) ||
                UniformType(fieldType) == UniformType::STRUCT)) {
            return false;
        }

        if (!unflattener.read(&fieldPrecision)) {
            return false;
        }
        if (UTILS_UNLIKELY(!isValidPrecision(fieldPrecision))) {
            return false;
        }

        if (!unflattener.read(&fieldAssociatedSampler)) {
            return false;
        }

        // a size of 1 means not an array
        builder.add({{{ fieldName.data(), fieldName.size() },
                      fieldAssociatedSampler,
                      uint32_t(fieldSize == 1 ? 0 : fieldSize),
                      BufferInterfaceBlock::Type(fieldType),
                      BufferInterfaceBlock::Precision(fieldPrecision) }});
    }

    *uib = builder.build();
    return true;
}

bool ChunkSamplerInterfaceBlock::unflatten(Unflattener& unflattener,
        SamplerInterfaceBlock* sib) {

    SamplerInterfaceBlock::Builder builder = SamplerInterfaceBlock::Builder();

    CString name;
    if (!unflattener.read(&name)) {
        return false;
    }
    builder.name({ name.data(), name.size() });

    // Read number of fields.
    uint64_t numFields = 0;
    if (!unflattener.read(&numFields)) {
        return false;
    }
    if (UTILS_UNLIKELY(numFields > MAX_DESCRIPTOR_COUNT)) {
        return false;
    }
    if (UTILS_UNLIKELY(numFields > 0 && name.empty())) {
        return false;
    }

    bitset64 seenBindings;
    for (uint64_t i = 0; i < numFields; i++) {
        static_assert(sizeof(descriptor_binding_t) == sizeof(uint8_t));
        CString fieldName;
        uint8_t fieldBinding = 0;
        uint8_t fieldType = 0;
        uint8_t fieldFormat = 0;
        uint8_t fieldPrecision = 0;
        bool fieldFilterable = false;
        bool fieldMultisample = false;
        CString fieldTransformName;

        if (!unflattener.read(&fieldName) || fieldName.empty()) {
            return false;
        }

        if (!unflattener.read(&fieldBinding)) {
            return false;
        }

        if (fieldBinding >= MAX_DESCRIPTOR_COUNT) {
            return false;
        }
        if (seenBindings[fieldBinding]) {
            return false;
        }
        seenBindings.set(fieldBinding);

        if (!unflattener.read(&fieldType)) {
            return false;
        }
        if (UTILS_UNLIKELY(!isValidSamplerType(fieldType))) {
            return false;
        }

        if (!unflattener.read(&fieldFormat)) {
            return false;
        }
        if (UTILS_UNLIKELY(!isValidSamplerFormat(fieldFormat) ||
                !isValidSamplerTypeAndFormat(
                        SamplerType(fieldType), SamplerFormat(fieldFormat)))) {
            return false;
        }

        if (!unflattener.read(&fieldPrecision)) {
            return false;
        }
        if (UTILS_UNLIKELY(!isValidPrecision(fieldPrecision))) {
            return false;
        }

        if (!unflattener.read(&fieldFilterable)) {
            return false;
        }

        if (!unflattener.read(&fieldMultisample)) {
            return false;
        }

        if (!unflattener.read(&fieldTransformName)) {
            return false;
        }

        builder.add({ fieldName.data(), fieldName.size() },
                SamplerInterfaceBlock::Binding(fieldBinding),
                SamplerInterfaceBlock::Type(fieldType),
                SamplerInterfaceBlock::Format(fieldFormat),
                SamplerInterfaceBlock::Precision(fieldPrecision),
                fieldFilterable,
                fieldMultisample,
                { fieldTransformName.data(), fieldTransformName.size() });
    }

    *sib = builder.build();
    return true;
}

bool ChunkSubpassInterfaceBlock::unflatten(Unflattener& unflattener,
        SubpassInfo* subpass) {

    CString block;
    if (!unflattener.read(&block)) {
        return false;
    }
    subpass->block = block;

    // Read number of subpasses.
    uint64_t numSubpasses = 0;
    if (!unflattener.read(&numSubpasses)) {
        return false;
    }

    for (uint64_t i = 0; i < numSubpasses; i++) {
        CString subpassName;
        uint8_t subpassType = 0;
        uint8_t subpassFormat = 0;
        uint8_t subpassPrecision = 0;

        if (!unflattener.read(&subpass->name)) {
            return false;
        }

        if (!unflattener.read(&subpassType)) {
            return false;
        }

        if (!unflattener.read(&subpassFormat)) {
            return false;
        }

        if (!unflattener.read(&subpassPrecision)) {
            return false;
        }

        if (!unflattener.read(&subpass->attachmentIndex)) {
            return false;
        }

        if (!unflattener.read(&subpass->binding)) {
            return false;
        }

        if (subpass->binding >= MAX_DESCRIPTOR_COUNT) {
            return false;
        }

        subpass->type = SubpassType (subpassType);
        subpass->format = Format (subpassFormat);
        subpass->precision = Precision (subpassPrecision);

        subpass->isValid = true;
    }

    return true;
}

bool ChunkBindingUniformInfo::unflatten(Unflattener& unflattener,
        MaterialParser::BindingUniformInfoContainer* bindingUniformInfo) {
    uint8_t bindingPointCount;
    if (!unflattener.read(&bindingPointCount)) {
        return false;
    }
    if (bindingPointCount > MAX_DESCRIPTOR_COUNT) {
        return false;
    }
    bindingUniformInfo->reserve(bindingPointCount);
    for (size_t i = 0; i < bindingPointCount; i++) {
        uint8_t index;
        if (!unflattener.read(&index)) {
            return false;
        }
        if (index >= Program::UNIFORM_BINDING_COUNT) {
            // could be a malicious or broken binary
            return false;
        }

        CString uboName;
        if (!unflattener.read(&uboName)) {
            return false;
        }
        uint8_t uniformCount;
        if (!unflattener.read(&uniformCount)) {
            return false;
        }

        Program::UniformInfo uniforms = Program::UniformInfo::with_capacity(uniformCount);
        for (size_t j = 0; j < uniformCount; j++) {
            CString name;
            if (!unflattener.read(&name)) {
                return false;
            }
            // `offset` and `size` describe a range inside a uniform buffer whose size is not
            // known here (it depends on the binding point and, for the per-material block, on
            // the engine's layout). They are therefore validated against the actual buffer in
            // OpenGLProgram::updateUniforms(), which is the only consumer.
            uint16_t offset;
            if (!unflattener.read(&offset)) {
                return false;
            }
            uint8_t size;
            if (!unflattener.read(&size)) {
                return false;
            }
            uint8_t type;
            if (!unflattener.read(&type)) {
                return false;
            }
            if (!isValidUniformType(type)) {
                // could be a malicious or broken binary
                return false;
            }
            uniforms.push_back({ name, offset, size, UniformType(type) });
        }
        bindingUniformInfo->emplace_back(index, std::move(uboName), std::move(uniforms));
    }
    return true;
}

bool ChunkAttributeInfo::unflatten(Unflattener& unflattener,
        MaterialParser::AttributeInfoContainer* attributeInfoContainer) {

    uint8_t attributeCount;
    if (!unflattener.read(&attributeCount)) {
        return false;
    }

    attributeInfoContainer->reserve(attributeCount);

    for (size_t j = 0; j < attributeCount; j++) {
        CString name;
        if (!unflattener.read(&name)) {
            return false;
        }
        uint8_t location;
        if (!unflattener.read(&location)) {
            return false;
        }
        attributeInfoContainer->emplace_back(name, location);
    }

    return true;
}

bool ChunkDescriptorBindingsInfo::unflatten(Unflattener& unflattener,
        MaterialParser::DescriptorBindingsContainer* container) {

    static_assert(sizeof(DescriptorSetBindingPoints) == sizeof(uint8_t));

    uint8_t descriptorCount;
    if (!unflattener.read(&descriptorCount)) {
        return false;
    }
    if (descriptorCount > MAX_DESCRIPTOR_COUNT) {
        return false;
    }

    auto& descriptors = (*container)[+DescriptorSetBindingPoints::PER_MATERIAL];
    descriptors.reserve(descriptorCount);
    bitset64 seenBindings;
    for (size_t i = 0; i < descriptorCount; i++) {
        CString name;
        if (!unflattener.read(&name)) {
            return false;
        }
        uint8_t type;
        if (!unflattener.read(&type)) {
            return false;
        }
        if (!isValidDescriptorType(type)) {
            // could be a malicious or broken binary
            return false;
        }
        uint8_t binding;
        if (!unflattener.read(&binding)) {
            return false;
        }
        if (binding >= MAX_DESCRIPTOR_COUNT) {
            // could be a malicious or broken binary. `binding` is used to index fixed-size
            // per-set arrays and 64-bit bitsets in the backends (e.g. BindingMap) as well as
            // in DescriptorSetLayout, so it must be in range.
            return false;
        }
        if (seenBindings[binding]) {
            return false;
        }
        seenBindings.set(binding);
        descriptors.push_back({
                std::move(name),
                DescriptorType(type),
                descriptor_binding_t(binding)});
    }

    return true;
}

bool ChunkDescriptorSetLayoutInfo::unflatten(Unflattener& unflattener,
        MaterialParser::DescriptorSetLayoutContainer* container) {
    uint8_t descriptorCount;
    if (!unflattener.read(&descriptorCount)) {
        return false;
    }
    if (descriptorCount > MAX_DESCRIPTOR_COUNT) {
        return false;
    }
    auto& descriptors = container->descriptors;
    descriptors.reserve(descriptorCount);
    bitset64 seenBindings;
    bool hasDynamicOffset = false;
    for (size_t i = 0; i < descriptorCount; i++) {
        uint8_t type;
        if (!unflattener.read(&type)) {
            return false;
        }
        if (!isValidDescriptorType(type)) {
            // could be a malicious or broken binary
            return false;
        }
        uint8_t stageFlags;
        if (!unflattener.read(&stageFlags)) {
            return false;
        }
        uint8_t binding;
        if (!unflattener.read(&binding)) {
            return false;
        }
        if (binding >= MAX_DESCRIPTOR_COUNT) {
            // could be a malicious or broken binary. `binding` is used to index fixed-size
            // per-set arrays and 64-bit bitsets (e.g. DescriptorSetLayout::mSamplers), so it
            // must be in range.
            return false;
        }
        if (seenBindings[binding]) {
            // The frontend keeps the last entry for a binding while backends may count every
            // entry, so a repeated binding makes them disagree about the layout.
            return false;
        }
        seenBindings.set(binding);
        uint8_t flags;
        if (!unflattener.read(&flags)) {
            return false;
        }
        if (any(DescriptorFlags(flags) & DescriptorFlags::DYNAMIC_OFFSET)) {
            // FMaterialInstance::use() binds this set with exactly one dynamic offset, and
            // backends read as many offsets as the layout declares.
            if (hasDynamicOffset) {
                return false;
            }
            hasDynamicOffset = true;
        }
        uint16_t count;
        if (!unflattener.read(&count)) {
            return false;
        }
        descriptors.push_back({
            DescriptorType(type),
            ShaderStageFlags(stageFlags),
            descriptor_binding_t(binding),
            DescriptorFlags(flags),
            count,
        });
    }
    return true;
}

bool ChunkMaterialConstants::unflatten(Unflattener& unflattener,
        FixedCapacityVector<MaterialConstant>* materialConstants) {
    assert_invariant(materialConstants);

    // Read number of constants.
    uint64_t numConstants = 0;
    if (!unflattener.read(&numConstants)) {
        return false;
    }

    // FixedCapacityVector::size_type is 32 bits, so a count of 2^32 or more is silently
    // truncated by reserve()/resize() while the loop below iterates the full 64-bit count,
    // which would write past the allocation. A count larger than the bytes remaining in the
    // chunk cannot be valid either. Reject both before sizing the container.
    if (numConstants > std::numeric_limits<decltype(materialConstants->size())>::max() ||
            unflattener.willOverflow(numConstants)) {
        return false;
    }

    materialConstants->reserve(numConstants);
    materialConstants->resize(numConstants);

    for (uint64_t i = 0; i < numConstants; i++) {
        CString constantName;
        uint8_t constantType = 0;
        ConstantValue defaultValue;

        if (!unflattener.read(&constantName)) {
            return false;
        }

        if (!unflattener.read(&constantType)) {
            return false;
        }

        if (!unflattener.read(&defaultValue.i)) {
            return false;
        }

        (*materialConstants)[i].name = constantName;
        (*materialConstants)[i].type = static_cast<ConstantType>(constantType);
        (*materialConstants)[i].defaultValue = defaultValue;
    }

    return true;
}

bool ChunkMaterialPushConstants::unflatten(Unflattener& unflattener,
        CString* structVarName,
        FixedCapacityVector<MaterialPushConstant>* materialPushConstants) {
    assert_invariant(materialPushConstants);

    if (!unflattener.read(structVarName)) {
        return false;
    }

    // Read number of constants.
    uint64_t numConstants = 0;
    if (!unflattener.read(&numConstants)) {
        return false;
    }

    // FixedCapacityVector::size_type is 32 bits, so a count of 2^32 or more is silently
    // truncated by reserve()/resize() while the loop below iterates the full 64-bit count,
    // which would write past the allocation. A count larger than the bytes remaining in the
    // chunk cannot be valid either. Reject both before sizing the container.
    if (numConstants > std::numeric_limits<decltype(materialPushConstants->size())>::max() ||
            unflattener.willOverflow(numConstants)) {
        return false;
    }

    materialPushConstants->reserve(numConstants);
    materialPushConstants->resize(numConstants);

    for (uint64_t i = 0; i < numConstants; i++) {
        CString constantName;
        uint8_t constantType = 0;
        uint8_t shaderStage = 0;

        if (!unflattener.read(&constantName)) {
            return false;
        }

        if (!unflattener.read(&constantType)) {
            return false;
        }

        if (!unflattener.read(&shaderStage)) {
            return false;
        }

        (*materialPushConstants)[i].name = constantName;
        (*materialPushConstants)[i].type = static_cast<ConstantType>(constantType);
        (*materialPushConstants)[i].stage = static_cast<ShaderStage>(shaderStage);
    }
    return true;
}

} // namespace filament
