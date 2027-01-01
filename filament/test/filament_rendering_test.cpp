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

#include <filament/Engine.h>
#include <filament/Renderer.h>
#include <filament/Scene.h>
#include <filament/Skybox.h>
#include <filament/View.h>
#include <filament/Viewport.h>

#include <backend/PixelBufferDescriptor.h>

#include <utils/EntityManager.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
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

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
// Included after gtest because BlueVK pulls in <X11/Xlib.h> on Linux, whose None/Bool macros
// collide with gtest headers.
#include <bluevk/BlueVK.h>

namespace {

class VulkanBeginRenderPassRecorder {
public:
    VulkanBeginRenderPassRecorder()
            : mOrigBeginRenderPass(bluevk::vkCmdBeginRenderPass) {
        sActive = this;
        bluevk::vkCmdBeginRenderPass = &onBeginRenderPass;
    }

    ~VulkanBeginRenderPassRecorder() {
        bluevk::vkCmdBeginRenderPass = mOrigBeginRenderPass;
        sActive = nullptr;
    }

    VulkanBeginRenderPassRecorder(VulkanBeginRenderPassRecorder const&) = delete;
    VulkanBeginRenderPassRecorder& operator=(VulkanBeginRenderPassRecorder const&) = delete;

    std::vector<VkRect2D> renderAreas() const {
        std::lock_guard<std::mutex> const lock(mMutex);
        return mRenderAreas;
    }

private:
    static VKAPI_ATTR void VKAPI_CALL onBeginRenderPass(VkCommandBuffer commandBuffer,
            VkRenderPassBeginInfo const* pRenderPassBegin, VkSubpassContents contents) {
        auto* self = sActive;
        {
            std::lock_guard<std::mutex> const lock(self->mMutex);
            self->mRenderAreas.push_back(pRenderPassBegin->renderArea);
        }
        self->mOrigBeginRenderPass(commandBuffer, pRenderPassBegin, contents);
    }

    PFN_vkCmdBeginRenderPass mOrigBeginRenderPass;
    mutable std::mutex mMutex;
    std::vector<VkRect2D> mRenderAreas;
    static inline VulkanBeginRenderPassRecorder* sActive = nullptr;
};

} // anonymous namespace

TEST(VulkanRenderingTest, SecondViewSubViewportNarrowsRenderAreaOnSwapChain) {
    constexpr uint32_t kWidth = 256;
    constexpr uint32_t kHeight = 256;

    Engine* engine = Engine::create(Engine::Backend::VULKAN);
    if (!engine) {
        GTEST_SKIP() << "Vulkan isn't available";
    }

    SwapChain* swapChain = engine->createSwapChain(kWidth, kHeight);
    Renderer* renderer = engine->createRenderer();
    renderer->setClearOptions({
        .clearColor = { 1.0f, 0.0f, 0.0f, 1.0f },
        .clear = true,
        .discard = true,
    });

    utils::Entity const cameraEntity = utils::EntityManager::get().create();
    Camera* camera = engine->createCamera(cameraEntity);

    Scene* scene1 = engine->createScene();
    Skybox* skybox1 = Skybox::Builder().color({ 1.0f, 0.0f, 0.0f, 1.0f }).build(*engine);
    scene1->setSkybox(skybox1);

    Scene* scene2 = engine->createScene();
    Skybox* skybox2 = Skybox::Builder().color({ 0.0f, 1.0f, 0.0f, 1.0f }).build(*engine);
    scene2->setSkybox(skybox2);

    View* view1 = engine->createView();
    view1->setViewport({ 0, 0, kWidth, kHeight });
    view1->setScene(scene1);
    view1->setCamera(camera);
    view1->setPostProcessingEnabled(false);
    view1->setDithering(View::Dithering::NONE);

    View* view2 = engine->createView();
    view2->setViewport({ 16, 32, 64, 48 });
    view2->setScene(scene2);
    view2->setCamera(camera);
    view2->setPostProcessingEnabled(false);
    view2->setDithering(View::Dithering::NONE);

    // Wait for engine setup and BlueVK initialization so the render thread is idle while we
    // install and remove the hook.
    engine->flushAndWait();

    std::vector<uint8_t> pixels(kWidth * kHeight * 4, 0);
    bool readDone = false;
    std::vector<VkRect2D> recordedAreas;
    {
        VulkanBeginRenderPassRecorder recorder;
        PixelBufferDescriptor pbd(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) {
                    *static_cast<bool*>(user) = true;
                },
                &readDone);

        ASSERT_TRUE(renderer->beginFrame(swapChain));
        renderer->render(view1);
        renderer->render(view2);
        renderer->readPixels(0, 0, kWidth, kHeight, std::move(pbd));
        renderer->endFrame();
        engine->flushAndWait();
        recordedAreas = recorder.renderAreas();
    }

    ASSERT_EQ(recordedAreas.size(), 2u);
    EXPECT_EQ(recordedAreas[0].offset.x, 0);
    EXPECT_EQ(recordedAreas[0].offset.y, 0);
    EXPECT_EQ(recordedAreas[0].extent.width, kWidth);
    EXPECT_EQ(recordedAreas[0].extent.height, kHeight);

    // Second view viewport {16, 32, 64, 48} flips in platform Y to 256 - 32 - 48 = 176.
    EXPECT_EQ(recordedAreas[1].offset.x, 16);
    EXPECT_EQ(recordedAreas[1].offset.y, 176);
    EXPECT_EQ(recordedAreas[1].extent.width, 64u);
    EXPECT_EQ(recordedAreas[1].extent.height, 48u);

    ASSERT_TRUE(readDone);
    // Corner pixel (0, 0) outside view2 remains red from view1.
    EXPECT_EQ(pixels[0], 255);
    EXPECT_EQ(pixels[1], 0);
    EXPECT_EQ(pixels[2], 0);
    // Center of view2 in top-left image space: (48, 200) is green from view2.
    size_t const innerOffset = (200u * kWidth + 48u) * 4u;
    EXPECT_EQ(pixels[innerOffset + 0], 0);
    EXPECT_EQ(pixels[innerOffset + 1], 255);
    EXPECT_EQ(pixels[innerOffset + 2], 0);

    engine->destroyCameraComponent(cameraEntity);
    utils::EntityManager::get().destroy(cameraEntity);
    engine->destroy(scene1);
    engine->destroy(scene2);
    engine->destroy(skybox1);
    engine->destroy(skybox2);
    engine->destroy(view1);
    engine->destroy(view2);
    engine->destroy(renderer);
    engine->destroy(swapChain);
    Engine::destroy(&engine);
}
#endif
