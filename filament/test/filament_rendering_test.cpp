/*
 * Copyright (C) 2019 The Android Open Source Project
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

#include "details/Engine.h"

#include <filament/Camera.h>
#include <filament/Engine.h>
#include <filament/IndexBuffer.h>
#include <filament/LightManager.h>
#include <filament/Material.h>
#include <filament/MaterialEnums.h>
#include <filament/MaterialInstance.h>
#include <filament/Options.h>
#include <filament/RenderableManager.h>
#include <filament/Renderer.h>
#include <filament/Scene.h>
#include <filament/Skybox.h>
#include <filament/VertexBuffer.h>
#include <filament/View.h>
#include <filament/Viewport.h>

#include <filamat/MaterialBuilder.h>
#include <filamat/Package.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>

#include <utils/Entity.h>
#include <utils/EntityManager.h>

#include <math/mat3.h>
#include <math/norm.h>
#include <math/vec3.h>
#include <math/vec4.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <vector>

using namespace filament;
using namespace filament::math;
using namespace backend;

class RenderingTest : public testing::Test {
protected:
    Engine* mEngine = nullptr;
    SwapChain* mSurface = nullptr;
    Renderer* mRenderer = nullptr;
    View* mView = nullptr;
    Skybox* mSkybox = nullptr;
    Scene* mScene = nullptr;
    Camera* mCamera = nullptr;
    utils::Entity mCameraEntity;

    using closure_t = std::function<void(uint8_t const* rgba, uint32_t width, uint32_t height)>;

    void SetUp() override {
        mEngine = Engine::create();
        mSurface = mEngine->createSwapChain(16, 16);
        mRenderer = mEngine->createRenderer();

        mScene = mEngine->createScene();

        mCameraEntity = utils::EntityManager::get().create();
        mCamera = mEngine->createCamera(mCameraEntity);

        mView = mEngine->createView();
        mView->setViewport({0, 0, 16, 16});
        mView->setScene(mScene);
        mView->setCamera(mCamera);
        mView->setPostProcessingEnabled(false);

        mSkybox = Skybox::Builder().build(*mEngine);
        mScene->setSkybox(mSkybox);
    }

    void TearDown() override {
        mEngine->destroyCameraComponent(mCameraEntity);
        utils::EntityManager::get().destroy(mCameraEntity);

        mEngine->destroy(mScene);
        mEngine->destroy(mView);
        mEngine->destroy(mSkybox);
        mEngine->destroy(mRenderer);
        mEngine->destroy(mSurface);
        Engine::destroy(&mEngine);
    }

    void runTest(closure_t closure) {
        auto* user = new closure_t(std::move(closure));

        size_t size = 16 * 16 * 4;
        void* buffer = malloc(size);
        memset(buffer, 0, size);
        PixelBufferDescriptor pd(buffer, size,
                PixelDataFormat::RGBA, PixelDataType::UBYTE,
                callback, user);

        Renderer* pRenderer = mRenderer;
        pRenderer->beginFrame(mSurface);
        pRenderer->render(mView);
        pRenderer->readPixels(0, 0, 16, 16, std::move(pd));
        pRenderer->endFrame();

        // Note: this is where the runTest() callback will be called.
        mEngine->flushAndWait();
    }

private:
    static void callback(void* buffer, size_t size, void* user) {
        closure_t* closure = (closure_t *)user;
        uint8_t const* rgba = (uint8_t const*)buffer;
        (*closure)(rgba, 16, 16);
        delete closure;
        ::free(buffer);
    }
};

TEST_F(RenderingTest, ClearRed) {
    mSkybox->setColor({ 1.0f, 0.0f, 0.0f, 1.0f });
    mView->setDithering(View::Dithering::NONE);
    bool callbackCalled = false;
    runTest([this, &callbackCalled](uint8_t const* rgba, uint32_t width, uint32_t height) {
        EXPECT_EQ(rgba[0], 0xff);
        EXPECT_EQ(rgba[1], 0);
        EXPECT_EQ(rgba[2], 0);
        EXPECT_EQ(rgba[3], 0xff);
        callbackCalled = true;
    });
    EXPECT_TRUE(callbackCalled);
}

TEST_F(RenderingTest, ClearGreen) {
    mSkybox->setColor({ 0.0f, 1.0f, 0.0f, 1.0f });
    mView->setDithering(View::Dithering::NONE);
    bool callbackCalled = false;
    runTest([this, &callbackCalled](uint8_t const* rgba, uint32_t width, uint32_t height) {
        EXPECT_EQ(rgba[0], 0);
        EXPECT_EQ(rgba[1], 0xff);
        EXPECT_EQ(rgba[2], 0);
        EXPECT_EQ(rgba[3], 0xff);
        callbackCalled = true;
    });
    EXPECT_TRUE(callbackCalled);
}

TEST_F(RenderingTest, VisibleRenderableCount) {
    EXPECT_EQ(mView->getVisibleRenderableCount(), -1);

    View* viewB = mEngine->createView();
    viewB->setViewport({0, 0, 16, 16});
    viewB->setScene(mScene);
    viewB->setCamera(mCamera);
    viewB->setPostProcessingEnabled(false);

    EXPECT_EQ(viewB->getVisibleRenderableCount(), -1);

    bool callbackCalled = false;
    runTest([this, viewB, &callbackCalled](uint8_t const*, uint32_t, uint32_t) {
        EXPECT_EQ(mView->getVisibleRenderableCount(), 1);
        EXPECT_EQ(viewB->getVisibleRenderableCount(), -1);
        callbackCalled = true;
    });
    EXPECT_TRUE(callbackCalled);

    mView->setScene(nullptr);
    EXPECT_EQ(mView->getVisibleRenderableCount(), -1);

    mEngine->destroy(viewB);
}

namespace {

Engine::Backend getRenderingTestBackend() noexcept {
    if (char const* const name = std::getenv("FILAMENT_TEST_BACKEND")) {
        if (!std::strcmp(name, "opengl")) return Engine::Backend::OPENGL;
        if (!std::strcmp(name, "vulkan")) return Engine::Backend::VULKAN;
        if (!std::strcmp(name, "metal")) return Engine::Backend::METAL;
        if (!std::strcmp(name, "webgpu")) return Engine::Backend::WEBGPU;
    }
    return Engine::Backend::DEFAULT;
}

class ShadowMultiplierRenderingTest : public testing::Test {
protected:
    static constexpr uint32_t kSize = 64;
    static constexpr uint32_t kProbeY = kSize / 2;

    static void TearDownTestSuite() {
        sShadowPlanePackage = {};
        sOccluderPackage = {};
    }

    void SetUp() override {
        mEngine = Engine::Builder().backend(getRenderingTestBackend()).build();
        if (!mEngine) {
            GTEST_SKIP() << "Requested backend is not available";
        }
        ensurePackagesBuilt();
        ASSERT_TRUE(sShadowPlanePackage.isValid());
        ASSERT_TRUE(sOccluderPackage.isValid());

        mSwapChain = mEngine->createSwapChain(kSize, kSize);
        mRenderer = mEngine->createRenderer();
        mScene = mEngine->createScene();

        mCameraEntity = utils::EntityManager::get().create();
        mCamera = mEngine->createCamera(mCameraEntity);
        mCamera->setProjection(45.0, 1.0, 0.1, 30.0, Camera::Fov::VERTICAL);
        mCamera->lookAt({ 0.0, 10.0, 0.0 }, { 0.0, 0.0, 0.0 }, { 0.0, 0.0, -1.0 });

        mView = mEngine->createView();
        mView->setViewport({ 0, 0, kSize, kSize });
        mView->setScene(mScene);
        mView->setCamera(mCamera);
        mView->setPostProcessingEnabled(false);
        mView->setAntiAliasing(View::AntiAliasing::NONE);
        mView->setDithering(View::Dithering::NONE);
        mView->setShadowingEnabled(true);

        // White background distinguishes transparent plane pixels from darkened shadow pixels.
        mSkybox = Skybox::Builder().color({ 1.0f, 1.0f, 1.0f, 1.0f }).build(*mEngine);
        mScene->setSkybox(mSkybox);

        mShadowPlaneMaterial = createMaterial(sShadowPlanePackage);
        mOccluderMaterial = createMaterial(sOccluderPackage);
        ASSERT_NE(mShadowPlaneMaterial, nullptr);
        ASSERT_NE(mOccluderMaterial, nullptr);

        // Ground plane at y = 0 spanning [-10, 10] in X and Z, normal +Y.
        addQuad(-10.0f, 10.0f, -10.0f, 10.0f, 0.0f, mShadowPlaneMaterial->getDefaultInstance(),
                /* castShadows= */ false, /* receiveShadows= */ true);

        // Primary occluder at y = 2.5, x in [-1.05, -0.45]: projects to x in [-1.40, -0.60] from
        // the camera, and casts a shadow onto x in [-0.10, +1.10] (px = 35) from (-2, 5, 0).
        addQuad(-1.05f, -0.45f, -1.0f, 1.0f, 2.5f, mOccluderMaterial->getDefaultInstance(),
                /* castShadows= */ true, /* receiveShadows= */ false);
    }

    void TearDown() override {
        if (!mEngine) {
            return;
        }
        auto& em = utils::EntityManager::get();
        for (utils::Entity const e : mEntities) {
            mEngine->destroy(e);
            em.destroy(e);
        }
        for (VertexBuffer* const vb : mVertexBuffers) {
            mEngine->destroy(vb);
        }
        for (IndexBuffer* const ib : mIndexBuffers) {
            mEngine->destroy(ib);
        }
        for (Material* const material : mMaterials) {
            mEngine->destroy(material);
        }
        mEngine->destroyCameraComponent(mCameraEntity);
        em.destroy(mCameraEntity);
        mEngine->destroy(mScene);
        mEngine->destroy(mView);
        mEngine->destroy(mSkybox);
        mEngine->destroy(mRenderer);
        mEngine->destroy(mSwapChain);
        Engine::destroy(&mEngine);
    }

    void ensurePackagesBuilt() {
        if (sShadowPlanePackage.getData() != nullptr) {
            return;
        }
        using filamat::MaterialBuilder;
        MaterialBuilder::init();
        auto buildPkg = [this](char const* name, bool shadowMultiplier, BlendingMode blending,
                bool doubleSided, char const* code) {
            bool const mobile = downcast(mEngine)->getShaderModel() == ShaderModel::MOBILE;
            return MaterialBuilder()
                    .name(name)
                    .targetApi(filamat::targetApiFromBackend(mEngine->getBackend()))
                    .platform(mobile ? MaterialBuilder::Platform::MOBILE
                                     : MaterialBuilder::Platform::DESKTOP)
                    .optimization(MaterialBuilder::Optimization::NONE)
                    .shading(Shading::UNLIT)
                    .shadowMultiplier(shadowMultiplier)
                    .blending(blending)
                    .doubleSided(doubleSided)
                    .material(code)
                    .build(mEngine->getJobSystem());
        };
        sShadowPlanePackage = buildPkg("ShadowMultiplierPlane", true, BlendingMode::TRANSPARENT,
                false, R"(
            void material(inout MaterialInputs material) {
                prepareMaterial(material);
                material.baseColor = vec4(0.0, 0.0, 0.0, 0.8);
            }
        )");
        sOccluderPackage = buildPkg("ShadowMultiplierOccluder", false, BlendingMode::OPAQUE, true,
                R"(
            void material(inout MaterialInputs material) {
                prepareMaterial(material);
                material.baseColor = vec4(0.0, 0.0, 1.0, 1.0);
            }
        )");
        MaterialBuilder::shutdown();
    }

    Material* createMaterial(filamat::Package const& pkg) {
        Material* const m =
                Material::Builder().package(pkg.getData(), pkg.getSize()).build(*mEngine);
        if (m) {
            mMaterials.push_back(m);
        }
        return m;
    }

    void addQuad(float x0, float x1, float z0, float z1, float y,
            MaterialInstance const* mi, bool castShadows, bool receiveShadows) {
        auto* const positions = new float3[4]{
            { x0, y, z1 }, { x1, y, z1 }, { x1, y, z0 }, { x0, y, z0 },
        };
        short4 const tbn = packSnorm16(mat3f::packTangentFrame(mat3f{
                float3{ 1.0f, 0.0f, 0.0f },
                float3{ 0.0f, 0.0f, -1.0f },
                float3{ 0.0f, 1.0f, 0.0f },
        }).xyzw);
        auto* const tangents = new short4[4]{ tbn, tbn, tbn, tbn };
        auto* const indices = new uint16_t[6]{ 0, 1, 2, 2, 3, 0 };

        VertexBuffer* const vb = VertexBuffer::Builder()
                .vertexCount(4).bufferCount(2)
                .attribute(VertexAttribute::POSITION, 0, VertexBuffer::AttributeType::FLOAT3)
                .attribute(VertexAttribute::TANGENTS, 1, VertexBuffer::AttributeType::SHORT4)
                .normalized(VertexAttribute::TANGENTS)
                .build(*mEngine);
        vb->setBufferAt(*mEngine, 0, VertexBuffer::BufferDescriptor(positions, 4 * sizeof(float3),
                [](void* b, size_t, void*) { delete[] static_cast<float3*>(b); }));
        vb->setBufferAt(*mEngine, 1, VertexBuffer::BufferDescriptor(tangents, 4 * sizeof(short4),
                [](void* b, size_t, void*) { delete[] static_cast<short4*>(b); }));
        mVertexBuffers.push_back(vb);

        IndexBuffer* const ib = IndexBuffer::Builder()
                .indexCount(6).bufferType(IndexBuffer::IndexType::USHORT).build(*mEngine);
        ib->setBuffer(*mEngine, IndexBuffer::BufferDescriptor(indices, 6 * sizeof(uint16_t),
                [](void* b, size_t, void*) { delete[] static_cast<uint16_t*>(b); }));
        mIndexBuffers.push_back(ib);

        utils::Entity const entity = createEntity();
        RenderableManager::Builder(1)
                .boundingBox({ { 0.5f * (x0 + x1), y, 0.5f * (z0 + z1) },
                               { 0.5f * (x1 - x0), 0.05f, 0.5f * (z1 - z0) } })
                .geometry(0, RenderableManager::PrimitiveType::TRIANGLES, vb, ib, 0, 6)
                .material(0, mi)
                .culling(false)
                .castShadows(castShadows)
                .receiveShadows(receiveShadows)
                .build(*mEngine, entity);
        mScene->addEntity(entity);
    }

    void addSpotLight(bool castShadows = true, unsigned int channel = 0) {
        utils::Entity const spot = createEntity();
        LightManager::Builder(LightManager::Type::SPOT)
                .position({ -2.0f, 5.0f, 0.0f })
                .direction(normalize(float3{ 2.0f, -5.0f, 0.0f }))
                .falloff(20.0f)
                .spotLightCone(0.28f, 0.35f)
                .intensity(100000.0f)
                .lightChannel(0, channel == 0)
                .lightChannel(channel, true)
                .castShadows(castShadows)
                .build(*mEngine, spot);
        mScene->addEntity(spot);
    }

    void verifySpotShadowType(ShadowType shadowType) {
        mView->setShadowType(shadowType);
        // Secondary occluder aligned with px = 59 (x = +3.56, outside outer cone), ensuring
        // cone attenuation prevents shadows from bleeding outside the cone.
        addQuad(0.68f, 0.88f, -1.0f, 1.0f, 2.5f, mOccluderMaterial->getDefaultInstance(),
                /* castShadows= */ true, /* receiveShadows= */ false);
        addSpotLight();

        std::vector<uint8_t> const rgba = renderAndReadPixels();
        expectShadowed(rgba, 35);     // x = +0.453: occluded, inside inner cone
        expectTransparent(rgba, 45);  // x = +1.747: unoccluded, inside inner cone
        expectTransparent(rgba, 59);  // x = +3.560: occluded ray, outside outer cone
    }

    utils::Entity createEntity() {
        utils::Entity const e = utils::EntityManager::get().create();
        mEntities.push_back(e);
        return e;
    }

    std::vector<uint8_t> renderAndReadPixels() {
        std::vector<uint8_t> result(kSize * kSize * 4, 0);
        struct ReadbackState {
            std::vector<uint8_t>* out;
            bool called = false;
        } state{ &result, false };

        size_t const size = result.size();
        void* const buffer = std::malloc(size);
        std::memset(buffer, 0, size);
        PixelBufferDescriptor pd(buffer, size, PixelDataFormat::RGBA, PixelDataType::UBYTE,
                [](void* buf, size_t sz, void* user) {
                    auto* const s = static_cast<ReadbackState*>(user);
                    std::memcpy(s->out->data(), buf, sz);
                    s->called = true;
                    std::free(buf);
                }, &state);

        EXPECT_TRUE(mRenderer->beginFrame(mSwapChain));
        mRenderer->render(mView);
        mRenderer->readPixels(0, 0, kSize, kSize, std::move(pd));
        mRenderer->endFrame();
        mEngine->flushAndWait();
        EXPECT_TRUE(state.called);
        return result;
    }

    // All probes sit on the horizontal centerline z = 0 (y = kProbeY), invariant to Y flip.
    static void expectShadowed(std::vector<uint8_t> const& rgba, uint32_t x) {
        size_t const idx = (size_t(kProbeY) * kSize + x) * 4;
        EXPECT_LT(rgba[idx + 0], 140) << "px=" << x;
        EXPECT_LT(rgba[idx + 1], 140) << "px=" << x;
        EXPECT_LT(rgba[idx + 2], 140) << "px=" << x;
    }

    static void expectTransparent(std::vector<uint8_t> const& rgba, uint32_t x) {
        size_t const idx = (size_t(kProbeY) * kSize + x) * 4;
        EXPECT_GE(rgba[idx + 0], 250) << "px=" << x;
        EXPECT_GE(rgba[idx + 1], 250) << "px=" << x;
        EXPECT_GE(rgba[idx + 2], 250) << "px=" << x;
    }

    static filamat::Package sShadowPlanePackage;
    static filamat::Package sOccluderPackage;

    Engine* mEngine = nullptr;
    SwapChain* mSwapChain = nullptr;
    Renderer* mRenderer = nullptr;
    Scene* mScene = nullptr;
    View* mView = nullptr;
    Skybox* mSkybox = nullptr;
    Camera* mCamera = nullptr;
    utils::Entity mCameraEntity;
    Material* mShadowPlaneMaterial = nullptr;
    Material* mOccluderMaterial = nullptr;
    std::vector<utils::Entity> mEntities;
    std::vector<VertexBuffer*> mVertexBuffers;
    std::vector<IndexBuffer*> mIndexBuffers;
    std::vector<Material*> mMaterials;
};

