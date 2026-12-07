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

#include "GLSLPostProcessor.h"
#include "MaterialVariants.h"
#include "PushConstantDefinitions.h"

#include "eiff/BlobDictionary.h"
#include "eiff/ChunkContainer.h"
#include "eiff/CompressedStringChunk.h"
#include "eiff/DictionarySpirvChunk.h"
#include "eiff/DictionaryTextChunk.h"
#include "eiff/LineDictionary.h"
#include "eiff/MaterialBinaryChunk.h"
#include "eiff/MaterialInterfaceBlockChunk.h"
#include "eiff/MaterialTextChunk.h"
#include "eiff/MaterialUirChunk.h"
#include "eiff/ShaderEntry.h"

#include "sca/GLSLTools.h"

#include "shaders/MaterialInfo.h"
#include "shaders/ShaderGenerator.h"
#include "shaders/UibGenerator.h"

#include "uir/UirEncoder.h"

#include <private/filament/BufferInterfaceBlock.h>
#include <private/filament/ConstantInfo.h>
#include <private/filament/SamplerInterfaceBlock.h>
#include <private/filament/UibStructs.h>
#include <private/filament/Variant.h>

#include <filament/MaterialChunkType.h>
#include <filament/MaterialEnums.h>

#include <filamat/Enums.h>
#include <filamat/MaterialBuilder.h>
#include <filamat/Package.h>

#include <backend/DriverEnums.h>
#include <backend/Program.h>

#include <filair/Format.h>

#include <utils/BitmaskEnum.h>
#include <utils/compiler.h>
#include <utils/debug.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Hash.h>
#include <utils/JobSystem.h>
#include <utils/Logger.h>
#include <utils/Mutex.h>
#include <utils/ostream.h>
#include <utils/Panic.h>

#include <math/vec3.h>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

namespace filamat {

using namespace utils;
using namespace filament;

// Note: the VertexAttribute enum value must match the index in the array
const MaterialBuilder::AttributeDatabase MaterialBuilder::sAttributeDatabase = {{
        { "position",      AttributeType::FLOAT4, POSITION     },
        { "tangents",      AttributeType::FLOAT4, TANGENTS     },
        { "color",         AttributeType::FLOAT4, COLOR        },
        { "uv0",           AttributeType::FLOAT2, UV0          },
        { "uv1",           AttributeType::FLOAT2, UV1          },
        { "bone_indices",  AttributeType::UINT4,  BONE_INDICES },
        { "bone_weights",  AttributeType::FLOAT4, BONE_WEIGHTS },
        { },
        { "custom0",       AttributeType::FLOAT4, CUSTOM0      },
        { "custom1",       AttributeType::FLOAT4, CUSTOM1      },
        { "custom2",       AttributeType::FLOAT4, CUSTOM2      },
        { "custom3",       AttributeType::FLOAT4, CUSTOM3      },
        { "custom4",       AttributeType::FLOAT4, CUSTOM4      },
        { "custom5",       AttributeType::FLOAT4, CUSTOM5      },
        { "custom6",       AttributeType::FLOAT4, CUSTOM6      },
        { "custom7",       AttributeType::FLOAT4, CUSTOM7      },
}};

std::atomic<int> MaterialBuilderBase::materialBuilderClients(0);

static void assertSingleTargetApi(MaterialBuilderBase::TargetApi api) {
    // Assert that a single bit is set.
    UTILS_UNUSED uint8_t const bits = uint8_t(api);
    assert_invariant(bits && !(bits & bits - 1u));
}

static bool isGlslIdentChar(char const c) noexcept {
    auto const uc = static_cast<unsigned char>(c);
    return (uc >= 'A' && uc <= 'Z') ||
           (uc >= 'a' && uc <= 'z') ||
           (uc >= '0' && uc <= '9') ||
           uc == '_';
}

static bool containsIdentifier(std::string_view const haystack,
        std::string_view const needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string_view::npos) {
        bool const leftOk = (pos == 0) || !isGlslIdentChar(haystack[pos - 1]);
        size_t const end = pos + needle.size();
        bool const rightOk = (end == haystack.size()) || !isGlslIdentChar(haystack[end]);
        if (leftOk && rightOk) {
            return true;
        }
        pos += 1;
    }
    return false;
}

static void warnDeprecatedTargetEnvironmentMacros(const char* materialName,
        const CString& vertexCode, const CString& fragmentCode) noexcept {
    static constexpr std::string_view kDeprecatedMacros[] = {
        "TARGET_OPENGL_ENVIRONMENT",
        "TARGET_GLES_ENVIRONMENT",
        "TARGET_GL_ENVIRONMENT",
        "TARGET_VULKAN_ENVIRONMENT",
        "TARGET_METAL_ENVIRONMENT",
        "TARGET_WEBGPU_ENVIRONMENT",
    };
    std::string_view const vert(vertexCode.c_str_safe(), vertexCode.size());
    std::string_view const frag(fragmentCode.c_str_safe(), fragmentCode.size());
    for (std::string_view const macro : kDeprecatedMacros) {
        if (containsIdentifier(vert, macro) || containsIdentifier(frag, macro)) {
            LOG(WARNING) << "Warning: material \"" << materialName
                         << "\" references deprecated macro " << macro
                         << ", which is undefined when compiling MAT_UIR.";
        }
    }
}

void MaterialBuilderBase::prepare(bool const vulkanSemantics,
        backend::FeatureLevel const featureLevel) {
    mCodeGenPermutations.clear();
    mShaderModels.reset();

    if (mPlatform == Platform::MOBILE) {
        mShaderModels.set(static_cast<size_t>(ShaderModel::MOBILE));
    } else if (mPlatform == Platform::DESKTOP) {
        mShaderModels.set(static_cast<size_t>(ShaderModel::DESKTOP));
    } else if (mPlatform == Platform::ALL) {
        mShaderModels.set(static_cast<size_t>(ShaderModel::MOBILE));
        mShaderModels.set(static_cast<size_t>(ShaderModel::DESKTOP));
    }

    // OpenGL is a special case. If we're doing any optimization, then we need to go to Spir-V.
    TargetLanguage glTargetLanguage = mOptimization > Optimization::PREPROCESSOR ?
                                      TargetLanguage::SPIRV : TargetLanguage::GLSL;
    if (vulkanSemantics || featureLevel == backend::FeatureLevel::FEATURE_LEVEL_0) {
        // Currently GLSLPostProcessor.cpp is incapable of compiling SPIRV to GLSL without
        // running the optimizer. For now we just activate the optimizer in that case.
        mOptimization = Optimization::PERFORMANCE;
        glTargetLanguage = TargetLanguage::SPIRV;
    }

    // Select OpenGL as the default TargetApi if none was specified.
    if (none(mTargetApi)) {
        mTargetApi = TargetApi::OPENGL;
    }

    // Generally build for a minimum of feature level 1. If feature level 0 is specified, an extra
    // permutation is specifically included for the OpenGL/mobile target.
    MaterialBuilder::FeatureLevel const effectiveFeatureLevel =
            std::max(featureLevel, backend::FeatureLevel::FEATURE_LEVEL_1);

    // When MAT_UIR is enabled with emitLegacy == false, omit legacy FL1+ OpenGL, Vulkan, and Metal
    // permutations while still retaining FL0 ESSL1 and WebGPU (MAT_WGSL) when requested.
    bool const emitLegacy = !mUseUniversalIr || mEmitLegacyShaders;

    // Build a list of codegen permutations, which is useful across all types of material builders.
    static_assert(backend::SHADER_MODEL_COUNT == 2);
    for (const auto shaderModel: { ShaderModel::MOBILE, ShaderModel::DESKTOP }) {
        const auto i = static_cast<uint8_t>(shaderModel);
        if (!mShaderModels.test(i)) {
            continue; // skip this shader model since it was not requested.
        }

        if (any(mTargetApi & TargetApi::OPENGL)) {
            if (emitLegacy) {
                mCodeGenPermutations.push_back({
                    shaderModel,
                    TargetApi::OPENGL,
                    glTargetLanguage,
                    effectiveFeatureLevel,
                });
            }
            if (mIncludeEssl1
                    && featureLevel == backend::FeatureLevel::FEATURE_LEVEL_0
                    && shaderModel == ShaderModel::MOBILE) {
                mCodeGenPermutations.push_back({
                    ShaderModel::MOBILE,
                    TargetApi::OPENGL,
                    glTargetLanguage,
                    backend::FeatureLevel::FEATURE_LEVEL_0
                });
            }
        }
        if (emitLegacy && any(mTargetApi & TargetApi::VULKAN)) {
            mCodeGenPermutations.push_back({
                shaderModel,
                TargetApi::VULKAN,
                TargetLanguage::SPIRV,
                effectiveFeatureLevel,
            });
        }
        if (emitLegacy && any(mTargetApi & TargetApi::METAL)) {
            mCodeGenPermutations.push_back({
                shaderModel,
                TargetApi::METAL,
                TargetLanguage::SPIRV,
                effectiveFeatureLevel,
            });
        }
        if (any(mTargetApi & TargetApi::WEBGPU)) {
            mCodeGenPermutations.push_back({
                shaderModel,
                TargetApi::WEBGPU,
                TargetLanguage::SPIRV,
                effectiveFeatureLevel,
            });
        }
    }
}

MaterialBuilder::MaterialBuilder() : mMaterialName("Unnamed") {
    std::fill_n(mProperties, MATERIAL_PROPERTIES_COUNT, false);
    mShaderModels.reset();

    initPushConstants();
}

MaterialBuilder::~MaterialBuilder() = default;

void MaterialBuilderBase::init() {
    ++materialBuilderClients;
    GLSLTools::init();
}

void MaterialBuilderBase::shutdown() {
    --materialBuilderClients;
    GLSLTools::shutdown();
}

MaterialBuilder& MaterialBuilder::name(const char* name) noexcept {
    mMaterialName = CString(name);
    return *this;
}

MaterialBuilder& MaterialBuilder::compilationParameters(const char* params) noexcept {
    mCompilationParameters = CString(params);
    return *this;
}

MaterialBuilder& MaterialBuilder::material(const char* code, size_t const line) noexcept {
    mMaterialFragmentCode.setCode(CString(code));
    mMaterialFragmentCode.setLineOffset(line);
    return *this;
}

MaterialBuilder& MaterialBuilder::materialVertex(const char* code, size_t const line) noexcept {
    mMaterialVertexCode.setCode(CString(code));
    mMaterialVertexCode.setLineOffset(line);
    return *this;
}

MaterialBuilder& MaterialBuilder::shading(Shading const shading) noexcept {
    mShading = shading;
    return *this;
}

