/*
 * Copyright (C) 2025 The Android Open Source Project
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
#ifndef TNT_FILAMENT_MATERIALDEFINITION_H
#define TNT_FILAMENT_MATERIALDEFINITION_H

#include "DynamicSpecConstKey.h"
#include "ProgramSpecialization.h"

#include "ds/DescriptorSetLayout.h"

#include <private/filament/BufferInterfaceBlock.h>
#include <private/filament/ConstantInfo.h>
#include <private/filament/EngineEnums.h>
#include <private/filament/SamplerInterfaceBlock.h>
#include <private/filament/SubpassInfo.h>
#include <private/filament/Variant.h>

#include <filament/MaterialEnums.h>

#include <backend/DriverApiForward.h>
#include <backend/DriverEnums.h>
#include <backend/Program.h>

#include <utils/compiler.h>

#include <tsl/robin_set.h>

#include <array>
#include <mutex>

#include <stddef.h>

namespace filament {

class FEngine;
class MaterialParser;
class ProgramSlotMap;

/** A MaterialDefinition is a parsed, unmarshalled material file, containing no state.
 *
 * Given that this is a pure read-only class, nearly all members are public without getters.
 */
struct MaterialDefinition {
    using BlendingMode = filament::BlendingMode;
    using Shading = filament::Shading;
    using Interpolation = filament::Interpolation;
    using VertexDomain = filament::VertexDomain;
    using TransparencyMode = filament::TransparencyMode;
    using CullingMode = backend::CullingMode;

    using AttributeInfoContainer = utils::FixedCapacityVector<std::pair<utils::CString, uint8_t>>;

    using BindingUniformInfoContainer = utils::FixedCapacityVector<
        std::tuple<uint8_t, utils::CString, backend::Program::UniformInfo>>;

    // public only due to std::make_unique().
    MaterialDefinition(FEngine& engine, std::unique_ptr<MaterialParser> parser,
            SamplerInterfaceBlock samplerInterfaceBlock,
            BufferInterfaceBlock uniformInterfaceBlock);

    // Free GPU resources owned by this MaterialDefinition.
    void terminate(FEngine& engine);

    // Creates the program for the material's given variant at the backend level. This function
    // unconditionally compiles the program, ignoring the cache.
    backend::Handle<backend::HwProgram> compileProgram(FEngine& engine,
            MaterialParser const& parser, ProgramSpecialization const& specialization,
            backend::CompilerPriorityQueue priorityQueue) const noexcept;

    // Returns a compiled program. It first consults MaterialCache, and only calls compileProgram()
    // when there is a cache miss.
    //
    // Must be called outside of backend render pass.
    // Must be called before Material::getProgram().
    backend::Handle<backend::HwProgram> prepareProgram(FEngine& engine, backend::DriverApi& driver,
            MaterialParser const& parser, ProgramSpecialization const& specialization,
            backend::CompilerPriorityQueue priorityQueue) const;

    void acquirePrograms(FEngine& engine,
            utils::Slice<backend::Handle<backend::HwProgram>> programCache,
            MaterialParser const& parser,
            utils::Slice<const backend::Program::SpecializationConstant> specializationConstants,
            bool isDefaultMaterial) const;

    void releasePrograms(FEngine& engine,
            utils::Slice<backend::Handle<backend::HwProgram>> programCache,
            MaterialParser const& parser,
            utils::Slice<const backend::Program::SpecializationConstant> specializationConstants,
            bool isDefaultMaterial) const;

    MaterialParser const& getMaterialParser() const noexcept { return *mMaterialParser; }

    utils::Slice<const Variant> getVariants() const noexcept;
    utils::Slice<const Variant> getDepthVariants() const noexcept;

    static utils::Slice<const Variant> getVariantsFor(MaterialDomain materialDomain,
            bool isVariantLit) noexcept;
    static utils::Slice<const Variant> getDepthVariantsFor(MaterialDomain materialDomain) noexcept;

    ProgramSlotMap const& getProgramSlotMap() const noexcept {
        assert_invariant(mProgramSlotMap);
        return *mProgramSlotMap;
    }

