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

#include "CommandStreamDispatcher.h"
#include "DynamicSpecConstKey.h"
#include "filament_test_resources.h"
#include "MaterialParser.h"
#include "MockDriver.h"

#include "details/Engine.h"
#include "details/Material.h"
#include "details/View.h"

#include "ds/DescriptorSet.h"
#include "ds/DescriptorSetLayout.h"

#include "generated/resources/materials.h"

#include <filament/Engine.h>
#include <filament/LightManager.h>
#include <filament/Material.h>
#include <filament/MaterialInstance.h>
#include <filament/Scene.h>

#include <filamat/MaterialBuilder.h>

#include <utils/Entity.h>
#include <utils/EntityManager.h>
#include <utils/Panic.h>

#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <tuple>
#include <vector>

using namespace filament;

namespace {

std::vector<std::unique_ptr<char[]>> churnHeapForMaterialParser() {
    std::vector<std::unique_ptr<char[]>> churn;
    churn.reserve(128);
    for (int i = 0; i < 128; ++i) {
        auto buf = std::make_unique<char[]>(296);
        std::memset(buf.get(), 0xAA, 296);
        churn.push_back(std::move(buf));
    }
    return churn;
}

#if defined(FILAMENT_SUPPORTS_MOTION_VECTORS)
// Returns the motion vectors variants that FEngine::compile() would prepare for this view.
std::vector<Variant> getMotionVectorsCompileVariants(View const* view, Material const* material,
        utils::tribool const skinning) {
    auto const variants = FEngine::getMaterialCompileVariants(downcast(view), downcast(material),
            skinning);
    std::vector<Variant> result;
    for (auto const v : variants) {
        if (Variant::isMotionVectorsVariant(v)) {
            result.push_back(v);
        }
    }
    return result;
}

Material* buildUnlitMaterial(Engine& engine, BlendingMode const blending,
        UserVariantFilterMask const variantFilter) {
    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("UnlitMaterial");
    builder.shading(Shading::UNLIT);
    builder.blending(blending);
    builder.variantFilter(variantFilter);
    filamat::Package const package = builder.build(engine.getJobSystem());
    if (!package.isValid()) {
        return nullptr;
    }
    return Material::Builder().package(package.getData(), package.getSize()).build(engine);
}
#endif

// Parameters: (enable_program_cache feature flag, whether to duplicate the instance).
class SpecializedInstanceLifetimeTest : public testing::TestWithParam<std::tuple<bool, bool>> {};

} // anonymous namespace

TEST(MaterialTransformName, QuerySamplerWithTransform) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    Material* material = Material::Builder()
                                 .package(FILAMENT_TEST_RESOURCES_TEST_MATERIAL_TRANSFORMNAME_DATA,
                                         FILAMENT_TEST_RESOURCES_TEST_MATERIAL_TRANSFORMNAME_SIZE)
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    EXPECT_STREQ(material->getParameterTransformName("sampler"), "transform");

    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(MaterialTransformName, QueryMultipleSamplersWithTransforms) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    Material* material = Material::Builder()
                                 .package(FILAMENT_TEST_RESOURCES_TEST_MATERIAL_TRANSFORMNAME_DATA,
                                         FILAMENT_TEST_RESOURCES_TEST_MATERIAL_TRANSFORMNAME_SIZE)
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    EXPECT_STREQ(material->getParameterTransformName("sampler"), "transform");
    EXPECT_STREQ(material->getParameterTransformName("videoTexture"), "videoTransform");

    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(MaterialTransformName, QuerySamplerWithoutTransform) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);
    Material* material = Material::Builder()
                                 .package(FILAMENT_TEST_RESOURCES_TEST_MATERIAL_TRANSFORMNAME_DATA,
                                         FILAMENT_TEST_RESOURCES_TEST_MATERIAL_TRANSFORMNAME_SIZE)
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    EXPECT_EQ(material->getParameterTransformName("sampler2"), nullptr);

    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(MaterialTransformName, QueryMultipleSamplersWithoutTransforms) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    Material* material = Material::Builder()
                                 .package(FILAMENT_TEST_RESOURCES_TEST_MATERIAL_TRANSFORMNAME_DATA,
                                         FILAMENT_TEST_RESOURCES_TEST_MATERIAL_TRANSFORMNAME_SIZE)
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    EXPECT_EQ(material->getParameterTransformName("sampler1"), nullptr);
    EXPECT_EQ(material->getParameterTransformName("sampler3"), nullptr);

    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(Material, MaterialWithSourceMaterialSuccessfullyRetrieveSource) {
    // Need to set a specific backend to create a proper MaterialParser.
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    std::string shaderCode(R"(
        void material(inout MaterialInputs material) {
            prepareMaterial(material);
            material.baseColor = vec4(1.);
        }
    )");
    filamat::MaterialBuilder builder;
    builder.init();
    builder.materialSource(shaderCode);
    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    Material* material = Material::Builder()
                                 .package(result.getData(), result.getSize())
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    EXPECT_EQ(material->getSource(), shaderCode);

    engine->destroy(material);
    Engine::destroy(engine);
}


TEST(Material, MaterialWithoutSourceMaterialReturnsEmptySource) {
    // Need to set a specific backend to create a proper MaterialParser.
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);
    filamat::MaterialBuilder builder;
    builder.init();
    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    Material* material = Material::Builder()
                                 .package(result.getData(), result.getSize())
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    EXPECT_EQ(material->getSource(), "");

    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(Material, MaterialSettingValidApiLevelReturnsAnValidPackage) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.setApiLevel(filament::RELEASED_MATERIAL_API_LEVEL);
    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    builder.init();
    builder.setApiLevel(filament::UNSTABLE_MATERIAL_API_LEVEL);
    result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    Engine::destroy(engine);
}

TEST(Material, MaterialSettingInvalidApiLevelReturnsAnInvalidPackage) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder builder;
    builder.init();
    // Set the API level higher than unstable, which is illegal.
    builder.setApiLevel(filament::UNSTABLE_MATERIAL_API_LEVEL + 1);
    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_FALSE(result.isValid());

    builder.init();
    // Set the API level lower than the minimum.
    builder.setApiLevel(0);
    result = builder.build(engine->getJobSystem());
    ASSERT_FALSE(result.isValid());

    Engine::destroy(engine);
}

TEST(MaterialInstanceTest, SetConstant) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    std::string shaderCode(R"(
        void material(inout MaterialInputs material) {
            prepareMaterial(material);
            material.baseColor = vec4(1.0);
        }
    )");

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("MaterialInstanceTest");
    builder.material(shaderCode.c_str());
    builder.constant("myFloat", filamat::MaterialBuilder::ConstantType::FLOAT, 1.0f);
    builder.constant("myInt", filamat::MaterialBuilder::ConstantType::INT, 2);
    builder.constant("myBool", filamat::MaterialBuilder::ConstantType::BOOL, false);

    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    Material* material = Material::Builder()
            .package(result.getData(), result.getSize())
            .build(*engine);
    ASSERT_NE(material, nullptr);

    MaterialInstance* instance = material->createInstance();
    ASSERT_NE(instance, nullptr);

    // Verify default values
    EXPECT_EQ(instance->getConstant<float>("myFloat"), 1.0f);
    EXPECT_EQ(instance->getConstant<int32_t>("myInt"), 2);
    EXPECT_EQ(instance->getConstant<bool>("myBool"), false);

    // Set new values
    instance->setConstant("myFloat", 3.0f);
    instance->setConstant("myInt", 4);
    instance->setConstant("myBool", true);

    // Verify new values
    EXPECT_EQ(instance->getConstant<float>("myFloat"), 3.0f);
    EXPECT_EQ(instance->getConstant<int32_t>("myInt"), 4);
    EXPECT_EQ(instance->getConstant<bool>("myBool"), true);

    engine->destroy(instance);
    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(MaterialInstanceTest, ParameterLargerThanFieldIsRejected) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    std::string shaderCode(R"(
        void material(inout MaterialInputs material) {
            prepareMaterial(material);
            material.baseColor = vec4(1.0);
        }
    )");

    // Layout: "m" at bytes [0, 48), "f" at 48, "g" at 52, "a" at [64, 96).
    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("MaterialInstanceTest");
    builder.material(shaderCode.c_str());
    builder.parameter("m", filamat::MaterialBuilder::UniformType::MAT3);
    builder.parameter("f", filamat::MaterialBuilder::UniformType::FLOAT);
    builder.parameter("g", filamat::MaterialBuilder::UniformType::FLOAT);
    builder.parameter("a", 2, filamat::MaterialBuilder::UniformType::FLOAT);

    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    Material* material = Material::Builder()
            .package(result.getData(), result.getSize())
            .build(*engine);
    ASSERT_NE(material, nullptr);

    MaterialInstance* instance = material->createInstance();
    ASSERT_NE(instance, nullptr);

    instance->setParameter("m", math::mat3f{ 2.0f });
    EXPECT_EQ(instance->getParameter<math::mat3f>("m"), math::mat3f{ 2.0f });
    math::mat3f const mat[1] = { math::mat3f{ 3.0f } };
    instance->setParameter("m", mat, 1);
    instance->setParameter("f", 1.0f);
    EXPECT_EQ(instance->getParameter<float>("f"), 1.0f);
    float const one[1] = { 1.0f };
    instance->setParameter("f", one, 1);
    instance->setParameter("g", 3.0f);
    float const two[2] = { 1.0f, 2.0f };
    instance->setParameter("a", two, 2);

#if GTEST_HAS_EXCEPTIONS
    // These stay inside the buffer but overrun the next field.
    EXPECT_THROW(instance->setParameter("f", math::float4{ 9.0f }), utils::PreconditionPanic);
    EXPECT_EQ(instance->getParameter<float>("g"), 3.0f);
    EXPECT_THROW(instance->setParameter("f", math::float2{}), utils::PreconditionPanic);
    EXPECT_THROW(instance->setParameter("f", math::mat3f{}), utils::PreconditionPanic);
    EXPECT_THROW(instance->setParameter("m", math::mat4f{}), utils::PreconditionPanic);
    EXPECT_THROW(instance->setParameter("f", two, 2), utils::PreconditionPanic);
    math::mat3f const mats[2] = {};
    EXPECT_THROW(instance->setParameter("m", mats, 2), utils::PreconditionPanic);
    EXPECT_THROW(instance->getParameter<math::float4>("f"), utils::PreconditionPanic);
    EXPECT_THROW(instance->getParameter<math::mat3f>("f"), utils::PreconditionPanic);
    EXPECT_THROW(instance->getParameter<math::mat4f>("m"), utils::PreconditionPanic);

    // This one runs past the end of the buffer.
    float const three[3] = { 1.0f, 2.0f, 3.0f };
    EXPECT_THROW(instance->setParameter("a", three, 3), utils::PreconditionPanic);
