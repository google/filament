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

#include "DynamicSpecConstKey.h"
#include "filament_test_resources.h"
#include "LocalProgramCache.h"
#include "MaterialCache.h"
#include "MaterialDefinition.h"
#include "MaterialParser.h"
#include "ProgramSlotMap.h"

#include "details/Engine.h"
#include "details/Material.h"

#include <private/filament/EngineEnums.h>
#include <private/filament/Variant.h>

#include <filament/Engine.h>
#include <filament/Material.h>
#include <filament/MaterialChunkType.h>
#include <filament/MaterialEnums.h>
#include <filament/RenderableManager.h>

#include <filamat/MaterialBuilder.h>

#include <filaflat/ChunkContainer.h>

#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/Program.h>

#include <utils/EntityManager.h>
#include <utils/Slice.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace filament;

namespace {

using Program = std::pair<Variant, DynamicSpecConstKey>;

// What MaterialDefinition::acquirePrograms() can store.
std::vector<Program> getCacheablePrograms(MaterialDomain const domain, bool const isLit) {
    std::vector<Program> programs;
    auto const add = [&](utils::Slice<const Variant> const variants) {
        for (Variant const variant : variants) {
            for (DynamicSpecConstKey const specKey :
                    DynamicSpecConstKey::getValidKeys(variant, domain, isLit)) {
                Program const program{ variant, specKey };
                if (std::find(programs.begin(), programs.end(), program) == programs.end()) {
                    programs.push_back(program);
                }
            }
        }
    };
    add(MaterialDefinition::getVariantsFor(domain, isLit));
    add(MaterialDefinition::getDepthVariantsFor(domain));
    return programs;
}

// Every (variant, specKey) the renderer can ask a material of this kind for, derived from the
// filtering the callers apply rather than from the variant lists the slot map is built from:
// - RenderPass::setupColorCommand(): Variant::filterVariant() then filterProgramSpecKey().
// - RenderPass depth commands: depth variants, filterProgramSpecKey() as if lit.
// - PostProcessManager: post-process variants with specKey 0.
std::vector<Program> getRequestablePrograms(MaterialDomain const domain, bool const isLit) {
    std::vector<Program> programs;
    if (domain == MaterialDomain::POST_PROCESS) {
        for (Variant::type_t v = 0; v < POST_PROCESS_VARIANT_COUNT; ++v) {
            for (DynamicSpecConstKey::type_t k = 0; k < DYNAMIC_SPEC_CONST_KEY_COUNT; ++k) {
                programs.emplace_back(Variant{ v }, DynamicSpecConstKey::filterProgramSpecKey(
                        Variant{ v }, DynamicSpecConstKey{ k }, domain, isLit));
            }
        }
        return programs;
    }
    for (size_t v = 0; v < VARIANT_COUNT; ++v) {
        Variant const raw{ Variant::type_t(v) };
        if (!Variant::isValid(raw)) {
            continue;
        }
        Variant const variant = Variant::filterVariant(raw, isLit);
        for (DynamicSpecConstKey::type_t k = 0; k < DYNAMIC_SPEC_CONST_KEY_COUNT; ++k) {
            DynamicSpecConstKey const key{ k };
            programs.emplace_back(variant,
                    DynamicSpecConstKey::filterProgramSpecKey(variant, key, domain, isLit));
            if (Variant::isValidDepthVariant(variant)) {
                programs.emplace_back(variant,
                        DynamicSpecConstKey::filterProgramSpecKey(variant, key, domain, true));
            }
        }
    }
    return programs;
}

// Builds the slot map MaterialCache builds for a material of this kind.
ProgramSlotMap makeSlotMap(MaterialDomain const domain, bool const isLit) {
    if (domain == MaterialDomain::COMPUTE) {
        Variant const computeVariants[] = { Variant{ 0 } };
        return ProgramSlotMap({ computeVariants, 1 }, {}, domain, false);
    }
    return ProgramSlotMap(MaterialDefinition::getVariantsFor(domain, isLit),
            MaterialDefinition::getDepthVariantsFor(domain), domain, isLit);
}

void mapWithoutSlot(MaterialDomain const domain, bool const isLit,
        Variant::type_t const variantKey, DynamicSpecConstKey::type_t const specKey) noexcept {
    (void) makeSlotMap(domain, isLit).map(Variant{ variantKey },
            DynamicSpecConstKey{ specKey });
}

// Compiles a genuine post-process material, i.e. the kind of asset an application can load at
// runtime from a package it did not author.
filamat::Package buildPostProcessMaterial(Engine& engine) {
    constexpr std::string_view SHADER_CODE = R"(
        void postProcess(inout PostProcessInputs postProcess) {
            postProcess.color = float4(1.0);
        }
    )";
    filamat::MaterialBuilder builder;
    builder.init();
    builder.name("test_post_process")
            .materialDomain(filamat::MaterialBuilder::MaterialDomain::POST_PROCESS)
            .materialSource(SHADER_CODE);
    return builder.build(downcast(engine).getJobSystem());
}

} // anonymous namespace