    // Checks whether a given combination of Variant and DynamicSpecConstKey produces a valid and
    // compiled shader program for this material under the specified shader model and platform
    // capabilities.
    bool isValidProgram(Variant const variant, DynamicSpecConstKey const specKey,
            backend::ShaderModel const sm, bool isStereoSupported) const noexcept;

    // Checks that `variant` belongs to this material domain's key space.
    //
    // Only MaterialDomain::SURFACE interprets the variant key as a bitfield of surface variant
    // bits; the other domains use a plain index (e.g. PostProcessVariant) drawn from a much
    // smaller space. Passing a variant from the wrong domain makes every Variant predicate
    // silently meaningless, so this is the precondition to assert wherever the two meet.
    bool isVariantValidForDomain(Variant const variant) const noexcept {
        switch (materialDomain) {
            case MaterialDomain::SURFACE:
                return variant.key < VARIANT_COUNT;
            case MaterialDomain::POST_PROCESS:
                return variant.key < POST_PROCESS_VARIANT_COUNT;
            case MaterialDomain::COMPUTE:
                return variant.key == 0;
            default:
                return false;
        }
    }

    // Domain-aware variant predicates.
    //
    // The Variant:: predicates all encode MaterialDomain::SURFACE semantics; evaluating them on a
    // variant from another domain yields a silently meaningless answer (e.g. the post-process key
    // 1 has the STE bit set, so Variant::isStereoVariant() reports it as a stereo variant). Prefer
    // these accessors over calling Variant:: directly: they resolve to the surface semantics only
    // when this material actually has them, and are inert otherwise.
    bool hasSurfaceVariants() const noexcept {
        return materialDomain == MaterialDomain::SURFACE;
    }

    bool isValidDepthVariant(Variant const variant) const noexcept {
        return hasSurfaceVariants() && Variant::isValidDepthVariant(variant);
    }

    bool isSSRVariant(Variant const variant) const noexcept {
        return hasSurfaceVariants() && Variant::isSSRVariant(variant);
    }

    bool isStereoVariant(Variant const variant) const noexcept {
        return hasSurfaceVariants() && Variant::isStereoVariant(variant);
    }

    bool isShadowSampler2DVariant(Variant const variant) const noexcept {
        return hasSurfaceVariants() && Variant::isShadowSampler2DVariant(variant);
    }

    bool isDepthMomentsVariant(Variant const variant) const noexcept {
        return hasSurfaceVariants() && Variant::isDepthMomentsVariant(variant);
    }

    bool isSharedVariant(Variant const variant, bool const isDefaultMaterial) const noexcept {
        // The default material explicitly filters VSM variants to reduce binary size, so it cannot
        // provide the MNT | DEP variant as a shared program.
        return !isDefaultMaterial && !hasCustomDepthShader &&
               isValidDepthVariant(variant) &&
               !isDepthMomentsVariant(variant);
    }

    bool isMotionVectorsVariant(Variant const variant) const noexcept {
        return hasSurfaceVariants() && Variant::isMotionVectorsVariant(variant);
    }

    // The user variant filter mask clears surface variant bits, so it must not be applied to a
    // key that isn't a surface variant bitfield -- doing so silently maps valid variants of the
    // other domains onto a different key.
    Variant filterUserVariant(Variant const variant,
            UserVariantFilterMask const filterMask) const noexcept {
        return hasSurfaceVariants() ? Variant::filterUserVariant(variant, filterMask) : variant;
    }

    bool isFogSupported() const noexcept {
        return !(variantFilterMask & UserVariantFilterMask(UserVariantFilterBit::FOG));
    }

    bool isShadowReceiverSupported() const noexcept {
        return !(variantFilterMask & UserVariantFilterMask(UserVariantFilterBit::SHADOW_RECEIVER));
    }

    bool isVsmSupported() const noexcept {
        return !(variantFilterMask & UserVariantFilterMask(UserVariantFilterBit::VSM));
    }

    // True if this material includes S2D shaders (used by non-PCF views; omitted on ESSL 1.0).
    bool isShadowSampler2DSupported() const noexcept {
        return hasShadowSampler2DVariant;
    }

