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

#include "MaterialDefinition.h"

#include "Froxelizer.h"
#include "LocalProgramCache.h"
#include "MaterialCache.h"
#include "MaterialParser.h"
#include "ProgramSlotMap.h"

#include "details/Engine.h"
#include "details/Material.h"

#include "ds/ColorPassDescriptorSet.h"

#include <private/filament/DescriptorSets.h>
#include <private/filament/EngineEnums.h>
#include <private/filament/PushConstantInfo.h>
#include <private/filament/SubpassInfo.h>

#include <filament/MaterialEnums.h>

#include <filaflat/ChunkContainer.h>

#include <backend/DriverEnums.h>

#include <utils/Logger.h>
#include <utils/Panic.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <utility>

namespace filament {

using namespace backend;
using namespace utils;

std::unique_ptr<MaterialParser> MaterialDefinition::createParser(Backend const backend,
        FixedCapacityVector<ShaderLanguage> languages, const void* data, size_t size,
        bool const copyPayload) {
    // unique_ptr so we don't leak MaterialParser on failures below
    auto materialParser = std::make_unique<MaterialParser>(languages, data, size, copyPayload);

    MaterialParser::ParseResult const materialResult = materialParser->parse();

    CString name;
    materialParser->getName(&name);
    if (UTILS_UNLIKELY(materialResult == MaterialParser::ParseResult::ERROR_MISSING_BACKEND)) {
        CString languageNames;
        for (auto it = languages.begin(); it != languages.end(); ++it) {
            languageNames.append(CString{shaderLanguageToString(*it)});
            if (std::next(it) != languages.end()) {
                languageNames.append(", ");
            }
        }

        FILAMENT_CHECK_POSTCONDITION(
                materialResult != MaterialParser::ParseResult::ERROR_MISSING_BACKEND)
                << "the material " << name.c_str_safe() << " was not built for any of the " << to_string(backend)
                << " backend's supported shader languages (" << languageNames.c_str() << ")\n";
    }

    if (backend == Backend::NOOP) {
        return materialParser;
    }

    FILAMENT_CHECK_POSTCONDITION(materialResult == MaterialParser::ParseResult::SUCCESS)
            << "could not parse the material package for material " << name.c_str_safe();

    uint32_t version = 0;
    materialParser->getMaterialVersion(&version);
    FILAMENT_CHECK_POSTCONDITION(version == MATERIAL_VERSION)
            << "Material version mismatch. Expected " << MATERIAL_VERSION << " but received "
            << version << " for material " << name.c_str_safe();

    assert_invariant(backend != Backend::DEFAULT && "Default backend has not been resolved.");

    return materialParser;
}

std::unique_ptr<MaterialDefinition> MaterialDefinition::create(FEngine& engine,
        std::unique_ptr<MaterialParser> parser) {
    MaterialDomain materialDomain{};
    if (!parser->getMaterialDomain(&materialDomain)) {
        LOG(ERROR) << "Material package is missing its material domain.";
        return nullptr;
    }
    switch (materialDomain) {
        case MaterialDomain::SURFACE:
        case MaterialDomain::POST_PROCESS:
        case MaterialDomain::COMPUTE:
            break;
        default:
            LOG(ERROR) << "Invalid material domain: " << static_cast<uint32_t>(materialDomain);
            return nullptr;
    }

    // Try checking CRC32 value for the package and skip if it's unavailable.
    if (downcast(engine).features.material.check_crc32_after_loading) {
        uint32_t parsedCrc32 = 0;
        parser->getMaterialCrc32(&parsedCrc32);

        uint32_t const expectedCrc32 = parser->computeCrc32();

        if (parsedCrc32 != expectedCrc32) {
            CString name;
            parser->getName(&name);
            LOG(ERROR) << "The material '" << name.c_str_safe()
                       << "' is corrupted: crc32_expected=" << expectedCrc32
                       << ", crc32_parsed=" << parsedCrc32;
            return nullptr;
        }
    }

    // processDescriptorSets() only asserts on these, which is compiled out in release builds.
    MaterialParser::DescriptorSetLayoutContainer descriptorSetLayout;
    if (!parser->getDescriptorSetLayout(&descriptorSetLayout)) {
        CString name;
        parser->getName(&name);
        LOG(ERROR) << "The material '" << name.c_str_safe()
                   << "' has an invalid descriptor set layout.";
        return nullptr;
    }

    MaterialParser::DescriptorBindingsContainer descriptorBindings;
    if (!parser->getDescriptorBindings(&descriptorBindings)) {
        CString name;
        parser->getName(&name);
        LOG(ERROR) << "The material '" << name.c_str_safe()
                   << "' has invalid descriptor bindings.";
        return nullptr;
    }

    SamplerInterfaceBlock samplerInterfaceBlock;
    if (!parser->getSIB(&samplerInterfaceBlock)) {
        CString name;
        parser->getName(&name);
        LOG(ERROR) << "The material '" << name.c_str_safe()
                   << "' has an invalid sampler interface block.";
        return nullptr;
    }

    BufferInterfaceBlock uniformInterfaceBlock;
    if (!parser->getUIB(&uniformInterfaceBlock)) {
        CString name;
        parser->getName(&name);
        LOG(ERROR) << "The material '" << name.c_str_safe()
                   << "' has an invalid uniform interface block.";
        return nullptr;
    }

    // ChunkDescriptorBindingsInfo and ChunkDescriptorSetLayoutInfo are independent chunks.
    // Every binding declared for the program's per-material set must exist in the layout with
    // the same type.
    auto const& layoutDescriptors = descriptorSetLayout.descriptors;
    for (auto const& binding : descriptorBindings[+DescriptorSetBindingPoints::PER_MATERIAL]) {
        bool const found = std::any_of(layoutDescriptors.begin(), layoutDescriptors.end(),
                [&binding](DescriptorSetLayoutDescriptor const& d) {
                    return d.binding == binding.binding && d.type == binding.type;
                });
        if (!found) {
            CString name;
            parser->getName(&name);
            LOG(ERROR) << "The material '" << name.c_str_safe()
                       << "' has a descriptor binding (" << +binding.binding
                       << ") that does not match its descriptor set layout.";
            return nullptr;
        }
    }

    // MaterialSib and MaterialDescriptorSetLayoutInfo are independent chunks, so cross-check them.
    for (auto const& sampler : samplerInterfaceBlock.getSamplerInfoList()) {
        DescriptorType const expectedType =
                descriptor_sets::getDescriptorType(sampler.type, sampler.format);
        bool const found = std::any_of(layoutDescriptors.begin(), layoutDescriptors.end(),
                [&sampler, expectedType](DescriptorSetLayoutDescriptor const& d) {
                    return d.binding == sampler.binding && d.type == expectedType;
                });
        if (!found) {
            CString name;
            parser->getName(&name);
            LOG(ERROR) << "The material '" << name.c_str_safe()
                       << "' has a sampler binding (" << +sampler.binding
                       << ") that does not match its descriptor set layout.";
            return nullptr;
        }
    }

    // Vulkan materials with a subpass input used to be built without a descriptor for that input,
    // whose binding was also the one of the uniform buffer. Their version is the current one, so
    // they can only be recognized by their layout. The other backends don't need the descriptor.
    SubpassInfo subpass;
    if (engine.getBackend() == Backend::VULKAN && parser->getSubpasses(&subpass) &&
            subpass.isValid) {
        bool const found = std::any_of(layoutDescriptors.begin(), layoutDescriptors.end(),
                [&subpass](DescriptorSetLayoutDescriptor const& d) {
                    return d.binding == subpass.binding &&
                            d.type == DescriptorType::INPUT_ATTACHMENT &&
                            any(d.stageFlags & ShaderStageFlags::FRAGMENT);
                });
        if (!found) {
            CString name;
            parser->getName(&name);
            LOG(ERROR) << "The material '" << name.c_str_safe()
                       << "' has a subpass input without a descriptor. It must be recompiled with "
                          "the latest version of matc.";
            return nullptr;
        }
    }

    // processBlendingMode() copies these into RasterState, which the backends trust.
    BlendingMode blendingMode = BlendingMode::OPAQUE;
    parser->getBlendingMode(&blendingMode);
    std::array<BlendFunction, 4> customBlendFunctions{};
    if (blendingMode == BlendingMode::CUSTOM &&
            !parser->getCustomBlendFunction(&customBlendFunctions)) {
        CString name;
        parser->getName(&name);
        LOG(ERROR) << "The material '" << name.c_str_safe()
                   << "' has an invalid custom blend function.";
        return nullptr;
    }

    uint32_t v = 0;
    parser->getShaderModels(&v);
    bitset32 shaderModels;
    shaderModels.setValue(v);

    ShaderModel const shaderModel = downcast(engine).getShaderModel();
    if (!shaderModels.test(static_cast<uint32_t>(shaderModel))) {
        CString name;
        parser->getName(&name);
        char shaderModelsString[16];
        snprintf(shaderModelsString, sizeof(shaderModelsString), "%#x", shaderModels.getValue());
        LOG(ERROR) << "The material '" << name.c_str_safe() << "' was not built for "
                   << to_string(shaderModel) << ".";
        LOG(ERROR) << "Compiled material contains shader models " << shaderModelsString << ".";
        return nullptr;
    }

    // Print a warning if the material's stereo type doesn't align with the engine's
    // setting.
    UserVariantFilterMask variantFilterMask;
    parser->getMaterialVariantFilterMask(&variantFilterMask);
    bool const hasStereoVariants =
            !(variantFilterMask & UserVariantFilterMask(UserVariantFilterBit::STE));
    if (materialDomain == MaterialDomain::SURFACE && hasStereoVariants) {
        StereoscopicType const engineStereoscopicType = engine.getConfig().stereoscopicType;
        // Default materials use multiview, so only check compatibility when stereo is enabled.
        if (engineStereoscopicType != StereoscopicType::NONE) {
            StereoscopicType materialStereoscopicType = StereoscopicType::NONE;
            parser->getStereoscopicType(&materialStereoscopicType);
            if (materialStereoscopicType != engineStereoscopicType) {
                CString name;
                parser->getName(&name);
                LOG(WARNING) << "The stereoscopic type in the compiled material '"
                             << name.c_str_safe() << "' is " << int(materialStereoscopicType)
                             << ", which is not compatible with the engine's setting "
                             << int(engineStereoscopicType) << ".";
            }
        }
    }

    auto definition = std::make_unique<MaterialDefinition>(engine, std::move(parser),
            std::move(samplerInterfaceBlock), std::move(uniformInterfaceBlock));
    if (engine.features.material.check_device_sampler_limits &&
            !definition->checkSamplerLimits(engine)) {
        definition->terminate(engine);
        return nullptr;
    }
    return definition;
}

bool MaterialDefinition::checkSamplerLimits(FEngine& engine) const noexcept {
    // Feature level 0 materials have never been validated. On ES2, samplers that a shader doesn't
    // reference don't consume texture units, so counting the whole layout would reject materials
    // that work in practice on devices with only 8 units (or no vertex texture units at all).
    if (featureLevel == FeatureLevel::FEATURE_LEVEL_0) {
        return true;
    }

    DriverApi& driver = engine.getDriverApi();

    // A sampler descriptor consumes one texture and one sampler, except for external samplers
    // whose cost depends on the backend (e.g. 4 textures and 1 sampler on WebGPU).
    struct Usage {
        size_t textures = 0;
        size_t samplers = 0;
    };
    size_t const externalTextureCost = driver.getExternalTextureCost();
    size_t const externalSamplerCost = driver.getExternalSamplerCost();

    auto const countUsage = [externalTextureCost, externalSamplerCost](
            backend::DescriptorSetLayout const& layout, ShaderStage const stage) {
        Usage usage;
        for (auto const& descriptor : layout.descriptors) {
            if (!DescriptorSetLayoutDescriptor::isSampler(descriptor.type) ||
                    !hasShaderType(descriptor.stageFlags, stage)) {
                continue;
            }
            bool const isExternal = descriptor.type == DescriptorType::SAMPLER_EXTERNAL;
            // count is unset (0) for non-array descriptors.
            size_t const count = std::max<size_t>(descriptor.count, 1);
            usage.textures += count * (isExternal ? externalTextureCost : 1);
            usage.samplers += count * (isExternal ? externalSamplerCost : 1);
        }
        return usage;
    };

    // Filament itself doesn't support more than the per-stage maximum of the highest feature
    // level. This also keeps the total within MAX_SAMPLER_COUNT, which sizes some backend tables
    // (e.g. the GL texture units).
    constexpr auto caps = FEATURE_LEVEL_CAPS[+FeatureLevel::FEATURE_LEVEL_3];
    static_assert(caps.MAX_VERTEX_SAMPLER_COUNT + caps.MAX_FRAGMENT_SAMPLER_COUNT <=
            MAX_SAMPLER_COUNT);

    for (ShaderStage const stage : { ShaderStage::VERTEX, ShaderStage::FRAGMENT }) {
        bool const isVertex = stage == ShaderStage::VERTEX;
        size_t const filamentMax =
                isVertex ? caps.MAX_VERTEX_SAMPLER_COUNT : caps.MAX_FRAGMENT_SAMPLER_COUNT;

        // Every program uses the PER_RENDERABLE layout (morphing and skinning samplers) and a
        // PER_VIEW layout. For the latter, the color pass uses the largest one; its PCF and VSM
        // versions only differ by the type of the shadow map sampler, so either can be used here.
        Usage const perViewUsage = countUsage(perViewDescriptorSetLayoutPcfDescription, stage);
        Usage const perRenderableUsage =
                countUsage(descriptor_sets::getPerRenderableLayout(), stage);
        Usage const engineUsage = {
            .textures = perViewUsage.textures + perRenderableUsage.textures,
            .samplers = perViewUsage.samplers + perRenderableUsage.samplers,
        };
        Usage const materialUsage = countUsage(descriptorSetLayoutDescription, stage);

        auto const fits = [&](char const* resource, size_t const engineCount,
                size_t const materialCount, size_t const deviceMax, size_t const externalCost) {
            size_t const maxCount = std::min(deviceMax, filamentMax);
            if (UTILS_LIKELY(engineCount + materialCount <= maxCount)) {
                return true;
            }
            LOG(ERROR) << "The material '" << name.c_str_safe() << "' needs " << materialCount
                       << (isVertex ? " vertex " : " fragment ") << resource << "s, but only "
                       << (maxCount > engineCount ? maxCount - engineCount : 0)
                       << " are available on this device (" << engineCount << " of " << maxCount
                       << " are used by Filament, and each external sampler uses "
                       << externalCost << " " << resource << "s).";
            return false;
        };

        if (UTILS_UNLIKELY(
                !fits("texture", engineUsage.textures, materialUsage.textures,
                        driver.getMaxTextureCount(stage), externalTextureCost) ||
                !fits("sampler", engineUsage.samplers, materialUsage.samplers,
                        driver.getMaxSamplerCount(stage), externalSamplerCost))) {
            for (auto const& sampler : samplerInterfaceBlock.getSamplerInfoList()) {
                LOG(ERROR) << "\"" << sampler.name.c_str() << "\" " << to_string(sampler.type);
            }
            return false;
        }
    }
    return true;
}

void MaterialDefinition::terminate(FEngine& engine) {
    DriverApi& driver = engine.getDriverApi();
    perViewDescriptorSetLayoutPcf.terminate(engine.getDescriptorSetLayoutFactory(), driver);
    perViewDescriptorSetLayoutS2d.terminate(engine.getDescriptorSetLayoutFactory(), driver);
    descriptorSetLayout.terminate(engine.getDescriptorSetLayoutFactory(), driver);
}

MaterialDefinition::MaterialDefinition(FEngine& engine,
        std::unique_ptr<MaterialParser> materialParser,
        SamplerInterfaceBlock sib, BufferInterfaceBlock uib)
        : samplerInterfaceBlock(std::move(sib)),
          uniformInterfaceBlock(std::move(uib)),
          uniqueId(engine.getMaterialCache().allocateDefinitionId()),
          mMaterialParser(std::move(materialParser)) {

    processMain();
    processBlendingMode();
    processSpecializationConstants(engine);
    processPushConstants();
    processDescriptorSets(engine);

    hasShadowSampler2DVariant = hasSurfaceVariants() &&
            mMaterialParser->hasShader(engine.getShaderModel(),
                    Variant{ Variant::S2D }, ShaderStage::FRAGMENT);

    updateProgramKeyMasks();
}

void MaterialDefinition::updateProgramKeyMasks() noexcept {
    using Key = DynamicSpecConstKey;
    bool const isSurface = hasSurfaceVariants();
    bool const isLit = isSurface && isVariantLit;

    Key::type_t specKey = 0;
    if (isSurface && isFogSupported()) {
        specKey |= Key::FOG;
    }
    if (isLit) {
        specKey |= Key::DYNAMIC_LIGHTING | Key::DIRECTIONAL_LIGHTING |
                   Key::EXTRA_DIRECTIONAL_LIGHTS;
    }
    Key::type_t const shadowReceiver =
            isLit && isShadowReceiverSupported() ? Key::SHADOW_RECEIVER : Key::type_t(0);

    // Unlit materials have no lighting variants.
    Variant::type_t const variant =
            isVariantLit ? Variant::type_t(~0u) : Variant::UNLIT_MASK;

    // Depth and SSR variants keep their variant and take no dynamic spec constants.
    programKeyMasks[0] = { Variant::type_t(~0u), 0 };
    programKeyMasks[1] = { variant, Key::type_t(specKey | shadowReceiver) };
    programKeyMasks[2] = programKeyMasks[1];
    if (!isShadowSampler2DSupported()) {
        // Fall back to the regular program without shadows (ESSL 1.0).
        programKeyMasks[2] = { Variant::type_t(variant & ~Variant::S2D), specKey };
    } else if (!isVsmSupported()) {
        // S2D programs compiled with variantFilter: [vsm] have no shadowing code.
        programKeyMasks[2].specKey = specKey;
    }
}

void MaterialDefinition::processMain() {
    UTILS_UNUSED_IN_RELEASE bool const nameOk = mMaterialParser->getName(&name);
    assert_invariant(nameOk);

    featureLevel = [this]() -> FeatureLevel {
        // code written this way so the IDE will complain when/if we add a FeatureLevel
        uint8_t level = 1;
        mMaterialParser->getFeatureLevel(&level);
        assert_invariant(level <= 3);
        FeatureLevel result = FeatureLevel::FEATURE_LEVEL_1;
        switch (FeatureLevel(level)) {
            case FeatureLevel::FEATURE_LEVEL_0:
            case FeatureLevel::FEATURE_LEVEL_1:
            case FeatureLevel::FEATURE_LEVEL_2:
            case FeatureLevel::FEATURE_LEVEL_3:
                result = FeatureLevel(level);
                break;
        }
        return result;
    }();

    UTILS_UNUSED_IN_RELEASE bool success;

    if (UTILS_UNLIKELY(mMaterialParser->getShaderLanguage() == ShaderLanguage::ESSL1)) {
        success = mMaterialParser->getAttributeInfo(&attributeInfo);
        assert_invariant(success);

        success = mMaterialParser->getBindingUniformInfo(&bindingUniformInfo);
        assert_invariant(success);
    }

    // Older materials will not have a subpass chunk; this should not be an error.
    if (!mMaterialParser->getSubpasses(&subpassInfo)) {
        subpassInfo.isValid = false;
    }

    mMaterialParser->getShading(&shading);
    mMaterialParser->getMaterialProperties(&materialProperties);
    mMaterialParser->getInterpolation(&interpolation);
    mMaterialParser->getVertexDomain(&vertexDomain);
    mMaterialParser->getMaterialDomain(&materialDomain);
    mMaterialParser->getMaterialVariantFilterMask(&variantFilterMask);
    mMaterialParser->getRequiredAttributes(&requiredAttributes);
    mMaterialParser->getRefractionMode(&refractionMode);
    mMaterialParser->getRefractionType(&refractionType);
    mMaterialParser->getReflectionMode(&reflectionMode);
    mMaterialParser->getTransparencyMode(&transparencyMode);
    mMaterialParser->getDoubleSided(&doubleSided);
    mMaterialParser->getCullingMode(&cullingMode);
    mMaterialParser->getInstanced(&instanced);

    if (shading == Shading::UNLIT) {
        mMaterialParser->hasShadowMultiplier(&hasShadowMultiplier);
    }

    isVariantLit = shading != Shading::UNLIT || hasShadowMultiplier;

    if (UTILS_UNLIKELY(materialDomain == MaterialDomain::COMPUTE)) {
        // TODO: implement MaterialDomain::COMPUTE
        Variant const computeVariants[] = { Variant{ 0 } };
        mProgramSlotMap = ProgramSlotMap({ computeVariants, 1 }, {}, materialDomain, false);
    } else {
        mProgramSlotMap = ProgramSlotMap(getVariants(), getDepthVariants(), materialDomain,
                isVariantLit);
    }

    // color write
    bool colorWrite = false;
    mMaterialParser->getColorWrite(&colorWrite);
    rasterState.colorWrite = colorWrite;

    // depth test
    bool depthTest = false;
    mMaterialParser->getDepthTest(&depthTest);
    rasterState.depthFunc = depthTest ? RasterState::DepthFunc::GE : RasterState::DepthFunc::A;

    // if doubleSided() was called we override culling()
    bool doubleSideSet = false;
    mMaterialParser->getDoubleSidedSet(&doubleSideSet);
    if (doubleSideSet) {
        doubleSidedCapability = true;
        rasterState.culling = doubleSided ? CullingMode::NONE : cullingMode;
    } else {
        rasterState.culling = cullingMode;
    }

    // specular anti-aliasing
    mMaterialParser->hasSpecularAntiAliasing(&specularAntiAliasing);
    if (specularAntiAliasing) {
        mMaterialParser->getSpecularAntiAliasingVariance(&specularAntiAliasingVariance);
        mMaterialParser->getSpecularAntiAliasingThreshold(&specularAntiAliasingThreshold);
    }

    mMaterialParser->hasCustomDepthShader(&hasCustomDepthShader);

    bool const isLit = isVariantLit || hasShadowMultiplier;
    bool const isSSR = reflectionMode == ReflectionMode::SCREEN_SPACE ||
            refractionMode == RefractionMode::SCREEN_SPACE;
    bool const hasFog = isFogSupported();

    perViewLayoutIndex = ColorPassDescriptorSet::getIndex(isLit, isSSR, hasFog);

    processParameterNames();
}

utils::CString const& MaterialDefinition::getSource() const noexcept {
    std::call_once(mSourceOnce, [this] {
        mMaterialParser->getSourceShader(&mSource);
    });
    return mSource;
}

void MaterialDefinition::processParameterNames() {
    size_t const parameterCount = uniformInterfaceBlock.getFieldInfoList().size() +
            samplerInterfaceBlock.getSamplerInfoList().size() +
            (subpassInfo.isValid ? 1 : 0);
    parameterNames.reserve(parameterCount);

    for (auto const& field : uniformInterfaceBlock.getFieldInfoList()) {
        parameterNames.insert({ field.name.data(), field.name.size() });
    }
    for (auto const& sampler : samplerInterfaceBlock.getSamplerInfoList()) {
        parameterNames.insert({ sampler.name.data(), sampler.name.size() });
    }
    if (subpassInfo.isValid) {
        parameterNames.insert({ subpassInfo.name.data(), subpassInfo.name.size() });
    }
}

void MaterialDefinition::processBlendingMode() {
    mMaterialParser->getBlendingMode(&blendingMode);

    if (blendingMode == BlendingMode::MASKED) {
        mMaterialParser->getMaskThreshold(&maskThreshold);
    }

    if (blendingMode == BlendingMode::CUSTOM) {
        // create() rejects materials where this fails.
        UTILS_UNUSED_IN_RELEASE bool const success =
                mMaterialParser->getCustomBlendFunction(&customBlendFunctions);
        assert_invariant(success);
    }

    // blending mode
    switch (blendingMode) {
        // Do not change the MASKED behavior without checking for regressions with
        // AlphaBlendModeTest and TextureLinearInterpolationTest, with and without
        // View::BlendMode::TRANSLUCENT.
        case BlendingMode::MASKED:
        case BlendingMode::OPAQUE:
            rasterState.blendFunctionSrcRGB   = BlendFunction::ONE;
            rasterState.blendFunctionSrcAlpha = BlendFunction::ONE;
            rasterState.blendFunctionDstRGB   = BlendFunction::ZERO;
            rasterState.blendFunctionDstAlpha = BlendFunction::ZERO;
            rasterState.depthWrite = true;
            break;
        case BlendingMode::TRANSPARENT:
        case BlendingMode::FADE:
            rasterState.blendFunctionSrcRGB   = BlendFunction::ONE;
            rasterState.blendFunctionSrcAlpha = BlendFunction::ONE;
            rasterState.blendFunctionDstRGB   = BlendFunction::ONE_MINUS_SRC_ALPHA;
            rasterState.blendFunctionDstAlpha = BlendFunction::ONE_MINUS_SRC_ALPHA;
            rasterState.depthWrite = false;
            break;
        case BlendingMode::ADD:
            rasterState.blendFunctionSrcRGB   = BlendFunction::ONE;
            rasterState.blendFunctionSrcAlpha = BlendFunction::ONE;
            rasterState.blendFunctionDstRGB   = BlendFunction::ONE;
            rasterState.blendFunctionDstAlpha = BlendFunction::ONE;
            rasterState.depthWrite = false;
            break;
        case BlendingMode::MULTIPLY:
            rasterState.blendFunctionSrcRGB   = BlendFunction::ZERO;
            rasterState.blendFunctionSrcAlpha = BlendFunction::ZERO;
            rasterState.blendFunctionDstRGB   = BlendFunction::SRC_COLOR;
            rasterState.blendFunctionDstAlpha = BlendFunction::SRC_COLOR;
            rasterState.depthWrite = false;
            break;
        case BlendingMode::SCREEN:
            rasterState.blendFunctionSrcRGB   = BlendFunction::ONE;
            rasterState.blendFunctionSrcAlpha = BlendFunction::ONE;
            rasterState.blendFunctionDstRGB   = BlendFunction::ONE_MINUS_SRC_COLOR;
            rasterState.blendFunctionDstAlpha = BlendFunction::ONE_MINUS_SRC_COLOR;
            rasterState.depthWrite = false;
            break;
        case BlendingMode::CUSTOM:
            rasterState.blendFunctionSrcRGB   = customBlendFunctions[0];
            rasterState.blendFunctionSrcAlpha = customBlendFunctions[1];
            rasterState.blendFunctionDstRGB   = customBlendFunctions[2];
            rasterState.blendFunctionDstAlpha = customBlendFunctions[3];
            rasterState.depthWrite = false;
    }

    // depth write
    bool depthWriteSet = false;
    mMaterialParser->getDepthWriteSet(&depthWriteSet);
    if (depthWriteSet) {
        bool depthWrite = false;
        mMaterialParser->getDepthWrite(&depthWrite);
        rasterState.depthWrite = depthWrite;
    }

    // alpha to coverage
    bool alphaToCoverageSet = false;
    mMaterialParser->getAlphaToCoverageSet(&alphaToCoverageSet);
    if (alphaToCoverageSet) {
        bool alphaToCoverage = false;
        mMaterialParser->getAlphaToCoverage(&alphaToCoverage);
        rasterState.alphaToCoverage = alphaToCoverage;
    } else {
        rasterState.alphaToCoverage = blendingMode == BlendingMode::MASKED;
    }
}

void MaterialDefinition::processSpecializationConstants(FEngine& engine) {
    FEngine::DriverApi& driver = engine.getDriverApi();

    // Older materials won't have a constants chunk, but that's okay.
    mMaterialParser->getConstants(&materialConstants);

    // Initialize the default specialization constant values.
    const int size =
        materialConstants.size() + CONFIG_MAX_INTERNAL_SPEC_CONSTANTS;
    specializationConstants.reserve(size);
    specializationConstants.resize(size);

    specializationConstants[+ReservedSpecializationConstants::BACKEND_FEATURE_LEVEL] =
            int(engine.getSupportedFeatureLevel());

    // Feature level 0 doesn't support instancing.
    specializationConstants[+ReservedSpecializationConstants::CONFIG_MAX_INSTANCES] =
            int((engine.getActiveFeatureLevel() == FeatureLevel::FEATURE_LEVEL_0)
                    ? 1 : CONFIG_MAX_INSTANCES);

    specializationConstants
            [+ReservedSpecializationConstants::CONFIG_STATIC_TEXTURE_TARGET_WORKAROUND] =
                    driver.isWorkaroundNeeded(
                            Workaround::METAL_STATIC_TEXTURE_TARGET_ERROR);

    specializationConstants[+ReservedSpecializationConstants::CONFIG_SRGB_SWAPCHAIN_EMULATION] =
            driver.isWorkaroundNeeded(Workaround::EMULATE_SRGB_SWAPCHAIN);

    // The 16u below denotes the 16 bytes in a uvec4, which is how the froxel buffer is stored.
    specializationConstants[+ReservedSpecializationConstants::CONFIG_FROXEL_BUFFER_HEIGHT] =
            int(Froxelizer::getFroxelBufferByteCount(driver) / 16u);

    specializationConstants[+ReservedSpecializationConstants::CONFIG_POWER_VR_SHADER_WORKAROUNDS] =
            driver.isWorkaroundNeeded(Workaround::POWER_VR_SHADER_WORKAROUNDS);

    specializationConstants[+ReservedSpecializationConstants::CONFIG_DEBUG_DIRECTIONAL_SHADOWMAP] =
            engine.debug.shadowmap.debug_directional_shadowmap;

    specializationConstants[+ReservedSpecializationConstants::CONFIG_DEBUG_FROXEL_VISUALIZATION] =
            engine.debug.lighting.debug_froxel_visualization;

    specializationConstants[+ReservedSpecializationConstants::CONFIG_STEREO_EYE_COUNT] =
            int(engine.getConfig().stereoscopicEyeCount);

    // Actual value set in FMaterial::processSpecializationConstants.
    specializationConstants[+ReservedSpecializationConstants::CONFIG_SH_BANDS_COUNT] = 0;

    // Actual value set in FMaterial::processSpecializationConstants.
    specializationConstants[+ReservedSpecializationConstants::CONFIG_SHADOW_SAMPLING_METHOD] = 0;

    specializationConstants[+ReservedSpecializationConstants::CONFIG_FROXEL_RECORD_BUFFER_HEIGHT] =
            int(Froxelizer::getFroxelRecordBufferByteCount(driver) / 16u);

    specializationConstants[CONFIG_MAX_RESERVED_SPEC_CONSTANTS +
                            +DynamicSpecializationConstants::RUNTIME_CONFIG_HAS_DYNAMIC_LIGHTING] =
            isVariantLit || hasShadowMultiplier;

    specializationConstants[CONFIG_MAX_RESERVED_SPEC_CONSTANTS +
            +DynamicSpecializationConstants::RUNTIME_CONFIG_HAS_EXTRA_DIRECTIONAL_LIGHTS] = false;

    specializationConstants
            [CONFIG_MAX_RESERVED_SPEC_CONSTANTS +
                    +DynamicSpecializationConstants::RUNTIME_CONFIG_HAS_DIRECTIONAL_LIGHTING] =
                    isVariantLit;

    specializationConstants[CONFIG_MAX_RESERVED_SPEC_CONSTANTS +
            +DynamicSpecializationConstants::RUNTIME_CONFIG_HAS_FOG] = false;

    specializationConstants[CONFIG_MAX_RESERVED_SPEC_CONSTANTS +
            +DynamicSpecializationConstants::RUNTIME_CONFIG_HAS_SHADOWING] = false;

    // Initialize the rest of the reserved constants with a dummy value.
    for (size_t i = CONFIG_NEXT_RESERVED_SPEC_CONSTANT; i < CONFIG_MAX_RESERVED_SPEC_CONSTANTS;
            i++) {
        specializationConstants[i] = 0;
    }

    // Initialize the rest of the dynamic constants with a dummy value.
    for (size_t i = CONFIG_NEXT_DYNAMIC_SPEC_CONSTANT;
            i < CONFIG_MAX_RESERVED_SPEC_CONSTANTS + CONFIG_MAX_DYNAMIC_SPEC_CONSTANTS; i++) {
        specializationConstants[i] = 0;
    }

    // Initialize the remaining constants and specializationConstantsNameToIndex.
    for (size_t i = 0, c = materialConstants.size(); i < c; i++) {
        auto& item = materialConstants[i];

        // the key can be a string_view because mMaterialConstant owns the CString
        std::string_view const key{ item.name.data(), item.name.size() };
        specializationConstantsNameToIndex[key] = i;

        // Copy the default value to the corresponding specializationConstants entry.
        const size_t id = CONFIG_MAX_INTERNAL_SPEC_CONSTANTS + i;
        switch (item.type) {
            case ConstantType::INT:
                specializationConstants[id] = item.defaultValue.i;
                break;
            case ConstantType::FLOAT:
                specializationConstants[id] = item.defaultValue.f;
                break;
            case ConstantType::BOOL:
                specializationConstants[id] = item.defaultValue.b;
                break;
        }
    }
}

void MaterialDefinition::processPushConstants() {
    FixedCapacityVector<Program::PushConstant>& vertexConstants = pushConstants[uint8_t(ShaderStage::VERTEX)];
    FixedCapacityVector<Program::PushConstant>& fragmentConstants = pushConstants[uint8_t(ShaderStage::FRAGMENT)];

    CString structVarName;
    FixedCapacityVector<MaterialPushConstant> allPushConstants;
    mMaterialParser->getPushConstants(&structVarName, &allPushConstants);

    vertexConstants.reserve(allPushConstants.size());
    fragmentConstants.reserve(allPushConstants.size());

    constexpr size_t MAX_NAME_LEN = 60;
    char buf[MAX_NAME_LEN];
    uint8_t vertexCount = 0, fragmentCount = 0;

    std::for_each(allPushConstants.cbegin(), allPushConstants.cend(),
            [&](MaterialPushConstant const& constant) {
                snprintf(buf, sizeof(buf), "%s.%s", structVarName.c_str(), constant.name.c_str());

                CString const cs(buf, strlen(buf));

                switch (constant.stage) {
                    case ShaderStage::VERTEX:
                        vertexConstants.push_back({cs, constant.type});
                        vertexCount++;
                        break;
                    case ShaderStage::FRAGMENT:
                        fragmentConstants.push_back({cs, constant.type});
                        fragmentCount++;
                        break;
                    case ShaderStage::COMPUTE:
                        break;
                }
            });
}

void MaterialDefinition::processDescriptorSets(FEngine& engine) {
    FEngine::DriverApi& driver = engine.getDriverApi();
    auto& descriptorSetLayoutFactory = engine.getDescriptorSetLayoutFactory();

    UTILS_UNUSED_IN_RELEASE bool success;

    if (engine.getBackend() == Backend::OPENGL) {
        success = mMaterialParser->getDescriptorBindings(&programDescriptorBindings);
        assert_invariant(success);
    }

    success = mMaterialParser->getDescriptorSetLayout(&this->descriptorSetLayoutDescription);
    assert_invariant(success);

    // get the PER_VIEW descriptor binding info
    bool const isLit = isVariantLit || hasShadowMultiplier;
    bool const isSSR = reflectionMode == ReflectionMode::SCREEN_SPACE ||
            refractionMode == RefractionMode::SCREEN_SPACE;
    bool const hasFog = isFogSupported();

    this->perViewDescriptorSetLayoutPcfDescription = descriptor_sets::getPerViewDescriptorSetLayout(
            materialDomain, isLit, isSSR, hasFog, false);

    this->perViewDescriptorSetLayoutS2dDescription = descriptor_sets::getPerViewDescriptorSetLayout(
            materialDomain, isLit, isSSR, hasFog, true);

    // set the labels
    this->descriptorSetLayoutDescription.label = CString{ name }.append("_perMat");
    this->perViewDescriptorSetLayoutPcfDescription.label = CString{ name }.append("_perView");
    this->perViewDescriptorSetLayoutS2dDescription.label = CString{ name }.append("_perViewVsm");

    if (engine.getBackend() == Backend::OPENGL) {
        // get the PER_RENDERABLE and PER_VIEW descriptor binding info
        for (auto&& [bindingPoint, dsl] : {
                std::pair{ DescriptorSetBindingPoints::PER_RENDERABLE,
                        descriptor_sets::getPerRenderableLayout() },
                std::pair{ DescriptorSetBindingPoints::PER_VIEW,
                        this->perViewDescriptorSetLayoutPcfDescription }}) {
            Program::DescriptorBindingsInfo& descriptors = programDescriptorBindings[+bindingPoint];
            descriptors.reserve(dsl.descriptors.size());
            for (auto const& entry: dsl.descriptors) {
                auto const& descriptorName = descriptor_sets::getDescriptorName(bindingPoint, entry.binding);
                descriptors.push_back({ descriptorName, entry.type, entry.binding });
            }
        }
    }

    this->descriptorSetLayout = {
            descriptorSetLayoutFactory, driver,
            this->descriptorSetLayoutDescription };

    this->perViewDescriptorSetLayoutPcf = {
            descriptorSetLayoutFactory, driver,
            this->perViewDescriptorSetLayoutPcfDescription };

    this->perViewDescriptorSetLayoutS2d = {
            descriptorSetLayoutFactory, driver,
            this->perViewDescriptorSetLayoutS2dDescription };
}

backend::DescriptorSetLayout const& MaterialDefinition::getPerViewDescriptorSetLayoutDescription(
        Variant const variant, bool const useS2dDescriptorSetLayout) const noexcept {
    if (isValidDepthVariant(variant)) {
        // Use the layout description used to create the per view depth variant layout.
        return descriptor_sets::getDepthVariantLayout();
    }
    if (isSSRVariant(variant)) {
        // Use the layout description used to create the per view SSR variant layout.
        return descriptor_sets::getSsrVariantLayout();
    }
    if (useS2dDescriptorSetLayout) {
        return perViewDescriptorSetLayoutS2dDescription;
    }
    return perViewDescriptorSetLayoutPcfDescription;
}

Handle<HwProgram> MaterialDefinition::compileProgram(
        FEngine& engine, MaterialParser const& parser,
        ProgramSpecialization const& specialization,
        CompilerPriorityQueue const priorityQueue) const noexcept {
    assert_invariant(engine.hasFeatureLevel(featureLevel));
    assert_invariant(isVariantValidForDomain(specialization.variant));
    Program pb;
    switch (materialDomain) {
        case MaterialDomain::SURFACE:
            pb = getSurfaceProgram(engine, parser, specialization);
            break;
        case MaterialDomain::POST_PROCESS:
            pb = getProgramWithVariants(engine, parser, specialization, specialization.variant,
                    specialization.variant);
            break;
        case MaterialDomain::COMPUTE:
            // TODO: implement MaterialDomain::COMPUTE
            PANIC_PRECONDITION("Compute shaders not yet supported");
    }
    pb.priorityQueue(priorityQueue);

    if (engine.getBackend() == Backend::VULKAN) {
        // Set descriptor sets for the program.
        // Lit programs are drawn with the layout matching their S2D bit. Unlit programs have
        // no S2D bit and get the PCF layout; Vulkan doesn't distinguish the two.
        pb.descriptorLayout(+DescriptorSetBindingPoints::PER_VIEW,
                getPerViewDescriptorSetLayoutDescription(
                        specialization.variant,
                        isShadowSampler2DVariant(specialization.variant)));
        pb.descriptorLayout(+DescriptorSetBindingPoints::PER_RENDERABLE,
                descriptor_sets::getPerRenderableLayout());
        pb.descriptorLayout(
                +DescriptorSetBindingPoints::PER_MATERIAL, descriptorSetLayoutDescription);
    }

    auto const program = engine.getDriverApi().createProgram(
            std::move(pb), ImmutableCString{name.c_str_safe()});
    assert_invariant(program);
    return program;
}

Program MaterialDefinition::getSurfaceProgram(FEngine& engine, MaterialParser const& parser,
        ProgramSpecialization const& specialization) const noexcept {
    // filterVariant() has already been applied in generateCommands(), shouldn't be needed here
    // if we're unlit, we don't have any bits that correspond to lit materials
    assert_invariant(specialization.variant ==
                     Variant::filterVariant(specialization.variant, isVariantLit));

    assert_invariant(!Variant::isReserved(specialization.variant));

    Variant const vertexVariant   = Variant::filterVariantVertex(specialization.variant);
    Variant const fragmentVariant = Variant::filterVariantFragment(specialization.variant);

    Program pb = getProgramWithVariants(engine, parser, specialization, vertexVariant, fragmentVariant);
    pb.multiview(
            engine.getConfig().stereoscopicType == StereoscopicType::MULTIVIEW &&
            isStereoVariant(specialization.variant));
    return pb;
}

Program MaterialDefinition::getProgramWithVariants(FEngine const& engine,
        MaterialParser const& parser,
        ProgramSpecialization const& specialization,
        Variant vertexVariant,
        Variant fragmentVariant) const {
    const ShaderModel sm = engine.getShaderModel();
    const bool isNoop = engine.getBackend() == Backend::NOOP;
    const Variant variant = specialization.variant;

    /*
     * Vertex shader
     */

    filaflat::ShaderContent vsBuilder;

    UTILS_UNUSED_IN_RELEASE bool const vsOK = parser.getShader(vsBuilder, sm,
            vertexVariant, ShaderStage::VERTEX);

    FILAMENT_CHECK_POSTCONDITION(isNoop || (vsOK && !vsBuilder.empty()))
            << "The material '" << name.c_str()
            << (parser.hasShader(sm, vertexVariant, ShaderStage::VERTEX)
                       ? "' failed to decode the vertex shader chunk (variant="
                       : "' has not been compiled to include the required GLSL or SPIR-V chunks "
                         "for the vertex shader (variant=")
            << variant << ", filtered=" << vertexVariant << ").";

    /*
     * Fragment shader
     */

    filaflat::ShaderContent fsBuilder;

    bool fsOK = parser.getShader(fsBuilder, sm, fragmentVariant, ShaderStage::FRAGMENT);
    if (!fsOK && isMotionVectorsVariant(variant)) {
        if (FMaterial const* const defaultMaterial = engine.getDefaultMaterial()) {
            fsBuilder.clear();
            fsOK = defaultMaterial->getDefinition().getMaterialParser().getShader(
                    fsBuilder, sm, fragmentVariant, ShaderStage::FRAGMENT);
        }
    }

    FILAMENT_CHECK_POSTCONDITION(isNoop || (fsOK && !fsBuilder.empty()))
            << "The material '" << name.c_str()
            << (parser.hasShader(sm, fragmentVariant, ShaderStage::FRAGMENT)
                       ? "' failed to decode the fragment shader chunk (variant="
                       : "' has not been compiled to include the required GLSL or SPIR-V chunks "
                         "for the fragment shader (variant=")
            << variant << ", filtered=" << fragmentVariant << ").";

    Program program;
    program.shader(ShaderStage::VERTEX, std::move(vsBuilder))
            .shader(ShaderStage::FRAGMENT, std::move(fsBuilder))
            .shaderLanguage(parser.getShaderLanguage())
            .diagnostics(name,
                    [variant, vertexVariant, fragmentVariant](CString const& name,
                            io::ostream& out) -> io::ostream& {
                        return out << name.c_str_safe() << ", variant=" << variant
                                   << ", vertexVariant=" << vertexVariant
                                   << ", fragmentVariant=" << fragmentVariant;
                    });

    if (UTILS_UNLIKELY(parser.getShaderLanguage() == ShaderLanguage::ESSL1)) {
        assert_invariant(!bindingUniformInfo.empty());
        for (auto const& [index, name, uniforms] : bindingUniformInfo) {
            program.uniforms(uint32_t(index), name, uniforms);
        }
        program.attributes(attributeInfo);
    }

    if (engine.getBackend() == Backend::OPENGL) {
        program.descriptorBindings(+DescriptorSetBindingPoints::PER_VIEW,
                programDescriptorBindings[+DescriptorSetBindingPoints::PER_VIEW]);
        program.descriptorBindings(+DescriptorSetBindingPoints::PER_RENDERABLE,
                programDescriptorBindings[+DescriptorSetBindingPoints::PER_RENDERABLE]);
        program.descriptorBindings(+DescriptorSetBindingPoints::PER_MATERIAL,
                programDescriptorBindings[+DescriptorSetBindingPoints::PER_MATERIAL]);
    }
    auto constants = FixedCapacityVector<Program::SpecializationConstant>(
            specialization.specializationConstants);
    if (isVariantLit || hasShadowMultiplier) {
        constants[CONFIG_MAX_RESERVED_SPEC_CONSTANTS +
                  +DynamicSpecializationConstants::RUNTIME_CONFIG_HAS_DYNAMIC_LIGHTING] =
                specialization.specKey.hasDynamicLighting();
        constants[CONFIG_MAX_RESERVED_SPEC_CONSTANTS +
                  +DynamicSpecializationConstants::RUNTIME_CONFIG_HAS_EXTRA_DIRECTIONAL_LIGHTS] =
                specialization.specKey.hasExtraDirectionalLights();
        constants[CONFIG_MAX_RESERVED_SPEC_CONSTANTS +
                  +DynamicSpecializationConstants::RUNTIME_CONFIG_HAS_DIRECTIONAL_LIGHTING] =
                specialization.specKey.hasDirectionalLighting();
        constants[CONFIG_MAX_RESERVED_SPEC_CONSTANTS +
                  +DynamicSpecializationConstants::RUNTIME_CONFIG_HAS_SHADOWING] =
                specialization.specKey.hasShadowReceiver();
    }
    constants[CONFIG_MAX_RESERVED_SPEC_CONSTANTS +
              +DynamicSpecializationConstants::RUNTIME_CONFIG_HAS_FOG] =
            specialization.specKey.hasFog();

    program.specializationConstants(std::move(constants));

    program.pushConstants(ShaderStage::VERTEX, pushConstants[uint8_t(ShaderStage::VERTEX)]);
    program.pushConstants(ShaderStage::FRAGMENT, pushConstants[uint8_t(ShaderStage::FRAGMENT)]);

    return program;
}

Handle<HwProgram> MaterialDefinition::prepareProgram(FEngine& engine, DriverApi& driver,
        MaterialParser const& parser, ProgramSpecialization const& specialization,
        CompilerPriorityQueue priorityQueue) const {
    if (!isValidProgram(specialization.variant, specialization.specKey, engine.getShaderModel(),
                driver.isStereoSupported())) {
        return {};
    }
    if (UTILS_LIKELY(engine.features.engine.enable_program_cache && parser == *mMaterialParser)) {
        Handle<HwProgram> const program = engine.getMaterialCache().getOrAcquireProgram(
                engine, specialization, *this, parser, priorityQueue, true);
        assert_invariant(program);
        return program;
    } else {
        return compileProgram(engine, parser, specialization, priorityQueue);
    }
}

void MaterialDefinition::acquirePrograms(FEngine& engine,
        Slice<Handle<HwProgram>> programCache,
        MaterialParser const& parser,
        Slice<const Program::SpecializationConstant> specializationConstants,
        bool isDefaultMaterial) const {
    bool const useCache =
            engine.features.engine.enable_program_cache && parser == *mMaterialParser;
    MaterialCache& materialCache = engine.getMaterialCache();
    ShaderModel const shaderModel = engine.getShaderModel();
    bool const isStereoSupported = engine.getDriverApi().isStereoSupported();
    ProgramSlotMap const& slotMap = getProgramSlotMap();
    assert_invariant(programCache.size() == slotMap.size());

    ProgramSpecialization specialization = {
        .definitionId = uniqueId,
        .specializationConstants = specializationConstants,
    };

    // We acquire an entry for all variants in the program cache, but we don't compile them.
    // Programs that are acquired but aren't compiled simply hold onto an empty entry in the program
    // cache which is initialized later.
    if (useCache) {
        for (auto variant: getVariants()) {
            specialization.variant = variant;
            for (auto const specKey: DynamicSpecConstKey::getValidKeys(variant,
                    materialDomain, isVariantLit)) {
                if (UTILS_LIKELY(isValidProgram(variant, specKey, shaderModel,
                            isStereoSupported))) {
                    specialization.specKey = specKey;
                    if (Handle<HwProgram> program = materialCache.acquireProgram(specialization)) {
                        programCache[slotMap.map(variant, specKey)] = program;
                    }
                }
            }
        }
    }

    if (UTILS_UNLIKELY(isDefaultMaterial && !engine.getDriverApi().isWorkaroundNeeded(
                Workaround::DISABLE_DEPTH_PRECACHE_FOR_DEFAULT_MATERIAL))) {
        // Precache depth programs.
        for (auto variant: getDepthVariants()) {
            DynamicSpecConstKey const specKey{0};
            if (UTILS_LIKELY(isValidProgram(variant, specKey, shaderModel,
                        isStereoSupported))) {
                specialization.variant = variant;
                specialization.specKey = specKey;
                LocalProgramCache::CacheKey mappedKey = slotMap.map(variant, specKey);
                // Motion vectors programs are only needed by Views that enable motion vectors,
                // they're compiled lazily (or by warm-up), never at engine init.
                bool const precache = !isMotionVectorsVariant(variant);
                if (useCache) {
                    Handle<HwProgram> const program = UTILS_LIKELY(precache)
                            ? materialCache.getOrAcquireProgram(engine, specialization, *this,
                                    parser, CompilerPriorityQueue::HIGH, false)
                            : materialCache.acquireProgram(specialization);
                    if (program) {
                        programCache[mappedKey] = program;
                    }
                } else if (UTILS_LIKELY(precache)) {
                    programCache[mappedKey] = compileProgram(engine, parser,
                            specialization, CompilerPriorityQueue::HIGH);
                }
            }
        }
    } else if (useCache) {
        // Don't precache depth programs, but acquire them.
        for (auto variant: getDepthVariants()) {
            DynamicSpecConstKey const specKey{ 0 };
            if (UTILS_LIKELY(isValidProgram(variant, specKey, shaderModel,
                        isStereoSupported))) {
                specialization.variant = variant;
                specialization.specKey = specKey;
                if (Handle<HwProgram> program = materialCache.acquireProgram(specialization)) {
                    programCache[slotMap.map(variant, specKey)] = program;
                }
            }
        }
    }
}

void MaterialDefinition::releasePrograms(FEngine& engine,
        Slice<Handle<HwProgram>> programCache, MaterialParser const& parser,
        Slice<const Program::SpecializationConstant> specializationConstants,
        bool isDefaultMaterial) const {
    bool const useCache =
            engine.features.engine.enable_program_cache && parser == *mMaterialParser;
    MaterialCache& materialCache = engine.getMaterialCache();
    ShaderModel const shaderModel = engine.getShaderModel();
    bool const isStereoSupported = engine.getDriverApi().isStereoSupported();
    ProgramSlotMap const& slotMap = getProgramSlotMap();
    assert_invariant(programCache.size() == slotMap.size());

    ProgramSpecialization specialization = {
        .definitionId = uniqueId,
        .specializationConstants = specializationConstants,
    };

    for (auto variant: getVariants()) {
        for (auto const specKey: DynamicSpecConstKey::getValidKeys(variant,
                materialDomain, isVariantLit)) {
            if (UTILS_LIKELY(isValidProgram(variant, specKey, shaderModel,
                        isStereoSupported))) {
                Handle<HwProgram>& program = programCache[slotMap.map(variant, specKey)];
                if (useCache) {
                    specialization.variant = variant;
                    specialization.specKey = specKey;
                    materialCache.releaseProgram(engine, specialization);
                } else if (program) {
                    engine.getDriverApi().destroyProgram(program);
                }
                program.clear();
            }
        }
    }

    // Only destroy depth programs owned by this material; shared depth
    // variants borrow their HwProgram from the default material.
    for (auto variant: getDepthVariants()) {
        DynamicSpecConstKey const specKey{ 0 };
        if (UTILS_LIKELY(isValidProgram(variant, specKey, shaderModel, isStereoSupported))) {
            Handle<HwProgram>& program = programCache[slotMap.map(variant, specKey)];
            if (useCache) {
                specialization.variant = variant;
                specialization.specKey = specKey;
                materialCache.releaseProgram(engine, specialization);
            } else if (!isSharedVariant(variant, isDefaultMaterial) && program) {
                engine.getDriverApi().destroyProgram(program);
            }
            program.clear();
        }
    }
}

bool MaterialDefinition::isValidProgram(Variant const variant, DynamicSpecConstKey const specKey,
        ShaderModel const sm, bool isStereoSupported) const noexcept {
    assert_invariant(isVariantValidForDomain(variant));
    if (!isStereoSupported && isStereoVariant(variant)) {
        return false;
    }

    Variant vertexVariant, fragmentVariant;
    switch (materialDomain) {
        case MaterialDomain::SURFACE:
            vertexVariant = Variant::filterVariantVertex(variant);
            fragmentVariant = Variant::filterVariantFragment(variant);
            break;
        case MaterialDomain::POST_PROCESS:
            vertexVariant = fragmentVariant = variant;
            break;
        case MaterialDomain::COMPUTE:
            // TODO: implement MaterialDomain::COMPUTE
            return false;
    }
    if (!mMaterialParser->hasShader(sm, vertexVariant, ShaderStage::VERTEX)) {
        return false;
    }
    if (!mMaterialParser->hasShader(sm, fragmentVariant, ShaderStage::FRAGMENT)) {
        // Materials with a custom vertex shader but a standard fragment shader omit the motion
        // vectors fragment shader from their package and share the default material's one.
        if (!isMotionVectorsVariant(variant)) {
            return false;
        }
    }

    if (filterProgramSpecKey(variant, specKey) != specKey) {
        return false;
    }

    return true;
}

Slice<const Variant> MaterialDefinition::getVariantsFor(MaterialDomain const materialDomain,
        bool const isVariantLit) noexcept {
    switch (materialDomain) {
        case MaterialDomain::SURFACE:
            return isVariantLit ? VariantUtils::getLitVariants()
                                : VariantUtils::getUnlitVariants();
        case MaterialDomain::POST_PROCESS:
            return VariantUtils::getPostProcessVariants();
        case MaterialDomain::COMPUTE:
            // TODO: implement MaterialDomain::COMPUTE
            PANIC_PRECONDITION("Compute shaders not yet supported");
    }
}

Slice<const Variant> MaterialDefinition::getDepthVariantsFor(
        MaterialDomain const materialDomain) noexcept {
    switch (materialDomain) {
        case MaterialDomain::SURFACE:
            return VariantUtils::getDepthVariants();
        case MaterialDomain::POST_PROCESS:
            return {};
        case MaterialDomain::COMPUTE:
            // TODO: implement MaterialDomain::COMPUTE
            PANIC_PRECONDITION("Compute shaders not yet supported");
    }
}

Slice<const Variant> MaterialDefinition::getVariants() const noexcept {
    return getVariantsFor(materialDomain, isVariantLit);
}

Slice<const Variant> MaterialDefinition::getDepthVariants() const noexcept {
    return getDepthVariantsFor(materialDomain);
}

} // namespace filament