TEST(ProgramSlotMap, EveryProgramHasItsOwnSlot) {
    // The cache is dense: each cacheable program has a distinct slot and no slot is unused.
    for (auto const [domain, isLit] : {
            std::pair{ MaterialDomain::SURFACE, true },
            std::pair{ MaterialDomain::SURFACE, false },
            std::pair{ MaterialDomain::POST_PROCESS, false } }) {
        ProgramSlotMap const slotMap = makeSlotMap(domain, isLit);
        std::vector<Program> const programs = getCacheablePrograms(domain, isLit);
        std::vector<bool> used(slotMap.size(), false);
        for (auto const& [variant, specKey] : programs) {
            ASSERT_TRUE(slotMap.hasSlot(variant, specKey))
                    << "variant=" << +variant.key << " specKey=" << specKey.key;
            uint32_t const slot = slotMap.map(variant, specKey);
            ASSERT_LT(slot, slotMap.size());
            EXPECT_FALSE(used[slot]) << "variant=" << +variant.key << " specKey=" << specKey.key;
            used[slot] = true;
        }
        EXPECT_EQ(programs.size(), slotMap.size()) << "lit=" << isLit;
    }
}

TEST(ProgramSlotMap, EveryRequestableProgramHasASlot) {
    for (auto const [domain, isLit] : {
            std::pair{ MaterialDomain::SURFACE, true },
            std::pair{ MaterialDomain::SURFACE, false },
            std::pair{ MaterialDomain::POST_PROCESS, false } }) {
        ProgramSlotMap const slotMap = makeSlotMap(domain, isLit);
        for (auto const& [variant, specKey] : getRequestablePrograms(domain, isLit)) {
            EXPECT_TRUE(slotMap.hasSlot(variant, specKey))
                    << "domain=" << int(domain) << " lit=" << isLit
                    << " variant=" << +variant.key << " specKey=" << specKey.key;
        }
    }
}

TEST(ProgramSlotMap, HasTheExpectedSize) {
    // Update when the variants or the specialization keys change:
    //   lit:    8 standard variants x 24 keys + 2 SSR + 14 depth = 208
    //   unlit:  4 standard variants x  2 keys + 2 SSR + 14 depth =  24
    EXPECT_EQ(makeSlotMap(MaterialDomain::SURFACE, true).size(), 208u);
    EXPECT_EQ(makeSlotMap(MaterialDomain::SURFACE, false).size(), 24u);
    EXPECT_EQ(makeSlotMap(MaterialDomain::POST_PROCESS, false).size(),
            POST_PROCESS_VARIANT_COUNT);
    EXPECT_EQ(makeSlotMap(MaterialDomain::COMPUTE, false).size(), 1u);
}