MaterialBuilder& MaterialBuilder::interpolation(Interpolation const interpolation) noexcept {
    mInterpolation = interpolation;
    return *this;
}

MaterialBuilder& MaterialBuilder::variable(Variable v, const char* name) noexcept {
    switch (v) {
        case Variable::CUSTOM0:
        case Variable::CUSTOM1:
        case Variable::CUSTOM2:
        case Variable::CUSTOM3:
        case Variable::CUSTOM4:
            assert_invariant(size_t(v) < MATERIAL_VARIABLES_COUNT);
            mVariables[size_t(v)] = { CString(name), Precision::DEFAULT, false };
            break;
    }
    return *this;
}

MaterialBuilder& MaterialBuilder::variable(Variable v,
        const char* name, ParameterPrecision const precision) noexcept {
    switch (v) {
        case Variable::CUSTOM0:
        case Variable::CUSTOM1:
        case Variable::CUSTOM2:
        case Variable::CUSTOM3:
        case Variable::CUSTOM4:
            assert_invariant(size_t(v) < MATERIAL_VARIABLES_COUNT);
            mVariables[size_t(v)] = { CString(name), precision, true };
            break;
    }
    return *this;
}

MaterialBuilder& MaterialBuilder::parameter(const char* name, size_t size, UniformType type,
        ParameterPrecision precision) {
    mParameters.emplace_back(name, type, size, precision );
    return *this;
}

MaterialBuilder& MaterialBuilder::parameter(const char* name, UniformType const type,
        ParameterPrecision const precision) noexcept {
    return parameter(name, 1, type, precision);
}

MaterialBuilder& MaterialBuilder::parameter(const char* name, SamplerType samplerType,
        SamplerFormat format, ParameterPrecision precision, bool filterable, bool multisample,
        const char* transformName, std::optional<ShaderStageFlags> stages) {
    FILAMENT_CHECK_PRECONDITION(
            !multisample || (format != SamplerFormat::SHADOW &&
                                    (samplerType == SamplerType::SAMPLER_2D ||
                                            samplerType == SamplerType::SAMPLER_2D_ARRAY)))
            << "multisample samplers only possible with SAMPLER_2D or SAMPLER_2D_ARRAY,"
               " as long as type is not SHADOW";

    mParameters.emplace_back( name, samplerType, format, precision, filterable,
        multisample, transformName, stages );
    return *this;
}

template<typename T, typename>
MaterialBuilder& MaterialBuilder::constant(const char* name, ConstantType const type, T defaultValue) {
    auto result = std::find_if(mConstants.begin(), mConstants.end(), [name](const Constant& c) {
        return !strcmp(c.name.c_str(), name);
    });
    FILAMENT_CHECK_POSTCONDITION(result == mConstants.end())
            << "There is already a constant parameter present with the name " << name << ".";
    Constant constant {
            .name = CString(name),
            .type = type,
    };
    auto toString = [](ConstantType const t) {
        switch (t) {
            case ConstantType::INT: return "INT";
            case ConstantType::FLOAT: return "FLOAT";
            case ConstantType::BOOL: return "BOOL";
        }
    };

    if constexpr (std::is_same_v<T, int32_t>) {
        FILAMENT_CHECK_POSTCONDITION(type == ConstantType::INT)
                << "Constant " << name << " was declared with type " << toString(type)
                << " but given an int default value.";
        constant.defaultValue.i = defaultValue;
    } else if constexpr (std::is_same_v<T, float>) {
        FILAMENT_CHECK_POSTCONDITION(type == ConstantType::FLOAT)
                << "Constant " << name << " was declared with type " << toString(type)
                << " but given a float default value.";
        constant.defaultValue.f = defaultValue;
    } else if constexpr (std::is_same_v<T, bool>) {
        FILAMENT_CHECK_POSTCONDITION(type == ConstantType::BOOL)
                << "Constant " << name << " was declared with type " << toString(type)
                << " but given a bool default value.";
        // Zero-initialize the union to prevent garbage values.
        constant.defaultValue.i = 0;
        constant.defaultValue.b = defaultValue;
    } else {
        assert_invariant(false);
    }

    mConstants.push_back(std::move(constant));
    return *this;
}
template MaterialBuilder& MaterialBuilder::constant<int32_t>(
        const char* name, ConstantType type, int32_t defaultValue);
template MaterialBuilder& MaterialBuilder::constant<float>(
        const char* name, ConstantType type, float defaultValue);
template MaterialBuilder& MaterialBuilder::constant<bool>(
        const char* name, ConstantType type, bool defaultValue);

MaterialBuilder& MaterialBuilder::buffer(BufferInterfaceBlock bib) {
    FILAMENT_CHECK_POSTCONDITION(mBuffers.size() < MAX_BUFFERS_COUNT) << "Too many buffers";
    mBuffers.emplace_back(std::make_unique<BufferInterfaceBlock>(std::move(bib)));
    return *this;
}

MaterialBuilder& MaterialBuilder::subpass(SubpassType subpassType, SamplerFormat format,
        ParameterPrecision precision, const char* name) {
    FILAMENT_CHECK_PRECONDITION(format == SamplerFormat::FLOAT)
            << "Subpass parameters must have FLOAT format.";

    FILAMENT_CHECK_POSTCONDITION(mSubpassCount < MAX_SUBPASS_COUNT) << "Too many subpasses";
    mSubpasses[mSubpassCount++] = { name, subpassType, format, precision };
    return *this;
}

MaterialBuilder& MaterialBuilder::subpass(SubpassType const subpassType, SamplerFormat const format,
        const char* name) {
    return subpass(subpassType, format, ParameterPrecision::DEFAULT, name);
}

MaterialBuilder& MaterialBuilder::subpass(SubpassType const subpassType, ParameterPrecision const precision,
        const char* name) {
    return subpass(subpassType, SamplerFormat::FLOAT, precision, name);
}

MaterialBuilder& MaterialBuilder::subpass(SubpassType const subpassType, const char* name) {
    return subpass(subpassType, SamplerFormat::FLOAT, ParameterPrecision::DEFAULT, name);
}

MaterialBuilder& MaterialBuilder::require(VertexAttribute const attribute) noexcept {
    mRequiredAttributes.set(attribute);
    return *this;
}

MaterialBuilder& MaterialBuilder::groupSize(math::uint3 const groupSize) noexcept {
    mGroupSize = groupSize;
    return *this;
}

MaterialBuilder& MaterialBuilder::useDefaultDepthVariant() noexcept {
    mUseDefaultDepthVariant = true;
    return *this;
}

MaterialBuilder& MaterialBuilder::isDefaultMaterial(bool const isDefault) noexcept {
    mIsDefaultMaterial = isDefault;
    return *this;
}

MaterialBuilder& MaterialBuilder::materialDomain(
        MaterialDomain const materialDomain) noexcept {
    mMaterialDomain = materialDomain;
    if (mMaterialDomain == MaterialDomain::COMPUTE) {
        // compute implies feature level 2
        if (mFeatureLevel < FeatureLevel::FEATURE_LEVEL_2) {
            mFeatureLevel = FeatureLevel::FEATURE_LEVEL_2;
        }
    }
    return *this;
}

MaterialBuilder& MaterialBuilder::refractionMode(RefractionMode const refraction) noexcept {
    mRefractionMode = refraction;
    return *this;
}

MaterialBuilder& MaterialBuilder::refractionType(RefractionType const refractionType) noexcept {
    mRefractionType = refractionType;
    return *this;
}

MaterialBuilder& MaterialBuilder::quality(ShaderQuality const quality) noexcept {
    mShaderQuality = quality;
    return *this;
}

MaterialBuilder& MaterialBuilder::featureLevel(FeatureLevel const featureLevel) noexcept {
    mFeatureLevel = featureLevel;
    return *this;
}

MaterialBuilder& MaterialBuilder::blending(BlendingMode const blending) noexcept {
    mBlendingMode = blending;
    return *this;
}

MaterialBuilder& MaterialBuilder::customBlendFunctions(
        BlendFunction const srcRGB, BlendFunction const srcA,
        BlendFunction const dstRGB, BlendFunction const dstA) noexcept {
    mCustomBlendFunctions[0] = srcRGB;
    mCustomBlendFunctions[1] = srcA;
    mCustomBlendFunctions[2] = dstRGB;
    mCustomBlendFunctions[3] = dstA;
    return *this;
}

MaterialBuilder& MaterialBuilder::postLightingBlending(BlendingMode const blending) noexcept {
    mPostLightingBlendingMode = blending;
    return *this;
}

MaterialBuilder& MaterialBuilder::vertexDomain(VertexDomain const domain) noexcept {
    mVertexDomain = domain;
    return *this;
}

MaterialBuilder& MaterialBuilder::culling(CullingMode const culling) noexcept {
    mCullingMode = culling;
    return *this;
}

MaterialBuilder& MaterialBuilder::colorWrite(bool const enable) noexcept {
    mColorWrite = enable;
    return *this;
}

MaterialBuilder& MaterialBuilder::depthWrite(bool const enable) noexcept {
    mDepthWrite = enable;
    mDepthWriteSet = true;
    return *this;
}

MaterialBuilder& MaterialBuilder::depthCulling(bool const enable) noexcept {
    mDepthTest = enable;
    return *this;
}

MaterialBuilder& MaterialBuilder::instanced(bool const enable) noexcept {
    mInstanced = enable;
    return *this;
}

MaterialBuilder& MaterialBuilder::doubleSided(bool const doubleSided) noexcept {
    mDoubleSided = doubleSided;
    mDoubleSidedCapability = true;
    return *this;
}

MaterialBuilder& MaterialBuilder::maskThreshold(float const threshold) noexcept {
    mMaskThreshold = threshold;
    return *this;
}

MaterialBuilder& MaterialBuilder::alphaToCoverage(bool const enable) noexcept {
    mAlphaToCoverage = enable;
    mAlphaToCoverageSet = true;
    return *this;
}

MaterialBuilder& MaterialBuilder::shadowMultiplier(bool const shadowMultiplier) noexcept {
    mShadowMultiplier = shadowMultiplier;
    return *this;
}

MaterialBuilder& MaterialBuilder::transparentShadow(bool const transparentShadow) noexcept {
    mTransparentShadow = transparentShadow;
    return *this;
}

MaterialBuilder& MaterialBuilder::coloredPenumbra(bool const coloredPenumbra) noexcept {
    mColoredPenumbra = coloredPenumbra;
    return *this;
}

MaterialBuilder& MaterialBuilder::specularAntiAliasing(bool const specularAntiAliasing) noexcept {
    mSpecularAntiAliasing = specularAntiAliasing;
    return *this;
}