#endif

    engine->destroy(instance);
    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(Material, CompileMaterialWithSkinningEnabled) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);

    filamat::MaterialBuilder builder;
    builder.init();

    builder.name("UnlitMaterial");
    builder.shading(Shading::UNLIT);

    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    View* view = engine->createView();
    ASSERT_NE(view, nullptr);

    Material* material = Material::Builder()
                                 .package(result.getData(), result.getSize())
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    auto variants = FEngine::getMaterialCompileVariants(
            downcast(view), downcast(material),
            /* skinning= */ utils::tribool(true));

    EXPECT_FALSE(variants.empty());
    for (auto const v : variants) {
        EXPECT_TRUE(v.hasSkinningOrMorphing());
    }

    // Unlit materials (without a shadow multiplier) never receive shadows.
    auto const specKeys = FEngine::getMaterialCompileDynamicSpecConstKey(
            downcast(view), downcast(material), /* shadowReceiver= */ utils::tribool{});
    EXPECT_FALSE(specKeys.empty());
    for (auto const specKey : specKeys) {
        EXPECT_FALSE(specKey.hasShadowReceiver());
    }

    engine->destroy(view);
    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(Material, CompileLitMaterialWithShadowReceiverEnabled) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);

    filamat::MaterialBuilder builder;
    builder.init();

    builder.name("LitMaterial");
    builder.shading(Shading::LIT);

    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    View* view = engine->createView();
    ASSERT_NE(view, nullptr);

    Material* material = Material::Builder()
                                 .package(result.getData(), result.getSize())
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    auto const specKeys = FEngine::getMaterialCompileDynamicSpecConstKey(
            downcast(view), downcast(material), /* shadowReceiver= */ utils::tribool(true));
    ASSERT_EQ(specKeys.size(), 1u);
    EXPECT_TRUE(specKeys[0].hasShadowReceiver());

    auto const allSpecKeys = FEngine::getMaterialCompileDynamicSpecConstKey(
            downcast(view), downcast(material), /* shadowReceiver= */ utils::tribool{});
    ASSERT_EQ(allSpecKeys.size(), 2u);
    EXPECT_FALSE(allSpecKeys[0].hasShadowReceiver());
    EXPECT_TRUE(allSpecKeys[1].hasShadowReceiver());

    FEngine const& fengine = downcast(*engine);
    MaterialDefinition const& definition = downcast(material)->getDefinition();
    DynamicSpecConstKey dynamicLighting;
    dynamicLighting.setDynamicLighting(true);
    DynamicSpecConstKey dynamicLightingAndShadowReceiver = dynamicLighting;
    dynamicLightingAndShadowReceiver.setShadowReceiver(true);

    EXPECT_TRUE(definition.isValidProgram(
            Variant(Variant::S2D), dynamicLightingAndShadowReceiver,
            fengine.getShaderModel(), fengine.isStereoSupported()));
    EXPECT_TRUE(definition.isValidProgram(
            Variant(Variant::S2D), dynamicLighting,
            fengine.getShaderModel(), fengine.isStereoSupported()));
    EXPECT_TRUE(definition.isValidProgram(
            Variant(Variant::SPECIAL_SSR_VARIANT), DynamicSpecConstKey{},
            fengine.getShaderModel(), fengine.isStereoSupported()));

    EXPECT_TRUE(definition.isShadowSampler2DSupported());
    EXPECT_TRUE(definition.isVsmSupported());
    auto const resolved = definition.resolveProgram(
            Variant(Variant::S2D), dynamicLightingAndShadowReceiver);
    EXPECT_EQ(resolved.variant, Variant(Variant::S2D));
    EXPECT_TRUE(resolved.specKey.hasShadowReceiver());

    // S2D depends only on the view's shadow type, even when hasShadowing() is false.
    view->setShadowType(ShadowType::VSM);
    EXPECT_FALSE(downcast(view)->hasShadowing());
    bool hasStandardVariant = false;
    for (auto const v : FEngine::getMaterialCompileVariants(
                 downcast(view), downcast(material),
                 /* skinning= */ utils::tribool(false))) {
        if (Variant::isValidStandardVariant(v)) {
            hasStandardVariant = true;
            EXPECT_TRUE(Variant::isShadowSampler2DVariant(v));
        }
    }
    EXPECT_TRUE(hasStandardVariant);

    engine->destroy(view);
    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(MaterialVariant, DynamicLightingSpecKeySupportsStandardVariants) {
    DynamicSpecConstKey dynamicLighting;
    dynamicLighting.setDynamicLighting(true);

    constexpr Variant::type_t STANDARD_VARIANTS[] = {
            0,
            Variant::SKN,
            Variant::S2D,
            Variant::S2D | Variant::SKN,
            Variant::S2D | Variant::STE,
    };

    for (Variant::type_t const key : STANDARD_VARIANTS) {
        Variant const variant(key);
        EXPECT_FALSE(Variant::isSSRVariant(variant));
        EXPECT_TRUE(DynamicSpecConstKey::filterProgramSpecKey(
                variant, dynamicLighting, MaterialDomain::SURFACE, true).hasDynamicLighting());
    }

    EXPECT_FALSE(DynamicSpecConstKey::filterProgramSpecKey(
            Variant(Variant::SPECIAL_SSR_VARIANT), dynamicLighting,
            MaterialDomain::SURFACE, true).hasDynamicLighting());
    EXPECT_FALSE(DynamicSpecConstKey::filterProgramSpecKey(
            Variant(Variant::DEPTH_VARIANT), dynamicLighting,
            MaterialDomain::SURFACE, true).hasDynamicLighting());
    EXPECT_FALSE(DynamicSpecConstKey::filterProgramSpecKey(
            Variant(Variant::S2D), dynamicLighting,
            MaterialDomain::SURFACE, false).hasDynamicLighting());
}

TEST(MaterialVariant, DirectionalLightingSpecKeyExcludesDepthAndSsr) {
    // Variant::DIR used to carry directional lighting, and Variant::filterVariant() cleared it on
    // depth and SSR variants. Now that the bit lives in the specialization key, the same exclusion
    // has to hold there instead.
    DynamicSpecConstKey directionalLighting;
    directionalLighting.setDirectionalLighting(true);

    EXPECT_FALSE(DynamicSpecConstKey::filterProgramSpecKey(
            Variant(Variant::SPECIAL_SSR_VARIANT), directionalLighting,
            MaterialDomain::SURFACE, true).hasDirectionalLighting());
    EXPECT_FALSE(DynamicSpecConstKey::filterProgramSpecKey(
            Variant(Variant::DEPTH_VARIANT), directionalLighting,
            MaterialDomain::SURFACE, true).hasDirectionalLighting());
    EXPECT_FALSE(DynamicSpecConstKey::filterProgramSpecKey(
            Variant(Variant::S2D), directionalLighting,
            MaterialDomain::SURFACE, false).hasDirectionalLighting());
    EXPECT_FALSE(DynamicSpecConstKey::filterProgramSpecKey(
            Variant{}, directionalLighting,
            MaterialDomain::POST_PROCESS, true).hasDirectionalLighting());

    // An ordinary lit surface variant keeps it, otherwise the assertions above prove nothing.
    EXPECT_TRUE(DynamicSpecConstKey::filterProgramSpecKey(
            Variant(Variant::S2D), directionalLighting,
            MaterialDomain::SURFACE, true).hasDirectionalLighting());
}

TEST(MaterialVariant, ExtraDirectionalLightsRequireDirectionalLighting) {
    DynamicSpecConstKey extraOnly;
    extraOnly.setExtraDirectionalLights(true);

    EXPECT_FALSE(DynamicSpecConstKey::isValidProgramSpecKey(
            Variant{}, extraOnly, MaterialDomain::SURFACE, true));

    DynamicSpecConstKey const filtered = DynamicSpecConstKey::filterProgramSpecKey(
            Variant{}, extraOnly, MaterialDomain::SURFACE, true);
    EXPECT_FALSE(filtered.hasExtraDirectionalLights());

    DynamicSpecConstKey directionalAndExtra;
    directionalAndExtra.setDirectionalLighting(true);
    directionalAndExtra.setExtraDirectionalLights(true);
    EXPECT_TRUE(DynamicSpecConstKey::isValidProgramSpecKey(
            Variant{}, directionalAndExtra, MaterialDomain::SURFACE, true));

    DynamicSpecConstKey const retained = DynamicSpecConstKey::filterProgramSpecKey(
            Variant{}, directionalAndExtra, MaterialDomain::SURFACE, true);
    EXPECT_TRUE(retained.hasDirectionalLighting());
    EXPECT_TRUE(retained.hasExtraDirectionalLights());

    auto const validKeys = DynamicSpecConstKey::getValidKeys(
            Variant{}, MaterialDomain::SURFACE, true);
    EXPECT_EQ(validKeys.size, 24);
    for (auto const key : validKeys) {
        EXPECT_FALSE(key.hasExtraDirectionalLights() && !key.hasDirectionalLighting());
    }
}

TEST(MaterialVariant, FogSpecKeyIsOnlyValidForColorSurfaceVariants) {
    DynamicSpecConstKey fog;
    fog.setFog(true);

    // Fog applies to both lit and unlit surface materials.
    for (bool const isLit : { false, true }) {
        EXPECT_TRUE(DynamicSpecConstKey::isValidProgramSpecKey(
                Variant{}, fog, MaterialDomain::SURFACE, isLit));
        EXPECT_TRUE(DynamicSpecConstKey::isValidProgramSpecKey(
                Variant(Variant::S2D | Variant::SKN), fog, MaterialDomain::SURFACE, isLit));
        EXPECT_TRUE(DynamicSpecConstKey::filterProgramSpecKey(
                Variant{}, fog, MaterialDomain::SURFACE, isLit).hasFog());
    }

    // ...but never to depth, SSR or post-process programs.
    for (Variant::type_t const key : { Variant::DEPTH_VARIANT,
                 Variant::type_t(Variant::DEP | Variant::PCK), Variant::SPECIAL_SSR_VARIANT }) {
        EXPECT_FALSE(DynamicSpecConstKey::isValidProgramSpecKey(
                Variant(key), fog, MaterialDomain::SURFACE, true)) << +key;
        EXPECT_FALSE(DynamicSpecConstKey::filterProgramSpecKey(
                Variant(key), fog, MaterialDomain::SURFACE, true).hasFog()) << +key;
    }
    EXPECT_FALSE(DynamicSpecConstKey::isValidProgramSpecKey(
            Variant{}, fog, MaterialDomain::POST_PROCESS, false));
    EXPECT_FALSE(DynamicSpecConstKey::filterProgramSpecKey(
            Variant{}, fog, MaterialDomain::POST_PROCESS, false).hasFog());

    // The FOG user variant filter removes the fog specialization.
    EXPECT_FALSE(DynamicSpecConstKey::filterUserVariant(
            fog, UserVariantFilterMask(UserVariantFilterBit::FOG)).hasFog());
    EXPECT_TRUE(DynamicSpecConstKey::filterUserVariant(
            fog, UserVariantFilterMask(UserVariantFilterBit::SSR)).hasFog());

    // Unlit surface materials only have the fog specialization.
    auto const unlitKeys = DynamicSpecConstKey::getValidKeys(
            Variant{}, MaterialDomain::SURFACE, false);
    EXPECT_EQ(unlitKeys.size, 2);
}

TEST(MaterialVariant, ShadowReceiverSpecKeyIsOnlyValidForLitColorSurfaceVariants) {
    DynamicSpecConstKey shadowReceiver;
    shadowReceiver.setShadowReceiver(true);

    for (Variant::type_t const key : { Variant::type_t(0), Variant::SKN, Variant::S2D,
                 Variant::type_t(Variant::S2D | Variant::SKN | Variant::STE) }) {
        EXPECT_TRUE(DynamicSpecConstKey::isValidProgramSpecKey(
                Variant(key), shadowReceiver, MaterialDomain::SURFACE, true)) << +key;
        EXPECT_TRUE(DynamicSpecConstKey::filterProgramSpecKey(
                Variant(key), shadowReceiver, MaterialDomain::SURFACE, true)
                .hasShadowReceiver()) << +key;
        EXPECT_FALSE(DynamicSpecConstKey::isValidProgramSpecKey(
                Variant(key), shadowReceiver, MaterialDomain::SURFACE, false)) << +key;
        EXPECT_FALSE(DynamicSpecConstKey::filterProgramSpecKey(
                Variant(key), shadowReceiver, MaterialDomain::SURFACE, false)
                .hasShadowReceiver()) << +key;
    }

    for (Variant::type_t const key : { Variant::DEPTH_VARIANT,
                 Variant::type_t(Variant::DEP | Variant::PCK), Variant::SPECIAL_SSR_VARIANT,
                 Variant::SPECIAL_MOT_VARIANT }) {
        EXPECT_FALSE(DynamicSpecConstKey::isValidProgramSpecKey(
                Variant(key), shadowReceiver, MaterialDomain::SURFACE, true)) << +key;
        EXPECT_FALSE(DynamicSpecConstKey::filterProgramSpecKey(
                Variant(key), shadowReceiver, MaterialDomain::SURFACE, true)
                .hasShadowReceiver()) << +key;
    }
    EXPECT_FALSE(DynamicSpecConstKey::isValidProgramSpecKey(
            Variant{}, shadowReceiver, MaterialDomain::POST_PROCESS, true));

    EXPECT_FALSE(DynamicSpecConstKey::filterUserVariant(shadowReceiver,
            UserVariantFilterMask(UserVariantFilterBit::SHADOW_RECEIVER)).hasShadowReceiver());
    EXPECT_TRUE(DynamicSpecConstKey::filterUserVariant(shadowReceiver,
            UserVariantFilterMask(UserVariantFilterBit::VSM)).hasShadowReceiver());
}