TEST(ProgramSlotMap, DepthIgnoresSpecialization) {
    // Depth variants are decoupled from the dynamic specialization space, so every specialization
    // key must collapse onto the depth variant's own slot (i.e. as if specKey were 0).
    for (bool const isLit : { true, false }) {
        ProgramSlotMap const slotMap = makeSlotMap(MaterialDomain::SURFACE, isLit);
        for (Variant const variant : VariantUtils::getDepthVariants()) {
            uint32_t const slot = slotMap.map(variant, DynamicSpecConstKey{ 0 });
            for (uint16_t key = 0; key < DYNAMIC_SPEC_CONST_KEY_COUNT; ++key) {
                EXPECT_EQ(slotMap.map(variant, DynamicSpecConstKey{ key }), slot)
                        << "variant=" << +variant.key << " specKey=" << key;
            }
        }
    }
}

TEST(ProgramSlotMap, HasNoSlotForProgramsTheMaterialCantHave) {
    ProgramSlotMap const lit = makeSlotMap(MaterialDomain::SURFACE, true);
    ProgramSlotMap const unlit = makeSlotMap(MaterialDomain::SURFACE, false);
    ProgramSlotMap const postProcess = makeSlotMap(MaterialDomain::POST_PROCESS, false);

    // Out of the variant space.
    EXPECT_FALSE(lit.hasSlot(Variant{ Variant::type_t(VARIANT_COUNT) }, DynamicSpecConstKey{}));
    EXPECT_FALSE(lit.hasSlot(Variant{ 0xFF }, DynamicSpecConstKey{}));
    EXPECT_FALSE(postProcess.hasSlot(
            Variant{ Variant::type_t(POST_PROCESS_VARIANT_COUNT) }, DynamicSpecConstKey{}));
    // Surface variants on a post-process material.
    EXPECT_FALSE(postProcess.hasSlot(Variant{ Variant::DEP }, DynamicSpecConstKey{}));
    // Specialization keys the material can't use.
    EXPECT_FALSE(postProcess.hasSlot(Variant{}, DynamicSpecConstKey{ DynamicSpecConstKey::FOG }));
    EXPECT_FALSE(unlit.hasSlot(Variant{},
            DynamicSpecConstKey{ DynamicSpecConstKey::DYNAMIC_LIGHTING }));
    EXPECT_FALSE(lit.hasSlot(Variant{},
            DynamicSpecConstKey{ DynamicSpecConstKey::EXTRA_DIRECTIONAL_LIGHTS }));
}

TEST(ProgramSlotMapDeathTest, RejectsProgramsWithoutSlot) {
    EXPECT_DEATH(mapWithoutSlot(MaterialDomain::SURFACE, true,
            Variant::type_t(VARIANT_COUNT), 0), "");
    EXPECT_DEATH(mapWithoutSlot(MaterialDomain::POST_PROCESS, false,
            Variant::type_t(POST_PROCESS_VARIANT_COUNT), 0), "");
    EXPECT_DEATH(mapWithoutSlot(MaterialDomain::POST_PROCESS, false, Variant::DEP, 0), "");
    EXPECT_DEATH(mapWithoutSlot(MaterialDomain::SURFACE, false, 0,
            DynamicSpecConstKey::DYNAMIC_LIGHTING), "");
}

TEST(ProgramSlotMapDeathTest, RejectsInvalidMaterialDomain) {
    auto const lookupInvalid = [](bool const populateLitSlot) {
        MaterialCache cache(0, 0);
        if (populateLitSlot) {
            (void) cache.getProgramSlotMap(MaterialDomain::SURFACE, true);
        }
        (void) cache.getProgramSlotMap(static_cast<MaterialDomain>(255), false);
    };
    EXPECT_DEATH(lookupInvalid(false), "");
    EXPECT_DEATH(lookupInvalid(true), "");
}

