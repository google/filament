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

#include "RenderPass.h"
#include "RenderPrimitive.h"

#include "details/Engine.h"
#include "details/MaterialInstance.h"
#include "details/Scene.h"

#include <filament/Engine.h>
#include <filament/Material.h>
#include <filament/MaterialInstance.h>

#include <filamat/MaterialBuilder.h>

#include <backend/DriverEnums.h>

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <memory>

using namespace filament;

TEST(RenderPassTest, TwoSidedTransparencySortsBackFacesFirstAfterOpaque) {
    auto destroyEngine = [](Engine* engine) { Engine::destroy(engine); };
    std::unique_ptr<Engine, decltype(destroyEngine)> engine(
            Engine::create(Engine::Backend::NOOP), destroyEngine);
    ASSERT_NE(engine, nullptr);
    FEngine& engineImpl = *downcast(engine.get());

    filamat::MaterialBuilder::init();
    auto const package = filamat::MaterialBuilder()
            .shading(Shading::UNLIT)
            .blending(BlendingMode::TRANSPARENT)
            .material("void material(inout MaterialInputs material) { prepareMaterial(material); }")
            .build(engineImpl.getJobSystem());
    filamat::MaterialBuilder::shutdown();
    ASSERT_TRUE(package.isValid());
    Material* const transparentMaterial = Material::Builder()
            .package(package.getData(), package.getSize())
            .build(*engine);
    ASSERT_NE(transparentMaterial, nullptr);
    auto* const transparent = downcast(transparentMaterial->createInstance());
    transparent->setTransparencyMode(TransparencyMode::TWO_PASSES_TWO_SIDES);
    transparent->setDepthWrite(true);

    Material const* const opaqueMaterial = engine->getDefaultMaterial();
    auto* opaque = downcast(opaqueMaterial->createInstance());
    // The opaque command must leave a 1 in the bit shared with the blended pass index.
    if ((opaque->getSortingKey() & 1u) == 0) {
        engine->destroy(opaque);
        opaque = downcast(opaqueMaterial->createInstance());
    }
    ASSERT_EQ(opaque->getSortingKey() & 1u, 1u);

    std::array<FRenderPrimitive, 2> primitives;
    primitives[0].setMaterialInstance(opaque);
    primitives[1].setMaterialInstance(transparent);

    FScene::RenderableSoa renderables;
    renderables.resize(2); // One renderable and one slot for the summed primitive count.
    renderables.elementAt<FScene::PRIMITIVES>(0) = { primitives.data(), primitives.size() };
    renderables.elementAt<FScene::VISIBLE_MASK>(0) = 1;
    alignas(RenderPass::Command) std::byte storage[8 * sizeof(RenderPass::Command)];
    RenderPass::Arena arena("RenderPassTest", { storage, storage + sizeof(storage) });
    auto const pass = RenderPassBuilder(arena)
            .commandTypeFlags(RenderPass::CommandTypeFlags::COLOR)
            .geometry(renderables, { 0, 1 })
            .camera({ 0, 0, 1 }, { 0, 0, -1 })
            .build(engineImpl, engineImpl.getDriverApi());
    ASSERT_EQ(pass.end() - pass.begin(), 3);

    RenderPass::Command const* back = nullptr;
    RenderPass::Command const* front = nullptr;
    for (auto const& command : pass) {
        if (command.info.mi != transparent) {
            continue;
        }
        if (command.info.rasterState.culling == backend::CullingMode::FRONT) {
            back = &command;
        } else if (command.info.rasterState.culling == backend::CullingMode::BACK) {
            front = &command;
        }
    }
    ASSERT_NE(back, nullptr);
    ASSERT_NE(front, nullptr);
    // Equal keys can happen to sort correctly, but don't guarantee back before front.
    EXPECT_LT(back->key, front->key);

    engine->destroy(opaque);
    engine->destroy(transparent);
    engine->destroy(transparentMaterial);
}