TEST(Material, SsrFilteredLitMaterialContainsPunctualShadowPrograms) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("LitMaterialWithoutSsr");
    builder.shading(Shading::LIT);
    builder.variantFilter(uint32_t(UserVariantFilterBit::SSR));

    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    Material* material = Material::Builder()
                                 .package(result.getData(), result.getSize())
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    FEngine const& fengine = downcast(*engine);
    MaterialDefinition const& definition = downcast(material)->getDefinition();
    DynamicSpecConstKey dynamicLighting;
    dynamicLighting.setDynamicLighting(true);
    DynamicSpecConstKey fog;
    fog.setFog(true);
    DynamicSpecConstKey dynamicLightingAndFog = dynamicLighting;
    dynamicLightingAndFog.setFog(true);
    DynamicSpecConstKey shadowReceiver;
    shadowReceiver.setShadowReceiver(true);
    DynamicSpecConstKey dynamicLightingAndShadowReceiver = dynamicLighting;
    dynamicLightingAndShadowReceiver.setShadowReceiver(true);
    constexpr Variant::type_t STANDARD_VARIANTS[] = {
            0,
            Variant::SKN,
            Variant::S2D,
            Variant::S2D | Variant::SKN,
    };

    for (Variant::type_t const key : STANDARD_VARIANTS) {
        for (DynamicSpecConstKey const specKey :
                { DynamicSpecConstKey{}, dynamicLighting, fog, dynamicLightingAndFog,
                        shadowReceiver, dynamicLightingAndShadowReceiver }) {
            EXPECT_TRUE(definition.isValidProgram(
                    Variant(key), specKey, fengine.getShaderModel(),
                    fengine.isStereoSupported()))
                    << "variant=" << +key << " specKey=" << specKey.key;
        }
    }
    EXPECT_FALSE(definition.isValidProgram(
            Variant(Variant::SPECIAL_SSR_VARIANT), DynamicSpecConstKey{},
            fengine.getShaderModel(), fengine.isStereoSupported()));

    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(Material, FogFilteredMaterialRejectsFogSpecKey) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("LitMaterialWithoutFog");
    builder.shading(Shading::LIT);
    builder.variantFilter(uint32_t(UserVariantFilterBit::FOG));

    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    Material* material = Material::Builder()
                                 .package(result.getData(), result.getSize())
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    FEngine const& fengine = downcast(*engine);
    MaterialDefinition const& definition = downcast(material)->getDefinition();
    DynamicSpecConstKey dynamicLighting;
    dynamicLighting.setDynamicLighting(true);
    DynamicSpecConstKey fog;
    fog.setFog(true);
    DynamicSpecConstKey dynamicLightingAndFog = dynamicLighting;
    dynamicLightingAndFog.setFog(true);

    for (Variant::type_t const key : { Variant::type_t(0), Variant::S2D }) {
        EXPECT_TRUE(definition.isValidProgram(Variant(key), DynamicSpecConstKey{},
                fengine.getShaderModel(), fengine.isStereoSupported())) << +key;
        EXPECT_TRUE(definition.isValidProgram(Variant(key), dynamicLighting,
                fengine.getShaderModel(), fengine.isStereoSupported())) << +key;
        // The material has no fog code; the fog specialization would be a duplicate program.
        EXPECT_FALSE(definition.isValidProgram(Variant(key), fog,
                fengine.getShaderModel(), fengine.isStereoSupported())) << +key;
        EXPECT_FALSE(definition.isValidProgram(Variant(key), dynamicLightingAndFog,
                fengine.getShaderModel(), fengine.isStereoSupported())) << +key;
    }

    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(Material, ShadowReceiverFilteredMaterialRejectsShadowReceiverSpecKey) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("LitMaterialWithoutShadowReceiver");
    builder.shading(Shading::LIT);
    builder.variantFilter(uint32_t(UserVariantFilterBit::SHADOW_RECEIVER));

    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    Material* material = Material::Builder()
                                 .package(result.getData(), result.getSize())
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    FEngine const& fengine = downcast(*engine);
    MaterialDefinition const& definition = downcast(material)->getDefinition();
    EXPECT_FALSE(definition.isShadowReceiverSupported());
    DynamicSpecConstKey dynamicLighting;
    dynamicLighting.setDynamicLighting(true);
    DynamicSpecConstKey shadowReceiver;
    shadowReceiver.setShadowReceiver(true);
    DynamicSpecConstKey dynamicLightingAndShadowReceiver = dynamicLighting;
    dynamicLightingAndShadowReceiver.setShadowReceiver(true);

    // S2D programs remain valid because non-PCF views use them even for non-receivers.
    for (Variant::type_t const key : { Variant::type_t(0), Variant::S2D }) {
        EXPECT_TRUE(definition.isValidProgram(Variant(key), DynamicSpecConstKey{},
                fengine.getShaderModel(), fengine.isStereoSupported())) << +key;
        EXPECT_TRUE(definition.isValidProgram(Variant(key), dynamicLighting,
                fengine.getShaderModel(), fengine.isStereoSupported())) << +key;
        // The material has no shadowing code; the shadow receiver specialization would be a
        // duplicate program.
        EXPECT_FALSE(definition.isValidProgram(Variant(key), shadowReceiver,
                fengine.getShaderModel(), fengine.isStereoSupported())) << +key;
        EXPECT_FALSE(definition.isValidProgram(Variant(key), dynamicLightingAndShadowReceiver,
                fengine.getShaderModel(), fengine.isStereoSupported())) << +key;
        EXPECT_FALSE(definition.resolveProgram(Variant(key), shadowReceiver)
                .specKey.hasShadowReceiver()) << +key;
    }

    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(Material, VsmFilteredMaterialKeepsS2dProgramsWithoutShadowing) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("LitMaterialWithoutVsm");
    builder.shading(Shading::LIT);
    builder.variantFilter(uint32_t(UserVariantFilterBit::VSM));

    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    Material* material = Material::Builder()
                                 .package(result.getData(), result.getSize())
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    FEngine const& fengine = downcast(*engine);
    MaterialDefinition const& definition = downcast(material)->getDefinition();
    EXPECT_TRUE(definition.isShadowSampler2DSupported());
    EXPECT_FALSE(definition.isVsmSupported());
    DynamicSpecConstKey shadowReceiver;
    shadowReceiver.setShadowReceiver(true);

    auto const pcf = definition.resolveProgram(Variant{}, shadowReceiver);
    EXPECT_EQ(pcf.variant, Variant{});
    EXPECT_TRUE(pcf.specKey.hasShadowReceiver());
    EXPECT_TRUE(definition.isValidProgram(Variant{}, shadowReceiver,
            fengine.getShaderModel(), fengine.isStereoSupported()));

    // Non-PCF views keep the S2D variant, but without shadow receiving (no shadowing code).
    for (Variant::type_t const key :
            { Variant::S2D, Variant::type_t(Variant::S2D | Variant::SKN) }) {
        Variant const requested(key);
        auto const resolved = definition.resolveProgram(requested, shadowReceiver);
        Variant const variant = resolved.variant;
        DynamicSpecConstKey const specKey = resolved.specKey;
        EXPECT_EQ(variant, requested) << +key;
        EXPECT_TRUE(definition.isValidProgram(variant, specKey,
                fengine.getShaderModel(), fengine.isStereoSupported())) << +key;

        EXPECT_FALSE(specKey.hasShadowReceiver()) << +key;
        EXPECT_FALSE(definition.isValidProgram(variant, shadowReceiver,
                fengine.getShaderModel(), fengine.isStereoSupported())) << +key;
    }

    // VSM shadow map depth programs are still filtered out.
    EXPECT_FALSE(definition.isValidProgram(Variant(Variant::DEP | Variant::MNT),
            DynamicSpecConstKey{}, fengine.getShaderModel(), fengine.isStereoSupported()));

    engine->destroy(material);
    Engine::destroy(engine);
}

static void checkResolveProgram(MaterialDefinition const& definition, FEngine const& engine) {
    backend::ShaderModel const sm = engine.getShaderModel();
    bool const stereo = engine.isStereoSupported();
    size_t const variantCount =
            definition.hasSurfaceVariants() ? VARIANT_COUNT : POST_PROCESS_VARIANT_COUNT;
    for (size_t v = 0; v < variantCount; v++) {
        for (size_t k = 0; k < DYNAMIC_SPEC_CONST_KEY_COUNT; k++) {
            Variant const variant{ Variant::type_t(v) };
            DynamicSpecConstKey const specKey{ DynamicSpecConstKey::type_t(k) };
            auto const resolved = definition.resolveProgram(variant, specKey);

            // Must only clear bits.
            ASSERT_EQ(resolved.specKey.key & ~specKey.key, 0)
                    << "variant=" << v << " specKey=" << k;

            // Must not keep a bit the material-independent rules reject.
            DynamicSpecConstKey const generic = DynamicSpecConstKey::filterProgramSpecKey(
                    resolved.variant, specKey, definition.materialDomain, definition.isVariantLit);
            ASSERT_EQ(resolved.specKey.key & ~generic.key, 0)
                    << "variant=" << v << " specKey=" << k;

            auto const again = definition.resolveProgram(resolved.variant, resolved.specKey);
            ASSERT_EQ(again.variant, resolved.variant) << "variant=" << v << " specKey=" << k;
            ASSERT_EQ(again.specKey, resolved.specKey) << "variant=" << v << " specKey=" << k;

            // Validity depends only on the resolved variant's shaders, not the resolved specKey.
            ASSERT_EQ(definition.isValidProgram(resolved.variant, resolved.specKey, sm, stereo),
                    definition.isValidProgram(resolved.variant, DynamicSpecConstKey{}, sm, stereo))
                    << "variant=" << v << " specKey=" << k;
        }
    }
}

TEST(Material, ResolveProgramIsIdempotentAndValid) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    FEngine const& fengine = downcast(*engine);

    constexpr uint32_t VSM = uint32_t(UserVariantFilterBit::VSM);
    constexpr uint32_t SHADOW_RECEIVER = uint32_t(UserVariantFilterBit::SHADOW_RECEIVER);
    constexpr uint32_t FOG = uint32_t(UserVariantFilterBit::FOG);
    struct Config {
        const char* name;
        bool postProcess;
        Shading shading;
        bool shadowMultiplier;
        uint32_t variantFilter;
    };
    const Config configs[] = {
            { "Lit", false, Shading::LIT, false, 0 },
            { "LitNoVsm", false, Shading::LIT, false, VSM },
            { "LitNoShadowReceiverNoFog", false, Shading::LIT, false, SHADOW_RECEIVER | FOG },
            { "Unlit", false, Shading::UNLIT, false, 0 },
            { "UnlitShadowMultiplierNoVsm", false, Shading::UNLIT, true, VSM },
            { "PostProcess", true, Shading::UNLIT, false, 0 },
    };

    DynamicSpecConstKey shadowReceiver;
    shadowReceiver.setShadowReceiver(true);

    for (Config const& config : configs) {
        SCOPED_TRACE(config.name);

        filamat::MaterialBuilder builder;
        builder.init();
        builder.name(config.name);
        if (config.postProcess) {
            builder.materialDomain(filamat::MaterialBuilder::MaterialDomain::POST_PROCESS);
            builder.materialSource(R"(
                void postProcess(inout PostProcessInputs postProcess) {
                    postProcess.color = float4(1.0);
                }
            )");
        } else {
            builder.shading(config.shading);
            builder.shadowMultiplier(config.shadowMultiplier);
            builder.variantFilter(config.variantFilter);
        }
        filamat::Package result = builder.build(engine->getJobSystem());
        ASSERT_TRUE(result.isValid());

        Material* material = Material::Builder()
                                     .package(result.getData(), result.getSize())
                                     .build(*engine);
        ASSERT_NE(material, nullptr);

        MaterialDefinition const& definition = downcast(material)->getDefinition();
        checkResolveProgram(definition, fengine);

        if (definition.isShadowSampler2DSupported()) {
            // Simulate an ESSL 1.0 package without S2D programs (cannot be loaded directly here).
            SCOPED_TRACE("without S2D programs");
            auto& mutableDefinition = const_cast<MaterialDefinition&>(definition);
            mutableDefinition.hasShadowSampler2DVariant = false;
            mutableDefinition.updateProgramKeyMasks();

            checkResolveProgram(definition, fengine);

            // S2D falls back to the regular variant without shadow receiving; PCF is unaffected.
            auto const fallback = definition.resolveProgram(
                    Variant(Variant::S2D | Variant::SKN), shadowReceiver);
            EXPECT_EQ(fallback.variant, Variant(Variant::SKN));
            EXPECT_FALSE(fallback.specKey.hasShadowReceiver());
            auto const pcf = definition.resolveProgram(Variant(Variant::SKN), shadowReceiver);
            EXPECT_EQ(pcf.variant, Variant(Variant::SKN));
            EXPECT_EQ(pcf.specKey.hasShadowReceiver(), definition.isShadowReceiverSupported());
            // The depth variants use the same bit as S2D for MNT; the fallback must not touch them.
            Variant const depthMoments(Variant::DEP | Variant::MNT);
            EXPECT_EQ(definition.resolveProgram(depthMoments, DynamicSpecConstKey{}).variant,
                    depthMoments);

            mutableDefinition.hasShadowSampler2DVariant = true;
            mutableDefinition.updateProgramKeyMasks();
        }

        engine->destroy(material);
    }

    Engine::destroy(engine);
}