MaterialBuilder& MaterialBuilder::specularAntiAliasingVariance(float const screenSpaceVariance) noexcept {
    mSpecularAntiAliasingVariance = screenSpaceVariance;
    return *this;
}

MaterialBuilder& MaterialBuilder::specularAntiAliasingThreshold(float const threshold) noexcept {
    mSpecularAntiAliasingThreshold = threshold;
    return *this;
}

MaterialBuilder& MaterialBuilder::clearCoatIorChange(bool const clearCoatIorChange) noexcept {
    mClearCoatIorChange = clearCoatIorChange;
    return *this;
}

MaterialBuilder& MaterialBuilder::flipUV(bool const flipUV) noexcept {
    mFlipUV = flipUV;
    return *this;
}

MaterialBuilder& MaterialBuilder::linearFog(bool const enabled) noexcept {
    mLinearFog = enabled;
    return *this;
}

MaterialBuilder& MaterialBuilder::shadowFarAttenuation(bool const enabled) noexcept {
    mShadowFarAttenuation = enabled;
    return *this;
}

MaterialBuilder& MaterialBuilder::customSurfaceShading(bool const customSurfaceShading) noexcept {
    mCustomSurfaceShading = customSurfaceShading;
    return *this;
}

MaterialBuilder& MaterialBuilder::multiBounceAmbientOcclusion(bool const multiBounceAO) noexcept {
    mMultiBounceAO = multiBounceAO;
    mMultiBounceAOSet = true;
    return *this;
}

MaterialBuilder& MaterialBuilder::specularAmbientOcclusion(SpecularAmbientOcclusion const specularAO) noexcept {
    mSpecularAO = specularAO;
    mSpecularAOSet = true;
    return *this;
}

MaterialBuilder& MaterialBuilder::transparencyMode(TransparencyMode const mode) noexcept {
    mTransparencyMode = mode;
    return *this;
}

MaterialBuilder& MaterialBuilder::stereoscopicType(StereoscopicType const stereoscopicType) noexcept {
    mStereoscopicType = stereoscopicType;
    return *this;
}
MaterialBuilder& MaterialBuilder::stereoscopicEyeCount(uint8_t const eyeCount) noexcept {
    mStereoscopicEyeCount = eyeCount;
    return *this;
}

MaterialBuilder& MaterialBuilder::reflectionMode(ReflectionMode const mode) noexcept {
    mReflectionMode = mode;
    return *this;
}

MaterialBuilder& MaterialBuilder::platform(Platform const platform) noexcept {
    mPlatform = platform;
    return *this;
}

MaterialBuilder& MaterialBuilder::targetApi(TargetApi const targetApi) noexcept {
    mTargetApi |= targetApi;
    return *this;
}

MaterialBuilder& MaterialBuilder::optimization(Optimization const optimization) noexcept {
    mOptimization = optimization;
    mRequestedOptimization = optimization;
    return *this;
}

MaterialBuilder& MaterialBuilder::workarounds(Workarounds const workarounds) noexcept {
    mWorkarounds = workarounds;
    return *this;
}

MaterialBuilder& MaterialBuilder::printShaders(bool const printShaders) noexcept {
    mPrintShaders = printShaders;
    return *this;
}

MaterialBuilder& MaterialBuilder::saveRawVariants(bool const saveRawVariants) noexcept {
    mSaveRawVariants = saveRawVariants;
    return *this;
}

MaterialBuilder& MaterialBuilder::generateDebugInfo(bool const generateDebugInfo) noexcept {
    mGenerateDebugInfo = generateDebugInfo;
    return *this;
}

MaterialBuilder& MaterialBuilder::variantFilter(UserVariantFilterMask const variantFilter) noexcept {
    mVariantFilter = variantFilter;
    return *this;
}

MaterialBuilder& MaterialBuilder::shaderDefine(const char* name, const char* value) noexcept {
    mDefines.emplace_back(name, value);
    return *this;
}

bool MaterialBuilder::hasSamplerType(SamplerType const samplerType) const noexcept {
    for (size_t i = 0, c = mParameters.size(); i < c; i++) {
        auto const& param = mParameters[i];
        if (param.isSampler() && param.samplerType == samplerType) {
            return  true;
        }
    }
    return false;
}

void MaterialBuilder::prepareToBuild(MaterialInfo& info) noexcept {
    prepare(mEnableFramebufferFetch, mFeatureLevel);

    const bool hasEmptyVertexCode = mMaterialVertexCode.getCode().empty();
    const bool isPostProcessMaterial = mMaterialDomain == MaterialDomain::POST_PROCESS;
    // TODO: Currently, for surface materials, we rely on the presence of a custom vertex shader to
    // infer the default shader stages. We could do better by analyzing the AST of the vertex shader
    // to see if the sampler is actually used.
    const ShaderStageFlags defaultShaderStages =
            isPostProcessMaterial || hasEmptyVertexCode
                    ? (ShaderStageFlags::FRAGMENT)
                    : (ShaderStageFlags::FRAGMENT | ShaderStageFlags::VERTEX);

    // Build the per-material sampler block and uniform block.
    SamplerInterfaceBlock::Builder sbb;
    BufferInterfaceBlock::Builder ibb;
    // sampler bindings start at 1, 0 is the ubo
    uint16_t binding = 1;
    for (size_t i = 0, c = mParameters.size(); i < c; i++) {
        auto const& param = mParameters[i];
        assert_invariant(!param.isSubpass());
        if (param.isSampler()) {
            FILAMENT_CHECK_PRECONDITION(binding < filament::backend::MAX_DESCRIPTOR_COUNT)
                    << "Exceeded maximum number of descriptor bindings ("
                    << filament::backend::MAX_DESCRIPTOR_COUNT << ").";
            ShaderStageFlags const stages = param.stages.value_or(defaultShaderStages);
            sbb.add({ param.name.data(), param.name.size() }, binding, param.samplerType,
                    param.format, param.precision, param.filterable, param.multisample,
                    { param.transformName.data(), param.transformName.size() }, stages);
            if (!param.transformName.empty()) {
                ibb.add({ { { param.transformName.data(), param.transformName.size() },
                    uint8_t(binding), 0, UniformType::MAT3, Precision::DEFAULT,
                    FeatureLevel::FEATURE_LEVEL_0 } });
            }
            binding++;
        } else if (param.isUniform()) {
            ibb.add({{{ param.name.data(), param.name.size() },
                      uint32_t(param.size == 1u ? 0u : param.size), param.uniformType,
                      param.precision, FeatureLevel::FEATURE_LEVEL_0 }});
        }
    }

    for (size_t i = 0, c = mSubpassCount; i < c; i++) {
        auto const& param = mSubpasses[i];
        assert_invariant(param.isSubpass());
        // For now, we only support a single subpass for attachment 0.
        // Subpasses belong to the "MaterialParams" block.
        info.subpass = { CString("MaterialParams"), param.name, param.subpassType,
                         param.format, param.precision, 0, 0 };
    }

    for (auto const& buffer : mBuffers) {
        info.buffers.emplace_back(buffer.get());
    }

    if (mSpecularAntiAliasing) {
        ibb.add({
                { "_specularAntiAliasingVariance",  0, UniformType::FLOAT },
                { "_specularAntiAliasingThreshold", 0, UniformType::FLOAT },
        });
    }

    if (mBlendingMode == BlendingMode::MASKED) {
        ibb.add({{ "_maskThreshold", 0, UniformType::FLOAT, Precision::DEFAULT, FeatureLevel::FEATURE_LEVEL_0 }});
    }

    if (mDoubleSidedCapability) {
        ibb.add({{ "_doubleSided", 0, UniformType::BOOL, Precision::DEFAULT, FeatureLevel::FEATURE_LEVEL_0 }});
    }

    mRequiredAttributes.set(POSITION);
    if (mShading != Shading::UNLIT || mShadowMultiplier) {
        mRequiredAttributes.set(TANGENTS);
    }

    info.sib = sbb.name("MaterialParams").build();
    info.uib = ibb.name("MaterialParams").build();

    info.isLit = isLit();
    info.hasDoubleSidedCapability = mDoubleSidedCapability;
    info.hasExternalSamplers = hasSamplerType(SamplerType::SAMPLER_EXTERNAL);
    info.has3dSamplers = hasSamplerType(SamplerType::SAMPLER_3D);
    info.specularAntiAliasing = mSpecularAntiAliasing;
    info.clearCoatIorChange = mClearCoatIorChange;
    info.flipUV = mFlipUV;
    info.linearFog = mLinearFog;
    info.shadowFarAttenuation = mShadowFarAttenuation;
    info.requiredAttributes = mRequiredAttributes;
    info.blendingMode = mBlendingMode;
    info.postLightingBlendingMode = mPostLightingBlendingMode;
    info.shading = mShading;
    info.hasShadowMultiplier = mShadowMultiplier;
    info.hasTransparentShadow = mTransparentShadow;
    info.hasColoredPenumbra = mColoredPenumbra;
    info.multiBounceAO = mMultiBounceAO;
    info.multiBounceAOSet = mMultiBounceAOSet;
    info.specularAO = mSpecularAO;
    info.specularAOSet = mSpecularAOSet;
    info.refractionMode = mRefractionMode;
    info.refractionType = mRefractionType;
    info.reflectionMode = mReflectionMode;
    info.quality = mShaderQuality;
    info.hasCustomSurfaceShading = mCustomSurfaceShading;
    info.useLegacyMorphing = mUseLegacyMorphing;
    info.instanced = mInstanced;
    info.vertexDomainDeviceJittered = mVertexDomainDeviceJittered;
    info.featureLevel = mFeatureLevel;
    info.groupSize = mGroupSize;
    info.stereoscopicType = mStereoscopicType;
    info.stereoscopicEyeCount = mStereoscopicEyeCount;

    // This is determined via static analysis of the glsl after prepareToBuild().
    info.userMaterialHasCustomDepth = false;
    info.userMaterialVertexHasCustomDepth = false;
}

void MaterialBuilder::initPushConstants() noexcept {
    mPushConstants.reserve(PUSH_CONSTANTS.size());
    mPushConstants.resize(PUSH_CONSTANTS.size());
    std::transform(PUSH_CONSTANTS.cbegin(), PUSH_CONSTANTS.cend(), mPushConstants.begin(),
            [](MaterialPushConstant const& inConstant) -> PushConstant {
                return {
                    .name = inConstant.name,
                    .type = inConstant.type,
                    .stage = inConstant.stage,
                };
            });
}

