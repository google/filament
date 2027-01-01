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

/*
 * Tests that color grading renders the same thing on Vulkan whether it's a subpass of the color
 * pass, or a pass of its own.
 *
 * Like RenderingTest, these tests render with the platform's default backend, so they need a GPU or
 * a software rasterizer (see test/filament-unit-test/README.md). They are skipped if the default
 * backend isn't Vulkan.
 */

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)

#include "details/Engine.h"

#include <filament/Camera.h>
#include <filament/DebugRegistry.h>
#include <filament/Engine.h>
#include <filament/IndexBuffer.h>
#include <filament/Material.h>
#include <filament/MaterialEnums.h>
#include <filament/Options.h>
#include <filament/RenderableManager.h>
#include <filament/Renderer.h>
#include <filament/Scene.h>
#include <filament/SwapChain.h>
#include <filament/VertexBuffer.h>
#include <filament/View.h>
#include <filament/Viewport.h>

#include <filamat/MaterialBuilder.h>
#include <filamat/Package.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>

#include <bluevk/BlueVK.h>
// Xlib.h defines these as macros, but gtest uses them as identifiers.
#undef Bool
#undef None

#include <utils/Entity.h>
#include <utils/EntityManager.h>

#include <math/vec2.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <set>
#include <tuple>
#include <vector>

using namespace filament;
using namespace filament::math;

namespace {

constexpr uint32_t kWidth = 96;
constexpr uint32_t kHeight = 64;

// The color buffer has a distinct HDR value at each pixel.
constexpr char const* kGradientMaterial = R"(
    void material(inout MaterialInputs material) {
        prepareMaterial(material);
        vec2 uv = getNormalizedViewportCoord().xy;
        material.baseColor = vec4(3.0 * uv.x, 2.0 * uv.y, 0.5 * (1.0 - uv.x), 1.0);
    }
)";

// Counts the calls to vkCmdNextSubpass(), for the lifetime of this object.
class NextSubpassCounter {
public:
    explicit NextSubpassCounter(Engine& engine) : mEngine(engine) {
        mEngine.flushAndWait(); // the backend thread is idle after this
        sCount = 0;
        sCmdNextSubpass = bluevk::vkCmdNextSubpass;
        bluevk::vkCmdNextSubpass = cmdNextSubpass;
    }

    ~NextSubpassCounter() {
        mEngine.flushAndWait();
        bluevk::vkCmdNextSubpass = sCmdNextSubpass;
    }

    NextSubpassCounter(NextSubpassCounter const&) = delete;
    NextSubpassCounter& operator=(NextSubpassCounter const&) = delete;

    size_t getCount() const { return sCount; }

private:
    static VKAPI_ATTR void VKAPI_CALL cmdNextSubpass(VkCommandBuffer commands,
            VkSubpassContents contents) {
        sCount++;
        sCmdNextSubpass(commands, contents);
    }
    static inline PFN_vkCmdNextSubpass sCmdNextSubpass = nullptr;
    static inline std::atomic<size_t> sCount{ 0 };
    Engine& mEngine;
};

} // anonymous namespace

class ColorGradingSubpassTest : public testing::Test {
protected:
    // Some effects need the history of previous frames.
    static constexpr size_t FRAME_COUNT = 3;

    void SetUp() override {
        mEngine = Engine::create();
        ASSERT_NE(mEngine, nullptr);
        if (mEngine->getBackend() != Engine::Backend::VULKAN) {
            Engine::destroy(&mEngine);
            GTEST_SKIP() << "The default backend isn't Vulkan";
        }
        mSwapChain = mEngine->createSwapChain(kWidth, kHeight, SwapChain::CONFIG_READABLE);
        mRenderer = mEngine->createRenderer();
        // the area around the Views is undefined otherwise
        mRenderer->setClearOptions({ .clearColor = { 0.0f, 0.0f, 0.0f, 1.0f }, .clear = true });
        mScene = mEngine->createScene();
        mCameraEntity = utils::EntityManager::get().create();
        mCamera = mEngine->createCamera(mCameraEntity);
        mCamera->setExposure(1.0f);
        createGradient();
        createView({ 0, 0, kWidth, kHeight });
    }

