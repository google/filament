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
#include "details/Texture.h"
#include "details/View.h"

#include "ds/DescriptorSet.h"
#include "ds/DescriptorSetLayout.h"

#include "generated/resources/materials.h"

#if defined(FILAMENT_SUPPORTS_OPENGL) && !defined(FILAMENT_USE_EXTERNAL_GLES3)
#include "opengl/OpenGLBlobCache.h"
#include "opengl/OpenGLDriver.h"
#include "opengl/ShaderCompilerService.h"
#endif

#include <private/filament/Variant.h>

#include <filament/Box.h>
#include <filament/Camera.h>
#include <filament/Engine.h>
#include <filament/IndexBuffer.h>
#include <filament/Material.h>
#include <filament/MaterialChunkType.h>
#include <filament/MaterialEnums.h>
#include <filament/MaterialInstance.h>
#include <filament/Options.h>
#include <filament/RenderableManager.h>
#include <filament/Renderer.h>
#include <filament/RenderTarget.h>
#include <filament/Scene.h>
#include <filament/Skybox.h>
#include <filament/SwapChain.h>
#include <filament/Texture.h>
#include <filament/TransformManager.h>
#include <filament/VertexBuffer.h>
#include <filament/View.h>
#include <filament/Viewport.h>

#include <filamat/MaterialBuilder.h>
#include <filamat/Package.h>

#include <filaflat/ChunkContainer.h>

#include <private/backend/PlatformFactory.h>

#include <backend/CallbackHandler.h>
#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#include <backend/Program.h>

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#include <filair/Format.h>
#endif
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#include <filair/Reader.h>
#endif

#include <utils/Entity.h>
#include <utils/EntityManager.h>
#include <utils/JobSystem.h>

#include <math/half.h>
#include <math/mat4.h>
#include <math/vec3.h>
#include <math/vec4.h>

#include <utils/Panic.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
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

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#if defined(FILAIR_ENABLE_GLSL) || defined(FILAIR_ENABLE_SPIRV)

struct MaterialBuilderScope {
    MaterialBuilderScope() { filamat::MaterialBuilder::init(); }
    ~MaterialBuilderScope() { filamat::MaterialBuilder::shutdown(); }
    MaterialBuilderScope(MaterialBuilderScope const&) = delete;
    MaterialBuilderScope& operator=(MaterialBuilderScope const&) = delete;
};

struct ScopedJobSystem {
    utils::JobSystem js;
    ScopedJobSystem() { js.adopt(); }
    ~ScopedJobSystem() { js.emancipate(); }
    ScopedJobSystem(ScopedJobSystem const&) = delete;
    ScopedJobSystem& operator=(ScopedJobSystem const&) = delete;
};

struct EngineDeleter {
    void operator()(Engine* e) const noexcept {
        if (e) {
            Engine::destroy(&e);
        }
    }
};

constexpr math::float3 kFullscreenQuadVertices[4] = {
    { -2.0f, -2.0f, 0.0f },
    {  2.0f, -2.0f, 0.0f },
    { -2.0f,  2.0f, 0.0f },
    {  2.0f,  2.0f, 0.0f },
};
constexpr uint16_t kQuadIndices[6] = { 0, 1, 2, 2, 1, 3 };

bool beginFrameWithRetry(Renderer* renderer, SwapChain* swapChain, Engine* engine) {
    for (int attempts = 0; !renderer->beginFrame(swapChain); attempts++) {
        if (attempts == 10) {
            ADD_FAILURE() << "beginFrame() keeps failing";
            return false;
        }
        engine->flushAndWait();
    }
    return true;
}

class OffscreenColorHarness {
public:
    OffscreenColorHarness(Engine& engine, math::float4 const skyboxColor,
            uint32_t const size = 16)
            : mEngine(engine),
              mSize(size) {
        mSwapChain = mEngine.createSwapChain(mSize, mSize);
        mRenderer = mEngine.createRenderer();
        mScene = mEngine.createScene();
        mSkybox = Skybox::Builder().color(skyboxColor).build(mEngine);
        mScene->setSkybox(mSkybox);

        utils::EntityManager& em = utils::EntityManager::get();
        mCameraEntity = em.create();
        mCamera = mEngine.createCamera(mCameraEntity);
        mCamera->setProjection(45.0, 1.0, 0.1, 100.0, Camera::Fov::VERTICAL);
        mCamera->lookAt({ 0.0, 0.0, 2.0 }, { 0.0, 0.0, 0.0 }, { 0.0, 1.0, 0.0 });

        mView = mEngine.createView();
        mView->setViewport({ 0, 0, mSize, mSize });
        mView->setScene(mScene);
        mView->setCamera(mCamera);
        mView->setPostProcessingEnabled(false);
        mView->setDithering(View::Dithering::NONE);
        mView->setAntiAliasing(View::AntiAliasing::NONE);
        mView->setShadowingEnabled(false);

        mVertexBuffer = VertexBuffer::Builder()
                .vertexCount(4)
                .bufferCount(1)
                .attribute(VertexAttribute::POSITION, 0, VertexBuffer::AttributeType::FLOAT3)
                .build(mEngine);
        mVertexBuffer->setBufferAt(mEngine, 0,
                VertexBuffer::BufferDescriptor(
                        kFullscreenQuadVertices, sizeof(kFullscreenQuadVertices)));
        mIndexBuffer = IndexBuffer::Builder()
                .indexCount(6)
                .bufferType(IndexBuffer::IndexType::USHORT)
                .build(mEngine);
        mIndexBuffer->setBuffer(mEngine,
                IndexBuffer::BufferDescriptor(kQuadIndices, sizeof(kQuadIndices)));

        mQuadEntity = em.create();
    }

    ~OffscreenColorHarness() {
        clearQuad();
        utils::EntityManager& em = utils::EntityManager::get();
        em.destroy(mQuadEntity);
        mEngine.destroy(mIndexBuffer);
        mEngine.destroy(mVertexBuffer);
        mEngine.destroy(mView);
        mEngine.destroy(mSkybox);
        mEngine.destroy(mScene);
        mEngine.destroyCameraComponent(mCameraEntity);
        em.destroy(mCameraEntity);
        mEngine.destroy(mRenderer);
        mEngine.destroy(mSwapChain);
    }

    OffscreenColorHarness(OffscreenColorHarness const&) = delete;
    OffscreenColorHarness& operator=(OffscreenColorHarness const&) = delete;

    void setQuadMaterial(MaterialInstance const* mi) {
        clearQuad();
        RenderableManager::Builder(1)
                .boundingBox({ { 0.0f, 0.0f, 0.0f }, { 2.0f, 2.0f, 0.1f } })
                .geometry(0, RenderableManager::PrimitiveType::TRIANGLES,
                        mVertexBuffer, mIndexBuffer, 0, 6)
                .material(0, mi)
                .culling(false)
                .castShadows(false)
                .receiveShadows(false)
                .build(mEngine, mQuadEntity);
        mScene->addEntity(mQuadEntity);
        mQuadAttached = true;
    }

    void clearQuad() {
        if (mQuadAttached) {
            mScene->remove(mQuadEntity);
            mEngine.destroy(mQuadEntity);
            mQuadAttached = false;
        }
    }

    bool renderFrameOnly() {
        if (!beginFrameWithRetry(mRenderer, mSwapChain, &mEngine)) {
            return false;
        }
        mRenderer->render(mView);
        mRenderer->endFrame();
        mEngine.flushAndWait();
        return true;
    }

    bool renderAndReadPixels(std::vector<uint8_t>& outRgba) {
        outRgba.assign(size_t(mSize) * size_t(mSize) * 4u, 0u);
        bool readbackDone = false;
        if (!beginFrameWithRetry(mRenderer, mSwapChain, &mEngine)) {
            return false;
        }
        mRenderer->render(mView);
        mRenderer->readPixels(0, 0, mSize, mSize,
                backend::PixelBufferDescriptor(outRgba.data(), outRgba.size(),
                        backend::PixelDataFormat::RGBA, backend::PixelDataType::UBYTE,
                        [](void*, size_t, void* user) {
                            *static_cast<bool*>(user) = true;
                        },
                        &readbackDone));
        mRenderer->endFrame();
        mEngine.flushAndWait();
        return readbackDone;
    }

    std::array<uint8_t, 4> pixelAt(std::vector<uint8_t> const& rgba,
            uint32_t const x, uint32_t const y) const {
        size_t const idx = (size_t(y) * size_t(mSize) + size_t(x)) * 4u;
        return { rgba[idx], rgba[idx + 1u], rgba[idx + 2u], rgba[idx + 3u] };
    }

private:
    Engine& mEngine;
    uint32_t mSize;
    SwapChain* mSwapChain = nullptr;
    Renderer* mRenderer = nullptr;
    Scene* mScene = nullptr;
    Skybox* mSkybox = nullptr;
    utils::Entity mCameraEntity;
    Camera* mCamera = nullptr;
    View* mView = nullptr;
    VertexBuffer* mVertexBuffer = nullptr;
    IndexBuffer* mIndexBuffer = nullptr;
    utils::Entity mQuadEntity;
    bool mQuadAttached = false;
};

#endif

#if defined(FILAMENT_SUPPORTS_OPENGL) && !defined(FILAMENT_USE_EXTERNAL_GLES3) && \
        defined(FILAIR_ENABLE_GLSL)

struct PlatformDeleter {
    void operator()(backend::Platform* p) const noexcept {
        if (p) {
            backend::PlatformFactory::destroy(&p);
        }
    }
};

class TestBlobStore {
public:
    struct Stats {
        uint64_t inserts = 0;
        uint64_t hits = 0;
        uint64_t misses = 0;
    };

    void insert(void const* key, size_t const keySize,
            void const* value, size_t const valueSize) {
        std::string keyStr(static_cast<char const*>(key), keySize);
        auto const* bytes = static_cast<uint8_t const*>(value);
        std::vector<uint8_t> blob(bytes, bytes + valueSize);
        std::lock_guard<std::mutex> const lock(mMutex);
        mBlobs[std::move(keyStr)] = std::move(blob);
        mStats.inserts++;
    }

    size_t retrieve(void const* key, size_t const keySize,
            void* value, size_t const valueSize) {
        std::string keyStr(static_cast<char const*>(key), keySize);
        std::lock_guard<std::mutex> const lock(mMutex);
        auto const it = mBlobs.find(keyStr);
        if (it == mBlobs.end()) {
            mStats.misses++;
            return 0u;
        }
        std::vector<uint8_t> const& blob = it->second;
        if (value != nullptr && valueSize >= blob.size()) {
            std::memcpy(value, blob.data(), blob.size());
            mStats.hits++;
        }
        return blob.size();
    }

    Stats snapshot() const {
        std::lock_guard<std::mutex> const lock(mMutex);
        return mStats;
    }

    static void attach(std::shared_ptr<TestBlobStore> const& store, backend::Platform& platform) {
        platform.setBlobFunc(
                [store](void const* key, size_t const keySize,
                        void const* value, size_t const valueSize) {
                    store->insert(key, keySize, value, valueSize);
                },
                [store](void const* key, size_t const keySize,
                        void* value, size_t const valueSize) -> size_t {
                    return store->retrieve(key, keySize, value, valueSize);
                });
    }

private:
    mutable std::mutex mMutex;
    std::unordered_map<std::string, std::vector<uint8_t>> mBlobs;
    Stats mStats;
};

#endif

#if (defined(FILAMENT_SUPPORTS_OPENGL) && !defined(FILAMENT_USE_EXTERNAL_GLES3) && \
        defined(FILAIR_ENABLE_GLSL)) || \
        (defined(FILAMENT_SUPPORTS_MOTION_VECTORS) && defined(FILAIR_ENABLE_GLSL) && \
                defined(FILAIR_ENABLE_SPIRV)) || \
        (defined(FILAMENT_DRIVER_SUPPORTS_VULKAN) && defined(FILAIR_ENABLE_SPIRV))

struct CapturedProgramStore {
    std::mutex mutex;
    std::vector<backend::Program> programs;

    void clear() {
        std::lock_guard<std::mutex> const lock(mutex);
        programs.clear();
    }
};