TEST(Material, SsrFilteredShadowMultiplierContainsPunctualShadowPrograms) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("ShadowMultiplierWithoutSsr");
    builder.shading(Shading::UNLIT);
    builder.shadowMultiplier(true);
    builder.variantFilter(uint32_t(UserVariantFilterBit::SSR));

    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    Material* material = Material::Builder()
                                 .package(result.getData(), result.getSize())
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    FEngine const& fengine = downcast(*engine);
    MaterialDefinition const& definition = downcast(material)->getDefinition();
    DynamicSpecConstKey dynamicLighting;
    dynamicLighting.setDynamicLighting(true);
    DynamicSpecConstKey dynamicLightingAndShadowReceiver = dynamicLighting;
    dynamicLightingAndShadowReceiver.setShadowReceiver(true);

    for (Variant::type_t const key : { Variant::type_t(0), Variant::S2D }) {
        EXPECT_TRUE(definition.isValidProgram(
                Variant(key), dynamicLighting,
                fengine.getShaderModel(), fengine.isStereoSupported())) << +key;
        EXPECT_TRUE(definition.isValidProgram(
                Variant(key), dynamicLightingAndShadowReceiver,
                fengine.getShaderModel(), fengine.isStereoSupported())) << +key;
    }
    EXPECT_FALSE(definition.isValidProgram(
            Variant(Variant::SPECIAL_SSR_VARIANT), DynamicSpecConstKey{},
            fengine.getShaderModel(), fengine.isStereoSupported()));

    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(Material, CompileUnlitMaterialShadowMultiplierWithShadowReceiverEnabled) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);

    filamat::MaterialBuilder builder;
    builder.init();

    builder.name("UnlitMaterial");
    builder.shading(Shading::UNLIT);
    // Unlit materials only have shadowing code with a shadow multiplier.
    builder.shadowMultiplier(true);

    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    View* view = engine->createView();
    ASSERT_NE(view, nullptr);

    Material* material = Material::Builder()
                                 .package(result.getData(), result.getSize())
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    auto const specKeys = FEngine::getMaterialCompileDynamicSpecConstKey(
            downcast(view), downcast(material), /* shadowReceiver= */ utils::tribool(true));
    bool hasShadowReceiver = false;
    for (auto const specKey : specKeys) {
        if (specKey.hasShadowReceiver()) {
            hasShadowReceiver = true;
            break;
        }
    }
    EXPECT_TRUE(hasShadowReceiver);

    engine->destroy(view);
    engine->destroy(material);
    Engine::destroy(engine);
}

#if defined(FILAMENT_SUPPORTS_MOTION_VECTORS)
TEST(Material, CompileVariantsIncludeMotionVectorsWhenEnabled) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("LitMaterial");
    builder.shading(Shading::LIT);

    filamat::Package result = builder.build(engine->getJobSystem());
    ASSERT_TRUE(result.isValid());

    View* view = engine->createView();
    ASSERT_NE(view, nullptr);

    Material* material = Material::Builder()
                                 .package(result.getData(), result.getSize())
                                 .build(*engine);
    ASSERT_NE(material, nullptr);

    FEngine const& fengine = downcast(*engine);
    FView const* const fview = downcast(view);
    Variant const motionVectors{ Variant::SPECIAL_MOT_VARIANT };
    Variant const skinnedMotionVectors{ Variant::SPECIAL_MOT_VARIANT | Variant::SKN };

    // Motion vectors are disabled by default.
    EXPECT_FALSE(view->getMotionVectorsOptions().enabled);
    EXPECT_FALSE(fview->evaluateMotionVectorsActive(fengine));
    EXPECT_TRUE(getMotionVectorsCompileVariants(view, material, utils::tribool{}).empty());

    View::MotionVectorsOptions options;
    options.enabled = true;
    view->setMotionVectorsOptions(options);
    EXPECT_TRUE(view->getMotionVectorsOptions().enabled);
    EXPECT_TRUE(fview->evaluateMotionVectorsActive(fengine));
    // The per-frame state is only latched by prepare().
    EXPECT_FALSE(fview->isMotionVectorsActive());

    auto variants = getMotionVectorsCompileVariants(view, material, utils::tribool(false));
    ASSERT_EQ(variants.size(), 1u);
    EXPECT_EQ(variants[0], motionVectors);

    variants = getMotionVectorsCompileVariants(view, material, utils::tribool(true));
    ASSERT_EQ(variants.size(), 1u);
    EXPECT_EQ(variants[0], skinnedMotionVectors);

    variants = getMotionVectorsCompileVariants(view, material, utils::tribool{});
    ASSERT_EQ(variants.size(), 2u);
    EXPECT_EQ(variants[0], motionVectors);
    EXPECT_EQ(variants[1], skinnedMotionVectors);

    // Worst case: 2 color + 2 depth + 2 motion vectors variants.
    auto const allVariants = FEngine::getMaterialCompileVariants(fview, downcast(material),
            /* skinning= */ utils::tribool{});
    EXPECT_EQ(allVariants.size(), 6u);

    // Standard materials omit motion vectors shaders from their package and render them using the
    // default material's programs.
    MaterialDefinition const& definition = downcast(material)->getDefinition();
    EXPECT_FALSE(definition.hasCustomDepthShader);
    for (Variant const variant : { motionVectors, skinnedMotionVectors }) {
        EXPECT_FALSE(definition.isValidProgram(variant, DynamicSpecConstKey{},
                fengine.getShaderModel(), fengine.isStereoSupported()));
        EXPECT_TRUE(downcast(material)->isValidProgram(variant, DynamicSpecConstKey{},
                fengine.getShaderModel(), fengine.isStereoSupported()));
    }
    EXPECT_TRUE(downcast(material)->hasMotionVectorsVariant());
    ASSERT_NE(fengine.getDefaultMaterial(), nullptr);
    EXPECT_TRUE(fengine.getDefaultMaterial()->hasMotionVectorsVariant());

    // Motion vectors are only consumed by post-processing.
    view->setPostProcessingEnabled(false);
    EXPECT_FALSE(fview->evaluateMotionVectorsActive(fengine));
    EXPECT_TRUE(getMotionVectorsCompileVariants(view, material, utils::tribool{}).empty());

    engine->destroy(view);
    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(Material, HasMotionVectorsVariantFollowsRenderedPrograms) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    constexpr auto motionVectorsFilter = uint32_t(UserVariantFilterBit::MOTION_VECTORS);

    // MASKED materials have their own depth programs, including the motion vectors ones.
    Material* masked = buildUnlitMaterial(*engine, BlendingMode::MASKED, 0);
    ASSERT_NE(masked, nullptr);
    EXPECT_TRUE(downcast(masked)->getDefinition().hasCustomDepthShader);
    EXPECT_TRUE(downcast(masked)->hasMotionVectorsVariant());

    // ...unless they're filtered out, in which case the motion vectors pass must draw them
    // depth-only.
    Material* maskedFiltered =
            buildUnlitMaterial(*engine, BlendingMode::MASKED, motionVectorsFilter);
    ASSERT_NE(maskedFiltered, nullptr);
    EXPECT_FALSE(downcast(maskedFiltered)->hasMotionVectorsVariant());

    // OPAQUE materials use the default material's depth programs, so the filter only shrinks
    // the package.
    Material* opaqueFiltered =
            buildUnlitMaterial(*engine, BlendingMode::OPAQUE, motionVectorsFilter);
    ASSERT_NE(opaqueFiltered, nullptr);
    EXPECT_FALSE(downcast(opaqueFiltered)->getDefinition().hasCustomDepthShader);
    EXPECT_TRUE(downcast(opaqueFiltered)->hasMotionVectorsVariant());

    engine->destroy(masked);
    engine->destroy(maskedFiltered);
    engine->destroy(opaqueFiltered);
    Engine::destroy(engine);
}

TEST(Material, MotionVectorsCompileVariantsFollowRenderedPrograms) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    FEngine const& fengine = downcast(*engine);
    auto const sm = fengine.getShaderModel();
    bool const stereo = fengine.isStereoSupported();
    constexpr auto motionVectorsFilter = uint32_t(UserVariantFilterBit::MOTION_VECTORS);

    View* view = engine->createView();
    ASSERT_NE(view, nullptr);
    View::MotionVectorsOptions options;
    options.enabled = true;
    view->setMotionVectorsOptions(options);

    // A material with its own motion vectors programs gets both warm-up variants.
    Material* masked = buildUnlitMaterial(*engine, BlendingMode::MASKED, 0);
    ASSERT_NE(masked, nullptr);
    EXPECT_EQ(getMotionVectorsCompileVariants(view, masked, utils::tribool{}).size(), 2u);

    // A material without them is always drawn depth-only in the motion vectors pass: no warm-up.
    Material* maskedFiltered =
            buildUnlitMaterial(*engine, BlendingMode::MASKED, motionVectorsFilter);
    ASSERT_NE(maskedFiltered, nullptr);
    EXPECT_TRUE(getMotionVectorsCompileVariants(view, maskedFiltered, utils::tribool{}).empty());
    EXPECT_FALSE(downcast(maskedFiltered)->isValidProgram(Variant{ Variant::SPECIAL_MOT_VARIANT },
            DynamicSpecConstKey{}, sm, stereo));

    // A material that renders them with the default material's programs gets both warm-up
    // variants, which are valid programs for it although its package doesn't have them, so that
    // Material::compile() prepares them.
    Material* opaqueFiltered =
            buildUnlitMaterial(*engine, BlendingMode::OPAQUE, motionVectorsFilter);
    ASSERT_NE(opaqueFiltered, nullptr);
    auto const variants = getMotionVectorsCompileVariants(view, opaqueFiltered, utils::tribool{});
    ASSERT_EQ(variants.size(), 2u);
    for (Variant const variant : variants) {
        EXPECT_FALSE(downcast(opaqueFiltered)->getDefinition().isValidProgram(variant,
                DynamicSpecConstKey{}, sm, stereo));
        EXPECT_TRUE(downcast(opaqueFiltered)->isValidProgram(variant, DynamicSpecConstKey{}, sm,
                stereo));
    }

    // Translucent materials keep them, since their instances can write depth.
    Material* translucent = buildUnlitMaterial(*engine, BlendingMode::TRANSPARENT, 0);
    ASSERT_NE(translucent, nullptr);
    EXPECT_EQ(getMotionVectorsCompileVariants(view, translucent, utils::tribool{}).size(), 2u);

    engine->destroy(view);
    engine->destroy(masked);
    engine->destroy(maskedFiltered);
    engine->destroy(opaqueFiltered);
    engine->destroy(translucent);
    Engine::destroy(engine);
}

