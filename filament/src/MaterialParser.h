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

#ifndef TNT_FILAMENT_MATERIALPARSER_H
#define TNT_FILAMENT_MATERIALPARSER_H

#include <private/filament/Variant.h>

#include <filament/MaterialChunkType.h>
#include <filament/MaterialEnums.h>

#include <filaflat/ChunkContainer.h>
#include <filaflat/MaterialChunk.h>

#include <backend/DriverEnums.h>
#include <backend/Program.h>

#include <utils/CString.h>
#include <utils/FixedCapacityVector.h>

#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <tuple>
#include <utility>

#include <stddef.h>
#include <stdint.h>

namespace filaflat {
class ChunkContainer;
class Unflattener;
}

namespace filament {

class BufferInterfaceBlock;
class SamplerInterfaceBlock;
struct SubpassInfo;
struct MaterialConstant;
struct MaterialPushConstant;

class MaterialParser {
public:
    MaterialParser(utils::FixedCapacityVector<backend::ShaderLanguage> preferredLanguages,
            const void* data, size_t size, bool copyPayload = true);
    ~MaterialParser() noexcept;

    MaterialParser(MaterialParser const& rhs) noexcept = delete;
    MaterialParser& operator=(MaterialParser const& rhs) noexcept = delete;

    enum class ParseResult {
        SUCCESS,
        ERROR_MISSING_BACKEND,
        ERROR_OTHER
    };

    bool operator==(MaterialParser const& rhs) const noexcept;

    bool parseChunkContainer() noexcept;
    ParseResult parse() noexcept;

    // Compute the CRC32 of the material or return the cached value.
    uint32_t computeCrc32() const noexcept;
    // Return the cached computed CRC32 or the CRC32 built into the material file if one exists.
    std::optional<uint32_t> getPrecomputedCrc32() const noexcept;

    backend::ShaderLanguage getShaderLanguage() const noexcept;

    // Accessors
    bool getMaterialVersion(uint32_t* value) const noexcept;
    bool getFeatureLevel(uint8_t* value) const noexcept;
    bool getName(utils::CString*) const noexcept;
    bool getUIB(BufferInterfaceBlock* uib) const noexcept;
    bool getSIB(SamplerInterfaceBlock* sib) const noexcept;
    bool getSubpasses(SubpassInfo* subpass) const noexcept;
    bool getShaderModels(uint32_t* value) const noexcept;
    bool getMaterialProperties(uint64_t* value) const noexcept;
    bool getConstants(utils::FixedCapacityVector<MaterialConstant>* value) const noexcept;
    bool getPushConstants(utils::CString* structVarName,
            utils::FixedCapacityVector<MaterialPushConstant>* value) const noexcept;

    using BindingUniformInfoContainer = utils::FixedCapacityVector<std::tuple<
            uint8_t, utils::CString, backend::Program::UniformInfo>>;
    bool getBindingUniformInfo(BindingUniformInfoContainer* container) const noexcept;

    using AttributeInfoContainer = utils::FixedCapacityVector<
            std::pair<utils::CString, uint8_t>>;
    bool getAttributeInfo(AttributeInfoContainer* container) const noexcept;

    using DescriptorBindingsContainer = backend::Program::DescriptorSetInfo;
    bool getDescriptorBindings(DescriptorBindingsContainer* container) const noexcept;

    using DescriptorSetLayoutContainer = backend::DescriptorSetLayout;
    bool getDescriptorSetLayout(DescriptorSetLayoutContainer* container) const noexcept;