TEST(MaterialDomainValidation, RejectsInvalidAndMissingDomain) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);
    for (int value : { -1, 255 }) {
        std::vector<uint8_t> bytes(FILAMENT_TEST_RESOURCES_TEST_MATERIAL_DATA,
                FILAMENT_TEST_RESOURCES_TEST_MATERIAL_DATA +
                        FILAMENT_TEST_RESOURCES_TEST_MATERIAL_SIZE);
        filaflat::ChunkContainer chunks(bytes.data(), bytes.size());
        ASSERT_TRUE(chunks.parse());
        auto const range = chunks.getChunkRange(filamat::ChunkType::MaterialDomain);
        ASSERT_NE(range.first, nullptr);
        ASSERT_EQ(range.second - range.first, 1);
        size_t const offset = range.first - bytes.data();
        if (value < 0) {
            // A chunk has a uint64_t type and uint32_t payload size before its payload.
            bytes.erase(bytes.begin() + offset - 12, bytes.begin() + offset + 1);
        } else {
            bytes[offset] = static_cast<uint8_t>(value);
        }
        Material* material = Material::Builder().package(bytes.data(), bytes.size()).build(*engine);
        EXPECT_EQ(material, nullptr);
        if (material) {
            engine->destroy(material);
        }
    }
    Engine::destroy(engine);
}

TEST(LocalProgramCacheRegressionDeathTest, SurfaceVariantOnPostProcessMaterialIsRejected) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    filamat::Package const package = buildPostProcessMaterial(*engine);
    ASSERT_TRUE(package.isValid());

    // 1. The asset loads. Rejecting post-process materials outright would break
    //    IBLPrefilterLibrary, so this is by design.
    Material* material =
            Material::Builder().package(package.getData(), package.getSize()).build(*engine);
    ASSERT_NE(material, nullptr);
    ASSERT_EQ(material->getMaterialDomain(), MaterialDomain::POST_PROCESS);

    // 2. Nothing stops that material from being attached to a renderable: RenderableManager
    //    only gates on feature level. This is what puts a post-process material under the
    //    control of the surface render path.
    utils::Entity const entity = utils::EntityManager::get().create();
    RenderableManager::Builder(1).boundingBox({{ 0, 0, 0 }, { 1, 1, 1 }}).build(*engine, entity);
    RenderableManager& rcm = engine->getRenderableManager();
    RenderableManager::Instance const renderable = rcm.getInstance(entity);
    ASSERT_TRUE(renderable.isValid());
    rcm.setMaterialInstanceAt(renderable, 0, material->getDefaultInstance());
    EXPECT_EQ(rcm.getMaterialInstanceAt(renderable, 0), material->getDefaultInstance());

    // 3. Meanwhile the program cache only has slots for the post-process variants.
    LocalProgramCache const& programs = downcast(material)->getPrograms();
    ProgramSlotMap const& slotMap = downcast(material)->getDefinition().getProgramSlotMap();
    ASSERT_EQ(programs.getPrograms().size(), slotMap.size());

    // 4. RenderPass::setupColorCommand() builds a surface variant for a renderable and
    //    RenderPass::instanceify() feeds it to prepareProgram(). A skinned renderable is about as
    //    ordinary as it gets, and it has no slot in the cache.
    Variant variant{};
    variant.key = Variant::SKN;
    ASSERT_FALSE(slotMap.hasSlot(variant, DynamicSpecConstKey{ 0 }))
            << "SKN must not have a slot in the post-process cache, otherwise this test proves "
               "nothing; pick a surface-only bit if the variant layout changes";

    // The Engine owns worker threads, and the default "fast" style forks without exec, which is
    // unsafe there. "threadsafe" re-executes the binary instead.
    std::string const previousStyle = GTEST_FLAG_GET(death_test_style);
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(programs.prepareProgram(downcast(engine)->getDriverApi(), variant,
            DynamicSpecConstKey{ 0 }, backend::CompilerPriorityQueue::HIGH),
            "utils::PostconditionPanic");
    GTEST_FLAG_SET(death_test_style, previousStyle);

    engine->destroy(entity);
    utils::EntityManager::get().destroy(entity);
    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(MaterialDomainValidation, UserVariantFilterIsInertForPostProcessMaterials) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    filamat::Package const package = buildPostProcessMaterial(*engine);
    ASSERT_TRUE(package.isValid());
    Material* material =
            Material::Builder().package(package.getData(), package.getSize()).build(*engine);
    ASSERT_NE(material, nullptr);

    MaterialDefinition const& definition = downcast(material)->getDefinition();
    ASSERT_EQ(definition.materialDomain, MaterialDomain::POST_PROCESS);

    // A post-process variant key is a plain PostProcessVariant index, not a bitfield of surface
    // variant bits, so the user variant filter must leave it completely untouched.
    //
    // This matters because callers compare the filtered key against the original to decide
    // whether to skip a variant (see FMaterialInstance::compile). If a filter mask happens to
    // clear a bit that a post-process key uses as part of its index, that variant silently
    // disappears from precompilation with no diagnostic.
    //
    // Asserting over every mask rather than a specific one keeps this test independent of the
    // surface variant bit layout, which is exactly what shifts when a variant bit is added or
    // removed.
    for (auto const variant: definition.getVariants()) {
        for (uint32_t mask = 0; mask <= uint32_t(UserVariantFilterBit::ALL); ++mask) {
            EXPECT_EQ(definition.filterUserVariant(variant, UserVariantFilterMask(mask)).key,
                    variant.key)
                    << "post-process variant " << +variant.key
                    << " was altered by user variant filter mask " << mask;
        }
    }

    engine->destroy(material);
    Engine::destroy(engine);
}