bool MaterialBuilder::findProperties(backend::ShaderStage const type,
        PropertyList const& allProperties,
        CodeGenParams const& semanticCodeGenParams) noexcept {
    GLSLTools const glslTools;
    std::string const shaderCodeAllProperties = peek(type, semanticCodeGenParams, allProperties);
    // Populate mProperties with the properties set in the shader.
    if (!glslTools.findProperties(type, shaderCodeAllProperties, mProperties,
            semanticCodeGenParams.targetApi,
            semanticCodeGenParams.targetLanguage,
            semanticCodeGenParams.shaderModel)) {
        if (mPrintShaders) {
            LOG(ERROR) << shaderCodeAllProperties;
        }
        return false;
    }
    return true;
}

bool MaterialBuilder::findAllProperties(CodeGenParams const& semanticCodeGenParams) noexcept {
    if (mMaterialDomain != MaterialDomain::SURFACE) {
        return true;
    }

    using namespace backend;

    // Some fields in MaterialInputs only exist if the property is set (e.g: normal, subsurface
    // for cloth shading model). Give our shader all properties. This will enable us to parse and
    // static code analyse the AST.
    PropertyList allProperties;
    std::fill_n(allProperties, MATERIAL_PROPERTIES_COUNT, true);
    if (!findProperties(ShaderStage::FRAGMENT, allProperties, semanticCodeGenParams)) {
        return false;
    }
    if (!findProperties(ShaderStage::VERTEX, allProperties, semanticCodeGenParams)) {
        return false;
    }
    return true;
}

bool MaterialBuilder::runSemanticAnalysis(MaterialInfo* inOutInfo,
        CodeGenParams const& semanticCodeGenParams) noexcept {
    using namespace backend;

    TargetApi targetApi = semanticCodeGenParams.targetApi;
    TargetLanguage const targetLanguage = semanticCodeGenParams.targetLanguage;
    assertSingleTargetApi(targetApi);

    if (mEnableFramebufferFetch) {
        // framebuffer fetch is only available with vulkan semantics
        targetApi = TargetApi::VULKAN;
    }

    bool success = false;
    std::string shaderCode;
    ShaderModel const model = semanticCodeGenParams.shaderModel;
    if (mMaterialDomain == MaterialDomain::COMPUTE) {
        shaderCode = peek(ShaderStage::COMPUTE, semanticCodeGenParams, mProperties);
        success = GLSLTools::analyzeComputeShader(shaderCode, model,
                targetApi, targetLanguage);
    } else {
        shaderCode = peek(ShaderStage::VERTEX, semanticCodeGenParams, mProperties);
        auto const vertexResult = GLSLTools::analyzeVertexShader(shaderCode, model, mMaterialDomain,
                targetApi, targetLanguage);
        success = vertexResult.has_value();
        if (success) {
            inOutInfo->userMaterialVertexHasCustomDepth =
                    vertexResult->userMaterialVertexHasCustomDepth;
            shaderCode = peek(ShaderStage::FRAGMENT, semanticCodeGenParams, mProperties);
            auto const result = GLSLTools::analyzeFragmentShader(shaderCode, model, mMaterialDomain,
                    targetApi, targetLanguage, mCustomSurfaceShading);
            success = result.has_value();
            if (success) {
                inOutInfo->userMaterialHasCustomDepth = result->userMaterialHasCustomDepth;
            }
        }
    }
    if (!success && mPrintShaders) {
        LOG(ERROR) << shaderCode;
    }
    return success;
}

static void showErrorMessage(const char* materialName, filament::Variant const variant,
        MaterialBuilder::TargetApi const targetApi, ShaderStage const shaderType,
        MaterialBuilder::FeatureLevel const featureLevel) {
    using TargetApi = MaterialBuilder::TargetApi;

    const char* targetApiString = "unknown";
    switch (targetApi) {
        case TargetApi::OPENGL:
            targetApiString = (featureLevel == MaterialBuilder::FeatureLevel::FEATURE_LEVEL_0) ?
                    "GLES 2.0" : "OpenGL";
            break;
        case TargetApi::VULKAN:
            targetApiString = "Vulkan";
            break;
        case TargetApi::METAL:
            targetApiString = "Metal";
            break;
        case TargetApi::WEBGPU:
            targetApiString = "WebGPU";
            break;
        case TargetApi::ALL:
            assert_invariant(false); // Unreachable.
            break;
    }

    const char* shaderStageString = "unknown";
    switch (shaderType) {
        case ShaderStage::VERTEX:
            shaderStageString = "Vertex Shader";
            break;
        case ShaderStage::FRAGMENT:
            shaderStageString = "Fragment Shader";
            break;
        case ShaderStage::COMPUTE:
            shaderStageString = "Compute Shader";
            break;
    }

    LOG(ERROR)
            << "Error in \"" << materialName << "\""
            << ", " << shaderStageString
            << ", Variant " << io::hex << +variant.key
            << ", API " << targetApiString;
}

