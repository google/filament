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

#include <gtest/gtest.h>

#include <filament/Camera.h>
#include <filament/ColorGrading.h>
#include <filament/Engine.h>
#include <filament/IndexBuffer.h>
#include <filament/Material.h>
#include <filament/RenderableManager.h>
#include <filament/Renderer.h>
#include <filament/Scene.h>
#include <filament/Skybox.h>
#include <filament/SwapChain.h>
#include <filament/ToneMapper.h>
#include <filament/VertexBuffer.h>
#include <filament/View.h>
#include <filament/Viewport.h>

#include <filamat/MaterialBuilder.h>
#include <filamat/Package.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include <backend/platforms/VulkanPlatform.h>
#include <bluevk/BlueVK.h>
#endif

#include <utils/EntityManager.h>

#include <math/vec3.h>
#include <math/vec4.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace filament;
using namespace backend;

class RenderingTest : public testing::Test {
protected:
    Engine* mEngine = nullptr;
    filament::SwapChain* mSurface = nullptr;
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
namespace {

class PreTransformMockVulkanPlatform : public VulkanPlatform {
public:
    struct MockSwapChain : public Platform::SwapChain {
        SwapChainBundle bundle;
        std::vector<std::pair<VkImage, VkDeviceMemory>> ownedImages;
        uint32_t nextIndex = 0;
    };

    VkExtent2D physicalExtent = { 64, 32 };
    VkSurfaceTransformFlagBitsKHR preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    bool pendingResize = false;
    VkImage lastPresentedImage = VK_NULL_HANDLE;
    VkExtent2D lastPresentedExtent = { 0, 0 };

    void setNextTransform(VkSurfaceTransformFlagBitsKHR transform, VkExtent2D physExt) {
        preTransform = transform;
        physicalExtent = physExt;
        pendingResize = true;
    }

    SwapChainPtr createSwapChain(void*, uint64_t, VkExtent2D) override {
        auto* sc = new MockSwapChain();
        populate(sc);
        return sc;
    }

    SwapChainBundle getSwapChainBundle(SwapChainPtr handle) override {
        return static_cast<MockSwapChain*>(handle)->bundle;
    }

    VkResult acquire(SwapChainPtr handle, ImageSyncData* outImageSyncData) override {
        auto* sc = static_cast<MockSwapChain*>(handle);
        outImageSyncData->imageIndex = sc->nextIndex;
        outImageSyncData->imageReadySemaphore = VK_NULL_HANDLE;
        sc->nextIndex = (sc->nextIndex + 1) % static_cast<uint32_t>(sc->bundle.colors.size());
        return VK_SUCCESS;
    }

    VkResult present(SwapChainPtr handle, uint32_t index, VkSemaphore) override {
        auto* sc = static_cast<MockSwapChain*>(handle);
        if (index < sc->bundle.colors.size()) {
            lastPresentedImage = sc->bundle.colors[index];
            lastPresentedExtent = sc->bundle.extent;
        }
        return VK_SUCCESS;
    }

    bool hasResized(SwapChainPtr) override {
        if (pendingResize) {
            pendingResize = false;
            return true;
        }
        return false;
    }

    bool isProtected(SwapChainPtr) override { return false; }

    VkResult recreate(SwapChainPtr handle) override {
        auto* sc = static_cast<MockSwapChain*>(handle);
        freeImages(sc);
        populate(sc);
        return VK_SUCCESS;
    }

    void destroy(SwapChainPtr handle) override {
        auto* sc = static_cast<MockSwapChain*>(handle);
        freeImages(sc);
        delete sc;
    }

    std::vector<uint8_t> readLastPresentedRawImage() const {
        VkDevice const device = getDevice();
        VkPhysicalDevice const phys = getPhysicalDevice();
        VkQueue const queue = getGraphicsQueue();
        uint32_t const width = lastPresentedExtent.width;
        uint32_t const height = lastPresentedExtent.height;
        size_t const byteSize = size_t(width) * height * 4;

        VkBuffer stagingBuffer = VK_NULL_HANDLE;
        VkBufferCreateInfo const bufInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = byteSize,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        };
        EXPECT_EQ(bluevk::vkCreateBuffer(device, &bufInfo, nullptr, &stagingBuffer), VK_SUCCESS);