filamat::Package ShadowMultiplierRenderingTest::sShadowPlanePackage;
filamat::Package ShadowMultiplierRenderingTest::sOccluderPackage;

} // anonymous namespace

TEST_F(ShadowMultiplierRenderingTest, SpotLightCastsShadowOnUnlitPlane) {
    verifySpotShadowType(ShadowType::PCF);
}

TEST_F(ShadowMultiplierRenderingTest, SpotLightVsmCastsShadowOnUnlitPlane) {
    verifySpotShadowType(ShadowType::VSM);
}

TEST_F(ShadowMultiplierRenderingTest, SpotLightPcssCastsShadowOnUnlitPlane) {
    verifySpotShadowType(ShadowType::PCSS);
}

TEST_F(ShadowMultiplierRenderingTest, PointLightCastsShadowOnUnlitPlane) {
    utils::Entity const point = createEntity();
    LightManager::Builder(LightManager::Type::POINT)
            .position({ -2.0f, 5.0f, 0.0f })
            .falloff(20.0f)
            .intensity(100000.0f)
            .castShadows(true)
            .build(*mEngine, point);
    mScene->addEntity(point);

    std::vector<uint8_t> const rgba = renderAndReadPixels();
    expectShadowed(rgba, 35);
    expectTransparent(rgba, 45);
}