    bool getDepthWriteSet(bool* value) const noexcept;
    bool getDepthWrite(bool* value) const noexcept;
    bool getDoubleSidedSet(bool* value) const noexcept;
    bool getDoubleSided(bool* value) const noexcept;
    bool getCullingMode(backend::CullingMode* value) const noexcept;
    bool getTransparencyMode(TransparencyMode* value) const noexcept;
    bool getColorWrite(bool* value) const noexcept;
    bool getDepthTest(bool* value) const noexcept;
    bool getInstanced(bool* value) const noexcept;
    bool getInterpolation(Interpolation* value) const noexcept;
    bool getVertexDomain(VertexDomain* value) const noexcept;
    bool getMaterialDomain(MaterialDomain* domain) const noexcept;
    bool getMaterialVariantFilterMask(UserVariantFilterMask* userVariantFilterMask) const noexcept;

    bool getShading(Shading*) const noexcept;
    bool getBlendingMode(BlendingMode*) const noexcept;
    bool getCustomBlendFunction(std::array<backend::BlendFunction, 4>*) const noexcept;
    bool getMaskThreshold(float*) const noexcept;
    bool getAlphaToCoverageSet(bool*) const noexcept;
    bool getAlphaToCoverage(bool*) const noexcept;
    bool hasShadowMultiplier(bool*) const noexcept;
    bool getRequiredAttributes(AttributeBitset*) const noexcept;
    bool getRefractionMode(RefractionMode* value) const noexcept;
    bool getRefractionType(RefractionType* value) const noexcept;
    bool getReflectionMode(ReflectionMode* value) const noexcept;
    bool hasCustomDepthShader(bool* value) const noexcept;
    bool hasSpecularAntiAliasing(bool* value) const noexcept;
    bool getSpecularAntiAliasingVariance(float* value) const noexcept;
    bool getSpecularAntiAliasingThreshold(float* value) const noexcept;
    bool getStereoscopicType(backend::StereoscopicType*) const noexcept;
    bool getMaterialCrc32(uint32_t* value) const noexcept;

    bool getShader(filaflat::ShaderContent& shader, backend::ShaderModel shaderModel,
            Variant variant, backend::ShaderStage stage) const noexcept;

    bool hasUniversalIr() const noexcept;

    bool getShaderIr(backend::Program::StageIrRef& outIr, backend::ShaderModel shaderModel,
            Variant variant, backend::ShaderStage stage) const noexcept;

    bool hasShader(backend::ShaderModel model,
            Variant variant, backend::ShaderStage stage) const noexcept;

    bool getSourceShader(utils::CString* cstring) const noexcept;

    filaflat::MaterialChunk const& getMaterialChunk() const noexcept {
        return *mImpl.mMaterialChunk;
    }

private:

    template<typename T>
    bool get(typename T::Container* container) const noexcept;

    struct MaterialParserDetails {
        MaterialParserDetails(
                utils::FixedCapacityVector<backend::ShaderLanguage> preferredLanguages,
                const void* data, size_t size, bool copyPayload);
        ~MaterialParserDetails() noexcept;

        template<typename T>
        bool getFromSimpleChunk(filamat::ChunkType type, T* value) const noexcept;

    private:
        friend class MaterialParser;

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
        struct SharedUirPackage;
#endif

        class ManagedBuffer {
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
            friend class MaterialParser;
#endif
            void* mStart = nullptr;
            size_t mSize = 0;
            bool mOwnsBuffer = true;
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
            bool releaseOwnership() noexcept {
                bool const owned = mOwnsBuffer;
                mOwnsBuffer = false;
                return owned;
            }
#endif
        public:
            explicit ManagedBuffer(const void* start, size_t size, bool copyPayload = true);
            ~ManagedBuffer() noexcept;
            ManagedBuffer(ManagedBuffer const& rhs) = delete;
            ManagedBuffer& operator=(ManagedBuffer const& rhs) = delete;
            void* data() const noexcept { return mStart; }
            void* begin() const noexcept { return mStart; }
            void* end() const noexcept { return (uint8_t*)mStart + mSize; }
            size_t size() const noexcept { return mSize; }
        };

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
        // Declared FIRST so it is destroyed LAST (after mBlobDictionary, mMaterialChunk,
        // mChunkContainer, and mManagedBuffer), keeping the buffer alive until all views drop.
        std::shared_ptr<const SharedUirPackage> mUirPackage;
#endif
        ManagedBuffer mManagedBuffer;
        filaflat::ChunkContainer mChunkContainer;
        utils::FixedCapacityVector<backend::ShaderLanguage> mPreferredLanguages;
        backend::ShaderLanguage mChosenLanguage = backend::ShaderLanguage::UNSPECIFIED;