    void TearDown() override {
        if (!mEngine) {
            return;
        }
        for (View const* view : mViews) {
            mEngine->destroy(view);
        }
        mEngine->destroy(mScene);
        if (mRenderable) {
            mEngine->destroy(mRenderable);
            utils::EntityManager::get().destroy(mRenderable);
        }
        mEngine->destroy(mMaterial);
        mEngine->destroy(mVertexBuffer);
        mEngine->destroy(mIndexBuffer);
        mEngine->destroyCameraComponent(mCameraEntity);
        utils::EntityManager::get().destroy(mCameraEntity);
        mEngine->destroy(mRenderer);
        mEngine->destroy(mSwapChain);
        Engine::destroy(&mEngine);
    }

    View* createView(Viewport const& viewport) {
        View* const view = mEngine->createView();
        view->setViewport(viewport);
        view->setScene(mScene);
        view->setCamera(mCamera);
        view->setPostProcessingEnabled(true);
        view->setDithering(View::Dithering::NONE);
        view->setAntiAliasing(View::AntiAliasing::NONE);
        view->setShadowingEnabled(false);
        mViews.push_back(view);
        return view;
    }

    std::vector<uint8_t> render() {
        std::vector<uint8_t> pixels(kWidth * kHeight * 4);
        bool done = false;
        for (size_t i = 0; i < FRAME_COUNT; i++) {
            EXPECT_TRUE(mRenderer->beginFrame(mSwapChain));
            for (View const* view : mViews) {
                mRenderer->render(view);
            }
            if (i == FRAME_COUNT - 1) {
                mRenderer->readPixels(0, 0, kWidth, kHeight, backend::PixelBufferDescriptor(
                        pixels.data(), pixels.size(), backend::PixelDataFormat::RGBA,
                        backend::PixelDataType::UBYTE,
                        [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; },
                        &done));
            }
            mRenderer->endFrame();
            mEngine->flushAndWait();
        }
        EXPECT_TRUE(done);
        return pixels;
    }

    bool setDebugProperty(char const* name, bool const value) {
        return mEngine->getDebugRegistry().setProperty(name, value);
    }

    // Renders with subpasses disabled then enabled, and checks that the results are the same.
    // `isSubpassExpected` tells if color grading is supposed to be a subpass when they're enabled.
    void compare(bool const isSubpassExpected) {
        ASSERT_TRUE(setDebugProperty("d.renderer.disable_subpasses", true));
        std::vector<uint8_t> expected;
        {
            NextSubpassCounter const counter(*mEngine);
            expected = render();
            EXPECT_EQ(counter.getCount(), 0);
        }

        ASSERT_TRUE(setDebugProperty("d.renderer.disable_subpasses", false));
        std::vector<uint8_t> actual;
        {
            NextSubpassCounter const counter(*mEngine);
            actual = render();
            EXPECT_EQ(counter.getCount(), isSubpassExpected ? FRAME_COUNT * mViews.size() : 0);
        }

        // Make sure we're comparing gradients, and not images with just a few colors.
        std::set<std::tuple<uint8_t, uint8_t, uint8_t>> colors;
        for (size_t i = 0; i < expected.size(); i += 4) {
            colors.insert({ expected[i], expected[i + 1], expected[i + 2] });
        }
        EXPECT_GT(colors.size(), 500);

        size_t mismatches = 0;
        int maxDifference = 0;
        for (size_t i = 0; i < expected.size(); i++) {
            int const difference = std::abs(int(expected[i]) - int(actual[i]));
            maxDifference = std::max(maxDifference, difference);
            mismatches += difference > 1;
        }
        EXPECT_EQ(mismatches, 0) << "max difference = " << maxDifference;
    }