bool MaterialBuilder::generateShaders(JobSystem& jobSystem, const std::vector<Variant>& variants,
        ChunkContainer& container, const MaterialInfo& info) const noexcept {
    // Create a postprocessor to optimize / compile to Spir-V if necessary.

    uint32_t flags = 0;
    flags |= mPrintShaders ? GLSLPostProcessor::PRINT_SHADERS : 0;
    flags |= mGenerateDebugInfo ? GLSLPostProcessor::GENERATE_DEBUG_INFO : 0;
    GLSLPostProcessor postProcessor(mOptimization, mWorkarounds, flags);

    // Start: must be protected by lock
    Mutex entriesLock;
    std::vector<TextEntry> glslEntries;
    std::vector<TextEntry> essl1Entries;
    std::vector<BinaryEntry> spirvEntries;
    std::vector<TextEntry> metalEntries;
    std::vector<TextEntry> wgslEntries;
    LineDictionary textDictionary;
    BlobDictionary spirvDictionary;
    // End: must be protected by lock

    ShaderGenerator sg(mProperties, mVariables, mOutputs, mDefines, mConstants, mPushConstants,
            mMaterialFragmentCode.getCode(), mMaterialFragmentCode.getLineOffset(),
            mMaterialVertexCode.getCode(), mMaterialVertexCode.getLineOffset(),
            mMaterialDomain);

    bool const hasCustomDepthShader = needsStandardDepthProgram(info);
    bool const hasCustomDepthFragmentShader = needsCustomDepthFragmentProgram(info);
    container.emplace<bool>(MaterialHasCustomDepthShader, hasCustomDepthShader);

    if (mUseUniversalIr) {
        warnDeprecatedTargetEnvironmentMacros(mMaterialName.c_str_safe(),
                mMaterialVertexCode.getCode(), mMaterialFragmentCode.getCode());
    }

    std::atomic_bool cancelJobs(false);
    bool firstJob = true;

    for (const auto& params : mCodeGenPermutations) {
        if (cancelJobs.load()) {
            return false;
        }

        const ShaderModel shaderModel = params.shaderModel;
        const TargetApi targetApi = params.targetApi;
        const TargetLanguage targetLanguage = params.targetLanguage;
        const FeatureLevel featureLevel = params.featureLevel;

        assertSingleTargetApi(targetApi);

        // Metal Shading Language is cross-compiled from Vulkan.
        const bool targetApiNeedsSpirv =
                (targetApi == TargetApi::VULKAN || targetApi == TargetApi::METAL || targetApi == TargetApi::WEBGPU);
        const bool targetApiNeedsMsl = targetApi == TargetApi::METAL;
        const bool targetApiNeedsWgsl = targetApi == TargetApi::WEBGPU;
        const bool targetApiNeedsGlsl = targetApi == TargetApi::OPENGL;

        const bool isSurfaceDomain = mMaterialDomain == MaterialDomain::SURFACE;

        // Set when a job fails
        JobSystem::Job* parent = jobSystem.createJob();

        for (const auto& v : variants) {
            if (isSurfaceDomain && !mIsDefaultMaterial &&
                    filament::Variant::isMotionVectorsVariant(v.variant)) {
                if (v.stage == ShaderStage::VERTEX && !hasCustomDepthShader) {
                    continue;
                }
                if (v.stage == ShaderStage::FRAGMENT && !hasCustomDepthFragmentShader) {
                    continue;
                }
            }

            // SRE is a spec constant, determineSurfaceVariants() never emits it.
            assert_invariant(!isSurfaceDomain ||
                    !filament::Variant::isShadowReceiverVariant(v.variant));

            if (params.featureLevel == FeatureLevel::FEATURE_LEVEL_0 && isSurfaceDomain) {
                assert_invariant(params.shaderModel == ShaderModel::MOBILE);
                assert_invariant(params.targetApi == TargetApi::OPENGL);
                // skip all variants that can't be used with ESSL1
                if (filament::Variant::isStereoVariant(v.variant)) {
                    continue;
                }
                if (filament::Variant::isDepthMomentsVariant(v.variant)) {
                    continue;
                }
                if (filament::Variant::isShadowSampler2DVariant(v.variant)) {
                    continue;
                }
                if (filament::Variant::isSSRVariant(v.variant)) {
                    continue;
                }
                if (filament::Variant::isMotionVectorsVariant(v.variant)) {
                    continue;
                }
            }

            JobSystem::Job* job = jobs::createJob(jobSystem, parent, [&]() {
                if (cancelJobs.load()) {
                    return;
                }

                // TODO: avoid allocations when not required
                std::vector<uint32_t> spirv;
                std::string msl;
                std::string wgsl;

                std::vector<uint32_t>* pSpirv = targetApiNeedsSpirv ? &spirv : nullptr;
                std::string* pMsl = targetApiNeedsMsl ? &msl : nullptr;
                std::string* pWgsl = targetApiNeedsWgsl ? &wgsl : nullptr;

                TextEntry glslEntry{};
                BinaryEntry spirvEntry{};
                TextEntry metalEntry{};
                TextEntry wgslEntry{};

                glslEntry.shaderModel  = params.shaderModel;
                spirvEntry.shaderModel = params.shaderModel;
                metalEntry.shaderModel = params.shaderModel;
                wgslEntry.shaderModel = params.shaderModel;

                glslEntry.variant  = v.variant;
                spirvEntry.variant = v.variant;
                metalEntry.variant = v.variant;
                wgslEntry.variant = v.variant;

                // Generate raw shader code.
                // The quotes in Google-style line directives cause problems with certain drivers. These
                // directives are optimized away when using the full filamat, so down below we
                // explicitly remove them when using filamat lite.
                std::string shader;
                if (v.stage == ShaderStage::VERTEX) {
                    shader = sg.createSurfaceVertexProgram(
                            shaderModel, targetApi, targetLanguage, featureLevel,
                            info, v.variant, mInterpolation, mVertexDomain, mVariantFilter,
                            mApiLevel);
                } else if (v.stage == ShaderStage::FRAGMENT) {
                    shader = sg.createSurfaceFragmentProgram(
                            shaderModel, targetApi, targetLanguage, featureLevel,
                            info, v.variant, mInterpolation, mVariantFilter, mApiLevel);
                } else if (v.stage == ShaderStage::COMPUTE) {
                    shader = sg.createSurfaceComputeProgram(
                            shaderModel, targetApi, targetLanguage, featureLevel,
                            info, mApiLevel);
                }

                // Write the variant to a file.
                if (UTILS_UNLIKELY(mSaveRawVariants)) {
                    int const variantKey = v.variant.key;
                    auto getExtension = [](backend::ShaderStage const stage) {
                        switch (stage) {
                            case ShaderStage::VERTEX:
                                return "vert";
                            case ShaderStage::FRAGMENT:
                                return "frag";
                            case ShaderStage::COMPUTE:
                                return "comp";
                        }
                        return "unknown";
                    };
                    char filename[256];
                    snprintf(filename, sizeof(filename), "%s_0x%02x_fl%d.%s",
                            mMaterialName.c_str_safe(), variantKey, int(featureLevel),
                            getExtension(v.stage));
                    printf("Writing variant 0x%02x to %s\n", variantKey, filename);
                    std::ofstream file(filename);
                    if (file.is_open()) {
                        file << shader;
                        file.close();
                    }
                }

                std::string* pGlsl = nullptr;
                if (targetApiNeedsGlsl) {
                    pGlsl = &shader;
                }

                GLSLPostProcessor::Config config{
                        .variant = v.variant,
                        .variantFilter = mVariantFilter,
                        .targetApi = targetApi,
                        .targetLanguage = targetLanguage,
                        .workarounds = mWorkarounds,
                        .shaderType = v.stage,
                        .shaderModel = shaderModel,
                        .featureLevel = featureLevel,
                        .domain = mMaterialDomain,
                        .materialInfo = &info,
                        .hasFramebufferFetch = mEnableFramebufferFetch,
                        .usesClipDistance = isSurfaceDomain && v.variant.hasStereo() &&
                                info.stereoscopicType == StereoscopicType::INSTANCED,
                        .glsl = {},
                };

                if (mEnableFramebufferFetch) {
                    config.glsl.subpassInputToColorLocation.emplace_back(0, 0);
                }

                bool const ok = postProcessor.process(shader, config, pGlsl, pSpirv, pMsl, pWgsl);
                if (!ok) {
                    showErrorMessage(mMaterialName.c_str_safe(), v.variant, targetApi, v.stage,
                            featureLevel);
                    cancelJobs = true;
                    if (mPrintShaders) {
                        LOG(ERROR) << shader;
                    }
                    return;
                }

                if (targetApi == TargetApi::OPENGL) {
                    if (targetLanguage == TargetLanguage::SPIRV) {
                        ShaderGenerator::fixupExternalSamplers(shaderModel, shader, featureLevel,
                                info);
                    }
                }

                // NOTE: Everything below touches shared structures protected by a lock
                // NOTE: do not execute expensive work from here on!
                std::unique_lock const lock(entriesLock);

                // below we rely on casting ShaderStage to uint8_t
                static_assert(sizeof(backend::ShaderStage) == 1);


                switch (targetApi) {
                    case TargetApi::WEBGPU:
                        assert_invariant(!spirv.empty());
                        assert_invariant(!wgsl.empty());
                        wgslEntry.stage = v.stage;
                        wgslEntry.shader = wgsl;
                        wgslEntries.push_back(wgslEntry);
                        break;
                    case TargetApi::ALL:
                        // should never happen
                        break;
                    case TargetApi::OPENGL:
                        glslEntry.stage = v.stage;
                        glslEntry.shader = shader;
                        if (featureLevel == FeatureLevel::FEATURE_LEVEL_0) {
                            essl1Entries.push_back(glslEntry);
                        } else {
                            glslEntries.push_back(glslEntry);
                        }
                        break;
                    case TargetApi::VULKAN: {
                        assert_invariant(!spirv.empty());
                        std::vector d(reinterpret_cast<uint8_t*>(spirv.data()),
                                reinterpret_cast<uint8_t*>(spirv.data() + spirv.size()));
                        spirvEntry.stage = v.stage;
                        spirvEntry.data = std::move(d);
                        spirvEntries.push_back(spirvEntry);
                        break;
                    }
                    case TargetApi::METAL:
                        assert_invariant(!spirv.empty());
                        assert_invariant(!msl.empty());
                        metalEntry.stage = v.stage;
                        metalEntry.shader = msl;
                        metalEntries.push_back(metalEntry);
                        break;
                }
            });

            // NOTE: We run the first job separately to work the lack of thread safety
            //       guarantees in glslang. This library performs unguarded global
            //       operations on first use.
            if (firstJob) {
                jobSystem.runAndWait(job);
                firstJob = false;
            } else {
                jobSystem.run(job);
            }
        }

        jobSystem.runAndWait(parent);
    }

    if (cancelJobs.load()) {
        return false;
    }

    std::vector<uir::InputEntry> uirEntries;
    bool const emitMetalSideband = any(mTargetApi & TargetApi::METAL);
    if (mUseUniversalIr) {
        FeatureLevel const effectiveFeatureLevel =
                std::max(mFeatureLevel, FeatureLevel::FEATURE_LEVEL_1);
        bool const isSurfaceDomain = mMaterialDomain == MaterialDomain::SURFACE;

        static_assert(backend::SHADER_MODEL_COUNT == 2);
        for (const auto shaderModel : { ShaderModel::MOBILE, ShaderModel::DESKTOP }) {
            if (cancelJobs.load()) {
                return false;
            }
            if (!mShaderModels.test(static_cast<uint8_t>(shaderModel))) {
                continue;
            }

            JobSystem::Job* parent = jobSystem.createJob();

            for (const auto& v : variants) {
                if (isSurfaceDomain && !mIsDefaultMaterial &&
                        filament::Variant::isMotionVectorsVariant(v.variant)) {
                    if (v.stage == ShaderStage::VERTEX && !hasCustomDepthShader) {
                        continue;
                    }
                    if (v.stage == ShaderStage::FRAGMENT && !hasCustomDepthFragmentShader) {
                        continue;
                    }
                }

                JobSystem::Job* job = jobs::createJob(jobSystem, parent,
                        [&, shaderModel, v]() {
                    if (cancelJobs.load()) {
                        return;
                    }

                    std::string shader;
                    if (v.stage == ShaderStage::VERTEX) {
                        shader = sg.createSurfaceVertexProgram(
                                shaderModel, TargetApi::VULKAN, TargetLanguage::SPIRV,
                                effectiveFeatureLevel, info, v.variant, mInterpolation,
                                mVertexDomain, mVariantFilter, mApiLevel, true);
                    } else if (v.stage == ShaderStage::FRAGMENT) {
                        shader = sg.createSurfaceFragmentProgram(
                                shaderModel, TargetApi::VULKAN, TargetLanguage::SPIRV,
                                effectiveFeatureLevel, info, v.variant, mInterpolation,
                                mVariantFilter, mApiLevel, true);
                    } else if (v.stage == ShaderStage::COMPUTE) {
                        shader = sg.createSurfaceComputeProgram(
                                shaderModel, TargetApi::VULKAN, TargetLanguage::SPIRV,
                                effectiveFeatureLevel, info, mApiLevel, true);
                    }

                    bool const usesClipDistance = isSurfaceDomain && v.variant.hasStereo() &&
                            info.stereoscopicType == StereoscopicType::INSTANCED;

                    GLSLPostProcessor::Config uirConfig{
                            .variant = v.variant,
                            .variantFilter = mVariantFilter,
                            .targetApi = TargetApi::VULKAN,
                            .targetLanguage = TargetLanguage::SPIRV,
                            .workarounds = mWorkarounds,
                            .shaderType = v.stage,
                            .shaderModel = shaderModel,
                            .featureLevel = effectiveFeatureLevel,
                            .domain = mMaterialDomain,
                            .materialInfo = &info,
                            .hasFramebufferFetch = mEnableFramebufferFetch,
                            .usesClipDistance = usesClipDistance,
                            .glsl = {},
                    };

                    uir::InputEntry entry{};
                    entry.model = shaderModel;
                    entry.variant = v.variant;
                    entry.stage = v.stage;
                    entry.usesClipDistance = usesClipDistance;

                    if (!postProcessor.compileToRawSpirv(shader, uirConfig, entry.spirv)) {
                        const char* stageStr = "unknown";
                        switch (v.stage) {
                            case ShaderStage::VERTEX:   stageStr = "Vertex Shader"; break;
                            case ShaderStage::FRAGMENT: stageStr = "Fragment Shader"; break;
                            case ShaderStage::COMPUTE:  stageStr = "Compute Shader"; break;
                        }
                        const char* modelStr =
                                (shaderModel == ShaderModel::MOBILE) ? "mobile" : "desktop";
                        LOG(ERROR)
                                << "Error in \"" << mMaterialName.c_str_safe() << "\""
                                << ", " << stageStr
                                << ", Variant " << io::hex << +v.variant.key << io::dec
                                << ", Model " << modelStr
                                << ", API Universal IR";
                        cancelJobs = true;
                        if (mPrintShaders) {
                            LOG(ERROR) << shader;
                        }
                        return;
                    }

                    if (emitMetalSideband) {
                        msl::collectDescriptorSets(uirConfig, entry.metalDescriptors);
                    }

                    std::unique_lock const lock(entriesLock);
                    uirEntries.push_back(std::move(entry));
                });

                if (firstJob) {
                    jobSystem.runAndWait(job);
                    firstJob = false;
                } else {
                    jobSystem.run(job);
                }
            }

            jobSystem.runAndWait(parent);
        }

        if (cancelJobs.load()) {
            return false;
        }

        std::sort(uirEntries.begin(), uirEntries.end(),
                [](const uir::InputEntry& a, const uir::InputEntry& b) {
                    static_assert(sizeof(decltype(a.variant.key)) == 1);
                    static_assert(sizeof(decltype(b.variant.key)) == 1);
                    const uint32_t akey = (uint32_t(a.model) << 16u) |
                            (uint32_t(a.variant.key) << 8u) | uint32_t(a.stage);
                    const uint32_t bkey = (uint32_t(b.model) << 16u) |
                            (uint32_t(b.variant.key) << 8u) | uint32_t(b.stage);
                    return akey < bkey;
                });
    }

    // Sort the variants.
    auto compare = [](const auto& a, const auto& b) {
        static_assert(sizeof(decltype(a.variant.key)) == 1);
        static_assert(sizeof(decltype(b.variant.key)) == 1);
        const uint32_t akey =
            (uint32_t(a.shaderModel) << 16) | (uint32_t(a.variant.key) << 8)  | uint32_t(a.stage);
        const uint32_t bkey =
            (uint32_t(b.shaderModel) << 16) | (uint32_t(b.variant.key) << 8)  | uint32_t(b.stage);
        return akey < bkey;
    };
    std::sort(glslEntries.begin(), glslEntries.end(), compare);
    std::sort(essl1Entries.begin(), essl1Entries.end(), compare);
    std::sort(spirvEntries.begin(), spirvEntries.end(), compare);
    std::sort(metalEntries.begin(), metalEntries.end(), compare);
    std::sort(wgslEntries.begin(), wgslEntries.end(), compare);

    // Generate the dictionaries.
    for (const auto& s : glslEntries) {
        textDictionary.addText(s.stage, s.shader);
    }
    for (const auto& s : essl1Entries) {
        textDictionary.addText(s.stage, s.shader);
    }
    for (auto& s : spirvEntries) {
        std::vector const spirv{ std::move(s.data) };
        s.dictionaryIndex = spirvDictionary.addBlob(spirv);
    }
    for (const auto& s : metalEntries) {
        textDictionary.addText(s.stage, s.shader);
    }
    for (const auto& s : wgslEntries) {
        textDictionary.addText(s.stage, s.shader);
    }

    bool const hasTextEntries = !glslEntries.empty() || !essl1Entries.empty() ||
            !metalEntries.empty() || !wgslEntries.empty();
    bool const emitTextDictionary = hasTextEntries || !mUseUniversalIr || mEmitLegacyShaders;
    const LineDictionary* resolvedTextDictionary = nullptr;
    if (emitTextDictionary) {
        textDictionary.resolve();

        // Emit dictionary chunk (TextDictionaryReader and DictionaryTextChunk)
        const auto& dictionaryChunk = container.push<DictionaryTextChunk>(
                std::move(textDictionary), DictionaryText);
        resolvedTextDictionary = &dictionaryChunk.getDictionary();
    }

    // Emit GLSL chunk (MaterialTextChunk).
    if (!glslEntries.empty()) {
        container.push<MaterialTextChunk>(std::move(glslEntries),
                *resolvedTextDictionary, MaterialGlsl);
    }

    // Emit ESSL1 chunk (MaterialTextChunk).
    if (!essl1Entries.empty()) {
        container.push<MaterialTextChunk>(std::move(essl1Entries),
                *resolvedTextDictionary, MaterialEssl1);
    }

    // Emit SPIRV chunks (SpirvDictionaryReader and MaterialBinaryChunk).
    if (!spirvEntries.empty()) {
        const bool stripInfo = !mGenerateDebugInfo;
        container.push<DictionarySpirvChunk>(std::move(spirvDictionary), stripInfo);
        container.push<MaterialBinaryChunk>(std::move(spirvEntries), MaterialSpirv);
    }

    // Emit Metal chunk (MaterialTextChunk).
    if (!metalEntries.empty()) {
        container.push<MaterialTextChunk>(std::move(metalEntries),
                *resolvedTextDictionary, MaterialMetal);
    }

    // Emit WGSL chunk (MaterialTextChunk).
    if (!wgslEntries.empty()) {
        container.push<MaterialTextChunk>(std::move(wgslEntries),
                *resolvedTextDictionary, MaterialWgsl);
    }

    if (mUseUniversalIr) {
        static_assert(uint16_t(TargetApi::OPENGL) == filair::API_OPENGL);
        static_assert(uint16_t(TargetApi::VULKAN) == filair::API_VULKAN);
        static_assert(uint16_t(TargetApi::METAL)  == filair::API_METAL);
        static_assert(uint16_t(TargetApi::WEBGPU) == filair::API_WEBGPU);

        // defaultMaterial's shared MOT fragment shader can be linked against legacy user vertex
        // shaders compiled at any optimization level. Matching legacy prepare() (which forces
        // PERFORMANCE for defaultMaterial) ensures Stage A DCE removes unused FrameUniforms and
        // ObjectUniforms from the shared MOT FS even in -g Debug builds.
        uir::EncodeOptions const uirOpts{
                .targetApiMask = static_cast<uint16_t>(mTargetApi),
                .optimization = mIsDefaultMaterial
                        ? Optimization::PERFORMANCE
                        : mRequestedOptimization,
                .emitMetalSideband = emitMetalSideband,
                .verifyRoundTrip = true,
                .scalarReplacementLimit = 100u,
        };
        uir::EncodedUirPackage encoded{};
        std::string uirError;
        if (!uir::encodeMaterialToUir(info, uirEntries, uirOpts, encoded, uirError)) {
            LOG(ERROR) << "Error encoding MAT_UIR for \"" << mMaterialName.c_str_safe()
                       << "\": " << uirError;
            return false;
        }
        container.push<MaterialUirChunk>(std::move(encoded.uirBytes));
        if (uirOpts.emitMetalSideband && !encoded.sidebandBytes.empty()) {
            container.push<MaterialUirSidebandChunk>(std::move(encoded.sidebandBytes));
        }
    }

    return true;
}

