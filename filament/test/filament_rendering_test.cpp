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

#include <filament/Box.h>
#include <filament/Camera.h>
#include <filament/Engine.h>
#include <filament/IndexBuffer.h>
#include <filament/IndirectLight.h>
#include <filament/LightManager.h>
#include <filament/Material.h>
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

#include <backend/PixelBufferDescriptor.h>

#include <utils/EntityManager.h>
#include <utils/JobSystem.h>

#include <math/mat3.h>
#include <math/quat.h>
#include <math/vec3.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string_view>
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
// Include VulkanPlatform.h after <gtest/gtest.h> because on Linux/X11 bluevk pulls in
// <X11/Xlib.h>, whose macros (None, Bool) collide with GoogleTest headers.
#include <backend/platforms/VulkanPlatform.h>

namespace {

bool isStoreOpNoneExtension(std::string_view name) {
    return name == VK_KHR_LOAD_STORE_OP_NONE_EXTENSION_NAME ||
           name == VK_EXT_LOAD_STORE_OP_NONE_EXTENSION_NAME ||
           name == VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME;
}

class SsaoVulkanProbePlatform : public VulkanPlatform {
public:
    explicit SsaoVulkanProbePlatform(bool hideStoreOpNone) : mHideStoreOpNone(hideStoreOpNone) {
        assert(sInstance == nullptr);
        sInstance = this;
    }

    ~SsaoVulkanProbePlatform() override {
        if (mHooksInstalled) {
            bluevk::vkEnumerateDeviceExtensionProperties = mOrigEnumerateDeviceExts;
            bluevk::vkCreateRenderPass = mOrigCreateRenderPass;
            bluevk::vkCreateImage = mOrigCreateImage;
        }
        sInstance = nullptr;
    }

    uint32_t storeOpNoneReadOnlyDepthPassCount() const {
        return mStoreOpNoneReadOnlyDepthPassCount.load(std::memory_order_acquire);
    }
    uint32_t depth32fImageCount() const {
        return mDepth32fImageCount.load(std::memory_order_acquire);
    }
    bool deviceAdvertisedStoreOpNone() const {
        return mDeviceAdvertisedStoreOpNone.load(std::memory_order_acquire);
    }
    uint32_t enabledStoreOpNoneExtensionCount() const {
        return mEnabledStoreOpNoneCount.load(std::memory_order_acquire);
    }

protected:
    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, VkExtent2D{} };
    }

    VkPhysicalDevice selectVkPhysicalDevice(VkInstance instance) noexcept override {
        VkPhysicalDevice const dev = VulkanPlatform::selectVkPhysicalDevice(instance);
        mOrigEnumerateDeviceExts = bluevk::vkEnumerateDeviceExtensionProperties;
        mOrigCreateRenderPass = bluevk::vkCreateRenderPass;
        mOrigCreateImage = bluevk::vkCreateImage;
        bluevk::vkEnumerateDeviceExtensionProperties = &onEnumerateDeviceExtensionProperties;
        bluevk::vkCreateRenderPass = &onCreateRenderPass;
        bluevk::vkCreateImage = &onCreateImage;
        mHooksInstalled = true;
        return dev;
    }

    VkDevice createVkDevice(const VkDeviceCreateInfo& createInfo) noexcept override {
        uint32_t count = 0;
        for (uint32_t i = 0; i < createInfo.enabledExtensionCount; ++i) {
            if (isStoreOpNoneExtension(createInfo.ppEnabledExtensionNames[i])) {
                count++;
            }
        }
        mEnabledStoreOpNoneCount.store(count, std::memory_order_release);
        return VulkanPlatform::createVkDevice(createInfo);
    }