    View* getView() const { return mViews[0]; }

private:
    void createGradient() {
        using filamat::MaterialBuilder;
        MaterialBuilder::init();
        bool const mobile =
                downcast(mEngine)->getShaderModel() == backend::ShaderModel::MOBILE;
        MaterialBuilder builder;
        builder.name("ColorGradingSubpassTest")
                .targetApi(filamat::targetApiFromBackend(mEngine->getBackend()))
                .platform(mobile ? MaterialBuilder::Platform::MOBILE
                                 : MaterialBuilder::Platform::DESKTOP)
                .optimization(MaterialBuilder::Optimization::NONE)
                .shading(Shading::UNLIT)
                .vertexDomain(VertexDomain::DEVICE)
                .culling(MaterialBuilder::CullingMode::NONE)
                .material(kGradientMaterial);
        filamat::Package const package = builder.build(mEngine->getJobSystem());
        MaterialBuilder::shutdown();
        ASSERT_TRUE(package.isValid());
        mMaterial = Material::Builder()
                .package(package.getData(), package.getSize())
                .build(*mEngine);
        ASSERT_NE(mMaterial, nullptr);

        static constexpr float2 kVertices[3] = { { -1, -1 }, { 3, -1 }, { -1, 3 } };
        static constexpr uint16_t kIndices[3] = { 0, 1, 2 };
        mVertexBuffer = VertexBuffer::Builder()
                .vertexCount(3)
                .bufferCount(1)
                .attribute(VertexAttribute::POSITION, 0, VertexBuffer::AttributeType::FLOAT2)
                .build(*mEngine);
        mVertexBuffer->setBufferAt(*mEngine, 0, { kVertices, sizeof(kVertices) });
        mIndexBuffer = IndexBuffer::Builder()
                .indexCount(3)
                .bufferType(IndexBuffer::IndexType::USHORT)
                .build(*mEngine);
        mIndexBuffer->setBuffer(*mEngine, { kIndices, sizeof(kIndices) });

        mRenderable = utils::EntityManager::get().create();
        RenderableManager::Builder(1)
                .geometry(0, RenderableManager::PrimitiveType::TRIANGLES, mVertexBuffer,
                        mIndexBuffer)
                .material(0, mMaterial->getDefaultInstance())
                .culling(false)
                .castShadows(false)
                .receiveShadows(false)
                .build(*mEngine, mRenderable);
        mScene->addEntity(mRenderable);
    }

    Engine* mEngine = nullptr;
    SwapChain* mSwapChain = nullptr;
    Renderer* mRenderer = nullptr;
    Scene* mScene = nullptr;
    Camera* mCamera = nullptr;
    Material* mMaterial = nullptr;
    VertexBuffer* mVertexBuffer = nullptr;
    IndexBuffer* mIndexBuffer = nullptr;
    utils::Entity mRenderable;
    utils::Entity mCameraEntity;
    std::vector<View*> mViews;
};

TEST_F(ColorGradingSubpassTest, Default) {
    compare(true);
}

TEST_F(ColorGradingSubpassTest, Fxaa) {
    getView()->setAntiAliasing(View::AntiAliasing::FXAA);
    compare(true);
}

TEST_F(ColorGradingSubpassTest, Translucent) {
    getView()->setBlendMode(BlendMode::TRANSLUCENT);
    compare(true);
}

TEST_F(ColorGradingSubpassTest, Vignette) {
    getView()->setVignetteOptions({ .enabled = true });
    compare(true);
}

// The color buffer is kept after the color pass: it's the history of the next frame.
TEST_F(ColorGradingSubpassTest, ScreenSpaceReflections) {
    getView()->setScreenSpaceReflectionsOptions({ .enabled = true });
    compare(true);
}

// The Views share the same material instance, but they have distinct color buffers.
TEST_F(ColorGradingSubpassTest, SeveralViews) {
    getView()->setViewport({ 0, 0, 32, 64 });
    createView({ 32, 0, 64, 32 });
    createView({ 32, 32, 48, 32 })->setAntiAliasing(View::AntiAliasing::FXAA);
    compare(true);
}

// The color buffer is only padded to multiples of 16 if there is a pass after color grading.
TEST_F(ColorGradingSubpassTest, OddSize) {
    getView()->setViewport({ 0, 0, 79, 49 });
    getView()->setVignetteOptions({ .roundness = 1.0f, .enabled = true });
    compare(true);
}

// Color grading can't be a subpass if the color buffer is padded.
TEST_F(ColorGradingSubpassTest, OddSizeWithPadding) {
    getView()->setViewport({ 0, 0, 79, 49 });
    getView()->setVignetteOptions({ .roundness = 1.0f, .enabled = true });
    getView()->setAntiAliasing(View::AntiAliasing::FXAA);
    compare(false);
}

TEST_F(ColorGradingSubpassTest, OddSizeWithPaddingDisabled) {
    ASSERT_TRUE(setDebugProperty("d.renderer.disable_buffer_padding", true));
    getView()->setViewport({ 0, 0, 79, 49 });
    getView()->setVignetteOptions({ .roundness = 1.0f, .enabled = true });
    getView()->setAntiAliasing(View::AntiAliasing::FXAA);
    compare(true);
}

TEST_F(ColorGradingSubpassTest, GuardBand) {
    getView()->setGuardBandOptions({ .enabled = true });
    getView()->setVignetteOptions({ .roundness = 1.0f, .enabled = true });
    getView()->setAntiAliasing(View::AntiAliasing::FXAA);
    compare(false);
}

#endif // FILAMENT_DRIVER_SUPPORTS_VULKAN