MaterialBuilder& MaterialBuilder::output(VariableQualifier qualifier, OutputTarget target,
        Precision precision, OutputType type, const char* name, int location) {
    FILAMENT_CHECK_PRECONDITION(target != OutputTarget::DEPTH || type == OutputType::FLOAT)
            << "Depth outputs must be of type FLOAT.";
    FILAMENT_CHECK_PRECONDITION(
            target != OutputTarget::DEPTH || qualifier == VariableQualifier::OUT)
            << "Depth outputs must use OUT qualifier.";

    FILAMENT_CHECK_PRECONDITION(location >= -1)
            << "Output location must be >= 0 (or use -1 for default location).";

    // A location value of -1 signals using the default location. We'll simply take the previous
    // output's location and add 1.
    if (location == -1) {
        location = mOutputs.empty() ? 0 : mOutputs.back().location + 1;
    }

    // Unconditionally add this output, then we'll check if we've maxed on on any particular target.
    mOutputs.emplace_back(name, qualifier, target, precision, type, location);

    uint8_t colorOutputCount = 0;
    uint8_t depthOutputCount = 0;
    for (const auto& output : mOutputs) {
        if (output.target == OutputTarget::COLOR) {
            colorOutputCount++;
        }
        if (output.target == OutputTarget::DEPTH) {
            depthOutputCount++;
        }
    }

    FILAMENT_CHECK_PRECONDITION(colorOutputCount <= MAX_COLOR_OUTPUT)
            << "A maximum of " << MAX_COLOR_OUTPUT << " COLOR outputs is allowed.";
    FILAMENT_CHECK_PRECONDITION(depthOutputCount <= MAX_DEPTH_OUTPUT)
            << "A maximum of " << MAX_DEPTH_OUTPUT << " DEPTH output is allowed.";

    assert_invariant(mOutputs.size() <= MAX_COLOR_OUTPUT + MAX_DEPTH_OUTPUT);

    return *this;
}

MaterialBuilder& MaterialBuilder::enableFramebufferFetch() noexcept {
    // This API is temporary, it is used to enable EXT_framebuffer_fetch for GLSL shaders,
    // this is used sparingly by filament's post-processing stage.
    mEnableFramebufferFetch = true;
    return *this;
}

MaterialBuilder& MaterialBuilder::vertexDomainDeviceJittered(bool const enabled) noexcept {
    mVertexDomainDeviceJittered = enabled;
    return *this;
}

MaterialBuilder& MaterialBuilder::useLegacyMorphing() noexcept {
    mUseLegacyMorphing = true;
    return *this;
}

MaterialBuilder& MaterialBuilder::materialSource(std::string_view const source) noexcept {
    mMaterialSource = source;
    return *this;
}

MaterialBuilder& MaterialBuilder::setApiLevel(uint32_t const apiLevel) noexcept {
    mApiLevel = apiLevel;
    return *this;
}

Package MaterialBuilder::build(JobSystem& jobSystem) {
    if (materialBuilderClients == 0) {
        LOG(ERROR) << "Error: MaterialBuilder::init() must be called before build().";
        // Return an empty package to signal a failure to build the material.
error:
        return Package::invalidPackage();
    }

    // Force post process materials to be unlit. This prevents imposing a lot of extraneous
    // data, code, and expectations for materials which do not need them.
    if (mMaterialDomain == MaterialDomain::POST_PROCESS) {
        mShading = Shading::UNLIT;
    }

    if (mMaterialDomain == MaterialDomain::SURFACE && !mOutputs.empty()) {
        if (mFeatureLevel == FeatureLevel::FEATURE_LEVEL_0) {
            LOG(ERROR) << "Error: feature level 0 does not support custom outputs.";
            goto error;
        }
        if (mOutputs.size() > 1) {
            LOG(ERROR) << "Error: surface materials only support a maximum of 1 custom output.";
            goto error;
        }
        if (mShading != Shading::UNLIT) {
            LOG(ERROR) << "Error: custom outputs are only supported for unlit surface materials.";
            goto error;
        }
        if (mBlendingMode != BlendingMode::OPAQUE) {
            LOG(ERROR) << "Error: surface materials with custom outputs must use opaque blending.";
            goto error;
        }
    }

    // Add a default color output.
    if (mMaterialDomain == MaterialDomain::POST_PROCESS && mOutputs.empty()) {
        output(VariableQualifier::OUT,
                OutputTarget::COLOR, Precision::DEFAULT, OutputType::FLOAT4, "color");
    }

    if (mMaterialDomain == MaterialDomain::SURFACE) {
        if (mRequiredAttributes[COLOR] &&
            !mVariables[int(Variable::CUSTOM4)].name.empty()) {
            // both the color attribute and the custom4 variable are present, that's not supported
            LOG(ERROR) << "Error: when the 'color' attribute is required 'Variable::CUSTOM4' is not supported.";
            goto error;
        }
    }

    // TODO: maybe check MaterialDomain::COMPUTE has outputs

    if (mCustomSurfaceShading && mShading != Shading::LIT) {
        LOG(ERROR) << "Error: customSurfaceShading can only be used with lit materials.";
        goto error;
    }

    if (mApiLevel < 1 || mApiLevel > UNSTABLE_MATERIAL_API_LEVEL) {
        LOG(ERROR) << "Error: api level can't be set below 1 or above unstable material level(" <<
                UNSTABLE_MATERIAL_API_LEVEL << ")";
        goto error;
    }

    // prepareToBuild must be called first, to populate mCodeGenPermutations.
    MaterialInfo info{};
    prepareToBuild(info);

    // check level features
    if (!checkMaterialLevelFeatures(info)) {
        goto error;
    }

    // Run checks, in order.
    // The call to findProperties populates mProperties and must come before runSemanticAnalysis.
    // Return an empty package to signal a failure to build the material.

    // For finding properties and running semantic analysis, we always use the same code gen
    // permutation. This is the first permutation generated with default arguments passed to matc.
    CodeGenParams const semanticCodeGenParams = {
            .shaderModel = ShaderModel::MOBILE,
            .targetApi = TargetApi::OPENGL,
            .targetLanguage = TargetLanguage::SPIRV,
            .featureLevel = info.featureLevel,
    };

    if (!findAllProperties(semanticCodeGenParams)) {
        goto error;
    }

    if (mProperties[size_t(Property::CLIP_SPACE_TRANSFORM)] &&
        mProperties[size_t(Property::CLIP_SPACE_POSITION)]) {
        LOG(WARNING) << "Warning: material \"" << mMaterialName.c_str()
                     << "\" writes to both clipSpaceTransform and clipSpacePosition. "
                     << "clipSpacePosition will take precedence and clipSpaceTransform will be ignored.";
    }

    if (!runSemanticAnalysis(&info, semanticCodeGenParams)) {
        goto error;
    }

    // Create chunk tree.
    ChunkContainer container;
    writeCommonChunks(container, info);
    if (mMaterialDomain == MaterialDomain::SURFACE) {
        writeSurfaceChunks(container);
    }

    info.useLegacyMorphing = mUseLegacyMorphing;

    // Generate all shaders and write the shader chunks.

    std::vector<Variant> variants;
    switch (mMaterialDomain) {
        case MaterialDomain::SURFACE:
            variants = determineSurfaceVariants(mVariantFilter, isLit(), mShadowMultiplier);
            break;
        case MaterialDomain::POST_PROCESS:
            variants = determinePostProcessVariants();
            break;
        case MaterialDomain::COMPUTE:
            variants = determineComputeVariants();
            break;
    }

    bool const success = generateShaders(jobSystem, variants, container, info);
    if (!success) {
        // Return an empty package to signal a failure to build the material.
        goto error;
    }

    // Flatten all container chunks into a single package and compute its CRC32 value, storing it as
    // a separate chunk.
    constexpr size_t crc32ChunkSize = sizeof(uint64_t) + sizeof(uint32_t) + sizeof(uint32_t);
    const size_t originalContainerSize = container.getSize();
    const size_t signedContainerSize = originalContainerSize + crc32ChunkSize;

    Package package(signedContainerSize);
    Flattener f{ package.getData() };
    size_t const flattenSize = container.flatten(f);

    std::vector<uint32_t> crc32Table;
    hash::crc32GenerateTable(crc32Table);
    uint32_t const crc = hash::crc32Update(0, f.getStartPtr(), flattenSize, crc32Table);
    f.writeUint64(MaterialCrc32);
    f.writeUint32(sizeof(crc));
    f.writeUint32(crc);

    assert_invariant(flattenSize == originalContainerSize);
    assert_invariant(signedContainerSize == f.getBytesWritten());

    return package;
}