class ProgramCaptureMockDriver : public MockDriver {
public:
    explicit ProgramCaptureMockDriver(std::shared_ptr<CapturedProgramStore> store)
            : mStore(std::move(store)) {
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

    void createProgramR(backend::Handle<backend::HwProgram>,
            backend::Program&& program, utils::ImmutableCString&&) {
        std::lock_guard<std::mutex> const lock(mStore->mutex);
        mStore->programs.push_back(std::move(program));
    }

    backend::Dispatcher getDispatcher() const noexcept override {
        return backend::ConcreteDispatcher<ProgramCaptureMockDriver>::make();
    }

private:
    std::shared_ptr<CapturedProgramStore> mStore;
};

class ProgramCaptureMockPlatform : public backend::Platform {
public:
    explicit ProgramCaptureMockPlatform(std::shared_ptr<CapturedProgramStore> store)
            : mStore(std::move(store)) {}

    int getOSVersion() const noexcept override { return 0; }
    utils::CString getDeviceInfo(DeviceInfoType, backend::Driver*) const override { return {}; }
    backend::Driver* createDriver(void*, const DriverConfig&) override {
        return new ::testing::NiceMock<ProgramCaptureMockDriver>(mStore);
    }

private:
    std::shared_ptr<CapturedProgramStore> mStore;
};

#endif

#if defined(FILAMENT_SUPPORTS_MOTION_VECTORS) && defined(FILAIR_ENABLE_GLSL) && \
        defined(FILAIR_ENABLE_SPIRV)

constexpr math::float3 kUnitQuadVertices[4] = {
    { -0.5f, -0.5f, 0.0f },
    {  0.5f, -0.5f, 0.0f },
    { -0.5f,  0.5f, 0.0f },
    {  0.5f,  0.5f, 0.0f },
};

#endif
#endif // FILAMENT_SUPPORTS_UNIVERSAL_IR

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

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#if defined(FILAMENT_SUPPORTS_OPENGL) && !defined(FILAMENT_USE_EXTERNAL_GLES3) && \
        defined(FILAIR_ENABLE_GLSL)
TEST(Material, UirOpenGLBlobCacheWarmZeroRehydrationAndSpecConstFiltering) {
    MaterialBuilderScope const mbScope;

    filamat::Package uirPkg;
    {
        ScopedJobSystem jsScope;
        filamat::MaterialBuilder uirBuilder;
        uirBuilder.name("UirOpenGLBlobCacheTestMat")
                .shading(Shading::UNLIT)
                .blending(BlendingMode::OPAQUE)
                .platform(filamat::MaterialBuilder::Platform::DESKTOP)
                .targetApi(filamat::MaterialBuilder::TargetApi::OPENGL)
                .useUniversalIr(true, false)
                .constant("usedConst", filamat::MaterialBuilder::ConstantType::FLOAT, 1.0f)
                .constant("unusedConst", filamat::MaterialBuilder::ConstantType::FLOAT, 0.25f)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = vec4(materialConstants_usedConst, 0.0, 1.0, 1.0);
                    }
                )");
        uirPkg = uirBuilder.build(jsScope.js);
        ASSERT_TRUE(uirPkg.isValid());

        filaflat::ChunkContainer cc(uirPkg.getData(), uirPkg.getSize());
        ASSERT_TRUE(cc.parse());
        EXPECT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialUir));
        EXPECT_FALSE(cc.hasChunk(filamat::ChunkType::MaterialGlsl));
    }

    class InlineCallbackHandler final : public backend::CallbackHandler {
    public:
        void post(void* user, Callback const callback) override {
            callback(user);
        }
    };

    // Declared strictly BEFORE `engine` in callers so ~Engine() (which joins CompilerThreadPool
    // and terminates CallbackManager / ServiceThread) always finishes before barrier destruction,
    // even if an ASSERT_* inside waitForPendingPrograms returns early.
    struct ProgramDrainBarrier {
        InlineCallbackHandler cbHandler;
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
    };

    auto const waitForPendingPrograms = [](Engine& engine, OffscreenColorHarness& harness,
            ProgramDrainBarrier& barrier) {
        downcast(engine).getDriverApi().compilePrograms(backend::CompilerPriorityQueue::LOW,
                &barrier.cbHandler,
                [](void* user) {
                    auto* const b = static_cast<ProgramDrainBarrier*>(user);
                    std::lock_guard<std::mutex> const lock(b->mutex);
                    b->done = true;
                    b->cv.notify_one();
                },
                &barrier);
        engine.flush();
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        std::unique_lock<std::mutex> lock(barrier.mutex);
        while (!barrier.done) {
            if (barrier.cv.wait_for(lock, std::chrono::milliseconds(50),
                        [&]() { return barrier.done; })) {
                break;
            }
            ASSERT_LT(std::chrono::steady_clock::now(), deadline)
                    << "Timed out waiting for ShaderCompilerService pending programs";
            // In SYNCHRONOUS / ASYNCHRONOUS modes, ShaderCompilerService::tick() advances queued
            // programs on beginRenderPass().
            lock.unlock();
            ASSERT_TRUE(harness.renderFrameOnly());
            lock.lock();
        }
    };

    // Multi-worker-safe drain (supports CompilerThreadPool poolSize > 1 on ANGLE/PowerVR):
    // Pre-warm all Engine defaultMaterial precache + skybox binaries into `store` and tear down
    // the warm-up Engine so CompilerThreadPool::terminate() joins every worker after
    // tryCachingProgram() finishes. Subsequent passes hit the blob cache for every defaultMaterial
    // precache job (tryRetrievingProgram() completes store->retrieve() before
    // trySubmittingCallback(), skips rehydration, and skips tryCachingProgram()), so
    // waitForPendingPrograms() gives a strict multi-worker happens-before barrier with zero
    // background store/counter races.
    auto const prewarmEngineDefaults = [&](std::shared_ptr<TestBlobStore> const& store) {
        backend::Backend backendHint = backend::Backend::OPENGL;
        std::unique_ptr<backend::Platform, PlatformDeleter> platform(
                backend::PlatformFactory::create(&backendHint));
        ASSERT_NE(platform, nullptr);
        ASSERT_EQ(backendHint, backend::Backend::OPENGL);
        TestBlobStore::attach(store, *platform);

        ProgramDrainBarrier drainBarrier;
        std::unique_ptr<Engine, EngineDeleter> engine(Engine::Builder()
                .backend(Engine::Backend::OPENGL)
                .platform(platform.get())
                .feature("engine.enable_program_cache", false)
                .build());
        ASSERT_NE(engine, nullptr);

        OffscreenColorHarness harness(*engine, { 0.0f, 1.0f, 0.0f, 1.0f });
        ASSERT_TRUE(harness.renderFrameOnly());
        ASSERT_NO_FATAL_FAILURE(waitForPendingPrograms(*engine, harness, drainBarrier));
        engine->flushAndWait();
    };

    struct PassResult {
        uint64_t rehydrations = 0;
        uint64_t insertDelta = 0;
        uint64_t hitDelta = 0;
        std::vector<uint8_t> pixels;
        std::array<uint8_t, 4> centerPixel{};
    };

    auto const runPass = [&](std::shared_ptr<TestBlobStore> const& store,
            float const usedVal, float const unusedVal, PassResult& outResult) {
        backend::Backend backendHint = backend::Backend::OPENGL;
        std::unique_ptr<backend::Platform, PlatformDeleter> platform(
                backend::PlatformFactory::create(&backendHint));
        ASSERT_NE(platform, nullptr);
        ASSERT_EQ(backendHint, backend::Backend::OPENGL);
        TestBlobStore::attach(store, *platform);

        ProgramDrainBarrier drainBarrier;
        std::unique_ptr<Engine, EngineDeleter> engine(Engine::Builder()
                .backend(Engine::Backend::OPENGL)
                .platform(platform.get())
                .feature("engine.enable_program_cache", false)
                .build());
        ASSERT_NE(engine, nullptr);

        OffscreenColorHarness harness(*engine, { 0.0f, 1.0f, 0.0f, 1.0f });
        ASSERT_TRUE(harness.renderFrameOnly());
        ASSERT_NO_FATAL_FAILURE(waitForPendingPrograms(*engine, harness, drainBarrier));
        engine->flushAndWait();

        backend::ShaderCompilerService::resetGlslRehydrationCountForTesting();
        TestBlobStore::Stats const before = store->snapshot();

        Material* uirMat = Material::Builder()
                .package(uirPkg.getData(), uirPkg.getSize())
                .constant("usedConst", usedVal)
                .constant("unusedConst", unusedVal)
                .build(*engine);
        ASSERT_NE(uirMat, nullptr);
        EXPECT_TRUE(downcast(uirMat)->getMaterialParser().hasUniversalIr());

        harness.setQuadMaterial(uirMat->getDefaultInstance());
        ASSERT_TRUE(harness.renderAndReadPixels(outResult.pixels));

        outResult.rehydrations =
                backend::ShaderCompilerService::getGlslRehydrationCountForTesting();
        TestBlobStore::Stats const after = store->snapshot();
        outResult.insertDelta = after.inserts - before.inserts;
        outResult.hitDelta = after.hits - before.hits;
        outResult.centerPixel = harness.pixelAt(outResult.pixels, 8u, 8u);

        harness.clearQuad();
        engine->destroy(uirMat);
        engine->flushAndWait();
    };

    auto store = std::make_shared<TestBlobStore>();
    ASSERT_NO_FATAL_FAILURE(prewarmEngineDefaults(store));

    PassResult coldPass;
    ASSERT_NO_FATAL_FAILURE(runPass(store, 1.0f, 0.25f, coldPass));
    EXPECT_GE(coldPass.insertDelta, 1u);
    EXPECT_EQ(coldPass.hitDelta, 0u);
    EXPECT_GE(coldPass.rehydrations, 2u);
    EXPECT_EQ(coldPass.centerPixel, (std::array<uint8_t, 4>{ 255u, 0u, 255u, 255u }));

    PassResult warmPass;
    ASSERT_NO_FATAL_FAILURE(runPass(store, 1.0f, 0.25f, warmPass));
    EXPECT_GE(warmPass.hitDelta, 1u);
    EXPECT_EQ(warmPass.insertDelta, 0u);
    EXPECT_EQ(warmPass.rehydrations, 0u);
    EXPECT_EQ(warmPass.pixels, coldPass.pixels);

    PassResult unusedMutatedPass;
    ASSERT_NO_FATAL_FAILURE(runPass(store, 1.0f, 999.5f, unusedMutatedPass));
    EXPECT_GE(unusedMutatedPass.hitDelta, 1u);
    EXPECT_EQ(unusedMutatedPass.insertDelta, 0u);
    EXPECT_EQ(unusedMutatedPass.rehydrations, 0u);
    EXPECT_EQ(unusedMutatedPass.pixels, coldPass.pixels);

    PassResult usedMutatedPass;
    ASSERT_NO_FATAL_FAILURE(runPass(store, 0.0f, 999.5f, usedMutatedPass));
    EXPECT_EQ(usedMutatedPass.hitDelta, 0u);
    EXPECT_GE(usedMutatedPass.insertDelta, 1u);
    EXPECT_GE(usedMutatedPass.rehydrations, 2u);
    EXPECT_EQ(usedMutatedPass.centerPixel, (std::array<uint8_t, 4>{ 0u, 0u, 255u, 255u }));
}