    struct ProgramKey {
        Variant variant;
        DynamicSpecConstKey specKey;
    };

    // Variant and specKey bits this material supports for one kind of variant.
    struct ProgramKeyMask {
        Variant::type_t variant;
        DynamicSpecConstKey::type_t specKey;
    };

    // Maps the program key requested by a view and a renderable to the program this material
    // has for it. Only clears bits.
    ProgramKey resolveProgram(Variant const variant,
            DynamicSpecConstKey const specKey) const noexcept {
        ProgramKeyMask const mask = programKeyMasks[getProgramKeyMaskIndex(variant)];
        return { variant & mask.variant, filterProgramSpecKey(specKey, mask) };
    }

    // Rebuilds programKeyMasks. The constructor calls it. Call it again after changing
    // materialDomain, isVariantLit, variantFilterMask or hasShadowSampler2DVariant (only tests
    // do), otherwise resolveProgram() and isValidProgram() keep using the old masks.
    void updateProgramKeyMasks() noexcept;

    backend::DescriptorSetLayout const& getPerViewDescriptorSetLayoutDescription(
            Variant const variant, bool useS2dDescriptorSetLayout) const noexcept;

    // Keep track of the definitions of the descriptor set layouts, as these
    // may be used by some backends in parallel compilation of programs.
    backend::DescriptorSetLayout perViewDescriptorSetLayoutPcfDescription;
    backend::DescriptorSetLayout perViewDescriptorSetLayoutS2dDescription;
    backend::DescriptorSetLayout descriptorSetLayoutDescription;

    // try to order by frequency of use
    filament::DescriptorSetLayout perViewDescriptorSetLayoutPcf;
    filament::DescriptorSetLayout perViewDescriptorSetLayoutS2d;
    filament::DescriptorSetLayout descriptorSetLayout;
    backend::Program::DescriptorSetInfo programDescriptorBindings;

    backend::RasterState rasterState;
    TransparencyMode transparencyMode = TransparencyMode::DEFAULT;
    bool isVariantLit = false;
    backend::FeatureLevel featureLevel = backend::FeatureLevel::FEATURE_LEVEL_1;
    Shading shading = Shading::UNLIT;

    BlendingMode blendingMode = BlendingMode::OPAQUE;
    std::array<backend::BlendFunction, 4> customBlendFunctions = {};
    Interpolation interpolation = Interpolation::SMOOTH;
    VertexDomain vertexDomain = VertexDomain::OBJECT;
    MaterialDomain materialDomain = MaterialDomain::SURFACE;
    CullingMode cullingMode = CullingMode::NONE;
    AttributeBitset requiredAttributes;
    UserVariantFilterMask variantFilterMask = 0;
    RefractionMode refractionMode = RefractionMode::NONE;
    RefractionType refractionType = RefractionType::SOLID;
    ReflectionMode reflectionMode = ReflectionMode::DEFAULT;
    uint64_t materialProperties = 0;
    uint8_t perViewLayoutIndex = 0;

    float maskThreshold = 0.4f;
    float specularAntiAliasingVariance = 0.0f;
    float specularAntiAliasingThreshold = 0.0f;

    bool doubleSided = false;
    bool doubleSidedCapability = false;
    bool hasShadowMultiplier = false;
    bool hasCustomDepthShader = false;
    bool hasShadowSampler2DVariant = false;
    bool specularAntiAliasing = false;
    bool instanced = false;

    // Indexed by getProgramKeyMaskIndex(). Derived from the fields above, see
    // updateProgramKeyMasks().
    std::array<ProgramKeyMask, 3> programKeyMasks = {};

    SamplerInterfaceBlock samplerInterfaceBlock;
    BufferInterfaceBlock uniformInterfaceBlock;
    SubpassInfo subpassInfo;
    tsl::robin_set<std::string_view> parameterNames;

    BindingUniformInfoContainer bindingUniformInfo;
    AttributeInfoContainer attributeInfo;