        VkMemoryRequirements memReqs{};
        bluevk::vkGetBufferMemoryRequirements(device, stagingBuffer, &memReqs);
        VkPhysicalDeviceMemoryProperties memProps{};
        bluevk::vkGetPhysicalDeviceMemoryProperties(phys, &memProps);
        uint32_t memType = UINT32_MAX;
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((memReqs.memoryTypeBits & (1u << i)) != 0 &&
                    (memProps.memoryTypes[i].propertyFlags &
                            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                memType = i;
                break;
            }
        }
        EXPECT_NE(memType, UINT32_MAX);

        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        VkMemoryAllocateInfo const allocInfo{
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = memReqs.size,
            .memoryTypeIndex = memType,
        };
        EXPECT_EQ(bluevk::vkAllocateMemory(device, &allocInfo, nullptr, &stagingMemory), VK_SUCCESS);
        EXPECT_EQ(bluevk::vkBindBufferMemory(device, stagingBuffer, stagingMemory, 0), VK_SUCCESS);

        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandPoolCreateInfo const poolInfo{
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .queueFamilyIndex = getGraphicsQueueFamilyIndex(),
        };
        EXPECT_EQ(bluevk::vkCreateCommandPool(device, &poolInfo, nullptr, &pool), VK_SUCCESS);

        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo const cmdAlloc{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        EXPECT_EQ(bluevk::vkAllocateCommandBuffers(device, &cmdAlloc, &cmd), VK_SUCCESS);

        VkCommandBufferBeginInfo const beginInfo{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        bluevk::vkBeginCommandBuffer(cmd, &beginInfo);

        VkImageMemoryBarrier toTransfer{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = lastPresentedImage,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        bluevk::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toTransfer);

        VkBufferImageCopy const region{
            .bufferRowLength = width,
            .bufferImageHeight = height,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { width, height, 1 },
        };
        bluevk::vkCmdCopyImageToBuffer(cmd, lastPresentedImage,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stagingBuffer, 1, &region);

        VkImageMemoryBarrier toPresent = toTransfer;
        toPresent.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        toPresent.dstAccessMask = 0;
        toPresent.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toPresent.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        bluevk::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &toPresent);

        bluevk::vkEndCommandBuffer(cmd);

        VkSubmitInfo const submitInfo{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1,
            .pCommandBuffers = &cmd,
        };
        EXPECT_EQ(bluevk::vkQueueSubmit(queue, 1, &submitInfo, VK_NULL_HANDLE), VK_SUCCESS);
        bluevk::vkQueueWaitIdle(queue);

        std::vector<uint8_t> out(byteSize, 0);
        void* mapped = nullptr;
        EXPECT_EQ(bluevk::vkMapMemory(device, stagingMemory, 0, byteSize, 0, &mapped), VK_SUCCESS);
        memcpy(out.data(), mapped, byteSize);
        bluevk::vkUnmapMemory(device, stagingMemory);

        bluevk::vkDestroyCommandPool(device, pool, nullptr);
        bluevk::vkDestroyBuffer(device, stagingBuffer, nullptr);
        bluevk::vkFreeMemory(device, stagingMemory, nullptr);
        return out;
    }

protected:
    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, VkExtent2D{} };
    }

private:
    void populate(MockSwapChain* sc) {
        sc->ownedImages.clear();
        sc->bundle.colors.clear();
        sc->bundle.colors.reserve(2);
        for (int i = 0; i < 2; ++i) {
            VkImageCreateInfo imageInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = VK_FORMAT_R8G8B8A8_UNORM,
                .extent = { physicalExtent.width, physicalExtent.height, 1 },
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            };
            VkImage img = VK_NULL_HANDLE;
            EXPECT_EQ(bluevk::vkCreateImage(getDevice(), &imageInfo, nullptr, &img), VK_SUCCESS);

            VkMemoryRequirements memReqs{};
            bluevk::vkGetImageMemoryRequirements(getDevice(), img, &memReqs);
            VkPhysicalDeviceMemoryProperties memProps{};
            bluevk::vkGetPhysicalDeviceMemoryProperties(getPhysicalDevice(), &memProps);
            uint32_t memType = UINT32_MAX;
            for (uint32_t t = 0; t < memProps.memoryTypeCount; ++t) {
                if ((memReqs.memoryTypeBits & (1u << t)) != 0 &&
                        (memProps.memoryTypes[t].propertyFlags &
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
                    memType = t;
                    break;
                }
            }
            EXPECT_NE(memType, UINT32_MAX);

            VkMemoryAllocateInfo allocInfo{
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .allocationSize = memReqs.size,
                .memoryTypeIndex = memType,
            };
            VkDeviceMemory mem = VK_NULL_HANDLE;
            EXPECT_EQ(bluevk::vkAllocateMemory(getDevice(), &allocInfo, nullptr, &mem), VK_SUCCESS);
            EXPECT_EQ(bluevk::vkBindImageMemory(getDevice(), img, mem, 0), VK_SUCCESS);

            sc->bundle.colors.push_back(img);
            sc->ownedImages.emplace_back(img, mem);
        }
        sc->bundle.depth = VK_NULL_HANDLE;
        sc->bundle.colorFormat = VK_FORMAT_R8G8B8A8_UNORM;
        sc->bundle.depthFormat = VK_FORMAT_UNDEFINED;
        sc->bundle.extent = physicalExtent;
        sc->bundle.layerCount = 1;
        sc->bundle.isProtected = false;
        sc->bundle.preTransform = preTransform;
        sc->bundle.colorUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        sc->nextIndex = 0;
    }

    void freeImages(MockSwapChain* sc) {
        bluevk::vkDeviceWaitIdle(getDevice());
        for (auto [img, mem] : sc->ownedImages) {
            bluevk::vkDestroyImage(getDevice(), img, nullptr);
            bluevk::vkFreeMemory(getDevice(), mem, nullptr);
        }
        sc->ownedImages.clear();
        sc->bundle.colors.clear();
    }
};

// Undo the app's Vulkan preTransform (matching AOSP SurfaceFlinger's InvertTransformToNative).
std::vector<uint8_t> applyVulkanPresentationTransform(std::vector<uint8_t> const& raw,
        uint32_t physW, uint32_t physH, VkSurfaceTransformFlagBitsKHR preTransform,
        uint32_t logicalW, uint32_t logicalH) {
    std::vector<uint8_t> out(size_t(logicalW) * logicalH * 4, 0);
    for (uint32_t py = 0; py < physH; ++py) {
        for (uint32_t px = 0; px < physW; ++px) {
            uint32_t col = 0;
            uint32_t row = 0;
            switch (preTransform) {
                case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR:
                    col = py;
                    row = (logicalH - 1) - px;
                    break;
                case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR:
                    col = (logicalW - 1) - px;
                    row = (logicalH - 1) - py;
                    break;
                case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR:
                    col = (logicalW - 1) - py;
                    row = px;
                    break;
                case VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR:
                default:
                    col = px;
                    row = py;
                    break;
            }
            size_t const srcOff = (size_t(py) * physW + px) * 4;
            size_t const dstOff = (size_t(row) * logicalW + col) * 4;
            for (int c = 0; c < 4; ++c) {
                out[dstOff + c] = raw[srcOff + c];
            }
        }
    }
    return out;
}

} // anonymous namespace