namespace {

// Minimal self-contained 8-byte-aligned UIR package containing:
//   Entry 0: Vertex shader using BuiltIn::ViewIndex WITHOUT FEAT_USES_MULTIVIEW
//   Entry 1: Vertex shader using BuiltIn::ViewIndex WITH FEAT_USES_MULTIVIEW
//   Entry 2: Valid minimal vertex shader (`gl_Position = vec4(0.0);`)
//   Entry 3: Corrupt fragment shader (invalid opcode 0xFF; parses cleanly, fails rehydration)
std::shared_ptr<const filair::UirPackageView> buildSyntheticGlTestUirPackage() {
    struct OwnedUirPackage {
        std::vector<uint64_t> storage;
        filair::UirPackageView view;
    };

    constexpr uint8_t kSpvStorageClassInput = 1u;
    constexpr uint8_t kSpvStorageClassOutput = 3u;
    constexpr uint8_t kSpvStorageClassFunction = 7u;
    constexpr uint16_t kSpvBuiltInPosition = 0u;
    constexpr uint16_t kSpvBuiltInViewIndex = 4440u;

    std::vector<uint8_t> buf(sizeof(filair::UirHeader), 0u);
    auto padTo = [&](size_t const align) {
        while ((buf.size() & (align - 1u)) != 0u) {
            buf.push_back(0u);
        }
    };
    auto appendBytes = [&](void const* data, size_t const size) {
        if (size == 0u) {
            return;
        }
        auto const* bytes = static_cast<uint8_t const*>(data);
        buf.insert(buf.end(), bytes, bytes + size);
    };
    auto appendU32 = [&](uint32_t const v) { appendBytes(&v, sizeof(v)); };
    auto appendU64 = [&](uint64_t const v) { appendBytes(&v, sizeof(v)); };

    // Stored types (starting at kMaterialTypeBase):
    //   +0: Pointer(Output, TYPE_VEC4)
    //   +1: Pointer(Input, TYPE_INT)
    //   +2: Pointer(Function, TYPE_INT)
    constexpr uint16_t kPtrOutVec4 = filair::kMaterialTypeBase + 0u;
    constexpr uint16_t kPtrInInt = filair::kMaterialTypeBase + 1u;
    constexpr uint16_t kPtrFnInt = filair::kMaterialTypeBase + 2u;
    filair::TypeRecord const types[3] = {
        { uint8_t(filair::TypeKind::Pointer), kSpvStorageClassOutput, 0u, filair::TF_NONE,
          filair::TYPE_VEC4, 0u },
        { uint8_t(filair::TypeKind::Pointer), kSpvStorageClassInput, 0u, filair::TF_NONE,
          filair::TYPE_INT, 0u },
        { uint8_t(filair::TypeKind::Pointer), kSpvStorageClassFunction, 0u, filair::TF_NONE,
          filair::TYPE_INT, 0u },
    };

    // Shared globals: SGLOB_POSITION (bit 0) and SGLOB_VIEW_INDEX (bit 5).
    filair::GlobalRecord gPos{};
    gPos.storageClass = kSpvStorageClassOutput;
    gPos.setBuiltIn(kSpvBuiltInPosition);
    gPos.precClass = uint8_t(filair::PrecisionClass::High32);
    gPos.valueTypeId = filair::TYPE_VEC4;
    gPos.ptrTypeId = kPtrOutVec4;
    gPos.flags = filair::GF_HAS_BUILTIN;

    filair::GlobalRecord gView{};
    gView.storageClass = kSpvStorageClassInput;
    gView.setBuiltIn(kSpvBuiltInViewIndex);
    gView.precClass = uint8_t(filair::PrecisionClass::High32);
    gView.valueTypeId = filair::TYPE_INT;
    gView.ptrTypeId = kPtrInInt;
    gView.flags = filair::GF_HAS_BUILTIN;

    filair::GlobalRecord const globals[2] = { gPos, gView };
    uint64_t const sharedGlobalMask =
            (1ull << filair::SGLOB_POSITION) | (1ull << filair::SGLOB_VIEW_INDEX);
    uint16_t const ifaceGlobals[2] = { filair::SGLOB_POSITION, filair::SGLOB_VIEW_INDEX };

    // Entries: 0 = ViewIndex without FEAT_USES_MULTIVIEW, 1 = ViewIndex with FEAT_USES_MULTIVIEW,
    // 2 = valid plain VS, 3 = corrupt FS.
    filair::EntryRecord entries[4]{};
    // Entry 0: ViewIndex VS, FEAT_NONE
    entries[0].shaderModel = 1u;
    entries[0].stage = 0u;
    entries[0].variant = 0u;
    entries[0].supportedApiMask = uint8_t(filair::API_OPENGL);
    entries[0].rootFuncId = 0u;
    entries[0].ifaceCount = 2u;
    entries[0].ifaceStart = 0u;
    entries[0].featureFlags = filair::FEAT_NONE;
    entries[0].auxMetaIdx = 0xFFFFu;
    entries[0].contentHash32 = 1u;
    // Entry 1: ViewIndex VS, FEAT_USES_MULTIVIEW
    entries[1] = entries[0];
    entries[1].variant = 1u;
    entries[1].featureFlags = filair::FEAT_USES_MULTIVIEW;
    entries[1].contentHash32 = 2u;
    // Entry 2: plain valid VS
    entries[2].shaderModel = 1u;
    entries[2].stage = 0u;
    entries[2].variant = 2u;
    entries[2].supportedApiMask = uint8_t(filair::API_OPENGL);
    entries[2].rootFuncId = 1u;
    entries[2].ifaceCount = 1u;
    entries[2].ifaceStart = 0u;
    entries[2].featureFlags = filair::FEAT_NONE;
    entries[2].auxMetaIdx = 0xFFFFu;
    entries[2].contentHash32 = 3u;
    // Entry 3: corrupt FS (invalid opcode 0xFF)
    entries[3].shaderModel = 1u;
    entries[3].stage = 1u;
    entries[3].variant = 0u;
    entries[3].supportedApiMask = uint8_t(filair::API_OPENGL);
    entries[3].rootFuncId = 2u;
    entries[3].ifaceCount = 0u;
    entries[3].ifaceStart = 0u;
    entries[3].featureFlags = filair::FEAT_NONE;
    entries[3].auxMetaIdx = 0xFFFFu;
    entries[3].contentHash32 = 4u;

    // Functions & locals:
    //   func 0: localVarCount=1 (lv 0 = int), rootBlock=0
    //   func 1: localVarCount=0, rootBlock=1
    //   func 2: localVarCount=0, rootBlock=2
    filair::FuncRecord const funcs[3] = {
        { filair::TYPE_VOID, 0u, filair::FUNC_ENTRY, 0u, 1u, 0u, 1u },
        { filair::TYPE_VOID, 0u, filair::FUNC_ENTRY, 0u, 0u, 1u, 2u },
        { filair::TYPE_VOID, 0u, filair::FUNC_ENTRY, 0u, 0u, 2u, 3u },
    };
    filair::LocalVarDecl const locals[1] = {
        { filair::TYPE_INT, kPtrFnInt, uint8_t(filair::PrecisionClass::High32),
          filair::LVF_LOCAL, { 0u, 0u } },
    };

    // Bytecode streams:
    //   Block 0: _l0 = ViewIndex; gl_Position = vec4(0.0);
    //   Block 1: gl_Position = vec4(0.0);
    //   Block 2: invalid opcode 0xFF
    uint8_t const opcodes[] = {
        // Block 0 (4 ops, opStart=0, opndStart=0)
        uint8_t(filair::IrOp::StmtStoreLocal),
        uint8_t(filair::IrOp::ExprLoadGlobal),
        uint8_t(filair::IrOp::StmtStoreGlobal),
        uint8_t(filair::IrOp::ExprConst),
        // Block 1 (2 ops, opStart=4, opndStart=4)
        uint8_t(filair::IrOp::StmtStoreGlobal),
        uint8_t(filair::IrOp::ExprConst),
        // Block 2 (1 op, opStart=6, opndStart=6)
        0xFFu,
    };
    uint8_t const operands[] = {
        // Block 0: lv=0, (SGLOB_VIEW_INDEX << 2) | High32, gid=SGLOB_POSITION, CONST_VEC4_0 << 1
        0u,
        uint8_t(filair::SGLOB_VIEW_INDEX << 2u),
        uint8_t(filair::SGLOB_POSITION),
        uint8_t(filair::CONST_VEC4_0 << 1u),
        // Block 1: gid=SGLOB_POSITION, CONST_VEC4_0 << 1
        uint8_t(filair::SGLOB_POSITION),
        uint8_t(filair::CONST_VEC4_0 << 1u),
    };
    filair::RawBlockRecord const blocks[3] = {
        { 0u, 4u, 0u, 0u, 0u },
        { 4u, 2u, 0u, 0u, 4u },
        { 6u, 1u, 0u, 0u, 6u },
    };

    filair::UirHeader hdr{};
    hdr.magic = filair::UIR_MAGIC;
    hdr.irVersion = filair::UIR_VERSION;
    hdr.flags = filair::HDR_NONE;
    hdr.supportedApiMask = filair::API_OPENGL;
    hdr.shaderModelMask = 0x3u;
    hdr.entryCount = 4u;
    hdr.uniqueFuncCount = 3u;
    hdr.typeCount = filair::kMaterialTypeBase + 3u;
    hdr.constCount = filair::kBuiltinConstCount;
    hdr.globalCount = filair::kMaterialGlobalBase;

    hdr.sections[filair::SEC_STRINGS] = { uint32_t(buf.size()), 0u };

    padTo(4u);
    hdr.sections[filair::SEC_TYPES].byteOffset = uint32_t(buf.size());
    appendU32(0u);
    appendU32(3u);
    appendBytes(types, sizeof(types));
    hdr.sections[filair::SEC_TYPES].countOrByteLen =
            uint32_t(buf.size()) - hdr.sections[filair::SEC_TYPES].byteOffset;

    padTo(4u);
    hdr.sections[filair::SEC_CONSTS].byteOffset = uint32_t(buf.size());
    appendU32(0u);
    appendU32(0u);
    hdr.sections[filair::SEC_CONSTS].countOrByteLen =
            uint32_t(buf.size()) - hdr.sections[filair::SEC_CONSTS].byteOffset;

    padTo(4u);
    hdr.sections[filair::SEC_GLOBALS].byteOffset = uint32_t(buf.size());
    appendU64(sharedGlobalMask);
    appendU32(2u);
    appendBytes(globals, sizeof(globals));
    appendBytes(ifaceGlobals, sizeof(ifaceGlobals));
    hdr.sections[filair::SEC_GLOBALS].countOrByteLen =
            uint32_t(buf.size()) - hdr.sections[filair::SEC_GLOBALS].byteOffset;

    padTo(8u);
    hdr.sections[filair::SEC_ENTRIES].byteOffset = uint32_t(buf.size());
    appendBytes(entries, sizeof(entries));
    hdr.sections[filair::SEC_ENTRIES].countOrByteLen = sizeof(entries);

    padTo(4u);
    hdr.sections[filair::SEC_FUNCS].byteOffset = uint32_t(buf.size());
    appendBytes(funcs, sizeof(funcs));
    appendBytes(locals, sizeof(locals));
    hdr.sections[filair::SEC_FUNCS].countOrByteLen =
            uint32_t(buf.size()) - hdr.sections[filair::SEC_FUNCS].byteOffset;

    padTo(4u);
    hdr.sections[filair::SEC_BLOCKS].byteOffset = uint32_t(buf.size());
    appendBytes(blocks, sizeof(blocks));
    hdr.sections[filair::SEC_BLOCKS].countOrByteLen = sizeof(blocks);

    hdr.sections[filair::SEC_OPCODES] = { uint32_t(buf.size()), uint32_t(sizeof(opcodes)) };
    appendBytes(opcodes, sizeof(opcodes));

    hdr.sections[filair::SEC_TYPETAGS] = { uint32_t(buf.size()), 0u };

    hdr.sections[filair::SEC_OPERANDS] = { uint32_t(buf.size()), uint32_t(sizeof(operands)) };
    appendBytes(operands, sizeof(operands));

    std::memcpy(buf.data(), &hdr, sizeof(hdr));

    auto owner = std::make_shared<OwnedUirPackage>();
    owner->storage.assign((buf.size() + 7u) / 8u, 0ull);
    std::memcpy(owner->storage.data(), buf.data(), buf.size());
    bool const ok = owner->view.parse(
            reinterpret_cast<uint8_t const*>(owner->storage.data()), buf.size());
    EXPECT_TRUE(ok);
    return std::shared_ptr<const filair::UirPackageView>(owner, &owner->view);
}

struct ScopedStandaloneOpenGLDriver {
    std::unique_ptr<backend::Platform, PlatformDeleter> platform;
    backend::Driver* rawDriver = nullptr;
    backend::OpenGLDriver* driver = nullptr;

    explicit ScopedStandaloneOpenGLDriver(std::shared_ptr<TestBlobStore> const& store) {
        backend::Backend hint = backend::Backend::OPENGL;
        platform.reset(backend::PlatformFactory::create(&hint));
        if (!platform || hint != backend::Backend::OPENGL) {
            return;
        }
        if (store) {
            TestBlobStore::attach(store, *platform);
        }
        rawDriver = platform->createDriver(nullptr, {});
        driver = static_cast<backend::OpenGLDriver*>(rawDriver);
    }

    ~ScopedStandaloneOpenGLDriver() {
        if (rawDriver) {
            rawDriver->terminate();
            delete rawDriver;
            rawDriver = nullptr;
            driver = nullptr;
        }
    }