TEST(MaterialDomainValidation, FeatureLevel0IncludesBothPostProcessVariants) {
    Engine* engine = Engine::create(Engine::Backend::NOOP);
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder::init();
    filamat::MaterialBuilder builder;
    builder.materialDomain(filamat::MaterialBuilder::MaterialDomain::POST_PROCESS)
            .featureLevel(backend::FeatureLevel::FEATURE_LEVEL_0)
            .platform(filamat::MaterialBuilder::Platform::MOBILE)
            .targetApi(filamat::MaterialBuilder::TargetApi::OPENGL)
            .materialSource(R"(
                void postProcess(inout PostProcessInputs postProcess) {
                    postProcess.color = float4(1.0);
                }
            )");
    filamat::Package const package = builder.build(downcast(engine)->getJobSystem());
    filamat::MaterialBuilder::shutdown();
    Engine::destroy(engine);
    ASSERT_TRUE(package.isValid());

    // Inspect ESSL1 specifically: a valid package can still be missing its translucent shaders
    // if the FL0 surface filter mistakes the post-process index for the DIR bit.
    MaterialParser parser({ backend::ShaderLanguage::ESSL1 },
            package.getData(), package.getSize());
    ASSERT_EQ(parser.parse(), MaterialParser::ParseResult::SUCCESS);
    for (auto const variant: { PostProcessVariant::OPAQUE, PostProcessVariant::TRANSLUCENT }) {
        for (auto const stage: { backend::ShaderStage::VERTEX, backend::ShaderStage::FRAGMENT }) {
            EXPECT_TRUE(parser.hasShader(backend::ShaderModel::MOBILE,
                    Variant(static_cast<Variant::type_t>(variant)), stage))
                    << "Missing ESSL1 shader for post-process variant " << int(variant)
                    << ", stage " << int(stage);
        }
    }
}