TEST(VulkanPreTransformRenderingTest, FourQuadrantParityAcrossPostProcessModes) {
    constexpr uint32_t kLogicalW = 64;
    constexpr uint32_t kLogicalH = 32;

    filamat::MaterialBuilder::init();

    enum class Mode {
        POST_PROCESS_OFF,
        COLOR_GRADING_DIRECT,
        FXAA_DIRECT,
    };

    auto renderScene = [&](VkSurfaceTransformFlagBitsKHR transform, Mode mode) {
        bool const swapped = (transform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR ||
                transform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR);
        uint32_t const physW = swapped ? kLogicalH : kLogicalW;
        uint32_t const physH = swapped ? kLogicalW : kLogicalH;

        PreTransformMockVulkanPlatform platform;
        platform.physicalExtent = { physW, physH };
        platform.preTransform = transform;

        Engine* engine = Engine::Builder()
                .backend(Engine::Backend::VULKAN)
                .platform(&platform)
                .feature("backend.vulkan.enable_swapchain_pre_transform", true)
                .build();
        EXPECT_NE(engine, nullptr);

        int dummyWindow = 1;
        filament::SwapChain* swapChain =
                engine->createSwapChain(&dummyWindow, filament::SwapChain::CONFIG_READABLE);
        Renderer* renderer = engine->createRenderer();
        Scene* scene = engine->createScene();

        auto& em = utils::EntityManager::get();
        utils::Entity cameraEntity = em.create();
        Camera* camera = engine->createCamera(cameraEntity);
        camera->setProjection(Camera::Projection::ORTHO, -1.0, 1.0, -1.0, 1.0, 0.1, 10.0);
        camera->lookAt({ 0.0, 0.0, 2.0 }, { 0.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 });

        LinearToneMapper toneMapper;
        ColorGrading* colorGrading = ColorGrading::Builder()
                .toneMapper(&toneMapper)
                .build(*engine);

        View* view = engine->createView();
        view->setViewport({ 0, 0, kLogicalW, kLogicalH });
        view->setScene(scene);
        view->setCamera(camera);
        view->setDithering(View::Dithering::NONE);
        view->setColorGrading(colorGrading);
        view->setShadowingEnabled(false);

        switch (mode) {
            case Mode::POST_PROCESS_OFF:
                view->setPostProcessingEnabled(false);
                view->setAntiAliasing(View::AntiAliasing::NONE);
                break;
            case Mode::COLOR_GRADING_DIRECT:
                view->setPostProcessingEnabled(true);
                view->setAntiAliasing(View::AntiAliasing::NONE);
                break;
            case Mode::FXAA_DIRECT:
                view->setPostProcessingEnabled(true);
                view->setAntiAliasing(View::AntiAliasing::FXAA);
                break;
        }

        // Unlit full-screen quad with 4 asymmetric colored quadrants + asymmetric magenta marker
        // inside the top-left quadrant, driven by world XY so any orientation error is caught.
        filamat::Package pkg = filamat::MaterialBuilder()
                .name("PreTransformQuadrants")
                .targetApi(filamat::MaterialBuilder::TargetApi::VULKAN)
                .platform(filamat::MaterialBuilder::Platform::DESKTOP)
                .optimization(filamat::MaterialBuilder::Optimization::NONE)
                .shading(Shading::UNLIT)
                .culling(CullingMode::NONE)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        vec2 p = getWorldPosition().xy;
                        if (p.x > -0.8 && p.x < -0.4 && p.y > 0.3 && p.y < 0.7) {
                            material.baseColor = vec4(1.0, 0.0, 1.0, 1.0);
                        } else if (p.x < 0.0 && p.y >= 0.0) {
                            material.baseColor = vec4(1.0, 0.0, 0.0, 1.0);
                        } else if (p.x >= 0.0 && p.y >= 0.0) {
                            material.baseColor = vec4(0.0, 1.0, 0.0, 1.0);
                        } else if (p.x < 0.0 && p.y < 0.0) {
                            material.baseColor = vec4(0.0, 0.0, 1.0, 1.0);
                        } else {
                            material.baseColor = vec4(1.0, 1.0, 0.0, 1.0);
                        }
                    }
                )")
                .build(engine->getJobSystem());
        EXPECT_TRUE(pkg.isValid());

        Material* material = Material::Builder()
                .package(pkg.getData(), pkg.getSize())
                .build(*engine);
        MaterialInstance* mi = material->createInstance();

        static constexpr math::float3 kVerts[4] = {
            { -1.0f, -1.0f, 0.0f },
            {  1.0f, -1.0f, 0.0f },
            {  1.0f,  1.0f, 0.0f },
            { -1.0f,  1.0f, 0.0f },
        };
        static constexpr uint16_t kIndices[6] = { 0, 1, 2, 0, 2, 3 };

        VertexBuffer* vb = VertexBuffer::Builder()
                .vertexCount(4)
                .bufferCount(1)
                .attribute(VertexAttribute::POSITION, 0, VertexBuffer::AttributeType::FLOAT3)
                .build(*engine);
        vb->setBufferAt(*engine, 0, VertexBuffer::BufferDescriptor(kVerts, sizeof(kVerts)));

        IndexBuffer* ib = IndexBuffer::Builder()
                .indexCount(6)
                .bufferType(IndexBuffer::IndexType::USHORT)
                .build(*engine);
        ib->setBuffer(*engine, IndexBuffer::BufferDescriptor(kIndices, sizeof(kIndices)));

        utils::Entity quadEntity = em.create();
        RenderableManager::Builder(1)
                .boundingBox({ { -1, -1, -1 }, { 1, 1, 1 } })
                .material(0, mi)
                .geometry(0, RenderableManager::PrimitiveType::TRIANGLES, vb, ib, 0, 6)
                .culling(false)
                .build(*engine, quadEntity);
        scene->addEntity(quadEntity);

        // Verify logical full-frame readPixels() AND logical 1x1 sub-rect readPixels().
        std::vector<uint8_t> logicalPixels(size_t(kLogicalW) * kLogicalH * 4, 0);
        bool readDone = false;
        PixelBufferDescriptor pbd(logicalPixels.data(), logicalPixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &readDone);

        uint8_t onePixel[4] = {};
        bool oneDone = false;
        PixelBufferDescriptor onePbd(onePixel, sizeof(onePixel), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &oneDone);

        EXPECT_TRUE(renderer->beginFrame(swapChain));
        renderer->render(view);
        renderer->readPixels(0, 0, kLogicalW, kLogicalH, std::move(pbd));
        // GL bottom-left (24, 27) = logical top-left (col=24, row=4) -> Top-Left Red quadrant.
        renderer->readPixels(24, 27, 1, 1, std::move(onePbd));
        renderer->endFrame();
        engine->flushAndWait();
        EXPECT_TRUE(readDone);
        EXPECT_TRUE(oneDone);
        EXPECT_GT(onePixel[0], 200u);
        EXPECT_LT(onePixel[1], 32u);
        EXPECT_LT(onePixel[2], 32u);

        // Also read the raw physical VkImage directly and apply AOSP presentation undo.
        std::vector<uint8_t> const rawPhysical = platform.readLastPresentedRawImage();
        std::vector<uint8_t> const presentedPhysical = applyVulkanPresentationTransform(
                rawPhysical, physW, physH, transform, kLogicalW, kLogicalH);
        EXPECT_EQ(logicalPixels, presentedPhysical)
                << "Logical readPixels vs raw physical presentation mismatch for mode="
                << static_cast<int>(mode) << " preTransform=" << static_cast<uint32_t>(transform);

        scene->remove(quadEntity);
        engine->destroy(quadEntity);
        em.destroy(quadEntity);
        engine->destroy(ib);
        engine->destroy(vb);
        engine->destroy(mi);
        engine->destroy(material);
        engine->destroy(view);
        engine->destroy(colorGrading);
        engine->destroyCameraComponent(cameraEntity);
        em.destroy(cameraEntity);
        engine->destroy(scene);
        engine->destroy(renderer);
        engine->destroy(swapChain);
        Engine::destroy(&engine);

        return presentedPhysical;
    };

    for (Mode const mode : { Mode::POST_PROCESS_OFF, Mode::COLOR_GRADING_DIRECT, Mode::FXAA_DIRECT }) {
        std::vector<uint8_t> const identity =
                renderScene(VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, mode);

        auto pixelAt = [&](std::vector<uint8_t> const& img, uint32_t col, uint32_t row) {
            size_t const off = (size_t(row) * kLogicalW + col) * 4;
            return math::ubyte4{ img[off], img[off + 1], img[off + 2], img[off + 3] };
        };
        // Sanity check the upright rendered quadrants before comparing against rotated renders.
        EXPECT_GT(pixelAt(identity, 24, 4).r, 200u);   // Top-Left: Red
        EXPECT_LT(pixelAt(identity, 24, 4).g, 32u);
        EXPECT_GT(pixelAt(identity, 48, 4).g, 200u);   // Top-Right: Green
        EXPECT_LT(pixelAt(identity, 48, 4).r, 32u);
        EXPECT_GT(pixelAt(identity, 16, 24).b, 200u);  // Bottom-Left: Blue
        EXPECT_LT(pixelAt(identity, 16, 24).r, 32u);
        EXPECT_GT(pixelAt(identity, 48, 24).r, 200u);  // Bottom-Right: Yellow
        EXPECT_GT(pixelAt(identity, 48, 24).g, 200u);
        EXPECT_LT(pixelAt(identity, 48, 24).b, 32u);
        // Magenta marker in Top-Left (world x in (-0.8,-0.4) -> col ~12, y in (0.3,0.7) -> row ~8)
        EXPECT_GT(pixelAt(identity, 12, 8).r, 200u);
        EXPECT_LT(pixelAt(identity, 12, 8).g, 32u);
        EXPECT_GT(pixelAt(identity, 12, 8).b, 200u);

        for (VkSurfaceTransformFlagBitsKHR const transform : {
                     VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR,
                     VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR,
                     VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR }) {
            std::vector<uint8_t> const rotated = renderScene(transform, mode);
            EXPECT_EQ(rotated, identity)
                    << "Mismatch for mode=" << static_cast<int>(mode)
                    << " preTransform=" << static_cast<uint32_t>(transform);
        }
    }

    filamat::MaterialBuilder::shutdown();
}