        // Keep MaterialChunk alive between calls to getShader to avoid reload the shader index.
        std::optional<filaflat::MaterialChunk> mMaterialChunk;
        filaflat::BlobDictionary mBlobDictionary;
    };

    filaflat::ChunkContainer& getChunkContainer() noexcept;
    filaflat::ChunkContainer const& getChunkContainer() const noexcept;
    MaterialParserDetails mImpl;
    // 0 == not cached. This technically means that a file with a CRC32 of 0 will never be cached,
    // but this is unlikely, and keeping it a 32-bit value guarantees that it will be lockless.
    mutable std::atomic<uint32_t> mCrc32 = 0;
};

struct ChunkUniformInterfaceBlock {
    static bool unflatten(filaflat::Unflattener& unflattener, BufferInterfaceBlock* uib);
    using Container = BufferInterfaceBlock;
    static filamat::ChunkType const tag = filamat::MaterialUib;
};

struct ChunkSamplerInterfaceBlock {
    static bool unflatten(filaflat::Unflattener& unflattener, SamplerInterfaceBlock* sib);
    using Container = SamplerInterfaceBlock;
    static filamat::ChunkType const tag = filamat::MaterialSib;
};

struct ChunkSubpassInterfaceBlock {
    static bool unflatten(filaflat::Unflattener& unflattener, SubpassInfo* sib);
    using Container = SubpassInfo;
    static filamat::ChunkType const tag = filamat::MaterialSubpass;
};

struct ChunkBindingUniformInfo {
    static bool unflatten(filaflat::Unflattener& unflattener,
            MaterialParser::BindingUniformInfoContainer* bindingUniformInfo);
    using Container = MaterialParser::BindingUniformInfoContainer;
    static filamat::ChunkType const tag = filamat::MaterialBindingUniformInfo;
};

struct ChunkAttributeInfo {
    static bool unflatten(filaflat::Unflattener& unflattener,
            MaterialParser::AttributeInfoContainer* attributeInfoContainer);
    using Container = MaterialParser::AttributeInfoContainer;
    static filamat::ChunkType const tag = filamat::MaterialAttributeInfo;
};

struct ChunkDescriptorBindingsInfo {
    static bool unflatten(filaflat::Unflattener& unflattener,
            MaterialParser::DescriptorBindingsContainer* container);
    using Container = MaterialParser::DescriptorBindingsContainer;
    static filamat::ChunkType const tag = filamat::MaterialDescriptorBindingsInfo;
};

struct ChunkDescriptorSetLayoutInfo {
    static bool unflatten(filaflat::Unflattener& unflattener,
            MaterialParser::DescriptorSetLayoutContainer* container);
    using Container = MaterialParser::DescriptorSetLayoutContainer;
    static filamat::ChunkType const tag = filamat::MaterialDescriptorSetLayoutInfo;
};

struct ChunkMaterialConstants {
    static bool unflatten(filaflat::Unflattener& unflattener,
            utils::FixedCapacityVector<MaterialConstant>* materialConstants);
    using Container = utils::FixedCapacityVector<MaterialConstant>;
    static filamat::ChunkType const tag = filamat::MaterialConstants;
};

struct ChunkMaterialPushConstants {
    static bool unflatten(filaflat::Unflattener& unflattener, utils::CString* structVarName,
            utils::FixedCapacityVector<MaterialPushConstant>* materialPushConstants);
};

} // namespace filament

#endif // TNT_FILAMENT_MATERIALPARSER_H