    ScopedStandaloneOpenGLDriver(ScopedStandaloneOpenGLDriver const&) = delete;
    ScopedStandaloneOpenGLDriver& operator=(ScopedStandaloneOpenGLDriver const&) = delete;
};

} // namespace

TEST(Material, UirOpenGLMultiviewGatingParityWithoutFeatureFlag) {
    auto const pkg = buildSyntheticGlTestUirPackage();
    ASSERT_TRUE(pkg->valid());

    auto store = std::make_shared<TestBlobStore>();
    ScopedStandaloneOpenGLDriver glEnv(store);
    ASSERT_NE(glEnv.platform, nullptr);
    ASSERT_NE(glEnv.driver, nullptr);

    auto makeProgram = [&](uint32_t const entryIdx, bool const progMultiview,
            int32_t const eyeCount) {
        backend::Program p;
        p.multiview(progMultiview);
        p.shaderIr(backend::ShaderStage::VERTEX,
                backend::Program::StageIrRef{ pkg, entryIdx, 0x1000ull + entryIdx });
        utils::FixedCapacityVector<backend::Program::SpecializationConstant> sc(9u);
        for (size_t i = 0; i < sc.size(); ++i) {
            sc[i] = int32_t(0);
        }
        // Index 8 == ReservedSpecializationConstants::CONFIG_STEREO_EYE_COUNT.
        sc[8] = eyeCount;
        p.specializationConstants(std::move(sc));
        return p;
    };

    auto sameKey = [](backend::BlobCacheKey const& a, backend::BlobCacheKey const& b) {
        return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size()) == 0;
    };

    auto shaderSourceOf = [](backend::Program::ShaderSource const& src) -> std::string_view {
        auto const& vs = src[size_t(backend::ShaderStage::VERTEX)];
        return vs.empty() ? std::string_view{}
                          : std::string_view(reinterpret_cast<char const*>(vs.data()),
                                    vs.size() - 1u);
    };

    // Case A: Synthetic ViewIndex WITHOUT FEAT_USES_MULTIVIEW and program.isMultiview() == false.
    // Both OpenGLBlobCache::retrieve() and ShaderCompilerService::compileShaders() must ignore
    // CONFIG_STEREO_EYE_COUNT so cache-key flags and rehydrated GLSL never diverge.
    {
        auto const res2 = backend::ShaderCompilerService::compileShadersForTesting(
                *glEnv.driver, makeProgram(0u, /*progMultiview=*/false, /*eyeCount=*/2));
        auto const res4 = backend::ShaderCompilerService::compileShadersForTesting(
                *glEnv.driver, makeProgram(0u, /*progMultiview=*/false, /*eyeCount=*/4));
        EXPECT_TRUE(res2.blobCacheKey);
        EXPECT_TRUE(res4.blobCacheKey);
        EXPECT_TRUE(sameKey(res2.blobCacheKey, res4.blobCacheKey));
        EXPECT_FALSE(res2.rehydrationFailed);
        EXPECT_FALSE(res4.rehydrationFailed);
        std::string_view const glsl2 = shaderSourceOf(res2.shaderSourceCode);
        std::string_view const glsl4 = shaderSourceOf(res4.shaderSourceCode);
        EXPECT_NE(glsl2.find("gl_ViewID_OVR"), std::string_view::npos) << glsl2;
        EXPECT_NE(glsl2.find("layout(num_views = 2) in;\n"), std::string_view::npos) << glsl2;
        EXPECT_EQ(glsl4.find("layout(num_views = 4) in;\n"), std::string_view::npos) << glsl4;
        EXPECT_EQ(glsl2, glsl4);
    }

    // Case B: program.isMultiview() == true (even without FEAT_USES_MULTIVIEW) propagates
    // CONFIG_STEREO_EYE_COUNT into both the blob cache key and rehydrated num_views.
    {
        auto const res2 = backend::ShaderCompilerService::compileShadersForTesting(
                *glEnv.driver, makeProgram(0u, /*progMultiview=*/true, /*eyeCount=*/2));
        auto const res4 = backend::ShaderCompilerService::compileShadersForTesting(
                *glEnv.driver, makeProgram(0u, /*progMultiview=*/true, /*eyeCount=*/4));
        EXPECT_TRUE(res2.blobCacheKey);
        EXPECT_TRUE(res4.blobCacheKey);
        EXPECT_FALSE(sameKey(res2.blobCacheKey, res4.blobCacheKey));
        EXPECT_FALSE(res2.rehydrationFailed);
        EXPECT_FALSE(res4.rehydrationFailed);
        std::string_view const glsl2 = shaderSourceOf(res2.shaderSourceCode);
        std::string_view const glsl4 = shaderSourceOf(res4.shaderSourceCode);
        EXPECT_NE(glsl2.find("layout(num_views = 2) in;\n"), std::string_view::npos) << glsl2;
        EXPECT_NE(glsl4.find("layout(num_views = 4) in;\n"), std::string_view::npos) << glsl4;
    }

    // Case C: FEAT_USES_MULTIVIEW set on the UIR entry (even with program.isMultiview() == false)
    // propagates CONFIG_STEREO_EYE_COUNT into both the blob cache key and rehydrated num_views.
    {
        auto const res2 = backend::ShaderCompilerService::compileShadersForTesting(
                *glEnv.driver, makeProgram(1u, /*progMultiview=*/false, /*eyeCount=*/2));
        auto const res4 = backend::ShaderCompilerService::compileShadersForTesting(
                *glEnv.driver, makeProgram(1u, /*progMultiview=*/false, /*eyeCount=*/4));
        EXPECT_TRUE(res2.blobCacheKey);
        EXPECT_TRUE(res4.blobCacheKey);
        EXPECT_FALSE(sameKey(res2.blobCacheKey, res4.blobCacheKey));
        EXPECT_FALSE(res2.rehydrationFailed);
        EXPECT_FALSE(res4.rehydrationFailed);
        std::string_view const glsl2 = shaderSourceOf(res2.shaderSourceCode);
        std::string_view const glsl4 = shaderSourceOf(res4.shaderSourceCode);
        EXPECT_NE(glsl2.find("layout(num_views = 2) in;\n"), std::string_view::npos) << glsl2;
        EXPECT_NE(glsl4.find("layout(num_views = 4) in;\n"), std::string_view::npos) << glsl4;
    }
}

TEST(Material, UirOpenGLFailRehydrationCleansUpShaders) {
    auto const pkg = buildSyntheticGlTestUirPackage();
    ASSERT_TRUE(pkg->valid());
    auto const invalidPkg = std::make_shared<const filair::UirPackageView>();
    ASSERT_FALSE(invalidPkg->valid());

    auto store = std::make_shared<TestBlobStore>();
    ScopedStandaloneOpenGLDriver glEnv(store);
    ASSERT_NE(glEnv.platform, nullptr);
    ASSERT_NE(glEnv.driver, nullptr);

    constexpr char const* kLegacyVs =
            "#version 410 core\nvoid main() { gl_Position = vec4(0.0); }\n";

    auto verifyFailCleanup = [&](char const* label, backend::Program&& prog) {
        SCOPED_TRACE(label);
        // Drain any pre-existing GL errors and snapshot live shader & program handles in a
        // bounded window around freshly probed IDs (safe even on drivers with large handle IDs).
        while (glGetError() != GL_NO_ERROR) {
        }
        GLuint const shProbe = glCreateShader(GL_VERTEX_SHADER);
        ASSERT_NE(shProbe, 0u);
        glDeleteShader(shProbe);
        GLuint const shMin = (shProbe > 32u) ? (shProbe - 32u) : 1u;
        GLuint const shMax = (shProbe <= 0xFFFFFFFFu - 32u) ? (shProbe + 32u) : 0xFFFFFFFFu;
        std::vector<bool> liveShBefore(size_t(shMax - shMin) + 1u, false);
        for (GLuint id = shMin; id <= shMax; ++id) {
            liveShBefore[size_t(id - shMin)] = (glIsShader(id) == GL_TRUE);
            if (id == shMax) {
                break;
            }
        }

        GLuint const progProbe = glCreateProgram();
        ASSERT_NE(progProbe, 0u);
        glDeleteProgram(progProbe);
        GLuint const progMin = (progProbe > 32u) ? (progProbe - 32u) : 1u;
        GLuint const progMax = (progProbe <= 0xFFFFFFFFu - 32u) ? (progProbe + 32u) : 0xFFFFFFFFu;
        std::vector<bool> liveProgBefore(size_t(progMax - progMin) + 1u, false);
        for (GLuint id = progMin; id <= progMax; ++id) {
            liveProgBefore[size_t(id - progMin)] = (glIsProgram(id) == GL_TRUE);
            if (id == progMax) {
                break;
            }
        }

        TestBlobStore::Stats const before = store->snapshot();
        auto const res = backend::ShaderCompilerService::compileShadersForTesting(
                *glEnv.driver, std::move(prog), /*runLinkAndCache=*/true);

        EXPECT_TRUE(res.rehydrationFailed);
        for (GLuint const sh : res.shadersAfterCompile) {
            EXPECT_EQ(sh, 0u);
        }
        EXPECT_FALSE(res.linked);
        EXPECT_EQ(store->snapshot().inserts, before.inserts);
        for (GLuint id = shMin; id <= shMax; ++id) {
            if (!liveShBefore[size_t(id - shMin)]) {
                EXPECT_EQ(glIsShader(id), GL_FALSE) << "leaked GL shader id=" << id;
            }
            if (id == shMax) {
                break;
            }
        }
        for (GLuint id = progMin; id <= progMax; ++id) {
            if (!liveProgBefore[size_t(id - progMin)]) {
                EXPECT_EQ(glIsProgram(id), GL_FALSE) << "leaked GL program id=" << id;
            }
            if (id == progMax) {
                break;
            }
        }
        EXPECT_EQ(glGetError(), GLenum(GL_NO_ERROR));
    };

    // 1. Valid legacy VS compiles into gl.shaders[VERTEX], then corrupt UIR FS fails rehydration.
    {
        backend::Program p;
        p.shader(backend::ShaderStage::VERTEX, kLegacyVs, std::strlen(kLegacyVs) + 1u);
        p.shaderIr(backend::ShaderStage::FRAGMENT,
                backend::Program::StageIrRef{ pkg, 3u, 0xF001ull });
        verifyFailCleanup("legacy VS + corrupt UIR FS", std::move(p));
    }

    // 2. Valid UIR VS rehydrates & compiles into gl.shaders[VERTEX], then corrupt UIR FS fails.
    {
        backend::Program p;
        p.shaderIr(backend::ShaderStage::VERTEX,
                backend::Program::StageIrRef{ pkg, 2u, 0xF002ull });
        p.shaderIr(backend::ShaderStage::FRAGMENT,
                backend::Program::StageIrRef{ pkg, 3u, 0xF003ull });
        verifyFailCleanup("UIR VS + corrupt UIR FS", std::move(p));
    }

    // 3. Valid UIR VS + out-of-bounds entryIndex on UIR FS.
    {
        backend::Program p;
        p.shaderIr(backend::ShaderStage::VERTEX,
                backend::Program::StageIrRef{ pkg, 2u, 0xF004ull });
        p.shaderIr(backend::ShaderStage::FRAGMENT,
                backend::Program::StageIrRef{ pkg, 99u, 0xF005ull });
        verifyFailCleanup("UIR VS + OOB entryIndex FS", std::move(p));
    }

    // 4. Valid UIR VS + unparsed (!valid()) UirPackageView on UIR FS.
    {
        backend::Program p;
        p.shaderIr(backend::ShaderStage::VERTEX,
                backend::Program::StageIrRef{ pkg, 2u, 0xF006ull });
        p.shaderIr(backend::ShaderStage::FRAGMENT,
                backend::Program::StageIrRef{ invalidPkg, 0u, 0xF007ull });
        verifyFailCleanup("UIR VS + invalid package FS", std::move(p));
    }
}