    // Constants defined by this material. Does not include reserved constants.
    utils::FixedCapacityVector<MaterialConstant> materialConstants;
    // A map from the Constant name to the materialConstants index.
    std::unordered_map<std::string_view, uint32_t> specializationConstantsNameToIndex;
    // A list of default values for spec constants. Includes reserved constants.
    utils::FixedCapacityVector<backend::Program::SpecializationConstant> specializationConstants;

    // current push constants for the HwProgram
    std::array<utils::FixedCapacityVector<backend::Program::PushConstant>,
            backend::Program::SHADER_TYPE_COUNT>
            pushConstants;

    utils::CString name;

    utils::CString const& getSource() const noexcept;

    // Keys the program cache. Ids are never reused, so a stale program entry can't match a new
    // definition. Reloading the same content after its definition is freed gets a new id.
    uint64_t const uniqueId;

private:
    friend class MaterialCache;
    friend class FMaterial; // for onEditCallback

    static std::unique_ptr<MaterialParser> createParser(backend::Backend const backend,
            utils::FixedCapacityVector<backend::ShaderLanguage> languages,
            const void* UTILS_NONNULL data, size_t size, bool copyPayload = true);

    static std::unique_ptr<MaterialDefinition> create(FEngine& engine,
            std::unique_ptr<MaterialParser> parser);

    // Returns false if this material uses more textures or samplers than the current device
    // supports in a shader stage. This depends on the backend (e.g. the cost of an external
    // sampler) and on the device, so it can't be validated when the material is compiled.
    // Only called when the material.check_device_sampler_limits feature flag is set.
    bool checkSamplerLimits(FEngine& engine) const noexcept;

    // Returns the programKeyMasks index for a requested variant:
    //   0: depth and SSR variants
    //   1: standard variants
    //   2: standard variants with S2D
    // ANDing the requested key with that mask gives the program this material has for it,
    // see resolveProgram(). Branch-free because it runs per primitive.
    static constexpr size_t getProgramKeyMaskIndex(Variant const variant) noexcept {
        return size_t(Variant::isValidStandardVariant(variant)) *
               (1 + size_t(Variant::isShadowSampler2DVariant(variant)));
    }

    static constexpr DynamicSpecConstKey filterProgramSpecKey(DynamicSpecConstKey specKey,
            ProgramKeyMask const mask) noexcept {
        using Key = DynamicSpecConstKey;
        static_assert(Key::DIRECTIONAL_LIGHTING >> 1 == Key::EXTRA_DIRECTIONAL_LIGHTS);
        specKey = specKey & mask.specKey;
        // Extra directional lights need directional lighting.
        return specKey & Key::type_t(~Key::EXTRA_DIRECTIONAL_LIGHTS |
                ((specKey.key & Key::DIRECTIONAL_LIGHTING) >> 1));
    }

    // Clears specKey bits unsupported by this material. Must only clear bits
    // (assumed by isValidProgram()).
    DynamicSpecConstKey filterProgramSpecKey(Variant const variant,
            DynamicSpecConstKey const specKey) const noexcept {
        return filterProgramSpecKey(specKey, programKeyMasks[getProgramKeyMaskIndex(variant)]);
    }

    void processMain();
    void processParameterNames();
    void processBlendingMode();
    void processSpecializationConstants(FEngine& engine);
    void processPushConstants();
    void processDescriptorSets(FEngine& engine);

    backend::Program getSurfaceProgram(FEngine& engine, MaterialParser const& parser,
            ProgramSpecialization const& specialization) const noexcept;

    backend::Program getProgramWithVariants(FEngine const& engine, MaterialParser const& parser,
            ProgramSpecialization const& specialization, Variant vertexVariant,
            Variant fragmentVariant) const;

    std::unique_ptr<MaterialParser> mMaterialParser;
    // Non-owning; owned by FEngine's MaterialCache and set in the constructor.
    ProgramSlotMap const* UTILS_NULLABLE mProgramSlotMap = nullptr;
    mutable std::once_flag mSourceOnce;
    mutable utils::CString mSource;
};

} // namespace filament

#endif  // TNT_FILAMENT_MATERIALDEFINITION_H