using namespace backend;
static const char* to_string(ShaderStageFlags const stageFlags) noexcept {
    switch (stageFlags) {
        case ShaderStageFlags::NONE:                    return "{ }";
        case ShaderStageFlags::VERTEX:                  return "{ vertex }";
        case ShaderStageFlags::FRAGMENT:                return "{ fragment }";
        case ShaderStageFlags::COMPUTE:                 return "{ compute }";
        case ShaderStageFlags::ALL_SHADER_STAGE_FLAGS:  return "{ vertex | fragment | COMPUTE }";
    }
    return nullptr;
}

bool MaterialBuilder::checkMaterialLevelFeatures(MaterialInfo const& info) const noexcept {

    auto logSamplerOverflow = [](SamplerInterfaceBlock const& sib, utils::LogSeverity severity) {
        auto const& samplers = sib.getSamplerInfoList();
        auto const* stage = to_string(sib.getStageFlags());
        for (auto const& sampler: samplers) {
            LOG(LEVEL(severity)) << "\"" << sampler.name.c_str() << "\" "
                   << Enums::toString(sampler.type) << " " << stage << '\n';
        }
    };

    // Fails if the material uses more samplers than guaranteed by its feature level. Here, each
    // external sampler counts as a single texture regardless of the backend. Its actual cost
    // depends on the backend and the device (e.g. 4 textures on WebGPU), and can optionally be
    // validated when the material is loaded (see MaterialDefinition::checkSamplerLimits()).
    //
    // On OpenGL ES and Vulkan, counting each external sampler as 2 textures is a good heuristic
    // for mobile devices. If the material targets either backend and exceeds the limit under
    // that accounting, a warning is emitted, but the check does not fail.
    auto checkSamplerCount = [this, &info, &logSamplerOverflow]() -> bool {
        if (mNoSamplerValidation) {
            return true;
        }

        uint32_t const userSamplerCount = info.sib.getSize();
        auto const& samplerList = info.sib.getSamplerInfoList();
        uint32_t const externalSamplerCount = uint32_t(std::count_if(
                samplerList.begin(), samplerList.end(),
                [](SamplerInterfaceBlock::SamplerInfo const& sampler) {
                    return sampler.type == SamplerInterfaceBlock::Type::SAMPLER_EXTERNAL;
                }));

        // Count how many samplers filament uses based on the material properties. This must
        // match descriptor_sets::getPerViewDescriptorSetLayout().
        // note: currently SSAO is not used with unlit, but we want to keep that possibility.
        uint32_t textureUsedByFilamentCount = 4;    // shadowMap, structure, ssao, fog texture
        if (info.isLit) {
            textureUsedByFilamentCount += 2;        // dfg, specular
        }
        if (info.reflectionMode == ReflectionMode::SCREEN_SPACE ||
            info.refractionMode == RefractionMode::SCREEN_SPACE) {
            textureUsedByFilamentCount += 1;        // ssr
        }
        if (mVariantFilter & uint32_t(UserVariantFilterBit::FOG)) {
            textureUsedByFilamentCount -= 1;        // fog texture
        }

        uint32_t const maxTextureCount =
                FEATURE_LEVEL_CAPS[+info.featureLevel].MAX_FRAGMENT_SAMPLER_COUNT;
        uint32_t const maxUserSamplerCount = maxTextureCount - textureUsedByFilamentCount;
        if (userSamplerCount > maxUserSamplerCount) {
            LOG(ERROR) << "Error: material \"" << mMaterialName.c_str()
                   << "\" has feature level " << +info.featureLevel
                   << " and is using more than " << maxUserSamplerCount
                   << " samplers.";
            logSamplerOverflow(info.sib, utils::LogSeverity::kError);
            return false;
        }

        bool const targetsGlesOrVulkan =
                any(mTargetApi & (TargetApi::OPENGL | TargetApi::VULKAN));
        if (targetsGlesOrVulkan &&
                userSamplerCount + externalSamplerCount > maxUserSamplerCount) {
            LOG(WARNING) << "Warning: material \"" << mMaterialName.c_str()
                   << "\" has feature level " << +info.featureLevel
                   << " and is using more than " << maxUserSamplerCount
                   << " samplers when each external sampler is counted as 2. This may exceed"
                   << " the sampler limits of OpenGL ES or Vulkan mobile devices.";
            logSamplerOverflow(info.sib, utils::LogSeverity::kWarning);
        }
        return true;
    };

    switch (info.featureLevel) {
        case FeatureLevel::FEATURE_LEVEL_0:
            // TODO: check FEATURE_LEVEL_0 features (e.g. unlit only, no texture arrays, etc...)
            if (info.isLit) {
                LOG(ERROR) << "Error: material \"" << mMaterialName.c_str()
                       << "\" has feature level " << +info.featureLevel
                       << " and is not 'unlit'.";
                return false;
            }
            return true;
        case FeatureLevel::FEATURE_LEVEL_1:
        case FeatureLevel::FEATURE_LEVEL_2: {
            if (!checkSamplerCount()) {
                return false;
            }
            auto const& samplerList = info.sib.getSamplerInfoList();
            using SamplerInfo = SamplerInterfaceBlock::SamplerInfo;
            // TODO: can be replaced with std::ranges once client fully supports c++20
            if (std::any_of(samplerList.begin(), samplerList.end(), [](const SamplerInfo& sampler) {
                    return sampler.type == SamplerType::SAMPLER_CUBEMAP_ARRAY;
                })) {
                LOG(ERROR) << "Error: material \"" << mMaterialName.c_str()
                       << "\" has feature level " << +info.featureLevel
                       << " and uses a samplerCubemapArray.";
                logSamplerOverflow(info.sib, utils::LogSeverity::kError);
                return false;
            }
            break;
        }
        case FeatureLevel::FEATURE_LEVEL_3: {
            if (!checkSamplerCount()) {
                return false;
            }
            break;
        }
    }
    return true;
}

bool MaterialBuilder::hasCustomVaryings() const noexcept {
    for (const auto& variable : mVariables) {
        if (!variable.name.empty()) {
            return true;
        }
    }
    return false;
}

bool MaterialBuilder::needsCustomDepthFragmentProgram(
        MaterialInfo const& info) const noexcept {
    if (mUseDefaultDepthVariant) {
        return false;
    }
    return info.userMaterialHasCustomDepth ||
           mBlendingMode == BlendingMode::MASKED ||
           (mTransparentShadow &&
            (mBlendingMode == BlendingMode::TRANSPARENT ||
             mBlendingMode == BlendingMode::FADE));
}

bool MaterialBuilder::needsStandardDepthProgram(MaterialInfo const& info) const noexcept {
    if (mUseDefaultDepthVariant) {
        return false;
    }
    return needsCustomDepthFragmentProgram(info) ||
           info.userMaterialVertexHasCustomDepth ||
           mProperties[size_t(Property::CLIP_SPACE_TRANSFORM)] ||
           mProperties[size_t(Property::CLIP_SPACE_POSITION)] ||
           mVertexDomain != VertexDomain::OBJECT ||
           mUseLegacyMorphing;
}

std::string MaterialBuilder::peek(backend::ShaderStage const stage,
        const CodeGenParams& params, const PropertyList& properties) noexcept {

    ShaderGenerator const sg(properties, mVariables, mOutputs, mDefines, mConstants, mPushConstants,
            mMaterialFragmentCode.getCode(), mMaterialFragmentCode.getLineOffset(),
            mMaterialVertexCode.getCode(), mMaterialVertexCode.getLineOffset(),
            mMaterialDomain);

    MaterialInfo info;
    prepareToBuild(info);

    switch (stage) {
        case ShaderStage::VERTEX:
            return sg.createSurfaceVertexProgram(
                    params.shaderModel, params.targetApi, params.targetLanguage,
                    params.featureLevel, info, {}, mInterpolation, mVertexDomain, mVariantFilter,
                    mApiLevel);
        case ShaderStage::FRAGMENT:
            return sg.createSurfaceFragmentProgram(
                    params.shaderModel, params.targetApi, params.targetLanguage,
                    params.featureLevel, info, {}, mInterpolation, mVariantFilter, mApiLevel);
        case ShaderStage::COMPUTE:
            return sg.createSurfaceComputeProgram(
                    params.shaderModel, params.targetApi, params.targetLanguage,
                    params.featureLevel, info, mApiLevel);
    }
    return {};
}