TEST(Material, UirOpenGLSpecializationConstantsOver64HeapFallback) {
    MaterialBuilderScope const mbScope;

    constexpr size_t kUserConstCount = 64u;
    filamat::Package pkg;
    {
        ScopedJobSystem jsScope;
        filamat::MaterialBuilder builder;
        builder.name("UirOver64SpecConstsMat")
                .shading(Shading::UNLIT)
                .blending(BlendingMode::OPAQUE)
                .platform(filamat::MaterialBuilder::Platform::DESKTOP)
                .targetApi(filamat::MaterialBuilder::TargetApi::OPENGL)
                .useUniversalIr(true, false);
        for (size_t i = 0; i < kUserConstCount; ++i) {
            std::string const cname = "c" + std::to_string(i);
            builder.constant(cname.c_str(), filamat::MaterialBuilder::ConstantType::FLOAT, 0.0f);
        }
        builder.material(R"(
            void material(inout MaterialInputs material) {
                prepareMaterial(material);
                material.baseColor = vec4(materialConstants_c0, materialConstants_c63, 0.0, 1.0);
            }
        )");
        pkg = builder.build(jsScope.js);
        ASSERT_TRUE(pkg.isValid());

        filaflat::ChunkContainer cc(pkg.getData(), pkg.getSize());
        ASSERT_TRUE(cc.parse());
        EXPECT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialUir));
        EXPECT_FALSE(cc.hasChunk(filamat::ChunkType::MaterialGlsl));
    }

    // Confirm the built Program genuinely exceeds ShaderCompilerService's stackOverrides[64].
    {
        auto captured = std::make_shared<CapturedProgramStore>();
        ProgramCaptureMockPlatform mockPlatform(captured);
        std::unique_ptr<Engine, EngineDeleter> mockEngine(Engine::Builder()
                .backend(Engine::Backend::OPENGL)
                .platform(&mockPlatform)
                .feature("engine.enable_program_cache", false)
                .build());
        ASSERT_NE(mockEngine, nullptr);

        Material* const mat = Material::Builder()
                .package(pkg.getData(), pkg.getSize())
                .constant("c0", 1.0f)
                .constant("c63", 1.0f)
                .build(*mockEngine);
        ASSERT_NE(mat, nullptr);
        mockEngine->flushAndWait();
        captured->clear();
        downcast(mat)->getPrograms().prepareProgram(downcast(*mockEngine).getDriverApi(),
                Variant{ 0 }, DynamicSpecConstKey{ 0 }, backend::CompilerPriorityQueue::HIGH);
        mockEngine->flushAndWait();

        {
            std::lock_guard<std::mutex> const lock(captured->mutex);
            ASSERT_EQ(captured->programs.size(), 1u);
            EXPECT_GT(captured->programs[0].getSpecializationConstants().size(), 64u);
        }
        mockEngine->destroy(mat);
        mockEngine->flushAndWait();
    }

    // Live OpenGL rendering proving both low (< 64) and high (>= 64) specialization constant
    // overrides survive the heapOverrides fallback path in ShaderCompilerService::compileShaders().
    {
        std::unique_ptr<Engine, EngineDeleter> engine(Engine::Builder()
                .backend(Engine::Backend::OPENGL)
                .feature("engine.enable_program_cache", false)
                .build());
        ASSERT_NE(engine, nullptr);

        Material* const matHighOnly = Material::Builder()
                .package(pkg.getData(), pkg.getSize())
                .constant("c0", 0.0f)
                .constant("c63", 1.0f)
                .build(*engine);
        Material* const matLowOnly = Material::Builder()
                .package(pkg.getData(), pkg.getSize())
                .constant("c0", 1.0f)
                .constant("c63", 0.0f)
                .build(*engine);
        Material* const matBoth = Material::Builder()
                .package(pkg.getData(), pkg.getSize())
                .constant("c0", 1.0f)
                .constant("c63", 1.0f)
                .build(*engine);
        ASSERT_NE(matHighOnly, nullptr);
        ASSERT_NE(matLowOnly, nullptr);
        ASSERT_NE(matBoth, nullptr);

        OffscreenColorHarness harness(*engine, { 0.0f, 0.0f, 1.0f, 1.0f });
        std::vector<uint8_t> pixels;

        harness.setQuadMaterial(matHighOnly->getDefaultInstance());
        ASSERT_TRUE(harness.renderAndReadPixels(pixels));
        EXPECT_EQ(harness.pixelAt(pixels, 8u, 8u), (std::array<uint8_t, 4>{ 0u, 255u, 0u, 255u }));

        harness.setQuadMaterial(matLowOnly->getDefaultInstance());
        ASSERT_TRUE(harness.renderAndReadPixels(pixels));
        EXPECT_EQ(harness.pixelAt(pixels, 8u, 8u), (std::array<uint8_t, 4>{ 255u, 0u, 0u, 255u }));

        harness.setQuadMaterial(matBoth->getDefaultInstance());
        ASSERT_TRUE(harness.renderAndReadPixels(pixels));
        EXPECT_EQ(harness.pixelAt(pixels, 8u, 8u),
                (std::array<uint8_t, 4>{ 255u, 255u, 0u, 255u }));

        harness.clearQuad();
        engine->destroy(matBoth);
        engine->destroy(matLowOnly);
        engine->destroy(matHighOnly);
        engine->flushAndWait();
    }
}
#endif

#if defined(FILAMENT_SUPPORTS_MOTION_VECTORS) && defined(FILAIR_ENABLE_GLSL) && \
        defined(FILAIR_ENABLE_SPIRV)
