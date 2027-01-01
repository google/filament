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

#include <filament/Camera.h>
#include <filament/Engine.h>
#include <filament/Renderer.h>
#include <filament/RenderTarget.h>
#include <filament/Scene.h>
#include <filament/Skybox.h>
#include <filament/Texture.h>
#include <filament/View.h>
#include <filament/Viewport.h>

#include <backend/CallbackHandler.h>
#include <backend/PixelBufferDescriptor.h>

#include <utils/EntityManager.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <future>
#include <vector>

using namespace filament;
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

TEST(StandaloneReadPixelsTest, StandaloneReadPixelsCompletesWithoutNextFrame) {
    struct ImmediateHandler final : public CallbackHandler {
        void post(void* user, Callback cb) override { cb(user); }
    };

    Engine* engine = Engine::create(Engine::Backend::VULKAN);
    if (!engine) {
        GTEST_SKIP() << "Vulkan backend unavailable";
    }

    constexpr uint32_t kSize = 16;
    Renderer* renderer = engine->createRenderer();
    Scene* scene = engine->createScene();
    utils::Entity cameraEntity = utils::EntityManager::get().create();
    Camera* camera = engine->createCamera(cameraEntity);
    Skybox* skybox = Skybox::Builder().color({ 1.0f, 0.0f, 0.0f, 1.0f }).build(*engine);
    scene->setSkybox(skybox);

    Texture* color = Texture::Builder()
            .width(kSize)
            .height(kSize)
            .levels(1)
            .format(Texture::InternalFormat::RGBA8)
            .usage(Texture::Usage::COLOR_ATTACHMENT | Texture::Usage::BLIT_SRC)
            .build(*engine);
    RenderTarget* rt = RenderTarget::Builder()
            .texture(RenderTarget::AttachmentPoint::COLOR, color)
            .build(*engine);

    View* view = engine->createView();
    view->setViewport({ 0, 0, kSize, kSize });
    view->setScene(scene);
    view->setCamera(camera);
    view->setRenderTarget(rt);
    view->setPostProcessingEnabled(false);
    view->setDithering(View::Dithering::NONE);

    renderer->renderStandaloneView(view);

    ImmediateHandler handler;
    std::vector<uint8_t> pixels(size_t(kSize) * kSize * 4, 0);
    std::promise<void> done;
    auto future = done.get_future();
    renderer->readPixels(rt, 0, 0, kSize, kSize,
            PixelBufferDescriptor(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                    PixelDataType::UBYTE, &handler,
                    [](void*, size_t, void* user) {
                        static_cast<std::promise<void>*>(user)->set_value();
                    },
                    &done));

    // Only flush the command stream (no flushAndWait() and no beginFrame()/endFrame()).
    engine->flush();
    auto const waitResult = future.wait_for(std::chrono::seconds(30));

    // Ensure any pending callback drains before destroying `handler` and `engine`.
    engine->flushAndWait();

    EXPECT_EQ(waitResult, std::future_status::ready);
    if (waitResult == std::future_status::ready) {
        EXPECT_EQ(pixels[0], 0xff);
        EXPECT_EQ(pixels[1], 0x00);
        EXPECT_EQ(pixels[2], 0x00);
        EXPECT_EQ(pixels[3], 0xff);
    }

    engine->destroy(view);
    engine->destroy(rt);
    engine->destroy(color);
    engine->destroy(skybox);
    engine->destroyCameraComponent(cameraEntity);
    utils::EntityManager::get().destroy(cameraEntity);
    engine->destroy(scene);
    engine->destroy(renderer);
    Engine::destroy(&engine);
}