private:
    static VKAPI_ATTR VkResult VKAPI_CALL onEnumerateDeviceExtensionProperties(
            VkPhysicalDevice physicalDevice, const char* pLayerName, uint32_t* pPropertyCount,
            VkExtensionProperties* pProperties) {
        auto* self = sInstance;
        uint32_t rawCount = 0;
        VkResult res = self->mOrigEnumerateDeviceExts(physicalDevice, pLayerName, &rawCount,
                nullptr);
        if (res != VK_SUCCESS) {
            return res;
        }
        std::vector<VkExtensionProperties> raw(rawCount);
        if (rawCount > 0) {
            res = self->mOrigEnumerateDeviceExts(physicalDevice, pLayerName, &rawCount, raw.data());
            if (res != VK_SUCCESS) {
                return res;
            }
        }
        std::vector<VkExtensionProperties> filtered;
        filtered.reserve(raw.size());
        for (auto const& prop : raw) {
            if (isStoreOpNoneExtension(prop.extensionName)) {
                self->mDeviceAdvertisedStoreOpNone.store(true, std::memory_order_release);
                if (self->mHideStoreOpNone) {
                    continue;
                }
            }
            filtered.push_back(prop);
        }
        if (!pProperties) {
            *pPropertyCount = static_cast<uint32_t>(filtered.size());
            return VK_SUCCESS;
        }
        uint32_t const toCopy = std::min(*pPropertyCount, static_cast<uint32_t>(filtered.size()));
        for (uint32_t i = 0; i < toCopy; ++i) {
            pProperties[i] = filtered[i];
        }
        *pPropertyCount = toCopy;
        return toCopy < filtered.size() ? VK_INCOMPLETE : VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL onCreateRenderPass(VkDevice device,
            const VkRenderPassCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
            VkRenderPass* pRenderPass) {
        auto* self = sInstance;
        if (pCreateInfo && pCreateInfo->subpassCount > 0 && pCreateInfo->pSubpasses &&
                pCreateInfo->pSubpasses[0].pDepthStencilAttachment) {
            auto const* dsRef = pCreateInfo->pSubpasses[0].pDepthStencilAttachment;
            if (dsRef->attachment < pCreateInfo->attachmentCount && pCreateInfo->pAttachments) {
                auto const& desc = pCreateInfo->pAttachments[dsRef->attachment];
                if (desc.storeOp == VK_ATTACHMENT_STORE_OP_NONE &&
                        dsRef->layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                    self->mStoreOpNoneReadOnlyDepthPassCount.fetch_add(1,
                            std::memory_order_relaxed);
                }
            }
        }
        return self->mOrigCreateRenderPass(device, pCreateInfo, pAllocator, pRenderPass);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL onCreateImage(VkDevice device,
            const VkImageCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
            VkImage* pImage) {
        auto* self = sInstance;
        if (pCreateInfo && pCreateInfo->format == VK_FORMAT_D32_SFLOAT) {
            self->mDepth32fImageCount.fetch_add(1, std::memory_order_relaxed);
        }
        return self->mOrigCreateImage(device, pCreateInfo, pAllocator, pImage);
    }

    static inline SsaoVulkanProbePlatform* sInstance = nullptr;
    bool mHideStoreOpNone = false;
    bool mHooksInstalled = false;
    std::atomic<bool> mDeviceAdvertisedStoreOpNone{ false };
    std::atomic<uint32_t> mEnabledStoreOpNoneCount{ 0 };
    std::atomic<uint32_t> mStoreOpNoneReadOnlyDepthPassCount{ 0 };
    std::atomic<uint32_t> mDepth32fImageCount{ 0 };
    PFN_vkEnumerateDeviceExtensionProperties mOrigEnumerateDeviceExts = nullptr;
    PFN_vkCreateRenderPass mOrigCreateRenderPass = nullptr;
    PFN_vkCreateImage mOrigCreateImage = nullptr;
};

struct SsaoRenderResult {
    std::vector<uint8_t> pixels;
    uint32_t storeOpNonePassCount = 0;
    uint32_t depth32fImageCount = 0;
    uint32_t enabledStoreOpNoneExtCount = 0;
    bool advertisedStoreOpNone = false;
};

SsaoRenderResult renderVulkanSsaoScene(bool hideStoreOpNone, bool enableSsao,
        filamat::Package const& matPkg) {
    constexpr uint32_t kDim = 64;
    SsaoRenderResult result;

    SsaoVulkanProbePlatform platform(hideStoreOpNone);
    Engine* engine = Engine::Builder()
            .backend(Backend::VULKAN)
            .platform(&platform)
            .build();
    if (!engine) {
        return result;
    }

    filament::SwapChain* swapChain = engine->createSwapChain(kDim, kDim);
    Renderer* renderer = engine->createRenderer();
    Scene* scene = engine->createScene();
    utils::Entity const cameraEntity = utils::EntityManager::get().create();
    Camera* camera = engine->createCamera(cameraEntity);
    camera->setProjection(45.0, 1.0, 0.1, 20.0, Camera::Fov::VERTICAL);
    camera->lookAt({ 0.0, 1.5, 3.0 }, { 0.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 });

    View* view = engine->createView();
    view->setViewport({ 0, 0, kDim, kDim });
    view->setScene(scene);
    view->setCamera(camera);
    view->setPostProcessingEnabled(true);
    view->setDithering(View::Dithering::NONE);
    View::AmbientOcclusionOptions ao{};
    ao.enabled = enableSsao;
    ao.resolution = 1.0f;
    view->setAmbientOcclusionOptions(ao);

    Skybox* skybox = Skybox::Builder().color({ 0.2f, 0.3f, 0.4f, 1.0f }).build(*engine);
    scene->setSkybox(skybox);

    // SSAO modulates indirect ambient lighting, so attach a non-zero IBL to ensure ambient
    // occlusion visibly changes the final rendered image.
    math::float3 sh[9] = { { 0.6f, 0.6f, 0.6f } };
    IndirectLight* ibl = IndirectLight::Builder()
            .irradiance(3, sh)
            .intensity(30000.0f)
            .build(*engine);
    scene->setIndirectLight(ibl);

    Material* material = Material::Builder()
            .package(matPkg.getData(), matPkg.getSize())
            .build(*engine);

    // Two orthogonal quads meeting in a crease so SSAO produces non-trivial depth & occlusion.
    struct Vertex {
        math::float3 pos;
        math::quatf tangent;
    };
    math::quatf const upTbn = math::mat3f::packTangentFrame({
        math::float3{ 1.0f, 0.0f, 0.0f },
        math::float3{ 0.0f, 0.0f, -1.0f },
        math::float3{ 0.0f, 1.0f, 0.0f },
    });
    math::quatf const frontTbn = math::mat3f::packTangentFrame({
        math::float3{ 1.0f, 0.0f, 0.0f },
        math::float3{ 0.0f, 1.0f, 0.0f },
        math::float3{ 0.0f, 0.0f, 1.0f },
    });
    static Vertex const kVertices[8] = {
        { { -1.5f, 0.0f, -1.5f }, upTbn },
        { {  1.5f, 0.0f, -1.5f }, upTbn },
        { {  1.5f, 0.0f,  1.5f }, upTbn },
        { { -1.5f, 0.0f,  1.5f }, upTbn },
        { { -1.5f, 0.0f, -0.2f }, frontTbn },
        { {  1.5f, 0.0f, -0.2f }, frontTbn },
        { {  1.5f, 1.5f, -0.2f }, frontTbn },
        { { -1.5f, 1.5f, -0.2f }, frontTbn },
    };
    static uint16_t const kIndices[12] = {
        0, 2, 1, 0, 3, 2,
        4, 5, 6, 4, 6, 7,
    };

    VertexBuffer* vb = VertexBuffer::Builder()
            .vertexCount(8)
            .bufferCount(1)
            .attribute(VertexAttribute::POSITION, 0, VertexBuffer::AttributeType::FLOAT3,
                    offsetof(Vertex, pos), sizeof(Vertex))
            .attribute(VertexAttribute::TANGENTS, 0, VertexBuffer::AttributeType::FLOAT4,
                    offsetof(Vertex, tangent), sizeof(Vertex))
            .build(*engine);
    vb->setBufferAt(*engine, 0, VertexBuffer::BufferDescriptor(kVertices, sizeof(kVertices)));

    IndexBuffer* ib = IndexBuffer::Builder()
            .indexCount(12)
            .bufferType(IndexBuffer::IndexType::USHORT)
            .build(*engine);
    ib->setBuffer(*engine, IndexBuffer::BufferDescriptor(kIndices, sizeof(kIndices)));

    utils::Entity const meshEntity = utils::EntityManager::get().create();
    RenderableManager::Builder(1)
            .boundingBox({ { -2.0f, -1.0f, -2.0f }, { 2.0f, 2.0f, 2.0f } })
            .material(0, material->getDefaultInstance())
            .geometry(0, RenderableManager::PrimitiveType::TRIANGLES, vb, ib)
            .culling(false)
            .build(*engine, meshEntity);
    scene->addEntity(meshEntity);

    utils::Entity const lightEntity = utils::EntityManager::get().create();
    LightManager::Builder(LightManager::Type::DIRECTIONAL)
            .color({ 1.0f, 1.0f, 1.0f })
            .intensity(100000.0f)
            .direction({ 0.3f, -1.0f, -0.5f })
            .build(*engine, lightEntity);
    scene->addEntity(lightEntity);

    result.pixels.assign(kDim * kDim * 4, 0);
    bool readDone = false;
    struct ReadCtx {
        bool* done;
    };
    auto* ctx = new ReadCtx{ &readDone };
    PixelBufferDescriptor pd(result.pixels.data(), result.pixels.size(), PixelDataFormat::RGBA,
            PixelDataType::UBYTE,
            [](void*, size_t, void* user) {
                auto* c = static_cast<ReadCtx*>(user);
                *c->done = true;
                delete c;
            },
            ctx);

    if (renderer->beginFrame(swapChain)) {
        renderer->render(view);
        renderer->readPixels(0, 0, kDim, kDim, std::move(pd));
        renderer->endFrame();
    }
    engine->flushAndWait();

    engine->destroy(lightEntity);
    utils::EntityManager::get().destroy(lightEntity);
    engine->destroy(meshEntity);
    utils::EntityManager::get().destroy(meshEntity);
    engine->destroy(vb);
    engine->destroy(ib);
    engine->destroy(material);
    engine->destroy(ibl);
    engine->destroy(skybox);
    engine->destroyCameraComponent(cameraEntity);
    utils::EntityManager::get().destroy(cameraEntity);
    engine->destroy(scene);
    engine->destroy(view);
    engine->destroy(renderer);
    engine->destroy(swapChain);
    Engine::destroy(&engine);

    EXPECT_TRUE(readDone);
    result.storeOpNonePassCount = platform.storeOpNoneReadOnlyDepthPassCount();
    result.depth32fImageCount = platform.depth32fImageCount();
    result.enabledStoreOpNoneExtCount = platform.enabledStoreOpNoneExtensionCount();
    result.advertisedStoreOpNone = platform.deviceAdvertisedStoreOpNone();
    return result;
}

} // anonymous namespace