TEST(VulkanPreTransformRenderingTest, RotationTransitionZeroStaleFrames) {
    constexpr uint32_t kLogicalW = 64;
    constexpr uint32_t kLogicalH = 32;

    filamat::MaterialBuilder::init();

    PreTransformMockVulkanPlatform platform;
    platform.physicalExtent = { kLogicalW, kLogicalH };
    platform.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;

    Engine* engine = Engine::Builder()
            .backend(Engine::Backend::VULKAN)
            .platform(&platform)
            .feature("backend.vulkan.enable_swapchain_pre_transform", true)
            .build();
    ASSERT_NE(engine, nullptr);

    int dummyWindow = 1;
    filament::SwapChain* swapChain =
            engine->createSwapChain(&dummyWindow, filament::SwapChain::CONFIG_READABLE);
    Renderer* renderer = engine->createRenderer();
    Scene* scene = engine->createScene();

    auto& em = utils::EntityManager::get();
    utils::Entity cameraEntity = em.create();
    Camera* camera = engine->createCamera(cameraEntity);
    camera->setProjection(Camera::Projection::ORTHO, -1.0, 1.0, -1.0, 1.0, 0.1, 10.0);
    camera->lookAt({ 0.0, 0.0, 2.0 }, { 0.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 });

    LinearToneMapper toneMapper;
    ColorGrading* colorGrading = ColorGrading::Builder().toneMapper(&toneMapper).build(*engine);

    View* view = engine->createView();
    view->setViewport({ 0, 0, kLogicalW, kLogicalH });
    view->setScene(scene);
    view->setCamera(camera);
    view->setDithering(View::Dithering::NONE);
    view->setColorGrading(colorGrading);
    view->setShadowingEnabled(false);
    view->setPostProcessingEnabled(true);
    view->setAntiAliasing(View::AntiAliasing::NONE);

    filamat::Package pkg = filamat::MaterialBuilder()
            .name("PreTransformTransition")
            .targetApi(filamat::MaterialBuilder::TargetApi::VULKAN)
            .platform(filamat::MaterialBuilder::Platform::DESKTOP)
            .optimization(filamat::MaterialBuilder::Optimization::NONE)
            .shading(Shading::UNLIT)
            .culling(CullingMode::NONE)
            .material(R"(
                void material(inout MaterialInputs material) {
                    prepareMaterial(material);
                    vec2 p = getWorldPosition().xy;
                    if (p.x < 0.0 && p.y >= 0.0) {
                        material.baseColor = vec4(1.0, 0.0, 0.0, 1.0);
                    } else if (p.x >= 0.0 && p.y >= 0.0) {
                        material.baseColor = vec4(0.0, 1.0, 0.0, 1.0);
                    } else if (p.x < 0.0 && p.y < 0.0) {
                        material.baseColor = vec4(0.0, 0.0, 1.0, 1.0);
                    } else {
                        material.baseColor = vec4(1.0, 1.0, 0.0, 1.0);
                    }
                }
            )")
            .build(engine->getJobSystem());
    ASSERT_TRUE(pkg.isValid());

    Material* material = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
    MaterialInstance* mi = material->createInstance();

    static constexpr math::float3 kVerts[4] = {
        { -1.0f, -1.0f, 0.0f }, { 1.0f, -1.0f, 0.0f },
        {  1.0f,  1.0f, 0.0f }, { -1.0f, 1.0f, 0.0f },
    };
    static constexpr uint16_t kIndices[6] = { 0, 1, 2, 0, 2, 3 };
    VertexBuffer* vb = VertexBuffer::Builder()
            .vertexCount(4).bufferCount(1)
            .attribute(VertexAttribute::POSITION, 0, VertexBuffer::AttributeType::FLOAT3)
            .build(*engine);
    vb->setBufferAt(*engine, 0, VertexBuffer::BufferDescriptor(kVerts, sizeof(kVerts)));
    IndexBuffer* ib = IndexBuffer::Builder()
            .indexCount(6).bufferType(IndexBuffer::IndexType::USHORT).build(*engine);
    ib->setBuffer(*engine, IndexBuffer::BufferDescriptor(kIndices, sizeof(kIndices)));

    utils::Entity quadEntity = em.create();
    RenderableManager::Builder(1)
            .boundingBox({ { -1, -1, -1 }, { 1, 1, 1 } })
            .material(0, mi)
            .geometry(0, RenderableManager::PrimitiveType::TRIANGLES, vb, ib, 0, 6)
            .culling(false)
            .build(*engine, quadEntity);
    scene->addEntity(quadEntity);

    auto renderOneFrame = [&](VkSurfaceTransformFlagBitsKHR transform) {
        bool const swapped = (transform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR ||
                transform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR);
        uint32_t const physW = swapped ? kLogicalH : kLogicalW;
        uint32_t const physH = swapped ? kLogicalW : kLogicalH;

        std::vector<uint8_t> logicalPixels(size_t(kLogicalW) * kLogicalH * 4, 0);
        bool readDone = false;
        PixelBufferDescriptor pbd(logicalPixels.data(), logicalPixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &readDone);

        EXPECT_TRUE(renderer->beginFrame(swapChain));
        renderer->render(view);
        renderer->readPixels(0, 0, kLogicalW, kLogicalH, std::move(pbd));
        renderer->endFrame();
        engine->flushAndWait();
        EXPECT_TRUE(readDone);

        std::vector<uint8_t> const rawPhysical = platform.readLastPresentedRawImage();
        std::vector<uint8_t> const presentedPhysical = applyVulkanPresentationTransform(
                rawPhysical, physW, physH, transform, kLogicalW, kLogicalH);
        EXPECT_EQ(logicalPixels, presentedPhysical);
        return presentedPhysical;
    };

    // Frame 0: IDENTITY baseline.
    std::vector<uint8_t> const baseline = renderOneFrame(VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);

    // Every single runtime rotation transition must have 0 stale pixels on the VERY FIRST frame!
    for (VkSurfaceTransformFlagBitsKHR const nextTransform : {
                 VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR,
                 VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR,
                 VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR,
                 VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR }) {
        bool const swapped = (nextTransform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR ||
                nextTransform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR);
        platform.setNextTransform(
                nextTransform, { swapped ? kLogicalH : kLogicalW, swapped ? kLogicalW : kLogicalH });
        std::vector<uint8_t> const firstFrame = renderOneFrame(nextTransform);
        EXPECT_EQ(firstFrame, baseline)
                << "Stale first frame after transition to preTransform="
                << static_cast<uint32_t>(nextTransform);
    }

    scene->remove(quadEntity);
    engine->destroy(quadEntity);
    em.destroy(quadEntity);
    engine->destroy(ib);
    engine->destroy(vb);
    engine->destroy(mi);
    engine->destroy(material);
    engine->destroy(view);
    engine->destroy(colorGrading);
    engine->destroyCameraComponent(cameraEntity);
    em.destroy(cameraEntity);
    engine->destroy(scene);
    engine->destroy(renderer);
    engine->destroy(swapChain);
    Engine::destroy(&engine);
    filamat::MaterialBuilder::shutdown();
}