TEST(ProgramSlotMap, SharedPerEngineByDomainAndLighting) {
    Engine::Config noCacheConfig{};
    noCacheConfig.materialCacheCapacity = 0;
    Engine::Config lruConfig{};
    lruConfig.materialCacheCapacity = 4;

    Engine* engine1 = Engine::Builder()
            .backend(Engine::Backend::NOOP)
            .config(&noCacheConfig)
            .build();
    Engine* engine2 = Engine::Builder()
            .backend(Engine::Backend::NOOP)
            .config(&lruConfig)
            .build();
    ASSERT_NE(engine1, nullptr);
    ASSERT_NE(engine2, nullptr);

    auto& jobSystem = downcast(engine1)->getJobSystem();
    filamat::MaterialBuilder::init();
    auto const buildSurface = [&](char const* name, filamat::MaterialBuilder::Shading shading,
            bool shadowMultiplier = false) {
        filamat::MaterialBuilder builder;
        builder.name(name)
                .shading(shading)
                .shadowMultiplier(shadowMultiplier);
        return builder.build(jobSystem);
    };
    auto const buildPostProcess = [&](char const* name) {
        filamat::MaterialBuilder builder;
        builder.name(name)
                .materialDomain(filamat::MaterialBuilder::MaterialDomain::POST_PROCESS);
        return builder.build(jobSystem);
    };

    filamat::Package const litAPkg = buildSurface("slot_map_lit_a",
            filamat::MaterialBuilder::Shading::LIT);
    filamat::Package const litBPkg = buildSurface("slot_map_lit_b",
            filamat::MaterialBuilder::Shading::LIT);
    filamat::Package const unlitPkg = buildSurface("slot_map_unlit",
            filamat::MaterialBuilder::Shading::UNLIT);
    filamat::Package const unlitShadowPkg = buildSurface("slot_map_unlit_shadow",
            filamat::MaterialBuilder::Shading::UNLIT, /* shadowMultiplier */ true);
    filamat::Package const postAPkg = buildPostProcess("slot_map_post_a");
    filamat::Package const postBPkg = buildPostProcess("slot_map_post_b");
    filamat::MaterialBuilder::shutdown();

    ASSERT_TRUE(litAPkg.isValid());
    ASSERT_TRUE(litBPkg.isValid());
    ASSERT_TRUE(unlitPkg.isValid());
    ASSERT_TRUE(unlitShadowPkg.isValid());
    ASSERT_TRUE(postAPkg.isValid());
    ASSERT_TRUE(postBPkg.isValid());

    auto const create = [](Engine* engine, filamat::Package const& pkg) {
        return Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    };
    Material* litA = create(engine1, litAPkg);
    Material* litB = create(engine1, litBPkg);
    Material* unlit = create(engine1, unlitPkg);
    Material* unlitShadow = create(engine1, unlitShadowPkg);
    Material* postA = create(engine1, postAPkg);
    Material* postB = create(engine1, postBPkg);
    Material* litAEngine2 = create(engine2, litAPkg);
    ASSERT_NE(litA, nullptr);
    ASSERT_NE(litB, nullptr);
    ASSERT_NE(unlit, nullptr);
    ASSERT_NE(unlitShadow, nullptr);
    ASSERT_NE(postA, nullptr);
    ASSERT_NE(postB, nullptr);
    ASSERT_NE(litAEngine2, nullptr);

    auto const& litADef = downcast(litA)->getDefinition();
    auto const& litBDef = downcast(litB)->getDefinition();
    auto const& unlitDef = downcast(unlit)->getDefinition();
    auto const& unlitShadowDef = downcast(unlitShadow)->getDefinition();
    auto const& postADef = downcast(postA)->getDefinition();
    auto const& postBDef = downcast(postB)->getDefinition();
    auto const& litAEngine2Def = downcast(litAEngine2)->getDefinition();

    ProgramSlotMap const* const litMap = &litADef.getProgramSlotMap();
    ProgramSlotMap const* const unlitMap = &unlitDef.getProgramSlotMap();
    ProgramSlotMap const* const postMap = &postADef.getProgramSlotMap();
    ProgramSlotMap const* const engine2LitMap = &litAEngine2Def.getProgramSlotMap();

    uint32_t const expectedLitSize = makeSlotMap(MaterialDomain::SURFACE, true).size();
    uint32_t const expectedUnlitSize = makeSlotMap(MaterialDomain::SURFACE, false).size();
    uint32_t const expectedPostSize = makeSlotMap(MaterialDomain::POST_PROCESS, false).size();
    uint32_t const expectedComputeSize = makeSlotMap(MaterialDomain::COMPUTE, false).size();

    EXPECT_NE(&litADef, &litBDef);
    EXPECT_EQ(litMap, &litBDef.getProgramSlotMap());
    EXPECT_EQ(litMap, &unlitShadowDef.getProgramSlotMap());
    EXPECT_NE(litMap, unlitMap);
    EXPECT_NE(litMap, postMap);
    EXPECT_NE(unlitMap, postMap);
    EXPECT_NE(&postADef, &postBDef);
    EXPECT_EQ(postMap, &postBDef.getProgramSlotMap());

    EXPECT_EQ(litMap->size(), expectedLitSize);
    EXPECT_EQ(unlitMap->size(), expectedUnlitSize);
    EXPECT_EQ(postMap->size(), expectedPostSize);

    // Non-SURFACE domains ignore isVariantLit (MaterialBuilder always forces POST_PROCESS unlit).
    MaterialCache& cache1 = downcast(engine1)->getMaterialCache();
    EXPECT_EQ(&cache1.getProgramSlotMap(MaterialDomain::POST_PROCESS, true), postMap);
    EXPECT_EQ(&cache1.getProgramSlotMap(MaterialDomain::POST_PROCESS, false), postMap);
    ProgramSlotMap const* const computeMap =
            &cache1.getProgramSlotMap(MaterialDomain::COMPUTE, false);
    EXPECT_EQ(&cache1.getProgramSlotMap(MaterialDomain::COMPUTE, true), computeMap);
    EXPECT_NE(computeMap, litMap);
    EXPECT_NE(computeMap, unlitMap);
    EXPECT_NE(computeMap, postMap);
    EXPECT_EQ(computeMap->size(), expectedComputeSize);

    // Separate engines own separate slot maps.
    EXPECT_NE(litMap, engine2LitMap);

    // Destroying litA (with no LRU) frees its definition without invalidating litB's shared map.
    engine1->destroy(litA);
    EXPECT_EQ(&downcast(litB)->getDefinition().getProgramSlotMap(), litMap);
    EXPECT_EQ(litMap->size(), expectedLitSize);
    EXPECT_TRUE(litMap->hasSlot(Variant{}, DynamicSpecConstKey{}));

    engine1->destroy(litB);
    engine1->destroy(unlit);
    engine1->destroy(unlitShadow);
    engine1->destroy(postA);
    engine1->destroy(postB);
    Engine::destroy(engine1);

    // engine2's slot map remains valid after engine1 is destroyed, including across LRU reuse.
    EXPECT_EQ(engine2LitMap->size(), expectedLitSize);
    EXPECT_TRUE(engine2LitMap->hasSlot(Variant{}, DynamicSpecConstKey{}));
    MaterialDefinition const* const engine2DefPtr = &downcast(litAEngine2)->getDefinition();
    engine2->destroy(litAEngine2);
    Material* litAEngine2Reloaded = create(engine2, litAPkg);
    ASSERT_NE(litAEngine2Reloaded, nullptr);
    EXPECT_EQ(&downcast(litAEngine2Reloaded)->getDefinition(), engine2DefPtr);
    EXPECT_EQ(&downcast(litAEngine2Reloaded)->getDefinition().getProgramSlotMap(), engine2LitMap);

    engine2->destroy(litAEngine2Reloaded);
    Engine::destroy(engine2);
}