TEST(VulkanSsaoRenderingTest, ReadOnlyDepthFeedbackLoopEliminatesBlitDepthWithPixelParity) {
    utils::JobSystem js;
    js.adopt();
    filamat::MaterialBuilder::init();
    filamat::Package const pkg = filamat::MaterialBuilder()
            .name("ssao_test_mat")
            .targetApi(filamat::MaterialBuilder::TargetApi::VULKAN)
            .platform(filamat::MaterialBuilder::Platform::DESKTOP)
            .shading(Shading::LIT)
            .material(R"(
                void material(inout MaterialInputs material) {
                    prepareMaterial(material);
                    material.baseColor.rgb = vec3(0.8);
                    material.roughness = 0.8;
                }
            )")
            .build(js);
    filamat::MaterialBuilder::shutdown();
    js.emancipate();
    ASSERT_TRUE(pkg.isValid());

    SsaoRenderResult const withStoreNone =
            renderVulkanSsaoScene(/* hideStoreOpNone */ false, /* enableSsao */ true, pkg);
    SsaoRenderResult const withoutStoreNone =
            renderVulkanSsaoScene(/* hideStoreOpNone */ true, /* enableSsao */ true, pkg);
    SsaoRenderResult const withoutSsao =
            renderVulkanSsaoScene(/* hideStoreOpNone */ false, /* enableSsao */ false, pkg);

    ASSERT_FALSE(withStoreNone.pixels.empty());
    ASSERT_EQ(withStoreNone.pixels.size(), withoutStoreNone.pixels.size());
    ASSERT_EQ(withStoreNone.pixels.size(), withoutSsao.pixels.size());

    // Verify the fallback path uses zero STORE_OP_NONE render passes.
    EXPECT_EQ(withoutStoreNone.enabledStoreOpNoneExtCount, 0u);
    EXPECT_EQ(withoutStoreNone.storeOpNonePassCount, 0u);

    if (withStoreNone.advertisedStoreOpNone) {
        EXPECT_EQ(withStoreNone.enabledStoreOpNoneExtCount, 1u);
        EXPECT_GT(withStoreNone.storeOpNonePassCount, 0u);
        // Eliminating blitDepth avoids allocating the duplicate DEPTH32F attachment for SSAO.
        EXPECT_LT(withStoreNone.depth32fImageCount, withoutStoreNone.depth32fImageCount);
    }

    // Confirm SSAO actually alters the rendered image (preventing a vacuous parity comparison),
    // and verify exact pixel parity between read-only depth feedback loop and blitDepth fallback.
    uint32_t maxDiff = 0;
    size_t aoChangedBytes = 0;
    for (size_t i = 0; i < withStoreNone.pixels.size(); ++i) {
        uint32_t const diff = static_cast<uint32_t>(std::abs(
                int(withStoreNone.pixels[i]) - int(withoutStoreNone.pixels[i])));
        maxDiff = std::max(maxDiff, diff);
        if (withStoreNone.pixels[i] != withoutSsao.pixels[i]) {
            aoChangedBytes++;
        }
    }
    EXPECT_GT(aoChangedBytes, 0u);
    EXPECT_EQ(maxDiff, 0u);
}
#endif // FILAMENT_DRIVER_SUPPORTS_VULKAN