TEST(VulkanPreTransformRenderingTest, DsrSharpnessTranslucentAlphaAndTransparentNoGhosting) {
    constexpr uint32_t kLogicalW = 64;
    constexpr uint32_t kLogicalH = 32;

    filamat::MaterialBuilder::init();

    // Part A: 0.5x DSR + sharpness=0.9 + BlendMode::TRANSLUCENT must preserve alpha (~128) across
    // all orientations instead of dropping alpha to 255.
    auto renderTranslucentDsr = [&](VkSurfaceTransformFlagBitsKHR transform) {
        bool const swapped = (transform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR ||
                transform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR);
        PreTransformMockVulkanPlatform platform;
        platform.physicalExtent = { swapped ? kLogicalH : kLogicalW, swapped ? kLogicalW : kLogicalH };
        platform.preTransform = transform;

        Engine* engine = Engine::Builder()
                .backend(Engine::Backend::VULKAN)
                .platform(&platform)
                .feature("backend.vulkan.enable_swapchain_pre_transform", true)
                .build();
        EXPECT_NE(engine, nullptr);

        int dummyWindow = 1;
        filament::SwapChain* swapChain = engine->createSwapChain(&dummyWindow,
                filament::SwapChain::CONFIG_READABLE | filament::SwapChain::CONFIG_TRANSPARENT);
        Renderer* renderer = engine->createRenderer();
        renderer->setClearOptions({ .clearColor = { 0.0f, 0.0f, 0.0f, 0.0f }, .clear = true });
        Scene* scene = engine->createScene();

        auto& em = utils::EntityManager::get();
        utils::Entity cameraEntity = em.create();
        Camera* camera = engine->createCamera(cameraEntity);
        camera->setProjection(Camera::Projection::ORTHO, -1.0, 1.0, -1.0, 1.0, 0.1, 10.0);
        camera->lookAt({ 0.0, 0.0, 2.0 }, { 0.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 });

        LinearToneMapper toneMapper;
        ColorGrading* colorGrading = ColorGrading::Builder().toneMapper(&toneMapper).build(*engine);

        View* view = engine->createView();
        view->setViewport({ 0, 0, kLogicalW, kLogicalH });
        view->setScene(scene);
        view->setCamera(camera);
        view->setDithering(View::Dithering::NONE);
        view->setColorGrading(colorGrading);
        view->setShadowingEnabled(false);
        view->setPostProcessingEnabled(true);
        view->setBlendMode(View::BlendMode::TRANSLUCENT);
        View::DynamicResolutionOptions dsr{};
        dsr.enabled = true;
        dsr.minScale = { 0.5f, 0.5f };
        dsr.maxScale = { 0.5f, 0.5f };
        dsr.sharpness = 0.9f;
        dsr.quality = View::QualityLevel::HIGH;
        view->setDynamicResolutionOptions(dsr);

        filamat::Package pkg = filamat::MaterialBuilder()
                .name("PreTransformTranslucentDsr")
                .targetApi(filamat::MaterialBuilder::TargetApi::VULKAN)
                .platform(filamat::MaterialBuilder::Platform::DESKTOP)
                .optimization(filamat::MaterialBuilder::Optimization::NONE)
                .shading(Shading::UNLIT)
                .blending(BlendingMode::TRANSPARENT)
                .culling(CullingMode::NONE)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = vec4(0.5, 0.0, 0.0, 0.5);
                    }
                )")
                .build(engine->getJobSystem());
        EXPECT_TRUE(pkg.isValid());

        Material* material = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
        MaterialInstance* mi = material->createInstance();

        static constexpr math::float3 kVerts[4] = {
            { -1.0f, -1.0f, 0.0f }, { 1.0f, -1.0f, 0.0f },
            {  1.0f,  1.0f, 0.0f }, { -1.0f, 1.0f, 0.0f },
        };
        static constexpr uint16_t kIndices[6] = { 0, 1, 2, 0, 2, 3 };
        VertexBuffer* vb = VertexBuffer::Builder()
                .vertexCount(4).bufferCount(1)
                .attribute(VertexAttribute::POSITION, 0, VertexBuffer::AttributeType::FLOAT3)
                .build(*engine);
        vb->setBufferAt(*engine, 0, VertexBuffer::BufferDescriptor(kVerts, sizeof(kVerts)));
        IndexBuffer* ib = IndexBuffer::Builder()
                .indexCount(6).bufferType(IndexBuffer::IndexType::USHORT).build(*engine);
        ib->setBuffer(*engine, IndexBuffer::BufferDescriptor(kIndices, sizeof(kIndices)));

        utils::Entity quadEntity = em.create();
        RenderableManager::Builder(1)
                .boundingBox({ { -1, -1, -1 }, { 1, 1, 1 } })
                .material(0, mi)
                .geometry(0, RenderableManager::PrimitiveType::TRIANGLES, vb, ib, 0, 6)
                .culling(false)
                .build(*engine, quadEntity);
        scene->addEntity(quadEntity);

        std::vector<uint8_t> pixels(size_t(kLogicalW) * kLogicalH * 4, 0);
        bool readDone = false;
        PixelBufferDescriptor pbd(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &readDone);

        EXPECT_TRUE(renderer->beginFrame(swapChain));
        renderer->render(view);
        renderer->readPixels(0, 0, kLogicalW, kLogicalH, std::move(pbd));
        renderer->endFrame();
        engine->flushAndWait();
        EXPECT_TRUE(readDone);

        scene->remove(quadEntity);
        engine->destroy(quadEntity);
        em.destroy(quadEntity);
        engine->destroy(ib);
        engine->destroy(vb);
        engine->destroy(mi);
        engine->destroy(material);
        engine->destroy(view);
        engine->destroy(colorGrading);
        engine->destroyCameraComponent(cameraEntity);
        em.destroy(cameraEntity);
        engine->destroy(scene);
        engine->destroy(renderer);
        engine->destroy(swapChain);
        Engine::destroy(&engine);

        return pixels;
    };

    std::vector<uint8_t> const idAlpha = renderTranslucentDsr(VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
    // Center pixel alpha should be ~128 (0.5), definitely not opaque 255.
    size_t const centerOff = (size_t(kLogicalH / 2) * kLogicalW + (kLogicalW / 2)) * 4;
    EXPECT_NEAR(idAlpha[centerOff + 3], 128, 8);
    for (VkSurfaceTransformFlagBitsKHR const t : {
                 VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR,
                 VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR,
                 VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR }) {
        std::vector<uint8_t> const rotAlpha = renderTranslucentDsr(t);
        EXPECT_EQ(rotAlpha, idAlpha)
                << "Translucent DSR+sharpness alpha/color mismatch for preTransform="
                << static_cast<uint32_t>(t);
    }

    // Part B: Transparent swapchain + BlendMode::OPAQUE + DSR + moving geometry across 2 frames
    // must NOT ghost frame 1's pixels into frame 2's uncleared intermediate upscaled texture.
    for (VkSurfaceTransformFlagBitsKHR const transform : {
                 VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR,
                 VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR }) {
        bool const swapped = (transform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR);
        PreTransformMockVulkanPlatform platform;
        platform.physicalExtent = { swapped ? kLogicalH : kLogicalW, swapped ? kLogicalW : kLogicalH };
        platform.preTransform = transform;

        Engine* engine = Engine::Builder()
                .backend(Engine::Backend::VULKAN)
                .platform(&platform)
                .feature("backend.vulkan.enable_swapchain_pre_transform", true)
                .build();
        ASSERT_NE(engine, nullptr);

        int dummyWindow = 1;
        filament::SwapChain* swapChain = engine->createSwapChain(&dummyWindow,
                filament::SwapChain::CONFIG_READABLE | filament::SwapChain::CONFIG_TRANSPARENT);
        Renderer* renderer = engine->createRenderer();
        renderer->setClearOptions({ .clearColor = { 0.0f, 0.0f, 0.0f, 0.0f }, .clear = true });
        Scene* scene = engine->createScene();

        auto& em = utils::EntityManager::get();
        utils::Entity cameraEntity = em.create();
        Camera* camera = engine->createCamera(cameraEntity);
        camera->setProjection(Camera::Projection::ORTHO, -1.0, 1.0, -1.0, 1.0, 0.1, 10.0);
        camera->lookAt({ 0.0, 0.0, 2.0 }, { 0.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 });

        LinearToneMapper toneMapper;
        ColorGrading* colorGrading = ColorGrading::Builder().toneMapper(&toneMapper).build(*engine);

        View* view = engine->createView();
        view->setViewport({ 0, 0, kLogicalW, kLogicalH });
        view->setScene(scene);
        view->setCamera(camera);
        view->setDithering(View::Dithering::NONE);
        view->setColorGrading(colorGrading);
        view->setShadowingEnabled(false);
        view->setPostProcessingEnabled(true);
        view->setBlendMode(View::BlendMode::OPAQUE);
        View::DynamicResolutionOptions dsr{};
        dsr.enabled = true;
        dsr.minScale = { 0.5f, 0.5f };
        dsr.maxScale = { 0.5f, 0.5f };
        dsr.sharpness = 0.5f;
        dsr.quality = View::QualityLevel::HIGH;
        view->setDynamicResolutionOptions(dsr);

        filamat::Package pkg = filamat::MaterialBuilder()
                .name("PreTransformGhostCheck")
                .targetApi(filamat::MaterialBuilder::TargetApi::VULKAN)
                .platform(filamat::MaterialBuilder::Platform::DESKTOP)
                .optimization(filamat::MaterialBuilder::Optimization::NONE)
                .shading(Shading::UNLIT)
                .culling(CullingMode::NONE)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = vec4(1.0, 0.0, 0.0, 1.0);
                    }
                )")
                .build(engine->getJobSystem());
        ASSERT_TRUE(pkg.isValid());

        Material* material = Material::Builder().package(pkg.getData(), pkg.getSize()).build(*engine);
        MaterialInstance* mi = material->createInstance();

        static constexpr math::float3 kLeftVerts[4] = {
            { -1.0f, -1.0f, 0.0f }, { -0.2f, -1.0f, 0.0f },
            { -0.2f,  1.0f, 0.0f }, { -1.0f,  1.0f, 0.0f },
        };
        static constexpr math::float3 kRightVerts[4] = {
            {  0.2f, -1.0f, 0.0f }, {  1.0f, -1.0f, 0.0f },
            {  1.0f,  1.0f, 0.0f }, {  0.2f,  1.0f, 0.0f },
        };
        static constexpr uint16_t kIndices[6] = { 0, 1, 2, 0, 2, 3 };
        VertexBuffer* vb = VertexBuffer::Builder()
                .vertexCount(4).bufferCount(1)
                .attribute(VertexAttribute::POSITION, 0, VertexBuffer::AttributeType::FLOAT3)
                .build(*engine);
        vb->setBufferAt(*engine, 0, VertexBuffer::BufferDescriptor(kLeftVerts, sizeof(kLeftVerts)));
        IndexBuffer* ib = IndexBuffer::Builder()
                .indexCount(6).bufferType(IndexBuffer::IndexType::USHORT).build(*engine);
        ib->setBuffer(*engine, IndexBuffer::BufferDescriptor(kIndices, sizeof(kIndices)));

        utils::Entity quadEntity = em.create();
        RenderableManager::Builder(1)
                .boundingBox({ { -1, -1, -1 }, { 1, 1, 1 } })
                .material(0, mi)
                .geometry(0, RenderableManager::PrimitiveType::TRIANGLES, vb, ib, 0, 6)
                .culling(false)
                .build(*engine, quadEntity);
        scene->addEntity(quadEntity);

        // Frame 1: red quad on the left side.
        EXPECT_TRUE(renderer->beginFrame(swapChain));
        renderer->render(view);
        renderer->endFrame();
        engine->flushAndWait();

        // Frame 2: move red quad to the right side; left side must be completely cleared (0 ghost).
        vb->setBufferAt(*engine, 0, VertexBuffer::BufferDescriptor(kRightVerts, sizeof(kRightVerts)));
        std::vector<uint8_t> frame2(size_t(kLogicalW) * kLogicalH * 4, 0xFF);
        bool readDone = false;
        PixelBufferDescriptor pbd(frame2.data(), frame2.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &readDone);

        EXPECT_TRUE(renderer->beginFrame(swapChain));
        renderer->render(view);
        renderer->readPixels(0, 0, kLogicalW, kLogicalH, std::move(pbd));
        renderer->endFrame();
        engine->flushAndWait();
        EXPECT_TRUE(readDone);

        size_t const leftOff = (size_t(kLogicalH / 2) * kLogicalW + 10) * 4;
        size_t const rightOff = (size_t(kLogicalH / 2) * kLogicalW + (kLogicalW - 10)) * 4;
        EXPECT_EQ(frame2[leftOff + 0], 0u) << "Ghosting detected on left half!";
        EXPECT_EQ(frame2[leftOff + 3], 0u) << "Alpha ghosting detected on left half!";
        EXPECT_GT(frame2[rightOff + 0], 200u);

        scene->remove(quadEntity);
        engine->destroy(quadEntity);
        em.destroy(quadEntity);
        engine->destroy(ib);
        engine->destroy(vb);
        engine->destroy(mi);
        engine->destroy(material);
        engine->destroy(view);
        engine->destroy(colorGrading);
        engine->destroyCameraComponent(cameraEntity);
        em.destroy(cameraEntity);
        engine->destroy(scene);
        engine->destroy(renderer);
        engine->destroy(swapChain);
        Engine::destroy(&engine);
    }

    filamat::MaterialBuilder::shutdown();
}

TEST(VulkanPreTransformRenderingTest, PausedEngineBeginFrameDoesNotDeadlock) {
    PreTransformMockVulkanPlatform platform;
    platform.physicalExtent = { 64, 32 };
    platform.preTransform = VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR;

    Engine* engine = Engine::Builder()
            .backend(Engine::Backend::VULKAN)
            .platform(&platform)
            .feature("backend.vulkan.enable_swapchain_pre_transform", true)
            .build();
    ASSERT_NE(engine, nullptr);

    int dummyWindow = 1;
    filament::SwapChain* swapChain = engine->createSwapChain(&dummyWindow, 0);
    Renderer* renderer = engine->createRenderer();
    engine->flushAndWait();

    // Pause the engine's backend thread, then call beginFrame(). With the !engine.isPaused()
    // guard, beginFrame() must return immediately instead of deadlocking on the backend fence.
    engine->setPaused(true);
    bool const began = renderer->beginFrame(swapChain);
    if (began) {
        renderer->endFrame();
    }
    engine->setPaused(false);
    engine->flushAndWait();

    engine->destroy(renderer);
    engine->destroy(swapChain);
    Engine::destroy(&engine);
}
#endif // defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