TEST(Material, MotionVectorsOmittedWhenSharedOrFragmentStandard) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);
    FEngine& fengine = downcast(*engine);
    FEngine::DriverApi& driver = fengine.getDriverApi();
    auto const sm = fengine.getShaderModel();
    bool const stereo = fengine.isStereoSupported();

    Variant const mot{ Variant::SPECIAL_MOT_VARIANT };
    Variant const skinnedMot{ Variant::SPECIAL_MOT_VARIANT | Variant::SKN };

    // 1. A material with custom varyings and a vertex shader that only modifies UVs/custom
    // varyings (not vertex position) has hasCustomDepthShader == false and omits both MOT VS and
    // MOT FS from its package, sharing the default material's programs.
    {
        filamat::MaterialBuilder builder;
        builder.init();
        builder.name("VaryingOnlyVertexMaterial")
                .shading(Shading::UNLIT)
                .variable(filamat::MaterialBuilder::Variable::CUSTOM0, "localPos")
                .materialVertex(R"(
                    void materialVertex(inout MaterialVertexInputs material) {
                        material.localPos = getPosition();
                    }
                )")
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = variable_localPos;
                    }
                )");
        filamat::Package const pkg = builder.build(engine->getJobSystem());
        ASSERT_TRUE(pkg.isValid());
        Material* mat = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
        ASSERT_NE(mat, nullptr);
        FMaterial* fmat = downcast(mat);
        MaterialParser const& parser = fmat->getDefinition().getMaterialParser();

        EXPECT_FALSE(fmat->getDefinition().hasCustomDepthShader);
        EXPECT_FALSE(parser.hasShader(sm, mot, backend::ShaderStage::VERTEX));
        EXPECT_FALSE(parser.hasShader(sm, skinnedMot, backend::ShaderStage::VERTEX));
        EXPECT_FALSE(parser.hasShader(sm, mot, backend::ShaderStage::FRAGMENT));
        EXPECT_TRUE(fmat->isSharedVariant(mot));
        EXPECT_TRUE(fmat->isSharedVariant(skinnedMot));
        EXPECT_TRUE(fmat->hasMotionVectorsVariant());

        engine->destroy(mat);
    }

    // 2. A material whose vertex shader modifies worldPosition but whose fragment shader is
    // standard (OPAQUE, no discard or gl_FragDepth) has hasCustomDepthShader == true, emits its
    // custom MOT vertex shaders, omits the MOT fragment shader, and links against the default
    // material's MOT fragment shader.
    {
        filamat::MaterialBuilder builder;
        builder.init();
        builder.name("PositionDisplacingVertexMaterial")
                .shading(Shading::UNLIT)
                .materialVertex(R"(
                    void materialVertex(inout MaterialVertexInputs material) {
                        material.worldPosition.xyz += vec3(0.0, 1.0, 0.0);
                    }
                )");
        filamat::Package const pkg = builder.build(engine->getJobSystem());
        ASSERT_TRUE(pkg.isValid());
        Material* mat = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
        ASSERT_NE(mat, nullptr);
        FMaterial* fmat = downcast(mat);
        MaterialParser const& parser = fmat->getDefinition().getMaterialParser();

        EXPECT_TRUE(fmat->getDefinition().hasCustomDepthShader);
        EXPECT_TRUE(parser.hasShader(sm, mot, backend::ShaderStage::VERTEX));
        EXPECT_TRUE(parser.hasShader(sm, skinnedMot, backend::ShaderStage::VERTEX));
        EXPECT_FALSE(parser.hasShader(sm, mot, backend::ShaderStage::FRAGMENT));
        EXPECT_FALSE(fmat->isSharedVariant(mot));
        EXPECT_TRUE(fmat->getDefinition().isValidProgram(mot, DynamicSpecConstKey{}, sm, stereo));
        EXPECT_TRUE(fmat->getDefinition().isValidProgram(skinnedMot, DynamicSpecConstKey{}, sm,
                stereo));
        EXPECT_TRUE(fmat->hasMotionVectorsVariant());
        EXPECT_TRUE(bool(fmat->getPrograms().prepareProgram(
                driver, mot, DynamicSpecConstKey{}, backend::CompilerPriorityQueue::HIGH)));
        EXPECT_TRUE(bool(fmat->getPrograms().prepareProgram(
                driver, skinnedMot, DynamicSpecConstKey{}, backend::CompilerPriorityQueue::HIGH)));

        engine->destroy(mat);
    }

    // 3. A material whose fragment shader calls discard in OPAQUE mode has a custom depth fragment
    // shader, so its package retains both MOT VS and MOT FS.
    {
        filamat::MaterialBuilder builder;
        builder.init();
        builder.name("CustomDepthDiscardMaterial")
                .shading(Shading::UNLIT)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        if (gl_FragCoord.x < 0.0) {
                            discard;
                        }
                    }
                )");
        filamat::Package const pkg = builder.build(engine->getJobSystem());
        ASSERT_TRUE(pkg.isValid());
        Material* mat = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
        ASSERT_NE(mat, nullptr);
        FMaterial* fmat = downcast(mat);
        MaterialParser const& parser = fmat->getDefinition().getMaterialParser();

        EXPECT_TRUE(fmat->getDefinition().hasCustomDepthShader);
        EXPECT_TRUE(parser.hasShader(sm, mot, backend::ShaderStage::VERTEX));
        EXPECT_TRUE(parser.hasShader(sm, skinnedMot, backend::ShaderStage::VERTEX));
        EXPECT_TRUE(parser.hasShader(sm, mot, backend::ShaderStage::FRAGMENT));
        EXPECT_TRUE(fmat->hasMotionVectorsVariant());

        engine->destroy(mat);
    }

    Engine::destroy(engine);
}
#endif

TEST(Material, FeatureLevel0PackageHasNoEssl1MotionVectorsShaders) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("FeatureLevel0Material")
            .shading(Shading::UNLIT)
            .featureLevel(backend::FeatureLevel::FEATURE_LEVEL_0)
            .isDefaultMaterial(true)
            .platform(filamat::MaterialBuilder::Platform::MOBILE)
            .targetApi(filamat::MaterialBuilder::TargetApi::OPENGL);
    filamat::Package const package = builder.build(engine->getJobSystem());
    Engine::destroy(engine);
    ASSERT_TRUE(package.isValid());

    using backend::ShaderStage;
    constexpr backend::ShaderModel sm = backend::ShaderModel::MOBILE;
    Variant const depth{ Variant::DEP };
    Variant const motionVectors{ Variant::SPECIAL_MOT_VARIANT };
    Variant const skinnedMotionVectors{ Variant::SPECIAL_MOT_VARIANT | Variant::SKN };

    // The ESSL3 shaders are used at feature level 1 and above and include motion vectors.
    MaterialParser essl3({ backend::ShaderLanguage::ESSL3 }, package.getData(), package.getSize());
    ASSERT_EQ(essl3.parse(), MaterialParser::ParseResult::SUCCESS);
    EXPECT_TRUE(essl3.hasShader(sm, motionVectors, ShaderStage::VERTEX));
    EXPECT_TRUE(essl3.hasShader(sm, skinnedMotionVectors, ShaderStage::VERTEX));
    EXPECT_TRUE(essl3.hasShader(sm, motionVectors, ShaderStage::FRAGMENT));

    // The ESSL1 shaders are only used at feature level 0, which doesn't support motion vectors.
    MaterialParser essl1({ backend::ShaderLanguage::ESSL1 }, package.getData(), package.getSize());
    ASSERT_EQ(essl1.parse(), MaterialParser::ParseResult::SUCCESS);
    EXPECT_TRUE(essl1.hasShader(sm, depth, ShaderStage::VERTEX));
    EXPECT_TRUE(essl1.hasShader(sm, depth, ShaderStage::FRAGMENT));
    EXPECT_FALSE(essl1.hasShader(sm, motionVectors, ShaderStage::VERTEX));
    EXPECT_FALSE(essl1.hasShader(sm, skinnedMotionVectors, ShaderStage::VERTEX));
    EXPECT_FALSE(essl1.hasShader(sm, motionVectors, ShaderStage::FRAGMENT));
}

TEST(Material, MaterialCacheDestroyTriggersUAF) {
    Engine::Config config;
    config.materialCacheCapacity = 4;

    Engine* engine = Engine::Builder().backend(Engine::Backend::NOOP).config(&config).build();
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("MaterialCacheLruHitPathA");
    builder.shading(Shading::UNLIT);
    filamat::Package pkg = builder.build(engine->getJobSystem());
    ASSERT_TRUE(pkg.isValid());

    // Step 1: Initial Build (Factory Path) -> mDefinitions stores {key1{&Parser_1} -> Def_1}
    Material* mat1 = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    ASSERT_NE(mat1, nullptr);

    // Step 2: Destroy -> Refcount drops to 0, Def_1 moves to LRU cache with key1{&Parser_1}
    engine->destroy(mat1);

    // Step 3: Rebuild with identical bytes -> LRU cache hits, pops Def_1.
    Material* mat2 = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    ASSERT_NE(mat2, nullptr);

    auto churn = churnHeapForMaterialParser();

    // Step 4 (Path A): Destroy mat2 directly.
    // Calls mDefinitions.release(key_r{&Parser_1}), triggering mMap.find(key_r) which compares
    // *Parser_1 == *dangling_Parser_2 (Heap UAF read / FILAMENT_CHECK_PRECONDITION abort).
    engine->destroy(mat2);

    Engine::destroy(engine);
}

TEST(Material, MaterialCacheThirdBuildTriggersUAFAndCorruption) {
    Engine::Config config;
    config.materialCacheCapacity = 4;

    Engine* engine = Engine::Builder().backend(Engine::Backend::NOOP).config(&config).build();
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("MaterialCacheLruHitPathB");
    builder.shading(Shading::UNLIT);
    filamat::Package pkg = builder.build(engine->getJobSystem());
    ASSERT_TRUE(pkg.isValid());

    // Step 1: Initial Build (Factory Path)
    Material* mat1 = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    ASSERT_NE(mat1, nullptr);

    // Step 2: Destroy (LRU Population)
    engine->destroy(mat1);

    // Step 3: Rebuild (LRU Hit)
    Material* mat2 = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    ASSERT_NE(mat2, nullptr);

    auto churn = churnHeapForMaterialParser();

    // Step 4 (Path B): Build a third material from the same package bytes.
    // mDefinitions.acquire calls mMap.find(key3{&Parser_3}), comparing *Parser_3 ==
    // *dangling_Parser_2.
    Material* mat3 = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    ASSERT_NE(mat3, nullptr);
    EXPECT_EQ(&downcast(mat2)->getDefinition(), &downcast(mat3)->getDefinition());

    engine->destroy(mat2);
    engine->destroy(mat3);

    Engine::destroy(engine);
}

TEST(Material, ProgramCacheLruEvictUAF) {
    Engine::Config config;
    config.programCacheCapacity = 1;

    Engine* engine = Engine::Builder()
                             .backend(Engine::Backend::NOOP)
                             .config(&config)
                             .feature("engine.enable_program_cache", true)
                             .build();
    ASSERT_NE(engine, nullptr);

    std::string shaderCode1(R"(
        void material(inout MaterialInputs material) {
            prepareMaterial(material);
            material.baseColor = vec4(1.0, 0.0, 0.0, 1.0);
        }
    )");
    filamat::MaterialBuilder builder1;
    builder1.init();
    builder1.name("Material1");
    builder1.material(shaderCode1.c_str());
    builder1.constant("myFloat", filamat::MaterialBuilder::ConstantType::FLOAT, 1.0f);
    filamat::Package pkg1 = builder1.build(engine->getJobSystem());
    ASSERT_TRUE(pkg1.isValid());

    std::string shaderCode2(R"(
        void material(inout MaterialInputs material) {
            prepareMaterial(material);
            material.baseColor = vec4(0.0, 1.0, 0.0, 1.0);
        }
    )");
    filamat::MaterialBuilder builder2;
    builder2.init();
    builder2.name("MaterialB");
    builder2.material(shaderCode2.c_str());
    builder2.constant("myInt", filamat::MaterialBuilder::ConstantType::INT, 42);
    filamat::Package pkg2 = builder2.build(engine->getJobSystem());
    ASSERT_TRUE(pkg2.isValid());

    // 1. Build, prepare program, and destroy Material A: populates LRU cache with compiled program
    // and releases LocalProgramCache's InternPool ref.
    Material* mat1 = Material::Builder().package(pkg1.getData(), pkg1.getSize()).build(*engine);
    ASSERT_NE(mat1, nullptr);
    downcast(mat1)->getPrograms().prepareProgram(downcast(*engine).getDriverApi(), Variant{ 0 },
            DynamicSpecConstKey{ 0 }, backend::CompilerPriorityQueue::HIGH);
    engine->destroy(mat1);

    // 2. Build, prepare program, and destroy Material B: exceeds LRU capacity (1), evicting
    // Material A's program from LRU. Eviction hashes Material A's key. Without pinning, this
    // triggers a heap-use-after-free in Slice::hash().
    Material* mat2 = Material::Builder().package(pkg2.getData(), pkg2.getSize()).build(*engine);
    ASSERT_NE(mat2, nullptr);
    downcast(mat2)->getPrograms().prepareProgram(downcast(*engine).getDriverApi(), Variant{ 0 },
            DynamicSpecConstKey{ 0 }, backend::CompilerPriorityQueue::HIGH);
    engine->destroy(mat2);

    Engine::destroy(engine);
}