TEST_F(ShadowMultiplierRenderingTest, DirectionalLightCastsShadowOnUnlitPlane) {
    utils::Entity const sun = createEntity();
    LightManager::Builder(LightManager::Type::DIRECTIONAL)
            .direction(normalize(float3{ 2.5f, -5.0f, 0.0f }))
            .intensity(100000.0f)
            .castShadows(true)
            .build(*mEngine, sun);
    mScene->addEntity(sun);

    std::vector<uint8_t> const rgba = renderAndReadPixels();
    expectShadowed(rgba, 35);
    expectTransparent(rgba, 45);
}

TEST_F(ShadowMultiplierRenderingTest, SpotLightWithoutShadowsRemainsTransparent) {
    addSpotLight(/* castShadows= */ false, /* channel= */ 0);
    // Shadow-casting spot light on light channel 1 (plane is on channel 0).
    addSpotLight(/* castShadows= */ true, /* channel= */ 1);

    expectTransparent(renderAndReadPixels(), 35);
}

TEST_F(ShadowMultiplierRenderingTest, DirectionalAndSpotLightsCombineShadowsOnUnlitPlane) {
    // Directional light shifts occluder [-1.05, -0.45] to [-2.30, -1.70] (px = 16).
    utils::Entity const sun = createEntity();
    LightManager::Builder(LightManager::Type::DIRECTIONAL)
            .direction(normalize(float3{ -2.5f, -5.0f, 0.0f }))
            .intensity(100000.0f)
            .castShadows(true)
            .build(*mEngine, sun);
    mScene->addEntity(sun);

    // Spot light shifts the same occluder onto [-0.10, +1.10] (px = 35).
    addSpotLight();

    std::vector<uint8_t> const rgba = renderAndReadPixels();
    expectShadowed(rgba, 16);
    expectShadowed(rgba, 35);
    expectTransparent(rgba, 45);
}