TEST(Material, UirMotionVectorsCrossMaterialFragmentBorrowAndZeroCopy) {
    MaterialBuilderScope const mbScope;

    filamat::Package motPkg;
    {
        ScopedJobSystem jsScope;
        filamat::MaterialBuilder builder;
        builder.name("UirMotBorrowTestMat")
                .shading(Shading::UNLIT)
                .blending(BlendingMode::OPAQUE)
                .platform(filamat::MaterialBuilder::Platform::DESKTOP)
                .targetApi(filamat::MaterialBuilder::TargetApi::OPENGL |
                        filamat::MaterialBuilder::TargetApi::VULKAN)
                .useUniversalIr(true, false)
                .materialVertex(R"(
                    void materialVertex(inout MaterialVertexInputs material) {
                        material.worldPosition.xyz += vec3(0.0, 0.6, 0.0);
                    }
                )")
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = vec4(1.0, 0.5, 0.25, 1.0);
                    }
                )");
        motPkg = builder.build(jsScope.js);
        ASSERT_TRUE(motPkg.isValid());

        filaflat::ChunkContainer cc(motPkg.getData(), motPkg.getSize());
        ASSERT_TRUE(cc.parse());
        EXPECT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialUir));
        EXPECT_FALSE(cc.hasChunk(filamat::ChunkType::MaterialGlsl));
        EXPECT_FALSE(cc.hasChunk(filamat::ChunkType::MaterialSpirv));
    }

    // Part A: Inspect exact Program generated for MOT variant via MockDriver to verify zero
    // main-thread shader byte copies and cross-material FS borrowing from defaultMaterial.
    {
        auto captured = std::make_shared<CapturedProgramStore>();
        ProgramCaptureMockPlatform mockPlatform(captured);
        std::unique_ptr<Engine, EngineDeleter> mockEngine(Engine::Builder()
                .backend(Engine::Backend::OPENGL)
                .platform(&mockPlatform)
                .feature("engine.enable_program_cache", false)
                .build());
        ASSERT_NE(mockEngine, nullptr);

        Material* mat = Material::Builder()
                .package(motPkg.getData(), motPkg.getSize())
                .build(*mockEngine);
        ASSERT_NE(mat, nullptr);

        FMaterial* const fmat = downcast(mat);
        MaterialDefinition const& def = fmat->getDefinition();
        MaterialParser const& parser = def.getMaterialParser();
        backend::ShaderModel const sm = downcast(*mockEngine).getShaderModel();
        Variant const mot{ Variant::SPECIAL_MOT_VARIANT };

        EXPECT_TRUE(parser.hasUniversalIr());
        EXPECT_TRUE(def.hasCustomDepthShader);
        EXPECT_TRUE(parser.hasShader(sm, mot, backend::ShaderStage::VERTEX));
        EXPECT_FALSE(parser.hasShader(sm, mot, backend::ShaderStage::FRAGMENT));
        EXPECT_FALSE(fmat->isSharedVariant(mot));
        EXPECT_TRUE(fmat->hasMotionVectorsVariant());

        mockEngine->flushAndWait();
        captured->clear();
        fmat->getPrograms().prepareProgram(downcast(*mockEngine).getDriverApi(), mot,
                DynamicSpecConstKey{}, backend::CompilerPriorityQueue::HIGH);
        mockEngine->flushAndWait();

        {
            std::lock_guard<std::mutex> const lock(captured->mutex);
            ASSERT_EQ(captured->programs.size(), 1u);
            backend::Program const& prog = captured->programs[0];
            constexpr size_t VS = size_t(backend::ShaderStage::VERTEX);
            constexpr size_t FS = size_t(backend::ShaderStage::FRAGMENT);

            EXPECT_TRUE(bool(prog.getShadersIr()[VS]));
            ASSERT_NE(prog.getShadersIr()[VS].package, nullptr);
            EXPECT_TRUE(prog.getShadersIr()[VS].package->valid());
            EXPECT_NE(prog.getShadersIr()[VS].contentHash64, 0u);
            EXPECT_TRUE(prog.getShadersSource()[VS].empty());

            FMaterial const* const defaultMat = downcast(*mockEngine).getDefaultMaterial();
            ASSERT_NE(defaultMat, nullptr);
            if (defaultMat->getDefinition().getMaterialParser().hasUniversalIr()) {
                EXPECT_TRUE(bool(prog.getShadersIr()[FS]));
                ASSERT_NE(prog.getShadersIr()[FS].package, nullptr);
                EXPECT_TRUE(prog.getShadersIr()[FS].package->valid());
                EXPECT_NE(prog.getShadersIr()[FS].contentHash64, 0u);
                EXPECT_TRUE(prog.getShadersSource()[FS].empty());
                EXPECT_NE(prog.getShadersIr()[FS].package.get(),
                        prog.getShadersIr()[VS].package.get());
            } else {
                EXPECT_FALSE(bool(prog.getShadersIr()[FS]));
                EXPECT_FALSE(prog.getShadersSource()[FS].empty());
            }
        }

        mockEngine->destroy(mat);
        mockEngine->flushAndWait();
    }

    // Part B: Live GPU MOT pass rendering & RG16F readback on OpenGL and Vulkan.
    auto const verifyLiveMotPass = [&](Engine::Backend const backend) {
        SCOPED_TRACE(backend == Engine::Backend::OPENGL ? "Backend::OPENGL" : "Backend::VULKAN");

        std::unique_ptr<Engine, EngineDeleter> engine(Engine::Builder()
                .backend(backend)
                .feature("engine.enable_program_cache", false)
                .build());
        ASSERT_NE(engine, nullptr);

        constexpr uint32_t kMotSize = 32;
        struct LiveMotContext {
            Engine& engine;
            SwapChain* swapChain = nullptr;
            Renderer* renderer = nullptr;
            Scene* scene = nullptr;
            Skybox* skybox = nullptr;
            utils::Entity cameraEntity;
            Camera* camera = nullptr;
            View* view = nullptr;
            Texture* mvTexture = nullptr;
            RenderTarget* mvTarget = nullptr;
            VertexBuffer* vertexBuffer = nullptr;
            IndexBuffer* indexBuffer = nullptr;
            Material* material = nullptr;
            utils::Entity quadEntity;

            explicit LiveMotContext(Engine& e) : engine(e) {}

            ~LiveMotContext() {
                utils::EntityManager& em = utils::EntityManager::get();
                if (quadEntity) {
                    if (scene) {
                        scene->remove(quadEntity);
                    }
                    engine.destroy(quadEntity);
                    em.destroy(quadEntity);
                }
                if (material) {
                    engine.destroy(material);
                }
                if (view) {
                    downcast(view)->setMotionVectorsReadback({});
                    engine.destroy(view);
                }
                if (mvTarget) {
                    engine.destroy(mvTarget);
                }
                if (mvTexture) {
                    engine.destroy(mvTexture);
                }
                if (indexBuffer) {
                    engine.destroy(indexBuffer);
                }
                if (vertexBuffer) {
                    engine.destroy(vertexBuffer);
                }
                if (skybox) {
                    engine.destroy(skybox);
                }
                if (scene) {
                    engine.destroy(scene);
                }
                if (cameraEntity) {
                    engine.destroyCameraComponent(cameraEntity);
                    em.destroy(cameraEntity);
                }
                if (renderer) {
                    engine.destroy(renderer);
                }
                if (swapChain) {
                    engine.destroy(swapChain);
                }
                engine.flushAndWait();
            }
        } ctx(*engine);

        ctx.material = Material::Builder()
                .package(motPkg.getData(), motPkg.getSize())
                .build(*engine);
        ASSERT_NE(ctx.material, nullptr);
        EXPECT_TRUE(downcast(ctx.material)->getMaterialParser().hasUniversalIr());

        ctx.swapChain = engine->createSwapChain(kMotSize, kMotSize);
        ctx.renderer = engine->createRenderer();
        ctx.scene = engine->createScene();
        ctx.skybox = Skybox::Builder().color({ 0.1f, 0.2f, 0.3f, 1.0f }).build(*engine);
        ctx.scene->setSkybox(ctx.skybox);

        utils::EntityManager& em = utils::EntityManager::get();
        ctx.cameraEntity = em.create();
        ctx.camera = engine->createCamera(ctx.cameraEntity);
        ctx.camera->setProjection(45.0, 1.0, 0.1, 100.0, Camera::Fov::VERTICAL);
        ctx.camera->lookAt({ 0.0, 0.0, 4.0 }, { 0.0, 0.0, 3.0 }, { 0.0, 1.0, 0.0 });

        ctx.view = engine->createView();
        ctx.view->setViewport({ 0, 0, kMotSize, kMotSize });
        ctx.view->setScene(ctx.scene);
        ctx.view->setCamera(ctx.camera);
        ctx.view->setPostProcessingEnabled(true);
        ctx.view->setDithering(View::Dithering::NONE);
        ctx.view->setAntiAliasing(View::AntiAliasing::NONE);
        ctx.view->setTemporalAntiAliasingOptions({ .enabled = false });
        ctx.view->setShadowingEnabled(false);
        ctx.view->setMotionVectorsOptions({ .enabled = true });
        ASSERT_TRUE(downcast(ctx.view)->evaluateMotionVectorsActive(downcast(*engine)));

        ctx.mvTexture = Texture::Builder()
                .width(kMotSize)
                .height(kMotSize)
                .levels(1)
                .format(Texture::InternalFormat::RG16F)
                .usage(Texture::Usage::COLOR_ATTACHMENT | Texture::Usage::SAMPLEABLE |
                        Texture::Usage::BLIT_SRC | Texture::Usage::BLIT_DST |
                        Texture::Usage::UPLOADABLE)
                .build(*engine);
        ASSERT_NE(ctx.mvTexture, nullptr);
        ctx.mvTarget = RenderTarget::Builder()
                .texture(RenderTarget::AttachmentPoint::COLOR, ctx.mvTexture)
                .build(*engine);
        ASSERT_NE(ctx.mvTarget, nullptr);
        downcast(ctx.view)->setMotionVectorsReadback({ .texture = downcast(ctx.mvTexture) });

        ctx.vertexBuffer = VertexBuffer::Builder()
                .vertexCount(4)
                .bufferCount(1)
                .attribute(VertexAttribute::POSITION, 0, VertexBuffer::AttributeType::FLOAT3)
                .build(*engine);
        ctx.vertexBuffer->setBufferAt(*engine, 0,
                VertexBuffer::BufferDescriptor(kUnitQuadVertices, sizeof(kUnitQuadVertices)));
        ctx.indexBuffer = IndexBuffer::Builder()
                .indexCount(6)
                .bufferType(IndexBuffer::IndexType::USHORT)
                .build(*engine);
        ctx.indexBuffer->setBuffer(*engine,
                IndexBuffer::BufferDescriptor(kQuadIndices, sizeof(kQuadIndices)));

        ctx.quadEntity = em.create();
        TransformManager& tcm = engine->getTransformManager();
        // Model Y = -0.6 places the undisplaced [-0.5, 0.5] quad below screen center (y <= -0.1);
        // only the custom UIR MOT vertex displacement (+0.6 Y) brings it over pixel (16, 16).
        tcm.create(ctx.quadEntity, TransformManager::Instance{},
                math::mat4f::translation(math::float3{ -0.2f, -0.6f, 0.0f }));
        RenderableManager::Builder(1)
                .boundingBox({ { 0.0f, 0.0f, 0.0f }, { 1.0f, 1.0f, 0.1f } })
                .geometry(0, RenderableManager::PrimitiveType::TRIANGLES,
                        ctx.vertexBuffer, ctx.indexBuffer, 0, 6)
                .material(0, ctx.material->getDefaultInstance())
                .culling(false)
                .castShadows(false)
                .receiveShadows(false)
                .build(*engine, ctx.quadEntity);
        ctx.scene->addEntity(ctx.quadEntity);

        std::vector<math::half> mvPixels(2u * size_t(kMotSize) * size_t(kMotSize));
        auto const renderAndReadMv = [&]() -> bool {
            bool readbackDone = false;
            if (!beginFrameWithRetry(ctx.renderer, ctx.swapChain, engine.get())) {
                return false;
            }
            ctx.renderer->render(ctx.view);
            ctx.renderer->readPixels(ctx.mvTarget, 0, 0, kMotSize, kMotSize,
                    backend::PixelBufferDescriptor(
                            mvPixels.data(), mvPixels.size() * sizeof(math::half),
                            backend::PixelDataFormat::RG, backend::PixelDataType::HALF,
                            [](void*, size_t, void* user) {
                                *static_cast<bool*>(user) = true;
                            },
                            &readbackDone));
            ctx.renderer->endFrame();
            engine->flushAndWait();
            return readbackDone;
        };
        auto const mvAt = [&](uint32_t const x, uint32_t const y) -> std::pair<float, float> {
            size_t const row = size_t(kMotSize - 1u - y);
            size_t const idx = 2u * (row * size_t(kMotSize) + size_t(x));
            return { float(mvPixels[idx]), float(mvPixels[idx + 1u]) };
        };

        // Frame 1: no history yet -> motion vectors read back as all zeros.
        ASSERT_TRUE(renderAndReadMv());
        EXPECT_TRUE(std::all_of(mvPixels.begin(), mvPixels.end(),
                [](math::half const h) { return float(h) == 0.0f; }));

        // Frame 2: shift +0.3 in X (still displaced +0.6 in Y to cover center pixel).
        auto const& previous = downcast(ctx.view)->getFrameHistory().getPrevious();
        ASSERT_TRUE(previous.motionVectors.valid);
        math::float4 const prevClipTransform = previous.motionVectors.clipTransform;

        tcm.setTransform(tcm.getInstance(ctx.quadEntity),
                math::mat4f::translation(math::float3{ 0.1f, -0.6f, 0.0f }));
        ASSERT_TRUE(renderAndReadMv());
        EXPECT_TRUE(downcast(ctx.view)->isMotionVectorsActive());
        EXPECT_TRUE(downcast(ctx.view)->hasMovingRenderables());

        constexpr double kPi = 3.14159265358979323846;
        double const expectedDx = double(prevClipTransform.x) *
                (0.5 * 0.3 / (4.0 * std::tan(22.5 * kPi / 180.0)));
        auto const [centerX, centerY] = mvAt(16u, 16u);
        EXPECT_TRUE(std::isfinite(centerX));
        EXPECT_TRUE(std::isfinite(centerY));
        EXPECT_GT(centerX, 0.05f);
        EXPECT_NEAR(centerX, expectedDx, 1.0e-3);
        EXPECT_NEAR(centerY, 0.0f, 1.0e-3);

        auto const [cornerX, cornerY] = mvAt(1u, 1u);
        EXPECT_FLOAT_EQ(cornerX, 0.0f);
        EXPECT_FLOAT_EQ(cornerY, 0.0f);
    };

#if defined(FILAMENT_SUPPORTS_OPENGL)
    ASSERT_NO_FATAL_FAILURE(verifyLiveMotPass(Engine::Backend::OPENGL));
#endif
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
    ASSERT_NO_FATAL_FAILURE(verifyLiveMotPass(Engine::Backend::VULKAN));
#endif
}