TEST(Material, ProgramCacheSeparatesMaterialsWithSameCrc32) {
    Engine* engine = Engine::Builder()
                             .backend(Engine::Backend::NOOP)
                             .feature("engine.enable_program_cache", true)
                             .feature("material.check_crc32_after_loading", false)
                             .build();
    ASSERT_NE(engine, nullptr);
    FEngine::DriverApi& driver = downcast(engine)->getDriverApi();

    auto const buildPackage = [engine](const char* name, const char* shader) {
        filamat::MaterialBuilder builder;
        builder.init();
        builder.name(name);
        builder.material(shader);
        return builder.build(engine->getJobSystem());
    };
    filamat::Package const pkgA = buildPackage("CrcA", R"(
        void material(inout MaterialInputs material) {
            prepareMaterial(material);
            material.baseColor = vec4(1.0, 0.0, 0.0, 1.0);
        }
    )");
    filamat::Package const pkgB = buildPackage("CrcB", R"(
        void material(inout MaterialInputs material) {
            prepareMaterial(material);
            material.baseColor = vec4(0.0, 1.0, 0.0, 1.0);
        }
    )");
    ASSERT_TRUE(pkgA.isValid());
    ASSERT_TRUE(pkgB.isValid());

    // Give B the MaterialCrc32 chunk of A. The packages still differ.
    auto const getCrc32Chunk = [](uint8_t const* data, size_t const size) -> uint8_t const* {
        filaflat::ChunkContainer cc(data, size);
        if (!cc.parse() || !cc.hasChunk(filamat::MaterialCrc32)) {
            return nullptr;
        }
        return cc.getChunkRange(filamat::MaterialCrc32).first;
    };
    std::vector<uint8_t> bytesB(pkgB.getData(), pkgB.getData() + pkgB.getSize());
    uint8_t const* const crcA = getCrc32Chunk(pkgA.getData(), pkgA.getSize());
    uint8_t const* const crcB = getCrc32Chunk(bytesB.data(), bytesB.size());
    ASSERT_NE(crcA, nullptr);
    ASSERT_NE(crcB, nullptr);
    std::memcpy(bytesB.data() + (crcB - bytesB.data()), crcA, sizeof(uint32_t));

    Material* matA = Material::Builder().package(pkgA.getData(), pkgA.getSize()).build(*engine);
    Material* matA2 = Material::Builder().package(pkgA.getData(), pkgA.getSize()).build(*engine);
    Material* matB = Material::Builder().package(bytesB.data(), bytesB.size()).build(*engine);
    ASSERT_NE(matA, nullptr);
    ASSERT_NE(matA2, nullptr);
    ASSERT_NE(matB, nullptr);
    uint32_t crc32A = 0;
    uint32_t crc32B = 0;
    ASSERT_TRUE(downcast(matA)->getMaterialParser().getMaterialCrc32(&crc32A));
    ASSERT_TRUE(downcast(matB)->getMaterialParser().getMaterialCrc32(&crc32B));
    ASSERT_EQ(crc32A, crc32B);
    ASSERT_NE(&downcast(matA)->getDefinition(), &downcast(matB)->getDefinition());

    auto const prepare = [&driver](Material* material) {
        return downcast(material)->getPrograms().prepareProgram(driver, Variant{ 0 },
                DynamicSpecConstKey{ 0 }, backend::CompilerPriorityQueue::HIGH);
    };
    auto const programA = prepare(matA);
    EXPECT_EQ(prepare(matA2), programA);
    EXPECT_NE(prepare(matB), programA);

    engine->destroy(matA);
    engine->destroy(matA2);
    engine->destroy(matB);
    Engine::destroy(engine);
}

TEST_P(SpecializedInstanceLifetimeTest, DestroyInstanceKeepsMaterialDefinition) {
    auto const [enableProgramCache, duplicateInstance] = GetParam();

    Engine* engine = Engine::Builder()
                             .backend(Engine::Backend::NOOP)
                             .feature("engine.enable_program_cache", enableProgramCache)
                             .build();
    ASSERT_NE(engine, nullptr);
    FEngine::DriverApi& driver = downcast(engine)->getDriverApi();

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("SpecializedInstanceLifetime");
    builder.material(R"(
        void material(inout MaterialInputs material) {
            prepareMaterial(material);
            material.baseColor = vec4(1.0);
        }
    )");
    builder.constant("probe", filamat::MaterialBuilder::ConstantType::BOOL, false);
    filamat::Package pkg = builder.build(engine->getJobSystem());
    ASSERT_TRUE(pkg.isValid());

    Material* material = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    ASSERT_NE(material, nullptr);

    // prepareProgram() flushes the pending constants, which initializes the instance's own
    // program cache (this is what rendering a frame does).
    MaterialInstance* instance = material->createInstance();
    instance->setConstant("probe", true);
    downcast(instance)->prepareProgram(driver, Variant{ 0 }, DynamicSpecConstKey{ 0 },
            backend::CompilerPriorityQueue::HIGH);

    if (duplicateInstance) {
        MaterialInstance* copy = MaterialInstance::duplicate(instance);
        ASSERT_NE(copy, nullptr);
        EXPECT_TRUE(copy->getConstant<bool>("probe"));
        engine->destroy(copy);
    }
    engine->destroy(instance);

    // The material still holds its MaterialDefinition, so building the same package again must
    // share it rather than create a new one.
    Material* sameMaterial =
            Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    ASSERT_NE(sameMaterial, nullptr);
    EXPECT_EQ(&downcast(sameMaterial)->getDefinition(), &downcast(material)->getDefinition());

    engine->destroy(sameMaterial);
    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(Material, RejectMismatchedDescriptorBindingsAndLayout) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("DescriptorMismatchTest");
    builder.shading(Shading::UNLIT);
    builder.parameter("tex", filamat::MaterialBuilder::SamplerType::SAMPLER_2D,
            filamat::MaterialBuilder::SamplerFormat::FLOAT);
    filamat::Package const pkg = builder.build(engine->getJobSystem());
    ASSERT_TRUE(pkg.isValid());

    Material* validMaterial =
            Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    ASSERT_NE(validMaterial, nullptr);
    engine->destroy(validMaterial);

    auto const getChunkSpan = [](std::vector<uint8_t>& bytes, filamat::ChunkType const type)
            -> std::pair<uint8_t*, uint8_t*> {
        filaflat::ChunkContainer cc(bytes.data(), bytes.size());
        if (!cc.parse() || !cc.hasChunk(type)) {
            return { nullptr, nullptr };
        }
        auto const [start, end] = cc.getChunkRange(type);
        return { bytes.data() + (start - bytes.data()), bytes.data() + (end - bytes.data()) };
    };

    // Case 1 (b/557281826 PoC): MAT_DSLI has 1 descriptor (binding 0), while MAT_DBDI declares
    // a sampler at binding 63.
    {
        std::vector<uint8_t> mutated(pkg.getData(), pkg.getData() + pkg.getSize());
        auto const [dsliStart, dsliEnd] =
                getChunkSpan(mutated, filamat::MaterialDescriptorSetLayoutInfo);
        auto const [dbdiStart, dbdiEnd] =
                getChunkSpan(mutated, filamat::MaterialDescriptorBindingsInfo);
        ASSERT_NE(dsliStart, nullptr);
        ASSERT_NE(dbdiStart, nullptr);
        dsliStart[0] = 1; // shrink layout to 1 descriptor (binding 0 only)
        dbdiEnd[-1] = 63; // move sampler binding in MAT_DBDI to 63
        EXPECT_EQ(Material::Builder().package(mutated.data(), mutated.size()).build(*engine),
                nullptr);
    }

    // Case 2: MAT_DBDI declares a descriptor type that disagrees with MAT_DSLI for the same
    // binding.
    {
        std::vector<uint8_t> mutated(pkg.getData(), pkg.getData() + pkg.getSize());
        auto const [dbdiStart, dbdiEnd] =
                getChunkSpan(mutated, filamat::MaterialDescriptorBindingsInfo);
        ASSERT_NE(dbdiStart, nullptr);
        dbdiEnd[-2] = uint8_t(backend::DescriptorType::SAMPLER_3D_FLOAT);
        EXPECT_EQ(Material::Builder().package(mutated.data(), mutated.size()).build(*engine),
                nullptr);
    }

    // Case 3: MAT_DBDI fails unflatten (duplicate binding 0).
    {
        std::vector<uint8_t> mutated(pkg.getData(), pkg.getData() + pkg.getSize());
        auto const [dbdiStart, dbdiEnd] =
                getChunkSpan(mutated, filamat::MaterialDescriptorBindingsInfo);
        ASSERT_NE(dbdiStart, nullptr);
        dbdiEnd[-1] = 0; // collides with UBO at binding 0
        EXPECT_EQ(Material::Builder().package(mutated.data(), mutated.size()).build(*engine),
                nullptr);
    }

    Engine::destroy(engine);
}

TEST(Material, RejectMismatchedSamplerInterfaceBlockAndLayout) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("SibMismatchTest");
    builder.shading(Shading::UNLIT);
    builder.parameter("tex", filamat::MaterialBuilder::SamplerType::SAMPLER_2D,
            filamat::MaterialBuilder::SamplerFormat::FLOAT);
    filamat::Package const pkg = builder.build(engine->getJobSystem());
    ASSERT_TRUE(pkg.isValid());

    Material* validMaterial =
            Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    ASSERT_NE(validMaterial, nullptr);
    engine->destroy(validMaterial);

    auto const getChunkSpan = [](std::vector<uint8_t>& bytes, filamat::ChunkType const type)
            -> std::pair<uint8_t*, uint8_t*> {
        filaflat::ChunkContainer cc(bytes.data(), bytes.size());
        if (!cc.parse() || !cc.hasChunk(type)) {
            return { nullptr, nullptr };
        }
        auto const [start, end] = cc.getChunkRange(type);
        return { bytes.data() + (start - bytes.data()), bytes.data() + (end - bytes.data()) };
    };

    // Tail of the single MAT_SIB field is binding, type, format, precision, filterable,
    // multisample, and empty transformName NUL terminator.
    constexpr ptrdiff_t kSibBindingOffset = -7;
    constexpr ptrdiff_t kSibTypeOffset = -6;

    // MAT_DSLI and MAT_DBDI declare only binding 0, while MAT_SIB points at an unmapped binding.
    for (uint8_t const badBinding : { uint8_t(50), uint8_t(200) }) {
        std::vector<uint8_t> mutated(pkg.getData(), pkg.getData() + pkg.getSize());
        auto const [dsliStart, dsliEnd] =
                getChunkSpan(mutated, filamat::MaterialDescriptorSetLayoutInfo);
        auto const [dbdiStart, dbdiEnd] =
                getChunkSpan(mutated, filamat::MaterialDescriptorBindingsInfo);
        auto const [sibStart, sibEnd] =
                getChunkSpan(mutated, filamat::MaterialSib);
        ASSERT_NE(dsliStart, nullptr);
        ASSERT_NE(dbdiStart, nullptr);
        ASSERT_NE(sibStart, nullptr);
        ASSERT_EQ(sibEnd[kSibBindingOffset], 1u);
        dsliStart[0] = 1;
        dbdiStart[0] = 1;
        sibEnd[kSibBindingOffset] = badBinding;
        EXPECT_EQ(Material::Builder().package(mutated.data(), mutated.size()).build(*engine),
                nullptr) << "binding=" << +badBinding;
    }

    // MAT_SIB sampler binding collides with the UBO at binding 0.
    {
        std::vector<uint8_t> mutated(pkg.getData(), pkg.getData() + pkg.getSize());
        auto const [sibStart, sibEnd] = getChunkSpan(mutated, filamat::MaterialSib);
        ASSERT_NE(sibStart, nullptr);
        ASSERT_EQ(sibEnd[kSibBindingOffset], 1u);
        sibEnd[kSibBindingOffset] = 0;
        EXPECT_EQ(Material::Builder().package(mutated.data(), mutated.size()).build(*engine),
                nullptr);
    }

    // MAT_SIB sampler type disagrees with MAT_DSLI for binding 1.
    {
        std::vector<uint8_t> mutated(pkg.getData(), pkg.getData() + pkg.getSize());
        auto const [sibStart, sibEnd] = getChunkSpan(mutated, filamat::MaterialSib);
        ASSERT_NE(sibStart, nullptr);
        ASSERT_EQ(sibEnd[kSibTypeOffset], uint8_t(backend::SamplerType::SAMPLER_2D));
        sibEnd[kSibTypeOffset] = uint8_t(backend::SamplerType::SAMPLER_3D);
        EXPECT_EQ(Material::Builder().package(mutated.data(), mutated.size()).build(*engine),
                nullptr);
    }

    Engine::destroy(engine);
}

TEST(Material, DescriptorSetBoundsCheck) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    FEngine& fengine = downcast(*engine);
    auto& factory = fengine.getDescriptorSetLayoutFactory();
    auto& driver = fengine.getDriverApi();

    filament::DescriptorSetLayout smallLayout(factory, driver, backend::DescriptorSetLayout{
        utils::StaticString("small"),
        {
            { backend::DescriptorType::UNIFORM_BUFFER,
              backend::ShaderStageFlags::FRAGMENT, 0 },
        }
    });
    filament::DescriptorSetLayout largerLayout(factory, driver, backend::DescriptorSetLayout{
        utils::StaticString("larger"),
        {
            { backend::DescriptorType::UNIFORM_BUFFER,
              backend::ShaderStageFlags::FRAGMENT, 0 },
            { backend::DescriptorType::SAMPLER_2D_FLOAT,
              backend::ShaderStageFlags::FRAGMENT, 1 },
        }
    });