TEST(LocalProgramCache, SetConstants) {
    // Disable the program cache so setConstantsImpl() clears prepared slots instead of
    // re-acquiring them.
    Engine* engine = Engine::Builder()
            .backend(Engine::Backend::NOOP)
            .feature("engine.enable_program_cache", false)
            .build();
    ASSERT_NE(engine, nullptr);

    filamat::MaterialBuilder::init();
    filamat::MaterialBuilder builder;
    builder.name("test_spec_constants")
            .materialDomain(filamat::MaterialBuilder::MaterialDomain::POST_PROCESS)
            .materialSource(R"(
                void postProcess(inout PostProcessInputs postProcess) {
                    postProcess.color = float4(1.0);
                }
            )")
            .constant("flag", filamat::MaterialBuilder::ConstantType::BOOL, false)
            .constant("count", filamat::MaterialBuilder::ConstantType::INT, int32_t(1))
            .constant("scale", filamat::MaterialBuilder::ConstantType::FLOAT, 1.0f);
    filamat::Package const package = builder.build(downcast(engine)->getJobSystem());
    filamat::MaterialBuilder::shutdown();
    ASSERT_TRUE(package.isValid());

    Material* material =
            Material::Builder().package(package.getData(), package.getSize()).build(*engine);
    ASSERT_NE(material, nullptr);

    FEngine::DriverApi& driver = downcast(engine)->getDriverApi();
    FMaterial* fmaterial = downcast(material);
    LocalProgramCache& programs = fmaterial->getPrograms();
    auto const& nameToIndex = fmaterial->getDefinition().specializationConstantsNameToIndex;
    uint32_t const flagId = nameToIndex.at("flag") + CONFIG_MAX_INTERNAL_SPEC_CONSTANTS;
    uint32_t const countId = nameToIndex.at("count") + CONFIG_MAX_INTERNAL_SPEC_CONSTANTS;
    Variant const variant{ Variant::type_t(PostProcessVariant::OPAQUE) };
    DynamicSpecConstKey const specKey{ 0 };
    LocalProgramCache::CacheKey const slot =
            fmaterial->getDefinition().getProgramSlotMap().map(variant, specKey);

    auto prepare = [&]() -> backend::Handle<backend::HwProgram> {
        return programs.prepareProgram(
                driver, variant, specKey, backend::CompilerPriorityQueue::HIGH);
    };

    // Unchanged, empty, and unknown-name updates leave the prepared program and slice untouched.
    auto const prepared = prepare();
    ASSERT_TRUE(prepared);
    auto const* initialData = programs.getSpecializationConstants().data();
    programs.setConstants(
            std::initializer_list<std::pair<std::string_view,
                    backend::Program::SpecializationConstant>>{});
    programs.setConstants({
        { "flag", false },
        { "missing", int32_t(99) },
        { "count", int32_t(1) },
    });
    programs.setConstants(
            std::initializer_list<std::pair<uint32_t,
                    backend::Program::SpecializationConstant>>{});
    programs.setConstants({ { flagId, false }, { countId, int32_t(1) } });
    EXPECT_EQ(programs.getPrograms()[slot], prepared);
    EXPECT_EQ(programs.getSpecializationConstants().data(), initialData);

    // A change after unchanged and unknown entries updates the changed and trailing entries only.
    programs.setConstants({
        { "flag", false },
        { "missing", int32_t(99) },
        { "count", int32_t(2) },
        { "missingAfter", true },
        { "scale", 3.5f },
    });
    EXPECT_FALSE(programs.getPrograms()[slot]);
    EXPECT_FALSE(programs.getConstant<bool>("flag"));
    EXPECT_EQ(programs.getConstant<int32_t>("count"), 2);
    EXPECT_EQ(programs.getConstant<float>("scale"), 3.5f);

    // Duplicate entries that change then revert still release the cached program.
    ASSERT_TRUE(prepare());
    programs.setConstants({ { "count", int32_t(7) }, { "count", int32_t(2) } });
    EXPECT_FALSE(programs.getPrograms()[slot]);
    EXPECT_EQ(programs.getConstant<int32_t>("count"), 2);

    ASSERT_TRUE(prepare());
    programs.setConstants({ { countId, int32_t(2) }, { flagId, true } });
    EXPECT_FALSE(programs.getPrograms()[slot]);
    EXPECT_EQ(programs.getConstant<int32_t>(countId), 2);
    EXPECT_TRUE(programs.getConstant<bool>(flagId));

    ASSERT_TRUE(prepare());
    programs.setConstants({ { countId, int32_t(9) }, { countId, int32_t(2) } });
    EXPECT_FALSE(programs.getPrograms()[slot]);
    EXPECT_EQ(programs.getConstant<int32_t>(countId), 2);

    engine->destroy(material);
    Engine::destroy(engine);
}