TEST(Material, UirLegacyMotionVectorsBorrowDefaultFragmentPerfAndNone) {
    MaterialBuilderScope const mbScope;

    auto const buildLegacyMotPkg = [](char const* const name,
            filamat::MaterialBuilder::Optimization const opt) -> filamat::Package {
        ScopedJobSystem jsScope;
        filamat::MaterialBuilder builder;
        builder.name(name)
                .shading(Shading::UNLIT)
                .blending(BlendingMode::OPAQUE)
                .platform(filamat::MaterialBuilder::Platform::DESKTOP)
                .targetApi(filamat::MaterialBuilder::TargetApi::OPENGL |
                        filamat::MaterialBuilder::TargetApi::VULKAN)
                .optimization(opt)
                .useUniversalIr(false)
                .materialVertex(R"(
                    void materialVertex(inout MaterialVertexInputs material) {
                        material.worldPosition.xyz += vec3(0.0, 0.6, 0.0);
                    }
                )")
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = vec4(0.25, 0.75, 1.0, 1.0);
                    }
                )");
        return builder.build(jsScope.js);
    };

    struct CaseSpec {
        char const* label;
        filamat::MaterialBuilder::Optimization opt;
        filamat::Package pkg;
    };
    std::array<CaseSpec, 2> cases = {{
        { "LegacyPerf", filamat::MaterialBuilder::Optimization::PERFORMANCE, {} },
        { "LegacyNone", filamat::MaterialBuilder::Optimization::NONE, {} },
    }};

    for (auto& c : cases) {
        SCOPED_TRACE(c.label);
        c.pkg = buildLegacyMotPkg(c.label, c.opt);
        ASSERT_TRUE(c.pkg.isValid());
        filaflat::ChunkContainer cc(c.pkg.getData(), c.pkg.getSize());
        ASSERT_TRUE(cc.parse());
        EXPECT_FALSE(cc.hasChunk(filamat::ChunkType::MaterialUir));
        EXPECT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialGlsl));
        EXPECT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialSpirv));
    }

    // Part A: Inspect exact Program generated for MOT variant via MockDriver to confirm legacy VS
    // borrows defaultMaterial's MOT FS (UIR under ON, legacy under OFF) and Desktop GL scanner
    // keeps explicit varying locations while Mobile GLES omits them for mixed-stage programs.
    {
        auto captured = std::make_shared<CapturedProgramStore>();
        ProgramCaptureMockPlatform mockPlatform(captured);
        std::unique_ptr<Engine, EngineDeleter> mockEngine(Engine::Builder()
                .backend(Engine::Backend::OPENGL)
                .platform(&mockPlatform)
                .feature("engine.enable_program_cache", false)
                .build());
        ASSERT_NE(mockEngine, nullptr);

        FMaterial const* const defaultMat = downcast(*mockEngine).getDefaultMaterial();
        ASSERT_NE(defaultMat, nullptr);
        bool const defaultHasUir = defaultMat->getDefinition().getMaterialParser().hasUniversalIr();
        backend::ShaderModel const sm = downcast(*mockEngine).getShaderModel();
        Variant const mot{ Variant::SPECIAL_MOT_VARIANT };

        for (auto const& c : cases) {
            SCOPED_TRACE(c.label);
            Material* const mat = Material::Builder()
                    .package(c.pkg.getData(), c.pkg.getSize())
                    .build(*mockEngine);
            ASSERT_NE(mat, nullptr);

            FMaterial* const fmat = downcast(mat);
            MaterialDefinition const& def = fmat->getDefinition();
            MaterialParser const& parser = def.getMaterialParser();
            EXPECT_FALSE(parser.hasUniversalIr());
            EXPECT_TRUE(def.hasCustomDepthShader);
            EXPECT_TRUE(parser.hasShader(sm, mot, backend::ShaderStage::VERTEX));
            EXPECT_FALSE(parser.hasShader(sm, mot, backend::ShaderStage::FRAGMENT));
            EXPECT_FALSE(fmat->isSharedVariant(mot));
            EXPECT_TRUE(fmat->hasMotionVectorsVariant());

            mockEngine->flushAndWait();
            captured->clear();
            fmat->getPrograms().prepareProgram(downcast(*mockEngine).getDriverApi(), mot,
                    DynamicSpecConstKey{}, backend::CompilerPriorityQueue::HIGH);
            mockEngine->flushAndWait();

            {
                std::lock_guard<std::mutex> const lock(captured->mutex);
                ASSERT_EQ(captured->programs.size(), 1u);
                backend::Program const& prog = captured->programs[0];
                constexpr size_t VS = size_t(backend::ShaderStage::VERTEX);
                constexpr size_t FS = size_t(backend::ShaderStage::FRAGMENT);

                EXPECT_FALSE(bool(prog.getShadersIr()[VS]));
                EXPECT_FALSE(prog.getShadersSource()[VS].empty());
                if (defaultHasUir) {
                    EXPECT_TRUE(bool(prog.getShadersIr()[FS]));
                    ASSERT_NE(prog.getShadersIr()[FS].package, nullptr);
                    EXPECT_TRUE(prog.getShadersIr()[FS].package->valid());
                    EXPECT_TRUE(prog.getShadersSource()[FS].empty());
                } else {
                    EXPECT_FALSE(bool(prog.getShadersIr()[FS]));
                    EXPECT_FALSE(prog.getShadersSource()[FS].empty());
                }
#if defined(FILAMENT_SUPPORTS_OPENGL) && !defined(FILAMENT_USE_EXTERNAL_GLES3)
                EXPECT_FALSE(backend::OpenGLBlobCache::shouldOmitVaryingLocations(
                        /*isDesktopGl=*/true, /*useModernVer=*/false,
                        prog.getShadersSource(), prog.getShadersIr()));
                EXPECT_EQ(backend::OpenGLBlobCache::shouldOmitVaryingLocations(
                        /*isDesktopGl=*/false, /*useModernVer=*/false,
                        prog.getShadersSource(), prog.getShadersIr()), defaultHasUir);
#endif
            }

            mockEngine->destroy(mat);
            mockEngine->flushAndWait();
        }
    }

    // Part B: Live OpenGL (llvmpipe) and Vulkan (lavapipe) MOT pass linking & RG16F readback for
    // both Legacy PERFORMANCE and Legacy NONE vertex-displacement materials.
    auto const verifyLiveLegacyMot = [&](Engine::Backend const backend, CaseSpec const& c) {
        SCOPED_TRACE(std::string(backend == Engine::Backend::OPENGL ? "OPENGL/" : "VULKAN/") +
                c.label);

        std::unique_ptr<Engine, EngineDeleter> engine(Engine::Builder()
                .backend(backend)
                .feature("engine.enable_program_cache", false)
                .build());
        ASSERT_NE(engine, nullptr);

        constexpr uint32_t kMotSize = 32;
        struct LiveMotCtx {
            Engine& engine;
            SwapChain* swapChain = nullptr;
            Renderer* renderer = nullptr;
            Scene* scene = nullptr;
            Skybox* skybox = nullptr;
            utils::Entity cameraEntity;
            Camera* camera = nullptr;
            View* view = nullptr;
            Texture* mvTexture = nullptr;
            RenderTarget* mvTarget = nullptr;
            VertexBuffer* vertexBuffer = nullptr;
            IndexBuffer* indexBuffer = nullptr;
            Material* material = nullptr;
            utils::Entity quadEntity;

            explicit LiveMotCtx(Engine& e) : engine(e) {}

            ~LiveMotCtx() {
                utils::EntityManager& em = utils::EntityManager::get();
                if (quadEntity) {
                    if (scene) {
                        scene->remove(quadEntity);
                    }
                    engine.destroy(quadEntity);
                    em.destroy(quadEntity);
                }
                if (material) {
                    engine.destroy(material);
                }
                if (view) {
                    downcast(view)->setMotionVectorsReadback({});
                    engine.destroy(view);
                }
                if (mvTarget) {
                    engine.destroy(mvTarget);
                }
                if (mvTexture) {
                    engine.destroy(mvTexture);
                }
                if (indexBuffer) {
                    engine.destroy(indexBuffer);
                }
                if (vertexBuffer) {
                    engine.destroy(vertexBuffer);
                }
                if (skybox) {
                    engine.destroy(skybox);
                }
                if (scene) {
                    engine.destroy(scene);
                }
                if (cameraEntity) {
                    engine.destroyCameraComponent(cameraEntity);
                    em.destroy(cameraEntity);
                }
                if (renderer) {
                    engine.destroy(renderer);
                }
                if (swapChain) {
                    engine.destroy(swapChain);
                }
                engine.flushAndWait();
            }
        } ctx(*engine);

        ctx.material = Material::Builder()
                .package(c.pkg.getData(), c.pkg.getSize())
                .build(*engine);
        ASSERT_NE(ctx.material, nullptr);
        EXPECT_FALSE(downcast(ctx.material)->getMaterialParser().hasUniversalIr());

        ctx.swapChain = engine->createSwapChain(kMotSize, kMotSize);
        ctx.renderer = engine->createRenderer();
        ctx.scene = engine->createScene();
        ctx.skybox = Skybox::Builder().color({ 0.1f, 0.2f, 0.3f, 1.0f }).build(*engine);
        ctx.scene->setSkybox(ctx.skybox);

        utils::EntityManager& em = utils::EntityManager::get();
        ctx.cameraEntity = em.create();
        ctx.camera = engine->createCamera(ctx.cameraEntity);
        ctx.camera->setProjection(45.0, 1.0, 0.1, 100.0, Camera::Fov::VERTICAL);
        ctx.camera->lookAt({ 0.0, 0.0, 4.0 }, { 0.0, 0.0, 3.0 }, { 0.0, 1.0, 0.0 });

        ctx.view = engine->createView();
        ctx.view->setViewport({ 0, 0, kMotSize, kMotSize });
        ctx.view->setScene(ctx.scene);
        ctx.view->setCamera(ctx.camera);
        ctx.view->setPostProcessingEnabled(true);
        ctx.view->setDithering(View::Dithering::NONE);
        ctx.view->setAntiAliasing(View::AntiAliasing::NONE);
        ctx.view->setTemporalAntiAliasingOptions({ .enabled = false });
        ctx.view->setShadowingEnabled(false);
        ctx.view->setMotionVectorsOptions({ .enabled = true });
        ASSERT_TRUE(downcast(ctx.view)->evaluateMotionVectorsActive(downcast(*engine)));

        ctx.mvTexture = Texture::Builder()
                .width(kMotSize)
                .height(kMotSize)
                .levels(1)
                .format(Texture::InternalFormat::RG16F)
                .usage(Texture::Usage::COLOR_ATTACHMENT | Texture::Usage::SAMPLEABLE |
                        Texture::Usage::BLIT_SRC | Texture::Usage::BLIT_DST |
                        Texture::Usage::UPLOADABLE)
                .build(*engine);
        ASSERT_NE(ctx.mvTexture, nullptr);
        ctx.mvTarget = RenderTarget::Builder()
                .texture(RenderTarget::AttachmentPoint::COLOR, ctx.mvTexture)
                .build(*engine);
        ASSERT_NE(ctx.mvTarget, nullptr);
        downcast(ctx.view)->setMotionVectorsReadback({ .texture = downcast(ctx.mvTexture) });

        ctx.vertexBuffer = VertexBuffer::Builder()
                .vertexCount(4)
                .bufferCount(1)
                .attribute(VertexAttribute::POSITION, 0, VertexBuffer::AttributeType::FLOAT3)
                .build(*engine);
        ctx.vertexBuffer->setBufferAt(*engine, 0,
                VertexBuffer::BufferDescriptor(kUnitQuadVertices, sizeof(kUnitQuadVertices)));
        ctx.indexBuffer = IndexBuffer::Builder()
                .indexCount(6)
                .bufferType(IndexBuffer::IndexType::USHORT)
                .build(*engine);
        ctx.indexBuffer->setBuffer(*engine,
                IndexBuffer::BufferDescriptor(kQuadIndices, sizeof(kQuadIndices)));

        ctx.quadEntity = em.create();
        TransformManager& tcm = engine->getTransformManager();
        tcm.create(ctx.quadEntity, TransformManager::Instance{},
                math::mat4f::translation(math::float3{ -0.2f, -0.6f, 0.0f }));
        RenderableManager::Builder(1)
                .boundingBox({ { 0.0f, 0.0f, 0.0f }, { 1.0f, 1.0f, 0.1f } })
                .geometry(0, RenderableManager::PrimitiveType::TRIANGLES,
                        ctx.vertexBuffer, ctx.indexBuffer, 0, 6)
                .material(0, ctx.material->getDefaultInstance())
                .culling(false)
                .castShadows(false)
                .receiveShadows(false)
                .build(*engine, ctx.quadEntity);
        ctx.scene->addEntity(ctx.quadEntity);

        std::vector<math::half> mvPixels(2u * size_t(kMotSize) * size_t(kMotSize));
        auto const renderAndReadMv = [&]() -> bool {
            bool readbackDone = false;
            if (!beginFrameWithRetry(ctx.renderer, ctx.swapChain, engine.get())) {
                return false;
            }
            ctx.renderer->render(ctx.view);
            ctx.renderer->readPixels(ctx.mvTarget, 0, 0, kMotSize, kMotSize,
                    backend::PixelBufferDescriptor(
                            mvPixels.data(), mvPixels.size() * sizeof(math::half),
                            backend::PixelDataFormat::RG, backend::PixelDataType::HALF,
                            [](void*, size_t, void* user) {
                                *static_cast<bool*>(user) = true;
                            },
                            &readbackDone));
            ctx.renderer->endFrame();
            engine->flushAndWait();
            return readbackDone;
        };
        auto const mvAt = [&](uint32_t const x, uint32_t const y) -> std::pair<float, float> {
            size_t const row = size_t(kMotSize - 1u - y);
            size_t const idx = 2u * (row * size_t(kMotSize) + size_t(x));
            return { float(mvPixels[idx]), float(mvPixels[idx + 1u]) };
        };

        ASSERT_TRUE(renderAndReadMv());
        EXPECT_TRUE(std::all_of(mvPixels.begin(), mvPixels.end(),
                [](math::half const h) { return float(h) == 0.0f; }));

        auto const& previous = downcast(ctx.view)->getFrameHistory().getPrevious();
        ASSERT_TRUE(previous.motionVectors.valid);
        math::float4 const prevClipTransform = previous.motionVectors.clipTransform;

        tcm.setTransform(tcm.getInstance(ctx.quadEntity),
                math::mat4f::translation(math::float3{ 0.1f, -0.6f, 0.0f }));
        ASSERT_TRUE(renderAndReadMv());
        EXPECT_TRUE(downcast(ctx.view)->isMotionVectorsActive());
        EXPECT_TRUE(downcast(ctx.view)->hasMovingRenderables());

        constexpr double kPi = 3.14159265358979323846;
        double const expectedDx = double(prevClipTransform.x) *
                (0.5 * 0.3 / (4.0 * std::tan(22.5 * kPi / 180.0)));
        auto const [centerX, centerY] = mvAt(16u, 16u);
        EXPECT_TRUE(std::isfinite(centerX));
        EXPECT_TRUE(std::isfinite(centerY));
        EXPECT_GT(centerX, 0.05f);
        EXPECT_NEAR(centerX, expectedDx, 1.0e-3);
        EXPECT_NEAR(centerY, 0.0f, 1.0e-3);

        auto const [cornerX, cornerY] = mvAt(1u, 1u);
        EXPECT_FLOAT_EQ(cornerX, 0.0f);
        EXPECT_FLOAT_EQ(cornerY, 0.0f);
    };

    for (auto const& c : cases) {
#if defined(FILAMENT_SUPPORTS_OPENGL)
        ASSERT_NO_FATAL_FAILURE(verifyLiveLegacyMot(Engine::Backend::OPENGL, c));
#endif
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
        ASSERT_NO_FATAL_FAILURE(verifyLiveLegacyMot(Engine::Backend::VULKAN, c));
#endif
    }
}
#endif

#if defined(FILAMENT_SUPPORTS_OPENGL) && !defined(FILAMENT_USE_EXTERNAL_GLES3) && \
        defined(FILAIR_ENABLE_GLSL)