#if GTEST_HAS_EXCEPTIONS
#define EXPECT_DS_PRECONDITION(stmt)                                                   \
    do {                                                                               \
        bool threw = false;                                                            \
        try {                                                                          \
            stmt;                                                                      \
        } catch (utils::PreconditionPanic const& e) {                                  \
            threw = true;                                                              \
            EXPECT_NE(std::strstr(e.getReason(), "out of bounds"), nullptr)            \
                    << "reason=" << e.getReason();                                     \
        }                                                                              \
        EXPECT_TRUE(threw);                                                            \
    } while (false)
#else
#define EXPECT_DS_PRECONDITION(stmt) EXPECT_DEATH(stmt, "out of bounds")
#endif

    // Default-constructed DescriptorSet has an empty vector even if the layout is valid.
    {
        DescriptorSet emptySet;
        EXPECT_DS_PRECONDITION(emptySet.setBuffer(largerLayout, 0, {}, 0, 16));
        EXPECT_DS_PRECONDITION(emptySet.setSampler(largerLayout, 1, {}, {}));
    }

    // DescriptorSet sized for smallLayout (1 slot) must reject bindings past its vector size.
    {
        DescriptorSet smallSet("small", smallLayout);
        EXPECT_DS_PRECONDITION(smallSet.setSampler(largerLayout, 1, {}, {}));
        EXPECT_DS_PRECONDITION(smallSet.setSampler(smallLayout, 200, {}, {}));
        EXPECT_DS_PRECONDITION(smallSet.setBuffer(smallLayout, 200, {}, 0, 16));
    }

#undef EXPECT_DS_PRECONDITION

    largerLayout.terminate(factory, driver);
    smallLayout.terminate(factory, driver);
    Engine::destroy(engine);
}

TEST(Material, RejectInvalidUniformInterfaceBlock) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("InvalidUibTest");
    builder.shading(Shading::UNLIT);
    builder.parameter("pad", 2, filamat::MaterialBuilder::UniformType::MAT4);
    filamat::Package const pkg = builder.build(engine->getJobSystem());
    ASSERT_TRUE(pkg.isValid());

    Material* validMaterial =
            Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    ASSERT_NE(validMaterial, nullptr);
    engine->destroy(validMaterial);

    auto const findPadField = [](std::vector<uint8_t>& bytes) -> uint8_t* {
        filaflat::ChunkContainer cc(bytes.data(), bytes.size());
        if (!cc.parse() || !cc.hasChunk(filamat::MaterialUib)) {
            return nullptr;
        }
        auto const [start, end] = cc.getChunkRange(filamat::MaterialUib);
        uint8_t* cur = bytes.data() + (start - bytes.data());
        uint8_t* const limit = bytes.data() + (end - bytes.data());
        while (cur < limit && *cur != '\0') {
            ++cur;
        }
        if (cur >= limit) {
            return nullptr;
        }
        ++cur;
        if (size_t(limit - cur) < sizeof(uint64_t)) {
            return nullptr;
        }
        uint64_t numFields = 0;
        memcpy(&numFields, cur, sizeof(numFields));
        cur += sizeof(numFields);
        for (uint64_t i = 0; i < numFields; ++i) {
            char const* fieldName = reinterpret_cast<char const*>(cur);
            while (cur < limit && *cur != '\0') {
                ++cur;
            }
            if (cur >= limit) {
                return nullptr;
            }
            ++cur;
            // fieldSize (8B), then type, precision, and associatedSampler (1B each).
            if (size_t(limit - cur) < sizeof(uint64_t) + 3) {
                return nullptr;
            }
            if (strcmp(fieldName, "pad") == 0) {
                return cur;
            }
            cur += sizeof(uint64_t) + 3;
        }
        return nullptr;
    };

    // A valid size must still load, so the cases below fail only on the injected value.
    {
        std::vector<uint8_t> mutated(pkg.getData(), pkg.getData() + pkg.getSize());
        uint8_t* fieldMeta = findPadField(mutated);
        ASSERT_NE(fieldMeta, nullptr);
        uint64_t const validSize = 3;
        memcpy(fieldMeta, &validSize, sizeof(validSize));
        Material* material =
                Material::Builder().package(mutated.data(), mutated.size()).build(*engine);
        ASSERT_NE(material, nullptr);
        engine->destroy(material);
    }

    // Overflowing MAT4[4096] must return nullptr without terminating across noexcept getUIB().
    {
        std::vector<uint8_t> mutated(pkg.getData(), pkg.getData() + pkg.getSize());
        uint8_t* fieldMeta = findPadField(mutated);
        ASSERT_NE(fieldMeta, nullptr);
        uint64_t const overflowingSize = 4096;
        memcpy(fieldMeta, &overflowingSize, sizeof(overflowingSize));
        EXPECT_EQ(Material::Builder().package(mutated.data(), mutated.size()).build(*engine),
                nullptr);
    }

    // Invalid field type in MAT_UIB must return nullptr in both debug and release builds.
    {
        std::vector<uint8_t> mutated(pkg.getData(), pkg.getData() + pkg.getSize());
        uint8_t* fieldMeta = findPadField(mutated);
        ASSERT_NE(fieldMeta, nullptr);
        fieldMeta[sizeof(uint64_t)] = uint8_t(backend::UniformType::STRUCT);
        EXPECT_EQ(Material::Builder().package(mutated.data(), mutated.size()).build(*engine),
                nullptr);
    }

    Engine::destroy(engine);
}

TEST(Material, MaterialInstanceNameAndLazySource) {
    static_assert(sizeof(FMaterialInstance) <= 288,
            "FMaterialInstance size regressed; keep cold state outlined.");

    Engine* engine = Engine::Builder().backend(Engine::Backend::NOOP).build();
    ASSERT_NE(engine, nullptr);

    constexpr std::string_view kSource = "material { name: TestMat }";
    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("ParentMaterialName");
    builder.materialSource(kSource);
    builder.shading(Shading::UNLIT);
    filamat::Package pkg = builder.build(engine->getJobSystem());
    ASSERT_TRUE(pkg.isValid());

    Material* mat = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    ASSERT_NE(mat, nullptr);

    // Lazy MaterialSource decompression on first getSource() access.
    EXPECT_EQ(downcast(mat)->getSource(), kSource);

    // Unnamed instance before getDefaultInstance() falls back to parent material name.
    MaterialInstance* unnamed1 = mat->createInstance();
    EXPECT_STREQ(unnamed1->getName(), "ParentMaterialName");

    // Default instance falls back to parent material name.
    MaterialInstance* defaultMi = mat->getDefaultInstance();
    EXPECT_STREQ(defaultMi->getName(), "ParentMaterialName");

    // Unnamed instance after getDefaultInstance() still falls back to parent material name.
    MaterialInstance* unnamed2 = mat->createInstance();
    EXPECT_STREQ(unnamed2->getName(), "ParentMaterialName");

    // Empty-string name also leaves CString unallocated and falls back to parent material name.
    MaterialInstance* emptyNamed = mat->createInstance("");
    EXPECT_STREQ(emptyNamed->getName(), "ParentMaterialName");

    // Explicitly named instance and duplicate preserve custom name.
    MaterialInstance* named = mat->createInstance("CustomInstance");
    EXPECT_STREQ(named->getName(), "CustomInstance");

    MaterialInstance* dupNamed = MaterialInstance::duplicate(named);
    EXPECT_STREQ(dupNamed->getName(), "CustomInstance");

    engine->destroy(dupNamed);
    engine->destroy(named);
    engine->destroy(emptyNamed);
    engine->destroy(unnamed2);
    engine->destroy(unnamed1);
    engine->destroy(mat);
    Engine::destroy(engine);
}

TEST(Material, BuiltInMaterialsAreAlignedAndParseZeroCopy) {
    struct BuiltInBlob {
        char const* name;
        uint8_t const* data;
        size_t size;
    };
    const BuiltInBlob blobs[] = {
        { "BLITARRAY", MATERIALS_BLITARRAY_DATA, MATERIALS_BLITARRAY_SIZE },
        { "BLITDEPTH", MATERIALS_BLITDEPTH_DATA, MATERIALS_BLITDEPTH_SIZE },
        { "BLITLOW", MATERIALS_BLITLOW_DATA, MATERIALS_BLITLOW_SIZE },
#ifdef FILAMENT_ENABLE_MULTIVIEW
        { "BLITMULTIVIEW", MATERIALS_BLITMULTIVIEW_DATA, MATERIALS_BLITMULTIVIEW_SIZE },
#endif
        { "CLEARDEPTH", MATERIALS_CLEARDEPTH_DATA, MATERIALS_CLEARDEPTH_SIZE },
        { "DEBUGSHADOWCASCADES", MATERIALS_DEBUGSHADOWCASCADES_DATA,
                MATERIALS_DEBUGSHADOWCASCADES_SIZE },
        { "DEFAULTMATERIAL", MATERIALS_DEFAULTMATERIAL_DATA, MATERIALS_DEFAULTMATERIAL_SIZE },
        { "RESOLVEDEPTH", MATERIALS_RESOLVEDEPTH_DATA, MATERIALS_RESOLVEDEPTH_SIZE },
        { "SEPARABLEGAUSSIANBLUR", MATERIALS_SEPARABLEGAUSSIANBLUR_DATA,
                MATERIALS_SEPARABLEGAUSSIANBLUR_SIZE },
        { "SKYBOX", MATERIALS_SKYBOX_DATA, MATERIALS_SKYBOX_SIZE },
        { "SHADOWMAP", MATERIALS_SHADOWMAP_DATA, MATERIALS_SHADOWMAP_SIZE },
    };

    for (auto const& blob : blobs) {
        EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(blob.data) % 8u) << blob.name;
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
        MaterialParser spirvParser(
                { backend::ShaderLanguage::SPIRV }, blob.data, blob.size, /*copyPayload=*/false);
        EXPECT_EQ(MaterialParser::ParseResult::SUCCESS, spirvParser.parse()) << blob.name;
#endif
    }
}