static Program::UniformInfo extractUniforms(BufferInterfaceBlock const& uib) noexcept {
    auto list = uib.getFieldInfoList();
    Program::UniformInfo uniforms = Program::UniformInfo::with_capacity(list.size());

    char const firstLetter = std::tolower( uib.getName().at(0) );
    std::string_view const nameAfterFirstLetter{
        uib.getName().data() + 1, uib.getName().size() - 1 };

    for (auto const& item : list) {
        // construct the fully qualified name
        std::string qualified;
        qualified.reserve(uib.getName().size() + item.name.size() + 1u);
        qualified.append({ &firstLetter, 1u });
        qualified.append(nameAfterFirstLetter);
        qualified.append(".");
        qualified.append({ item.name.data(), item.name.size() });

        uniforms.push_back({
            { qualified.data(), qualified.size() },
            item.offset,
            uint8_t(item.size < 1u ? 1u : item.size),
            item.type
        });
    }
    return uniforms;
}

void MaterialBuilder::writeCommonChunks(ChunkContainer& container, MaterialInfo& info) const noexcept {
    container.emplace<uint32_t>(MaterialVersion, MATERIAL_VERSION);
    container.emplace<uint8_t>(MaterialFeatureLevel, (uint8_t)info.featureLevel);
    container.emplace<const char*>(MaterialName, mMaterialName.c_str_safe());
    container.emplace<const char*>(MaterialCompilationParameters,
            mCompilationParameters.c_str_safe());
    container.emplace<uint32_t>(MaterialShaderModels, mShaderModels.getValue());
    container.emplace<uint8_t>(ChunkType::MaterialDomain, static_cast<uint8_t>(mMaterialDomain));

    // if that ever needed to change, this would require a material version bump
    static_assert(sizeof(uint32_t) >= sizeof(UserVariantFilterMask));

    container.emplace<uint32_t>(MaterialVariantFilterMask, mVariantFilter);

    using namespace filament;

    if (info.featureLevel == FeatureLevel::FEATURE_LEVEL_0) {
        // FIXME: don't hardcode this
        FixedCapacityVector<std::tuple<uint8_t, CString, Program::UniformInfo>> list({
                { 0, "FrameUniforms",  extractUniforms(UibGenerator::getPerViewUib()) },
                { 1, "ObjectUniforms", extractUniforms(UibGenerator::getPerRenderableUib()) },
                { 2, "MaterialParams", extractUniforms(info.uib) },
        });
        auto& uniforms = std::get<2>(list[1]);
        uniforms.clear();
        uniforms.reserve(6);
        uniforms.push_back({
                "objectUniforms.data[0].worldFromModelMatrix",
                offsetof(PerRenderableUib, data[0].worldFromModelMatrix), 1,
                UniformType::MAT4 });
        uniforms.push_back({
                "objectUniforms.data[0].worldFromModelNormalMatrix",
                offsetof(PerRenderableUib, data[0].worldFromModelNormalMatrix), 1,
                UniformType::MAT3 });
        uniforms.push_back({
                "objectUniforms.data[0].morphTargetCount",
                offsetof(PerRenderableUib, data[0].morphTargetCount), 1,
                UniformType::INT });
        uniforms.push_back({
                "objectUniforms.data[0].flagsChannels",
                offsetof(PerRenderableUib, data[0].flagsChannels), 1,
                UniformType::INT });
        uniforms.push_back({
                "objectUniforms.data[0].objectId",
                offsetof(PerRenderableUib, data[0].objectId), 1,
                UniformType::INT });
        uniforms.push_back({
                "objectUniforms.data[0].userData",
                offsetof(PerRenderableUib, data[0].userData), 1,
                UniformType::FLOAT });

        container.push<MaterialBindingUniformInfoChunk>(std::move(list));

        using Container = FixedCapacityVector<std::pair<CString, uint8_t>>;
        auto attributes = Container::with_capacity(sAttributeDatabase.size());
        for (auto const& attribute: sAttributeDatabase) {
            std::string name("mesh_");
            name.append(attribute.name);
            attributes.emplace_back(CString{ name.data(), name.size() }, attribute.location);
        }
        container.push<MaterialAttributesInfoChunk>(std::move(attributes));
    }

    // User parameters (UBO)
    container.push<MaterialUniformInterfaceBlockChunk>(info.uib);

    // User texture parameters
    container.push<MaterialSamplerInterfaceBlockChunk>(info.sib);

    // Descriptor layout and descriptor name/binding mapping
    container.push<MaterialDescriptorBindingsChuck>(info.sib);
    container.push<MaterialDescriptorSetLayoutChunk>(info.sib);

    // User constant parameters
    FixedCapacityVector<MaterialConstant> constantsEntry(mConstants.size());
    std::transform(mConstants.begin(), mConstants.end(), constantsEntry.begin(),
            [](Constant const& c) { return MaterialConstant(c.name, c.type, c.defaultValue); });
    container.push<MaterialConstantParametersChunk>(std::move(constantsEntry));

    FixedCapacityVector<MaterialPushConstant> pushConstantsEntry(mPushConstants.size());
    std::transform(mPushConstants.begin(), mPushConstants.end(), pushConstantsEntry.begin(),
            [](PushConstant const& c) {
                return MaterialPushConstant(c.name.c_str(), c.type, c.stage);
            });
    container.push<MaterialPushConstantParametersChunk>(
            CString(PUSH_CONSTANT_STRUCT_VAR_NAME), std::move(pushConstantsEntry));

    // TODO: should we write the SSBO info? this would only be needed if we wanted to provide
    //       an interface to set [get?] values in the buffer. But we can do that easily
    //       with a c-struct (what about kotlin/java?). tbd.

    if (mMaterialDomain != MaterialDomain::COMPUTE) {
        // User Subpass
        container.push<MaterialSubpassInterfaceBlockChunk>(info.subpass);

        container.emplace<bool>(MaterialDoubleSidedSet, mDoubleSidedCapability);
        container.emplace<bool>(MaterialDoubleSided, mDoubleSided);
        container.emplace<uint8_t>(MaterialBlendingMode,
                static_cast<uint8_t>(mBlendingMode));

        if (mBlendingMode == BlendingMode::CUSTOM) {
            uint32_t const blendFunctions =
                    (uint32_t(mCustomBlendFunctions[0]) << 24) |
                    (uint32_t(mCustomBlendFunctions[1]) << 16) |
                    (uint32_t(mCustomBlendFunctions[2]) <<  8) |
                    (uint32_t(mCustomBlendFunctions[3]) <<  0);
            container.emplace< uint32_t >(MaterialBlendFunction, blendFunctions);
        }

        container.emplace<uint8_t>(MaterialTransparencyMode,
                static_cast<uint8_t>(mTransparencyMode));
        container.emplace<uint8_t>(MaterialReflectionMode,
                static_cast<uint8_t>(mReflectionMode));
        container.emplace<bool>(MaterialColorWrite, mColorWrite);
        container.emplace<bool>(MaterialDepthWriteSet, mDepthWriteSet);
        container.emplace<bool>(MaterialDepthWrite, mDepthWrite);
        container.emplace<bool>(MaterialDepthTest, mDepthTest);
        container.emplace<bool>(MaterialInstanced, mInstanced);
        container.emplace<bool>(MaterialAlphaToCoverageSet, mAlphaToCoverageSet);
        container.emplace<bool>(MaterialAlphaToCoverage, mAlphaToCoverage);
        container.emplace<uint8_t>(MaterialCullingMode,
                static_cast<uint8_t>(mCullingMode));

        uint64_t properties = 0;
        UTILS_NOUNROLL
        for (size_t i = 0; i < MATERIAL_PROPERTIES_COUNT; i++) {
            if (mProperties[i]) {
                properties |= uint64_t(1u) << i;
            }
        }
        container.emplace<uint64_t>(MaterialProperties, properties);
        container.emplace<uint8_t>(MaterialStereoscopicType, static_cast<uint8_t>(mStereoscopicType));
    }

    if (!mMaterialSource.empty()) {
        container.push<CompressedStringChunk>(
                MaterialSource, mMaterialSource,
                CompressedStringChunk::CompressionLevel::MAX);
    }
}

void MaterialBuilder::writeSurfaceChunks(ChunkContainer& container) const noexcept {
    if (mBlendingMode == BlendingMode::MASKED) {
        container.emplace<float>(MaterialMaskThreshold, mMaskThreshold);
    }

    container.emplace<uint8_t>(MaterialShading, static_cast<uint8_t>(mShading));

    if (mShading == Shading::UNLIT) {
        container.emplace<bool>(MaterialShadowMultiplier, mShadowMultiplier);
    }

    container.emplace<uint8_t>(MaterialRefraction, static_cast<uint8_t>(mRefractionMode));
    container.emplace<uint8_t>(MaterialRefractionType,
            static_cast<uint8_t>(mRefractionType));
    container.emplace<bool>(MaterialClearCoatIorChange, mClearCoatIorChange);
    container.emplace<uint32_t>(MaterialRequiredAttributes,
            mRequiredAttributes.getValue());
    container.emplace<bool>(MaterialSpecularAntiAliasing, mSpecularAntiAliasing);
    container.emplace<float>(MaterialSpecularAntiAliasingVariance,
            mSpecularAntiAliasingVariance);
    container.emplace<float>(MaterialSpecularAntiAliasingThreshold,
            mSpecularAntiAliasingThreshold);
    container.emplace<uint8_t>(MaterialVertexDomain, static_cast<uint8_t>(mVertexDomain));
    container.emplace<uint8_t>(MaterialInterpolation,
            static_cast<uint8_t>(mInterpolation));
}

MaterialBuilder& MaterialBuilder::noSamplerValidation(bool const enabled) noexcept {
    mNoSamplerValidation = enabled;
    return *this;
}

MaterialBuilder& MaterialBuilder::includeEssl1(bool const enabled) noexcept {
    mIncludeEssl1 = enabled;
    return *this;
}

MaterialBuilder& MaterialBuilder::useUniversalIr(
        bool const enabled, bool const emitLegacy) noexcept {
    mUseUniversalIr = enabled;
    mEmitLegacyShaders = emitLegacy;
    return *this;
}

} // namespace filamat