TEST(Material, UirCompilerThreadPoolDestroyWhileInFlightStress) {
    MaterialBuilderScope const mbScope;

    filamat::Package stressPkg;
    {
        ScopedJobSystem jsScope;
        UserVariantFilterMask const filter =
                UserVariantFilterMask(UserVariantFilterBit::STE) |
                UserVariantFilterMask(UserVariantFilterBit::VSM) |
                UserVariantFilterMask(UserVariantFilterBit::SSR);
        filamat::MaterialBuilder builder;
        builder.name("UirCompilerThreadPoolStressMat")
                .shading(Shading::UNLIT)
                .blending(BlendingMode::OPAQUE)
                .platform(filamat::MaterialBuilder::Platform::DESKTOP)
                .targetApi(filamat::MaterialBuilder::TargetApi::OPENGL)
                .variantFilter(filter)
                .useUniversalIr(true, false)
                .constant("seed", filamat::MaterialBuilder::ConstantType::INT, int32_t(0))
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        material.baseColor = vec4(1.0, float(materialConstants_seed & 1), 0.0, 1.0);
                    }
                )");
        stressPkg = builder.build(jsScope.js);
        ASSERT_TRUE(stressPkg.isValid());

        filaflat::ChunkContainer cc(stressPkg.getData(), stressPkg.getSize());
        ASSERT_TRUE(cc.parse());
        EXPECT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialUir));
        EXPECT_FALSE(cc.hasChunk(filamat::ChunkType::MaterialGlsl));
    }

    Engine::Config config{};
    config.materialCacheCapacity = 0;
    config.programCacheCapacity = 0;
    std::unique_ptr<Engine, EngineDeleter> engine(Engine::Builder()
            .backend(Engine::Backend::OPENGL)
            .config(&config)
            .feature("engine.enable_program_cache", false)
            .build());
    ASSERT_NE(engine, nullptr);
    EXPECT_TRUE(downcast(*engine).getDriverApi().isParallelShaderCompileSupported());

    auto const buildFromPoisonedHeapCopy = [&](int32_t const seed) -> Material* {
        std::vector<uint8_t> tmp(stressPkg.getData(), stressPkg.getData() + stressPkg.getSize());
        Material* const m = Material::Builder()
                .package(tmp.data(), tmp.size())
                .constant("seed", seed)
                .build(*engine);
        std::memset(tmp.data(), 0xDD, tmp.size());
        tmp.clear();
        tmp.shrink_to_fit();
        return m;
    };

    // Batch A: 24 batched materials built, queued on CompilerThreadPool, flushed, and destroyed
    // immediately before flushAndWait().
    std::vector<Material*> batch;
    batch.reserve(24u);
    for (int32_t i = 0; i < 24; i++) {
        Material* const m = buildFromPoisonedHeapCopy(i);
        ASSERT_NE(m, nullptr);
        EXPECT_TRUE(downcast(m)->getMaterialParser().hasUniversalIr());
        m->compile(Material::CompilerPriorityQueue::HIGH, UserVariantFilterBit::ALL);
        batch.push_back(m);
    }
    engine->flush();
    for (Material* const m : batch) {
        engine->destroy(m);
    }
    batch.clear();
    engine->flushAndWait();

    // Batch B: 24 interleaved build -> compile -> flush -> immediate destroy iterations so
    // MaterialDefinition/MaterialParser refcount drops to 0 on every iteration while in flight.
    for (int32_t i = 24; i < 48; i++) {
        Material* const m = buildFromPoisonedHeapCopy(i);
        ASSERT_NE(m, nullptr);
        m->compile(Material::CompilerPriorityQueue::HIGH, UserVariantFilterBit::ALL);
        engine->flush();
        engine->destroy(m);
        if ((i + 1) % 12 == 0) {
            engine->flushAndWait();
        }
    }
    engine->flushAndWait();

    // Post-stress health check: render a fresh pure-MAT_UIR material on the same Engine.
    OffscreenColorHarness harness(*engine, { 0.0f, 1.0f, 0.0f, 1.0f });
    Material* const finalMat = buildFromPoisonedHeapCopy(1);
    ASSERT_NE(finalMat, nullptr);
    EXPECT_TRUE(downcast(finalMat)->getMaterialParser().hasUniversalIr());
    harness.setQuadMaterial(finalMat->getDefaultInstance());
    std::vector<uint8_t> pixels;
    ASSERT_TRUE(harness.renderAndReadPixels(pixels));
    EXPECT_EQ(harness.pixelAt(pixels, 8u, 8u), (std::array<uint8_t, 4>{ 255u, 255u, 0u, 255u }));
    harness.clearQuad();
    engine->destroy(finalMat);
    engine->flushAndWait();
}
#endif

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN) && defined(FILAIR_ENABLE_SPIRV)
TEST(Material, UirVulkanEndToEndRenderingAndSpecConstFolding) {
    MaterialBuilderScope const mbScope;

    filamat::Package vkPkg;
    {
        ScopedJobSystem jsScope;
        filamat::MaterialBuilder builder;
        builder.name("UirVulkanSpecConstFoldMat")
                .shading(Shading::UNLIT)
                .blending(BlendingMode::OPAQUE)
                .platform(filamat::MaterialBuilder::Platform::DESKTOP)
                .targetApi(filamat::MaterialBuilder::TargetApi::VULKAN)
                .useUniversalIr(true, false)
                .constant("useAltPalette", filamat::MaterialBuilder::ConstantType::BOOL, false)
                .constant("channelMode", filamat::MaterialBuilder::ConstantType::INT, int32_t(0))
                .constant("blueScale", filamat::MaterialBuilder::ConstantType::FLOAT, 0.0f)
                .material(R"(
                    void material(inout MaterialInputs material) {
                        prepareMaterial(material);
                        if (materialConstants_useAltPalette) {
                            float g = (materialConstants_channelMode == 2) ? 1.0 : 0.0;
                            material.baseColor = vec4(0.0, g, materialConstants_blueScale, 1.0);
                        } else {
                            material.baseColor = vec4(1.0, 0.0, materialConstants_blueScale, 1.0);
                        }
                    }
                )");
        vkPkg = builder.build(jsScope.js);
        ASSERT_TRUE(vkPkg.isValid());

        filaflat::ChunkContainer cc(vkPkg.getData(), vkPkg.getSize());
        ASSERT_TRUE(cc.parse());
        EXPECT_TRUE(cc.hasChunk(filamat::ChunkType::MaterialUir));
        EXPECT_FALSE(cc.hasChunk(filamat::ChunkType::MaterialSpirv));
        EXPECT_FALSE(cc.hasChunk(filamat::ChunkType::MaterialGlsl));
    }

    // Part A: Verify Vulkan SPIRV Program populates mShadersIr and keeps mShadersSource empty.
    {
        auto captured = std::make_shared<CapturedProgramStore>();
        ProgramCaptureMockPlatform mockPlatform(captured);
        std::unique_ptr<Engine, EngineDeleter> mockEngine(Engine::Builder()
                .backend(Engine::Backend::VULKAN)
                .platform(&mockPlatform)
                .feature("engine.enable_program_cache", false)
                .build());
        ASSERT_NE(mockEngine, nullptr);

        Material* const mat = Material::Builder()
                .package(vkPkg.getData(), vkPkg.getSize())
                .build(*mockEngine);
        ASSERT_NE(mat, nullptr);

        MaterialParser const& parser = downcast(mat)->getMaterialParser();
        EXPECT_EQ(parser.getShaderLanguage(), backend::ShaderLanguage::SPIRV);
        EXPECT_TRUE(parser.hasUniversalIr());

        mockEngine->flushAndWait();
        captured->clear();
        downcast(mat)->getPrograms().prepareProgram(
                downcast(*mockEngine).getDriverApi(), Variant{ 0 }, DynamicSpecConstKey{ 0 },
                backend::CompilerPriorityQueue::HIGH);
        mockEngine->flushAndWait();

        {
            std::lock_guard<std::mutex> const lock(captured->mutex);
            ASSERT_EQ(captured->programs.size(), 1u);
            backend::Program const& prog = captured->programs[0];
            constexpr size_t VS = size_t(backend::ShaderStage::VERTEX);
            constexpr size_t FS = size_t(backend::ShaderStage::FRAGMENT);

            EXPECT_EQ(prog.getShaderLanguage(), backend::ShaderLanguage::SPIRV);
            EXPECT_TRUE(bool(prog.getShadersIr()[VS]));
            EXPECT_TRUE(bool(prog.getShadersIr()[FS]));
            ASSERT_NE(prog.getShadersIr()[VS].package, nullptr);
            ASSERT_NE(prog.getShadersIr()[FS].package, nullptr);
            EXPECT_TRUE(prog.getShadersIr()[VS].package->valid());
            EXPECT_TRUE(prog.getShadersIr()[FS].package->valid());
            EXPECT_TRUE(prog.getShadersSource()[VS].empty());
            EXPECT_TRUE(prog.getShadersSource()[FS].empty());
        }

        mockEngine->destroy(mat);
        mockEngine->flushAndWait();
    }

    // Part B: Live Vulkan (Mesa lavapipe) rendering & spec-constant folding across bool/int/float.
    {
        std::unique_ptr<Engine, EngineDeleter> engine(Engine::Builder()
                .backend(Engine::Backend::VULKAN)
                .feature("engine.enable_program_cache", false)
                .build());
        ASSERT_NE(engine, nullptr);

        Material* const matA = Material::Builder()
                .package(vkPkg.getData(), vkPkg.getSize())
                .constant("useAltPalette", false)
                .constant("channelMode", int32_t(0))
                .constant("blueScale", 0.0f)
                .build(*engine);
        ASSERT_NE(matA, nullptr);
        EXPECT_TRUE(downcast(matA)->getMaterialParser().hasUniversalIr());
        EXPECT_EQ(downcast(matA)->getMaterialParser().getShaderLanguage(),
                backend::ShaderLanguage::SPIRV);

        Material* const matB = Material::Builder()
                .package(vkPkg.getData(), vkPkg.getSize())
                .constant("useAltPalette", true)
                .constant("channelMode", int32_t(2))
                .constant("blueScale", 1.0f)
                .build(*engine);
        ASSERT_NE(matB, nullptr);
        EXPECT_TRUE(downcast(matB)->getMaterialParser().hasUniversalIr());
        EXPECT_EQ(downcast(matB)->getMaterialParser().getShaderLanguage(),
                backend::ShaderLanguage::SPIRV);

        Material* const matC = Material::Builder()
                .package(vkPkg.getData(), vkPkg.getSize())
                .constant("useAltPalette", true)
                .constant("channelMode", int32_t(1))
                .constant("blueScale", 1.0f)
                .build(*engine);
        ASSERT_NE(matC, nullptr);
        EXPECT_TRUE(downcast(matC)->getMaterialParser().hasUniversalIr());
        EXPECT_EQ(downcast(matC)->getMaterialParser().getShaderLanguage(),
                backend::ShaderLanguage::SPIRV);

        OffscreenColorHarness harness(*engine, { 1.0f, 1.0f, 0.0f, 1.0f });

        std::vector<uint8_t> pixelsA;
        harness.setQuadMaterial(matA->getDefaultInstance());
        ASSERT_TRUE(harness.renderAndReadPixels(pixelsA));
        EXPECT_EQ(harness.pixelAt(pixelsA, 8u, 8u), (std::array<uint8_t, 4>{ 255u, 0u, 0u, 255u }));

        std::vector<uint8_t> pixelsB;
        harness.setQuadMaterial(matB->getDefaultInstance());
        ASSERT_TRUE(harness.renderAndReadPixels(pixelsB));
        EXPECT_EQ(harness.pixelAt(pixelsB, 8u, 8u),
                (std::array<uint8_t, 4>{ 0u, 255u, 255u, 255u }));

        std::vector<uint8_t> pixelsC;
        harness.setQuadMaterial(matC->getDefaultInstance());
        ASSERT_TRUE(harness.renderAndReadPixels(pixelsC));
        EXPECT_EQ(harness.pixelAt(pixelsC, 8u, 8u), (std::array<uint8_t, 4>{ 0u, 0u, 255u, 255u }));

        EXPECT_NE(pixelsA, pixelsB);
        EXPECT_NE(pixelsB, pixelsC);
        EXPECT_NE(pixelsA, pixelsC);

        harness.clearQuad();
        engine->destroy(matC);
        engine->destroy(matB);
        engine->destroy(matA);
        engine->flushAndWait();
    }
}
#endif
#endif // FILAMENT_SUPPORTS_UNIVERSAL_IR

INSTANTIATE_TEST_SUITE_P(MaterialInstanceTest, SpecializedInstanceLifetimeTest,
        testing::Combine(testing::Bool(), testing::Bool()),
        [](testing::TestParamInfo<std::tuple<bool, bool>> const& info) {
            return std::string(std::get<0>(info.param) ? "ProgramCache" : "NoProgramCache") +
                   (std::get<1>(info.param) ? "_Duplicated" : "_Single");
        });