TEST(Material, MisalignedStaticMaterialBufferAndDuplicatePendingSpecConstants) {
    class SimpleMockDriver : public MockDriver {
    public:
        SimpleMockDriver() {
            using ::testing::_;
            using ::testing::Return;
            ON_CALL(*this, getFeatureLevel())
                    .WillByDefault(Return(backend::FeatureLevel::FEATURE_LEVEL_1));
            ON_CALL(*this, isTextureFormatSupported(_)).WillByDefault(Return(true));
            ON_CALL(*this, isRenderTargetFormatSupported(_)).WillByDefault(Return(true));
            ON_CALL(*this, isTextureFormatMipmappable(_)).WillByDefault(Return(true));
            ON_CALL(*this, isTextureFormatFilterable(_)).WillByDefault(Return(true));
            ON_CALL(*this, getMaxTextureSize(_)).WillByDefault(Return(size_t(2048)));
            ON_CALL(*this, getMaxUniformBufferSize()).WillByDefault(Return(size_t(65536)));
            ON_CALL(*this, getUniformBufferOffsetAlignment()).WillByDefault(Return(size_t(256)));
            ON_CALL(*this, getMaxDrawBuffers()).WillByDefault(Return(uint8_t(4)));
        }
        backend::Dispatcher getDispatcher() const noexcept override {
            return backend::ConcreteDispatcher<SimpleMockDriver>::make();
        }
    };
    class SimpleMockPlatform : public backend::Platform {
    public:
        int getOSVersion() const noexcept override { return 0; }
        utils::CString getDeviceInfo(DeviceInfoType, backend::Driver*) const override { return {}; }
        backend::Driver* createDriver(void*, const DriverConfig&) override {
            return new ::testing::NiceMock<SimpleMockDriver>();
        }
    };
    struct EngineDestroyer {
        void operator()(Engine* e) const noexcept {
            if (e) {
                Engine::destroy(&e);
            }
        }
    };

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
    SimpleMockPlatform mockPlatform;
    std::unique_ptr<Engine, EngineDestroyer> vulkanEngine(Engine::Builder()
            .backend(Engine::Backend::VULKAN)
            .platform(&mockPlatform)
            .build());
    ASSERT_NE(vulkanEngine, nullptr);

    // Build a SPIR-V-only package so MaterialParser::parse() must unflatten DictionarySpirv.
    filamat::MaterialBuilder spirvBuilder;
    spirvBuilder.init();
    spirvBuilder.name("SpirvOnlyMisalignedMat");
    spirvBuilder.shading(Shading::UNLIT);
    spirvBuilder.targetApi(filamat::MaterialBuilder::TargetApi::VULKAN);
    filamat::Package spirvPkg = spirvBuilder.build(vulkanEngine->getJobSystem());
    ASSERT_TRUE(spirvPkg.isValid());

    // Place the SPIR-V package at every misalignment offset 1..7 and verify StaticMaterialBuilder
    // (copyPayload = false) succeeds via MaterialDefinition::createParser()'s alignment fallback.
    std::vector<uint8_t> storage(spirvPkg.getSize() + 16);
    uint8_t* alignedBase = storage.data();
    while (reinterpret_cast<uintptr_t>(alignedBase) % 8u != 0u) {
        ++alignedBase;
    }
    for (size_t misalign = 1; misalign < 8; ++misalign) {
        uint8_t* const misaligned = alignedBase + misalign;
        std::memmove(misaligned, spirvPkg.getData(), spirvPkg.getSize());

        MaterialParser directParser({ backend::ShaderLanguage::SPIRV }, misaligned,
                spirvPkg.getSize(), /*copyPayload=*/false);
        EXPECT_EQ(MaterialParser::ParseResult::SUCCESS, directParser.parse())
                << "misalign=" << misalign;

        Material* staticMat = FMaterial::DefaultMaterialBuilder()
                .package(misaligned, spirvPkg.getSize())
                .build(*vulkanEngine);
        ASSERT_NE(staticMat, nullptr) << "misalign=" << misalign;
        vulkanEngine->destroy(staticMat);
    }
    vulkanEngine.reset();
#endif

    // Verify MaterialInstance::duplicate() preserves unflushed pending specialization constants.
    std::unique_ptr<Engine, EngineDestroyer> engine(
            Engine::Builder().backend(Engine::Backend::NOOP).build());
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("SpecConstDupMat");
    builder.shading(Shading::UNLIT);
    builder.constant("mySpecInt", filamat::MaterialBuilder::ConstantType::INT, 7);
    builder.targetApi(filamat::MaterialBuilder::TargetApi::OPENGL);
    filamat::Package pkg = builder.build(engine->getJobSystem());
    ASSERT_TRUE(pkg.isValid());

    Material* mat = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    ASSERT_NE(mat, nullptr);
    MaterialInstance* srcMi = mat->createInstance("TemplateMi");
    srcMi->setConstant("mySpecInt", int32_t(42));
    MaterialInstance* dupMi = MaterialInstance::duplicate(srcMi, "DuplicatedMi");
    EXPECT_EQ(42, dupMi->getConstant<int32_t>("mySpecInt"));

    engine->destroy(dupMi);
    engine->destroy(srcMi);
    engine->destroy(mat);
}

TEST(Material, InstancedStereoscopicConfigDisablesStereo) {
    Engine::Config config{};
    config.stereoscopicType = Engine::StereoscopicType::INSTANCED;
    Engine* engine = Engine::Builder()
                             .backend(Engine::Backend::NOOP)
                             .config(&config)
                             .build();
    ASSERT_NE(engine, nullptr);
    EXPECT_EQ(engine->getConfig().stereoscopicType, Engine::StereoscopicType::NONE);
    Engine::destroy(&engine);
}

TEST(Material, MultiviewConfigFollowsBuildOption) {
    Engine::Config config{};
    config.stereoscopicType = Engine::StereoscopicType::MULTIVIEW;
    Engine* engine = Engine::Builder()
                             .backend(Engine::Backend::NOOP)
                             .config(&config)
                             .build();
    ASSERT_NE(engine, nullptr);
#ifdef FILAMENT_ENABLE_MULTIVIEW
    EXPECT_EQ(engine->getConfig().stereoscopicType, Engine::StereoscopicType::MULTIVIEW);
#else
    EXPECT_EQ(engine->getConfig().stereoscopicType, Engine::StereoscopicType::NONE);
#endif
    Engine::destroy(&engine);
}

TEST(Material, CompileEvaluatesSceneLightingBeforeFirstFrame) {
    Engine::Config config{};
    config.enableMultipleDirectionalLights = true;
    Engine* engine = Engine::Builder()
                             .backend(Engine::Backend::NOOP)
                             .config(&config)
                             .build();
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder litBuilder;
    litBuilder.init();
    litBuilder.name("LitMaterial");
    litBuilder.shading(Shading::LIT);
    filamat::Package litPkg = litBuilder.build(engine->getJobSystem());
    ASSERT_TRUE(litPkg.isValid());
    Material* litMaterial = Material::Builder()
                                    .package(litPkg.getData(), litPkg.getSize())
                                    .build(*engine);

    filamat::MaterialBuilder unlitBuilder;
    unlitBuilder.init();
    unlitBuilder.name("UnlitMaterial");
    unlitBuilder.shading(Shading::UNLIT);
    filamat::Package unlitPkg = unlitBuilder.build(engine->getJobSystem());
    ASSERT_TRUE(unlitPkg.isValid());
    Material* unlitMaterial = Material::Builder()
                                      .package(unlitPkg.getData(), unlitPkg.getSize())
                                      .build(*engine);

    Scene* scene = engine->createScene();
    View* view = engine->createView();
    view->setPostProcessingEnabled(false);
    view->setScene(scene);

    auto hasDepthVariant = [](auto const& variants) {
        for (auto const v : variants) {
            if (Variant::isValidDepthVariant(v)) {
                return true;
            }
        }
        return false;
    };

    utils::EntityManager& em = engine->getEntityManager();
    utils::Entity const sun = em.create();
    utils::Entity const extraSun = em.create();
    utils::Entity const inactivePoint = em.create();
    utils::Entity const unlitPoint = em.create();
    utils::Entity const activePoint = em.create();

    // Add before building the LightManager component to verify deferred entity insertion.
    scene->addEntity(sun);
    LightManager::Builder(LightManager::Type::SUN)
            .intensity(100000.0f)
            .castShadows(false)
            .build(*engine, sun);

    // Non-dominant extra directional light does not cast shadows.
    LightManager::Builder(LightManager::Type::DIRECTIONAL)
            .intensity(1000.0f)
            .castShadows(true)
            .build(*engine, extraSun);
    scene->addEntity(extraSun);

    // Positional lights with intensity <= 0 or castLight(false) are ignored.
    LightManager::Builder(LightManager::Type::POINT)
            .intensity(0.0f)
            .castShadows(true)
            .build(*engine, inactivePoint);
    scene->addEntity(inactivePoint);

    LightManager::Builder(LightManager::Type::POINT)
            .intensity(100.0f)
            .castLight(false)
            .castShadows(true)
            .build(*engine, unlitPoint);
    scene->addEntity(unlitPoint);

    // FView::prepare() has not run, so latched flags remain false.
    EXPECT_FALSE(downcast(view)->hasDirectionalLighting());
    EXPECT_FALSE(downcast(view)->hasExtraDirectionalLights());
    EXPECT_FALSE(downcast(view)->hasDynamicLighting());
    EXPECT_FALSE(downcast(view)->hasShadowing());

    auto specKeys = FEngine::getMaterialCompileDynamicSpecConstKey(
            downcast(view), downcast(litMaterial), utils::tribool(false));
    ASSERT_EQ(specKeys.size(), 1u);
    EXPECT_TRUE(specKeys[0].hasDirectionalLighting());
    EXPECT_TRUE(specKeys[0].hasExtraDirectionalLights());
    EXPECT_FALSE(specKeys[0].hasDynamicLighting());

    EXPECT_FALSE(hasDepthVariant(FEngine::getMaterialCompileVariants(
            downcast(view), downcast(litMaterial), utils::tribool(false))));

    // Add an active shadow-casting point light.
    LightManager::Builder(LightManager::Type::POINT)
            .intensity(100.0f)
            .castShadows(true)
            .build(*engine, activePoint);
    scene->addEntity(activePoint);

    specKeys = FEngine::getMaterialCompileDynamicSpecConstKey(
            downcast(view), downcast(litMaterial), utils::tribool(false));
    ASSERT_EQ(specKeys.size(), 1u);
    EXPECT_TRUE(specKeys[0].hasDynamicLighting());

    EXPECT_TRUE(hasDepthVariant(FEngine::getMaterialCompileVariants(
            downcast(view), downcast(litMaterial), utils::tribool(false))));

    view->setShadowingEnabled(false);
    EXPECT_FALSE(hasDepthVariant(FEngine::getMaterialCompileVariants(
            downcast(view), downcast(litMaterial), utils::tribool(false))));
    view->setShadowingEnabled(true);

    // Unlit materials never enable lighting spec-const bits.
    auto const unlitKeys = FEngine::getMaterialCompileDynamicSpecConstKey(
            downcast(view), downcast(unlitMaterial), utils::tribool(false));
    ASSERT_EQ(unlitKeys.size(), 1u);
    EXPECT_FALSE(unlitKeys[0].hasDirectionalLighting());
    EXPECT_FALSE(unlitKeys[0].hasExtraDirectionalLights());
    EXPECT_FALSE(unlitKeys[0].hasDynamicLighting());

    // Removing the active point light immediately clears dynamic lighting and shadowing.
    scene->remove(activePoint);
    specKeys = FEngine::getMaterialCompileDynamicSpecConstKey(
            downcast(view), downcast(litMaterial), utils::tribool(false));
    ASSERT_EQ(specKeys.size(), 1u);
    EXPECT_FALSE(specKeys[0].hasDynamicLighting());
    EXPECT_FALSE(hasDepthVariant(FEngine::getMaterialCompileVariants(
            downcast(view), downcast(litMaterial), utils::tribool(false))));

    // Detaching the scene clears all lighting flags.
    view->setScene(nullptr);
    specKeys = FEngine::getMaterialCompileDynamicSpecConstKey(
            downcast(view), downcast(litMaterial), utils::tribool(false));
    ASSERT_EQ(specKeys.size(), 1u);
    EXPECT_FALSE(specKeys[0].hasDirectionalLighting());
    EXPECT_FALSE(specKeys[0].hasExtraDirectionalLights());
    EXPECT_FALSE(specKeys[0].hasDynamicLighting());

    for (utils::Entity const e : { sun, extraSun, inactivePoint, unlitPoint, activePoint }) {
        scene->remove(e);
        engine->destroy(e);
        em.destroy(e);
    }
    engine->destroy(view);
    engine->destroy(scene);
    engine->destroy(litMaterial);
    engine->destroy(unlitMaterial);
    Engine::destroy(&engine);
}

TEST(Material, CompileRespectsEnableMultipleDirectionalLightsConfig) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("LitMaterial");
    builder.shading(Shading::LIT);
    filamat::Package pkg = builder.build(engine->getJobSystem());
    ASSERT_TRUE(pkg.isValid());
    Material* material = Material::Builder()
                                 .package(pkg.getData(), pkg.getSize())
                                 .build(*engine);

    Scene* scene = engine->createScene();
    View* view = engine->createView();
    view->setScene(scene);

    utils::EntityManager& em = engine->getEntityManager();
    utils::Entity const sun1 = em.create();
    utils::Entity const sun2 = em.create();
    LightManager::Builder(LightManager::Type::SUN).intensity(100000.0f).build(*engine, sun1);
    LightManager::Builder(LightManager::Type::DIRECTIONAL).intensity(1000.0f).build(*engine, sun2);
    scene->addEntity(sun1);
    scene->addEntity(sun2);

    auto const specKeys = FEngine::getMaterialCompileDynamicSpecConstKey(
            downcast(view), downcast(material), utils::tribool(false));
    ASSERT_EQ(specKeys.size(), 1u);
    EXPECT_TRUE(specKeys[0].hasDirectionalLighting());
    EXPECT_FALSE(specKeys[0].hasExtraDirectionalLights());

    for (utils::Entity const e : { sun1, sun2 }) {
        scene->remove(e);
        engine->destroy(e);
        em.destroy(e);
    }
    engine->destroy(view);
    engine->destroy(scene);
    engine->destroy(material);
    Engine::destroy(&engine);
}

INSTANTIATE_TEST_SUITE_P(MaterialInstanceTest, SpecializedInstanceLifetimeTest,
        testing::Combine(testing::Bool(), testing::Bool()),
        [](testing::TestParamInfo<std::tuple<bool, bool>> const& info) {
            return std::string(std::get<0>(info.param) ? "ProgramCache" : "NoProgramCache") +
                   (std::get<1>(info.param) ? "_Duplicated" : "_Single");
        });
