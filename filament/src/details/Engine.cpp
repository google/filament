/*
 * Copyright (C) 2015 The Android Open Source Project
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

#include "Froxelizer.h"
#include "MaterialParser.h"
#include "RenderPrimitive.h"
#include "TextureCache.h"

#include "components/CameraManager.h"
#include "components/LightManager.h"
#include "components/RenderableManager.h"
#include "components/TransformManager.h"

#include "details/BufferObject.h"
#include "details/Camera.h"
#include "details/Fence.h"
#include "details/IndexBuffer.h"
#include "details/IndirectLight.h"
#include "details/InstanceBuffer.h"
#include "details/Material.h"
#include "details/MorphTargetBuffer.h"
#include "details/Renderer.h"
#include "details/Scene.h"
#include "details/SkinningBuffer.h"
#include "details/Skybox.h"
#include "details/Stream.h"
#include "details/SwapChain.h"
#include "details/Sync.h"
#include "details/Texture.h"
#include "details/VertexBuffer.h"
#include "details/View.h"

#if FILAMENT_ENABLE_FGVIEWER
#include "fg/FgviewerManager.h"
#endif

#include "generated/resources/materials.h"

#include <private/filament/DescriptorSets.h>
#include <private/filament/EngineEnums.h>
#include <private/filament/UibStructs.h>
#include <private/filament/Variant.h>

#include <filament/ColorGrading.h>
#include <filament/Engine.h>
#include <filament/MaterialEnums.h>

#include <private/backend/PlatformFactory.h>

#include <backend/DriverEnums.h>

#include <private/utils/FeatureFlagManager.h>
#include <private/utils/Tracing.h>

#include <utils/Allocator.h>
#include <utils/CallStack.h>
#include <utils/compiler.h>
#include <utils/CString.h>
#include <utils/debug.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Invocable.h>
#include <utils/JobSystem.h>
#include <utils/Logger.h>
#include <utils/Mutex.h>
#include <utils/ostream.h>
#include <utils/Panic.h>
#include <utils/PrivateImplementation-impl.h>
#include <utils/Slice.h>
#include <utils/ThreadUtils.h>
#include <utils/tribool.h>

#include <math/vec3.h>
#include <math/vec4.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#ifdef __EXCEPTIONS
#include <exception>
#endif
#include <initializer_list>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

using namespace filament::math;
using namespace utils;

namespace filament {

using namespace backend;
using namespace filaflat;

namespace {

#if FILAMENT_ENABLE_FGVIEWER || FILAMENT_ENABLE_MATDBG
utils::CString getPortString(std::string_view serviceType) {
    #ifndef __ANDROID__
    char const* portString = getenv(serviceType.data());
    #else
    char const* portString = [&]() -> char const*{
        if (serviceType == "FILAMENT_MATDBG_PORT") {
            return "8081";
        } else if (serviceType == "FILAMENT_FGVIEWER_PORT") {
            return "8085";
        }
        return nullptr;
    }();
    #endif
    if (portString) {
        return utils::CString { portString };
    }
    return {};
}
#endif // FILAMENT_ENABLE_FGVIEWER || FILAMENT_ENABLE_MATDBG

Platform::DriverConfig getDriverConfig(FEngine* instance) {
    Platform::DriverConfig const driverConfig{
        .featureFlagManager = instance,
        .debugRegistry = &instance->getDebugRegistry().internalRegistry,
        .handleArenaSize = instance->getRequestedDriverHandleArenaSize(),
        .metalUploadBufferSizeBytes = instance->getConfig().metalUploadBufferSizeBytes,
        .forceGLES2Context = instance->getConfig().forceGLES2Context,
        .stereoscopicType = instance->getConfig().stereoscopicType,
        .stereoscopicEyeCount = instance->getConfig().stereoscopicEyeCount,
        .metalDisablePanicOnDrawableFailure =
                instance->getConfig().metalDisablePanicOnDrawableFailure,
        .gpuContextPriority = instance->getConfig().gpuContextPriority,
        .asynchronousMode = instance->features.backend.enable_asynchronous_operation
                                    ? instance->getConfig().asynchronousMode
                                    : AsynchronousMode::NONE,
        .asynchronousFrameBudget = instance->getConfig().asynchronousFrameBudget,
    };
    return driverConfig;
}

} // anonymous

struct Engine::BuilderDetails {
    Backend mBackend = Backend::DEFAULT;
    Platform* mPlatform = nullptr;
    Config mConfig;
    FeatureLevel mFeatureLevel = FeatureLevel::FEATURE_LEVEL_1;
    void* mSharedContext = nullptr;
    bool mPaused = false;
    std::unordered_map<CString, bool> mFeatureFlags;
    std::optional<ColorGrading::Builder> mColorGradingBuilder;

    static Config validateConfig(Config config) noexcept;
};

Engine* FEngine::create(Builder const& builder) {
    FILAMENT_TRACING_ENABLE(FILAMENT_TRACING_CATEGORY_FILAMENT);
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);

    FEngine* instance = new FEngine(builder);

    // initialize all fields that need an instance of FEngine
    // (this cannot be done safely in the ctor)

    // Normally we launch a thread and create the context and Driver from there (see FEngine::loop).
    // In the single-threaded case, we do so in the here and now.
    if constexpr (!UTILS_HAS_THREADING) {
        Platform* platform = builder->mPlatform;
        void* const sharedContext = builder->mSharedContext;

        if (platform == nullptr) {
            platform = PlatformFactory::create(&instance->mBackend);
            instance->mPlatform = platform;
            instance->mOwnPlatform = true;
        }
        if (platform == nullptr) {
            LOG(ERROR) << "Selected backend not supported in this build.";
            delete instance;
            return nullptr;
        }
        instance->mDriver = platform->createDriver(sharedContext, getDriverConfig(instance));

    } else {
        // start the driver thread
        instance->mDriverThread = std::thread(&FEngine::loop, instance);

        // wait for the driver to be ready
        instance->mDriverBarrier.await();

        if (UTILS_UNLIKELY(!instance->mDriver)) {
            // something went horribly wrong during driver initialization
            instance->mDriverThread.join();
            delete instance;
            return nullptr;
        }
    }

    // now we can initialize the largest part of the engine
    instance->init();

    if constexpr (!UTILS_HAS_THREADING) {
        instance->execute();
    }

    return instance;
}

#if UTILS_HAS_THREADING

void FEngine::create(Builder const& builder, Invocable<void(void*)>&& callback) {
    FILAMENT_TRACING_ENABLE(FILAMENT_TRACING_CATEGORY_FILAMENT);
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);

    FEngine* instance = new FEngine(builder);

    // start the driver thread
    instance->mDriverThread = std::thread(&FEngine::loop, instance);

    // launch a thread to call the callback -- so it can't do any damage.
    std::thread callbackThread = std::thread([instance, callback = std::move(callback)] {
        instance->mDriverBarrier.await();
        callback(instance);
    });

    // let the callback thread die on its own
    callbackThread.detach();
}

FEngine* FEngine::getEngine(void* token) {

    FEngine* instance = static_cast<FEngine*>(token);

    FILAMENT_CHECK_PRECONDITION(ThreadUtils::isThisThread(instance->mMainThreadId))
            << "Engine::createAsync() and Engine::getEngine() must be called on the same thread.";

    if (!instance->mInitialized) {
        if (UTILS_UNLIKELY(!instance->mDriver)) {
            // something went horribly wrong during driver initialization
            instance->mDriverThread.join();
            delete instance;
            return nullptr;
        }

        // now we can initialize the largest part of the engine
        instance->init();
    }

    return instance;
}

#endif

// These must be static because only a pointer is copied to the render stream
// Note that these coordinates are specified in OpenGL clip space. Other backends can transform
// these in the vertex shader as needed.
static constexpr float4 sFullScreenTriangleVertices[3] = {
        { -1.0f, -1.0f, 1.0f, 1.0f },
        {  3.0f, -1.0f, 1.0f, 1.0f },
        { -1.0f,  3.0f, 1.0f, 1.0f }
};

// these must be static because only a pointer is copied to the render stream
static constexpr uint16_t sFullScreenTriangleIndices[3] = { 0, 1, 2 };

FEngine::FEngine(Builder const& builder)
        : FEngine(builder, builder->validateConfig(builder->mConfig)) {
}

FEngine::FEngine(Builder const& builder, Config const& validatedConfig) :
        mBackend(builder->mBackend),
        mActiveFeatureLevel(builder->mFeatureLevel),
        mPlatform(builder->mPlatform),
        mSharedGLContext(builder->mSharedContext),
        mPostProcessManager(*this),
        mEntityManager(EntityManager::get()),
        mRenderableManager(*this),
        mTransformManager(mEntityManager),
        mLightManager(*this),
        mCameraManager(*this),
        mMaterialCache(validatedConfig.materialCacheCapacity, validatedConfig.programCacheCapacity),
        mCommandBufferQueue(
                validatedConfig.minCommandBufferSizeMB * MiB,
                validatedConfig.commandBufferSizeMB * MiB,
                builder->mPaused),
        mPerRenderPassArena(
                "FEngine::mPerRenderPassAllocator",
                validatedConfig.perRenderPassArenaSizeMB * MiB + FRenderer::FRAMEGRAPH_ARENA_SIZE),
        mHeapAllocator("FEngine::mHeapAllocator", AreaPolicy::NullArea{}),
        mJobSystem(getJobSystemThreadPoolSize(validatedConfig)),
        mEngineEpoch(std::chrono::steady_clock::now()),
        mDriverBarrier(1),
        mMainThreadId(ThreadUtils::getThreadId()),
        mConfig(validatedConfig),
        mColorGradingBuilder(builder->mColorGradingBuilder)
{
    // update all the features flags specified in the builder
    for (auto const& [feature, value] : builder->mFeatureFlags) {
        auto* const p = getFeatureFlagPtr(feature.c_str_safe(), true);
        if (p) {
            *p = value;
        }
    }


    // update a feature flag from Engine::Config if the flag is not specified in the Builder
    auto const featureFlagsBackwardCompatibility =
            [this, &builder](std::string_view const name, bool const value) {
        if (builder->mFeatureFlags.find(CString(name)) == builder->mFeatureFlags.end()) {
            auto* const p = getFeatureFlagPtr(name, true);
            if (p) {
                *p = value;
            }
        }
    };

    // update "old" feature flags that were specified in Engine::Config
    featureFlagsBackwardCompatibility("backend.disable_parallel_shader_compile",
            mConfig.disableParallelShaderCompile);
    featureFlagsBackwardCompatibility("backend.disable_handle_use_after_free_check",
            mConfig.disableHandleUseAfterFreeCheck);
    featureFlagsBackwardCompatibility("backend.opengl.assert_native_window_is_valid",
            mConfig.assertNativeWindowIsValid);

    // We're assuming we're on the main thread here.
    // (it may not be the case)
    mJobSystem.adopt();

    LOG(INFO) << "FEngine (" << sizeof(void*) * 8 << " bits) created at " << this << " "
              << "(threading is " << (UTILS_HAS_THREADING ? "enabled)" : "disabled)");

    // Backend debug flags
    // Must be registered before the driver thread starts.
    mDebugRegistry.registerProperty("d.vulkan.debug_utils_names",
            &debug.vulkan.enable_debug_utils_names);
    mDebugRegistry.registerProperty("d.vulkan.renderdoc_capture",
            &debug.vulkan.enable_renderdoc_capture);

    // Renderer debug flags
    mDebugRegistry.registerProperty("d.renderer.disable_set_presentation_time",
            &debug.renderer.disable_set_presentation_time);
}

uint32_t FEngine::getJobSystemThreadPoolSize(Config const& config) noexcept {
    if (config.jobSystemThreadCount > 0) {
        return config.jobSystemThreadCount;
    }

    // 1 thread for the user, 1 thread for the backend
    int threadCount = int(std::thread::hardware_concurrency()) - 2;
    // make sure we have at least 1 thread though
    threadCount = std::max(1, threadCount);
    // Leave one slot for the thread that calls Engine::create(), which adopts itself into the
    // JobSystem.
    threadCount = std::min(threadCount, int(JobSystem::MAX_THREADS - 1));
    return threadCount;
}

/*
 * init() is called just after the driver thread is initialized. Driver commands are therefore
 * possible.
 */

void FEngine::init() {
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);

    // this must be first.
    assert_invariant( intptr_t(&mDriverApiStorage) % alignof(DriverApi) == 0 );
    ::new(&mDriverApiStorage) DriverApi(*mDriver, mCommandBufferQueue.getCircularBuffer());

    DriverApi& driverApi = getDriverApi();

    mActiveFeatureLevel = std::min(mActiveFeatureLevel, driverApi.getFeatureLevel());

    LOG(INFO) << "Backend feature level: " << int(driverApi.getFeatureLevel());
    LOG(INFO) << "FEngine feature level: " << int(mActiveFeatureLevel);

    // the object motion vectors pass renders into an RG16F color target
    mIsRG16FColorRenderTargetSupported =
            driverApi.isRenderTargetFormatSupported(TextureFormat::RG16F);

    mResourceAllocatorDisposer = std::make_shared<TextureCacheDisposer>(driverApi);

    mFullScreenTriangleVb = downcast(VertexBuffer::Builder()
            .vertexCount(3)
            .bufferCount(1)
            .attribute(POSITION, 0, VertexBuffer::AttributeType::FLOAT4, 0)
            .build(*this));

    mFullScreenTriangleVb->setBufferAt(*this, 0,
            { sFullScreenTriangleVertices, sizeof(sFullScreenTriangleVertices) });

    mFullScreenTriangleIb = downcast(IndexBuffer::Builder()
            .indexCount(3)
            .bufferType(IndexBuffer::IndexType::USHORT)
            .build(*this));

    mFullScreenTriangleIb->setBuffer(*this,
            { sFullScreenTriangleIndices, sizeof(sFullScreenTriangleIndices) });

    mFullScreenTriangleRph = driverApi.createRenderPrimitive(
            mFullScreenTriangleVb->getHwHandle(), mFullScreenTriangleIb->getHwHandle(),
            PrimitiveType::TRIANGLES);

    // Compute a clip-space [-1 to 1] to texture space [0 to 1] matrix, taking into account
    // backend differences.
    const bool textureSpaceYFlipped = mBackend == Backend::METAL || mBackend == Backend::VULKAN ||
                                      mBackend == Backend::WEBGPU;
    if (textureSpaceYFlipped) {
        mUvFromClipMatrix = mat4f(mat4f::row_major_init{
                0.5f,  0.0f,   0.0f, 0.5f,
                0.0f, -0.5f,   0.0f, 0.5f,
                0.0f,  0.0f,   1.0f, 0.0f,
                0.0f,  0.0f,   0.0f, 1.0f
        });
    } else {
        mUvFromClipMatrix = mat4f(mat4f::row_major_init{
                0.5f,  0.0f,   0.0f, 0.5f,
                0.0f,  0.5f,   0.0f, 0.5f,
                0.0f,  0.0f,   1.0f, 0.0f,
                0.0f,  0.0f,   0.0f, 1.0f
        });
    }

    // initialize the dummy textures so that their contents are not undefined

    mDefaultIblTexture = downcast(Texture::Builder()
            .width(1).height(1).levels(1)
            .format(Texture::InternalFormat::RGBA8)
            .sampler(Texture::Sampler::SAMPLER_CUBEMAP)
            .build(*this));

    static constexpr std::array<uint32_t, 6> zeroCubemap{};
    static constexpr std::array<uint32_t, 1> zeroRGBA{};
    static constexpr std::array<uint32_t, 1> oneRGBA{ 0xffffffff };
    static constexpr std::array<float   , 1> oneFloat{ 1.0f };
    auto const size = [](auto&& array) {
        return array.size() * sizeof(decltype(array[0]));
    };

    driverApi.update3DImage(mDefaultIblTexture->getHwHandle(), 0, 0, 0, 0, 1, 1, 6,
            { zeroCubemap.data(), size(zeroCubemap), Texture::Format::RGBA, Texture::Type::UBYTE });

    // 3 bands = 9 float3
    constexpr float sh[9 * 3] = { 0.0f };
    mDefaultIbl = downcast(IndirectLight::Builder()
            .irradiance(3, reinterpret_cast<const float3*>(sh))
            .build(*this));

    mDefaultRenderTarget = driverApi.createDefaultRenderTarget();

    // Create a dummy morph target buffer, without using the builder
    mDummyMorphTargetBuffer = createMorphTargetBuffer(
            FMorphTargetBuffer::EmptyMorphTargetBuilder());

    // create dummy textures we need throughout the engine
    mDummyOneTexture = driverApi.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, 1, 1, 1, TextureUsage::DEFAULT);

    mDummyZeroTexture = driverApi.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, 1, 1, 1, TextureUsage::DEFAULT);

    driverApi.update3DImage(mDummyOneTexture, 0, 0, 0, 0, 1, 1, 1,
            { oneRGBA.data(), size(oneRGBA), Texture::Format::RGBA, Texture::Type::UBYTE });

    driverApi.update3DImage(mDummyZeroTexture, 0, 0, 0, 0, 1, 1, 1,
            { zeroRGBA.data(), size(zeroRGBA), Texture::Format::RGBA, Texture::Type::UBYTE });


    mPerViewDescriptorSetLayoutSsrVariant = {
            mHwDescriptorSetLayoutFactory,
            driverApi,
            descriptor_sets::getSsrVariantLayout() };

    mPerViewDescriptorSetLayoutDepthVariant = {
            mHwDescriptorSetLayoutFactory,
            driverApi,
            descriptor_sets::getDepthVariantLayout() };

    mPerRenderableDescriptorSetLayout = {
            mHwDescriptorSetLayoutFactory,
            driverApi,
            descriptor_sets::getPerRenderableLayout() };

    FMaterial::DefaultMaterialBuilder defaultMaterialBuilder;
    defaultMaterialBuilder.package(
            MATERIALS_DEFAULTMATERIAL_DATA, MATERIALS_DEFAULTMATERIAL_SIZE);
    FMaterial* const defaultMaterial = downcast(defaultMaterialBuilder.build(*this));
    mDefaultMaterial = defaultMaterial;

    // We must commit the default material instance here. It may not be used in a scene, but its
    // descriptor set may still be used for shared variants.
    //
    // Note that this material instance is instantiated before the creation of UboManager, so at
    // this point `isUboBatchingEnabled` is `false`, and it will fall back to individual UBO
    // automatically.
    mDefaultMaterialInstance = defaultMaterial->getDefaultInstance();
    mDefaultMaterialInstance->commit(driverApi, mUboManager);

    if (UTILS_UNLIKELY(getSupportedFeatureLevel() >= FeatureLevel::FEATURE_LEVEL_1)) {
        // UBO batching is not supported in feature level 0
        bool uboBatching = features.material.enable_material_instance_uniform_batching &&
                           !driverApi.isWorkaroundNeeded(
                                   Workaround::DISABLE_MATERIAL_INSTANCE_UNIFORM_BATCHING);
        if (uboBatching) {
            // Ubo size of each material instance is at least 16 bytes.
            constexpr BufferAllocator::allocation_size_t minSlotSize = 16;
            auto const uboOffsetAlignment = static_cast<BufferAllocator::allocation_size_t>(
                    driverApi.getUniformBufferOffsetAlignment());
            BufferAllocator::allocation_size_t slotSize = std::max(minSlotSize, uboOffsetAlignment);
            mUboManager =
                    new UboManager(getDriverApi(), slotSize, mConfig.sharedUboInitialSizeInBytes);
        }

        // A user-supplied ColorGrading::Builder may hold non-owning pointers (toneMapper,
        // exportUser) whose lifetime only extends until Engine::Builder::build() returns, so build
        // it synchronously here. Only the default builder path (!mColorGradingBuilder.has_value())
        // is deferred to FEngine::getDefaultColorGrading().
        if (mColorGradingBuilder.has_value()) {
            mDefaultColorGrading = downcast(mColorGradingBuilder->build(*this));
        }

        constexpr float3 dummyPositions[1] = {};
        constexpr short4 dummyTangents[1] = {};
        mDummyMorphTargetBuffer->setPositionsAt(*this, 0, dummyPositions, 1, 0);
        mDummyMorphTargetBuffer->setTangentsAt(*this, 0, dummyTangents, 1, 0);

        mDummyOneTextureArray = driverApi.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
                TextureFormat::RGBA8, 1, 1, 1, 1, TextureUsage::DEFAULT);

        mDummyOneTextureArrayDepth = driverApi.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
                TextureFormat::DEPTH32F, 1, 1, 1, 1, TextureUsage::DEFAULT);

        mDummyZeroTextureArray = driverApi.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
                TextureFormat::RGBA8, 1, 1, 1, 1, TextureUsage::DEFAULT);

        driverApi.update3DImage(mDummyOneTextureArray, 0, 0, 0, 0, 1, 1, 1,
                { oneRGBA.data(), size(oneRGBA), Texture::Format::RGBA, Texture::Type::UBYTE });

        driverApi.update3DImage(mDummyOneTextureArrayDepth, 0, 0, 0, 0, 1, 1, 1,
                { oneFloat.data(), size(oneFloat), Texture::Format::DEPTH_COMPONENT, Texture::Type::FLOAT });

        driverApi.update3DImage(mDummyZeroTextureArray, 0, 0, 0, 0, 1, 1, 1,
                { zeroRGBA.data(), size(zeroRGBA), Texture::Format::RGBA, Texture::Type::UBYTE });

        size_t const dummyUboSize = std::max({
                size_t(CONFIG_MINSPEC_UBO_SIZE),
                sizeof(PerRenderableUib),
                sizeof(PerRenderableBoneUib),
                sizeof(PerRenderableMorphingUib),
                sizeof(ShadowUib),
                CONFIG_MAX_LIGHT_COUNT * sizeof(LightsUib),
                Froxelizer::getFroxelBufferByteCount(driverApi),
                Froxelizer::getFroxelRecordBufferByteCount(driverApi),
        });
        mDummyUniformBuffer = driverApi.createBufferObject(dummyUboSize,
                BufferObjectBinding::UNIFORM, BufferUsage::STATIC);
        if (UTILS_UNLIKELY(driverApi.isWorkaroundNeeded(Workaround::ADRENO_UNIFORM_ARRAY_CRASH))) {
            auto* const initData = driverApi.allocatePod<PerRenderableBoneUib::BoneData>(1);
            memset(initData, 0, sizeof(PerRenderableBoneUib::BoneData));
            driverApi.updateBufferObject(mDummyUniformBuffer,
                    { initData, sizeof(PerRenderableBoneUib::BoneData) }, 0);
        }

        mLightManager.init(*this);
        mDFG.init(*this);
    }
    mColorGradingBuilder.reset();

    mPostProcessManager.init();

    mDebugRegistry.registerProperty("d.shadowmap.debug_directional_shadowmap",
            &debug.shadowmap.debug_directional_shadowmap, [this] {
                mMaterials.forEach([this](FMaterial* material) {
                    if (material->getMaterialDomain() == MaterialDomain::SURFACE) {
                        material->getPrograms().setConstants({
                            { +ReservedSpecializationConstants::CONFIG_DEBUG_DIRECTIONAL_SHADOWMAP,
                              debug.shadowmap.debug_directional_shadowmap },
                        });
                    }
                });
            });

    mDebugRegistry.registerProperty("d.lighting.debug_froxel_visualization",
            &debug.lighting.debug_froxel_visualization, [this] {
                mMaterials.forEach([this](FMaterial* material) {
                    if (material->getMaterialDomain() == MaterialDomain::SURFACE) {
                        material->getPrograms().setConstants({
                            { +ReservedSpecializationConstants::CONFIG_DEBUG_FROXEL_VISUALIZATION,
                              debug.lighting.debug_froxel_visualization },
                        });
                    }
                });
            });

    mInitialized = true;
}

FEngine::~FEngine() noexcept {
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);
    assert_invariant(!mResourceAllocatorDisposer);
    delete mDriver;
    if (mOwnPlatform) {
        PlatformFactory::destroy(&mPlatform);
    }
}

void FEngine::shutdown() {
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);

    // by construction this should never be nullptr
    assert_invariant(mResourceAllocatorDisposer);

    FILAMENT_CHECK_PRECONDITION(ThreadUtils::isThisThread(mMainThreadId))
            << "Engine::shutdown() called from the wrong thread!";

#ifndef NDEBUG
    // print out some statistics about this run
    size_t const wm = mCommandBufferQueue.getHighWatermark();
    size_t const wmpct = wm / (getCommandBufferSize() / 100);
    DLOG(INFO) << "CircularBuffer: High watermark " << wm / 1024 << " KiB (" << wmpct << "%)";
#endif

    DriverApi& driver = getDriverApi();

    /*
     * Destroy our own state first
     */

    mPostProcessManager.terminate(driver);  // free-up post-process manager resources
    mResourceAllocatorDisposer->terminate();
    mResourceAllocatorDisposer.reset();
    mDFG.terminate(*this);                  // free-up the DFG
    mRenderableManager.terminate(driver);   // free-up all renderables
    mLightManager.terminate();              // free-up all lights
    mCameraManager.terminate(*this);        // free-up all cameras

    mPerViewDescriptorSetLayoutDepthVariant.terminate(mHwDescriptorSetLayoutFactory, driver);
    mPerViewDescriptorSetLayoutSsrVariant.terminate(mHwDescriptorSetLayoutFactory, driver);
    mPerRenderableDescriptorSetLayout.terminate(mHwDescriptorSetLayoutFactory, driver);

    driver.destroyRenderPrimitive(std::move(mFullScreenTriangleRph));

    destroy(mFullScreenTriangleIb);
    mFullScreenTriangleIb = nullptr;

    destroy(mFullScreenTriangleVb);
    mFullScreenTriangleVb = nullptr;

    destroy(mDummyMorphTargetBuffer);
    mDummyMorphTargetBuffer = nullptr;

    destroy(mDefaultIblTexture);
    mDefaultIblTexture = nullptr;

    destroy(mDefaultIbl);
    mDefaultIbl = nullptr;

    destroy(mDefaultColorGrading);
    mDefaultColorGrading = nullptr;

    // destroying the default material destroys its default instance
    mDefaultMaterialInstance = nullptr;
    destroy(mDefaultMaterial);
    mDefaultMaterial = nullptr;

    destroy(mUnprotectedDummySwapchain);
    mUnprotectedDummySwapchain = nullptr;

    /*
     * clean-up after the user -- we call terminate on each "leaked" object and clear each list.
     *
     * This should free up everything.
     */

    // try to destroy objects in the inverse dependency
    cleanupResourceList(std::move(mRenderers));
    cleanupResourceList(std::move(mViews));
    cleanupResourceList(std::move(mScenes));
    cleanupResourceList(std::move(mSkyboxes));
    cleanupResourceList(std::move(mColorGradings));

    // this must be done after Skyboxes and before materials
    destroy(mSkyboxMaterial);
    mSkyboxMaterial = nullptr;

    cleanupResourceList(std::move(mBufferObjects));
    cleanupResourceList(std::move(mIndexBuffers));
    cleanupResourceList(std::move(mMorphTargetBuffers));
    cleanupResourceList(std::move(mSkinningBuffers));
    cleanupResourceList(std::move(mVertexBuffers));
    cleanupResourceList(std::move(mTextures));
    cleanupResourceList(std::move(mRenderTargets));
    cleanupResourceList(std::move(mMaterials));
    cleanupResourceList(std::move(mInstanceBuffers));
    for (auto& item : mMaterialInstances) {
        cleanupResourceList(std::move(item.second));
    }

    /* Destroy any leftover items in the cache. This should be after material list cleanup to prevent
     * double-free.
     */
    mMaterialCache.terminate(*this);

    {
        LockGuard const lock(mFenceListLock);
        cleanupResourceList(std::move(mFences));
    }

    driver.destroyTexture(std::move(mDummyOneTexture));
    driver.destroyTexture(std::move(mDummyOneTextureArray));
    driver.destroyTexture(std::move(mDummyZeroTexture));
    driver.destroyTexture(std::move(mDummyZeroTextureArray));
    driver.destroyTexture(std::move(mDummyOneTextureArrayDepth));

    driver.destroyBufferObject(std::move(mDummyUniformBuffer));

    driver.destroyRenderTarget(std::move(mDefaultRenderTarget));

    if (isUboBatchingEnabled()) {
        mUboManager->terminate(driver);
        delete mUboManager;
        mUboManager = nullptr;
    }

    /*
     * Shutdown the backend...
     */

    // There might be commands added by the `terminate()` calls, so we need to flush all commands
    // up to this point. After flushCommandBuffer() is called, all pending commands are guaranteed
    // to be executed before the driver thread exits.
    flushCommandBuffer(mCommandBufferQueue);

    // now wait for all pending commands to be executed and the thread to exit
    mCommandBufferQueue.requestExit();
    if constexpr (!UTILS_HAS_THREADING) {
        execute();
        getDriverApi().terminate();
    } else {
        mDriverThread.join();
        // Driver::terminate() has been called here.
    }

    // Call user callbacks that might have been scheduled. This is the last chance to run them, so
    // it has to drain the ones that schedule other callbacks.
    // These callbacks CANNOT call driver APIs.
    getDriver().purgeAll();

    // Handle any pending deferred destruction for asynchronous objects. This must run after
    // purgeAll() because it dispatches the completion callback that settles `mCreationState`,
    // which in turn is used to determine whether an object can be garbage collected below.
    if (isAsynchronousModeEnabled()) {
        gcDeferredAsyncObjectDestruction();
        assert_invariant(mDeferredAsyncObjectDestruction.empty());
    }

    // and destroy the CommandStream
    std::destroy_at(std::launder(reinterpret_cast<DriverApi*>(&mDriverApiStorage)));

    /*
     * Terminate the JobSystem...
     */

    // detach this thread from the JobSystem
    mJobSystem.emancipate();
}

void FEngine::prepare(DriverApi& driver) {
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);
    // prepare() is called once per Renderer frame. Ideally we would upload the content of
    // UBOs that are visible only. It's not such a big issue because the actual upload() is
    // skipped if the UBO hasn't changed. Still we could have a lot of these.
    const bool useUboBatching = isUboBatchingEnabled();

    if (useUboBatching) {
        assert_invariant(mUboManager != nullptr);
        mUboManager->beginFrame(driver);
    }

    UboManager* uboManager = mUboManager;
    size_t const capacity = getMinCommandBufferSize();
    for (auto& materialInstanceList: mMaterialInstances) {
        materialInstanceList.second.forEach(
                [this, &driver, uboManager, capacity](FMaterialInstance const* item) {
                    // post-process materials instances must be commited explicitly because their
                    // parameters are typically not set at this point in time.
                    if (item->getMaterial()->getMaterialDomain() == MaterialDomain::SURFACE) {
                        // If the remaining space is less than half the capacity, we flush right
                        // away to allow some headroom for commands that might come later.
                        if (UTILS_UNLIKELY(driver.getCircularBuffer().getUsed() > capacity / 2)) {
                            flush();
                        }
                        item->commit(driver, uboManager);
                    }
                });
    }

    if (useUboBatching) {
        assert_invariant(mUboManager != nullptr);
        getUboManager()->finishBeginFrame(driver);
    }

    mMaterials.forEach([](FMaterial* material) {
#if FILAMENT_ENABLE_MATDBG // NOLINT(*-include-cleaner)
        material->checkProgramEdits();
#endif
    });
}

void FEngine::gc() {
    JobSystem& js = getJobSystem();
    JobSystem::Job* asyncJob = nullptr;

    if (isAsynchronousModeEnabled()) {
        asyncJob = js.createJob();
        js.run(jobs::createJob(js, asyncJob, &FEngine::gcDeferredAsyncObjectDestruction, this));
    }

    mLightManager.gc();
    mTransformManager.gc();
    mCameraManager.gc(*this);
    mRenderableManager.gc(getDriverApi());
    mScenes.forEach([](FScene* scene) {
        scene->gc();
    });

    // Because the managers just drained their pending destructions and updated their watermarks
    // to the latest harvested epoch, advanceEpoch() will see the highest possible safe threshold,
    // allowing it to reclaim the maximum amount of global IDs this frame.
    mEntityManager.advanceEpoch();

    if (asyncJob) {
        js.runAndWait(asyncJob);
    }
}

void FEngine::gcDeferredAsyncObjectDestruction() {
    if (mDeferredAsyncObjectDestruction.empty()) {
        return;
    }
    auto it = std::remove_if(
            mDeferredAsyncObjectDestruction.begin(),
            mDeferredAsyncObjectDestruction.end(),
            [](auto& f) {
                return f(); // Returns true if it should be removed
            }
    );
    // Actually erase the elements from the vector
    mDeferredAsyncObjectDestruction.erase(it, mDeferredAsyncObjectDestruction.end());
}

void FEngine::submitFrame() {
    if (isUboBatchingEnabled()) {
        DriverApi& driver = getDriverApi();
        getUboManager()->endFrame(driver);
    }
}

void FEngine::flush() {
    if (UTILS_VERY_UNLIKELY(mCommandBufferQueue.hasUnrecoverableError())) {
        return;
    }
    propagateBackendException();

    // flush the command buffer
    flushCommandBuffer(mCommandBufferQueue);

    // In single-threaded mode, we have to call execute() to drain the command
    // buffer to really free up space
    if constexpr (!UTILS_HAS_THREADING) {
        execute();
    }
}

void FEngine::flushAndWait() {
    flushAndWait(FENCE_WAIT_FOR_EVER);
}

bool FEngine::flushAndWait(uint64_t const timeout) {
    if (UTILS_VERY_UNLIKELY(mCommandBufferQueue.hasUnrecoverableError())) {
        return false;
    }
    propagateBackendException();

    FILAMENT_CHECK_PRECONDITION(!mCommandBufferQueue.isPaused())
            << "Cannot call Engine::flushAndWait() when rendering thread is paused!";

    // first make sure we've not terminated filament
    FILAMENT_CHECK_PRECONDITION(!mCommandBufferQueue.isExitRequested())
            << "Calling Engine::flushAndWait() after Engine::shutdown()!";

    // enqueue finish command -- this will stall in the driver until the GPU is done
    getDriverApi().finish();

    FenceStatus status = FenceStatus::CONDITION_SATISFIED;
    if constexpr (UTILS_HAS_THREADING) {
        FFence* fence = createFence();
        status = fence->wait(FFence::Mode::FLUSH, timeout);
        destroy(fence);
    } else {
        // Without threads nothing could signal a fence, so run the commands here instead.
        // flush() executes them, finish() included, before it returns.
        flush();
    }

    // finally, execute callbacks that might have been scheduled
    getDriver().purge();

    return status == FenceStatus::CONDITION_SATISFIED;
}

// -----------------------------------------------------------------------------------------------
// Render thread / command queue
// -----------------------------------------------------------------------------------------------

int FEngine::loop() {
    if (mPlatform == nullptr) {
        mPlatform = PlatformFactory::create(&mBackend);
        mOwnPlatform = true;
        LOG(INFO) << "FEngine resolved backend: " << to_string(mBackend);
        if (mPlatform == nullptr) {
            LOG(ERROR) << "Selected backend not supported in this build.";
            mDriverBarrier.latch();
            return 0;
        }
    }

    JobSystem::setThreadName("FEngine::loop");
    JobSystem::setThreadPriority(JobSystem::Priority::DISPLAY);

    mDriver = mPlatform->createDriver(mSharedGLContext, getDriverConfig(this));

    mDriverBarrier.latch();
    if (UTILS_UNLIKELY(!mDriver)) {
        // if we get here, it's because the driver couldn't be initialized and the problem has
        // been logged.
        return 0;
    }

#if FILAMENT_ENABLE_MATDBG
    if (auto portString = getPortString("FILAMENT_MATDBG_PORT"); !portString.empty()) {
        const int port = atoi(portString.c_str());

        ShaderLanguage preferredLanguage = ShaderLanguage::UNSPECIFIED;
        if (mBackend == Backend::METAL) {
            preferredLanguage = ShaderLanguage::MSL;
        }

        debug.server = new matdbg::DebugServer(mBackend,
                mDriver->getShaderLanguages(preferredLanguage).front(),
                matdbg::DbgShaderModel((uint8_t) mDriver->getShaderModel()), port);

        // Sometimes the server can fail to spin up (e.g. if the above port is already in use).
        // When this occurs, carry onward, developers can look at civetweb.txt for details.
        if (!debug.server->isReady()) {
            delete debug.server;
            debug.server = nullptr;
        } else {
            debug.server->setEditCallback(FMaterial::onEditCallback);
            debug.server->setQueryCallback(FMaterial::onQueryCallback);
        }
    }
#endif

#if FILAMENT_ENABLE_FGVIEWER // NOLINT(*-include-cleaner)
    if (auto portString = getPortString("FILAMENT_FGVIEWER_PORT"); !portString.empty()) {
        debug.fgviewer = new FgviewerManager(*this, std::move(portString));
        // Sometimes the server can fail to spin up (e.g. if the above port is already in use).
        // When this occurs, carry onward, developers can look at civetweb.txt for details.
        if (!debug.fgviewer->isReady()) {
            delete debug.fgviewer;
            debug.fgviewer = nullptr;
        }
    }
#endif

    while (true) {
        if (!execute()) {
            break;
        }
    }

#if FILAMENT_ENABLE_MATDBG
    if(debug.server) {
        delete debug.server;
    }
#endif
#if FILAMENT_ENABLE_FGVIEWER
    if (debug.fgviewer) {
        delete debug.fgviewer;
    }
#endif

    // terminate() is a synchronous API
    getDriverApi().terminate();
    return 0;
}

void FEngine::flushCommandBuffer(CommandBufferQueue& commandBufferQueue) const {
    if (!commandBufferQueue.hasUnrecoverableError()) {
        getDriver().purge();
        commandBufferQueue.flush();
    }
}

const FMaterial* FEngine::getSkyboxMaterial() noexcept {
    if (UTILS_UNLIKELY(mSkyboxMaterial == nullptr)) {
        mSkyboxMaterial = FSkybox::createMaterial(*this);
    }
    return mSkyboxMaterial;
}

const FColorGrading* FEngine::getDefaultColorGrading() noexcept {
    if (UTILS_UNLIKELY(mDefaultColorGrading == nullptr &&
                getSupportedFeatureLevel() >= FeatureLevel::FEATURE_LEVEL_1)) {
        assert_invariant(!mColorGradingBuilder.has_value());
        mDefaultColorGrading = downcast(ColorGrading::Builder().build(*this));
    }
    return mDefaultColorGrading;
}

// -----------------------------------------------------------------------------------------------
// Resource management
// -----------------------------------------------------------------------------------------------

/*
 * Object created from a Builder
 */

template<typename T, typename ... ARGS>
T* FEngine::create(ResourceList<T>& list,
        typename T::Builder const& builder, ARGS&& ... args) noexcept {
    T* p = mHeapAllocator.make<T>(*this, builder, std::forward<ARGS>(args)...);
    if (UTILS_LIKELY(p)) {
        list.insert(p);
    }
    return p;
}

FBufferObject* FEngine::createBufferObject(const BufferObject::Builder& builder) noexcept {
    return create(mBufferObjects, builder);
}

FVertexBuffer* FEngine::createVertexBuffer(const VertexBuffer::Builder& builder) noexcept {
    return create(mVertexBuffers, builder);
}

FIndexBuffer* FEngine::createIndexBuffer(const IndexBuffer::Builder& builder) noexcept {
    return create(mIndexBuffers, builder);
}

FSkinningBuffer* FEngine::createSkinningBuffer(const SkinningBuffer::Builder& builder) noexcept {
    return create(mSkinningBuffers, builder);
}

FMorphTargetBuffer* FEngine::createMorphTargetBuffer(const MorphTargetBuffer::Builder& builder) noexcept {
    return create(mMorphTargetBuffers, builder);
}

FInstanceBuffer* FEngine::createInstanceBuffer(const InstanceBuffer::Builder& builder) noexcept {
    return create(mInstanceBuffers, builder);
}

FTexture* FEngine::createTexture(const Texture::Builder& builder) noexcept {
    return create(mTextures, builder);
}

FIndirectLight* FEngine::createIndirectLight(const IndirectLight::Builder& builder) noexcept {
    return create(mIndirectLights, builder);
}

FMaterial* FEngine::createMaterial(const Material::Builder& builder,
        MaterialDefinition const& definition) noexcept {
    return create(mMaterials, builder, definition);
}

FSkybox* FEngine::createSkybox(const Skybox::Builder& builder) noexcept {
    return create(mSkyboxes, builder);
}

FFramePacer* FEngine::createFramePacer(const FramePacer::Builder& builder) noexcept {
    return create(mFramePacers, builder);
}

FColorGrading* FEngine::createColorGrading(const ColorGrading::Builder& builder) noexcept {
    return create(mColorGradings, builder);
}

FStream* FEngine::createStream(const Stream::Builder& builder) noexcept {
    return create(mStreams, builder);
}

FRenderTarget* FEngine::createRenderTarget(const RenderTarget::Builder& builder) noexcept {
    return create(mRenderTargets, builder);
}

/*
 * Special cases
 */

FRenderer* FEngine::createRenderer() noexcept {
    FRenderer* p = mHeapAllocator.make<FRenderer>(*this);
    if (UTILS_LIKELY(p)) {
        mRenderers.insert(p);
    }
    return p;
}

FMaterialInstance* FEngine::createMaterialInstance(const FMaterial* material,
        const FMaterialInstance* other, const char* name) noexcept {
    FMaterialInstance* p = mHeapAllocator.make<FMaterialInstance>(*this, other, name);
    if (UTILS_LIKELY(p)) {
        auto const pos = mMaterialInstances.emplace(material, "MaterialInstance");
        pos.first->second.insert(p);
    }
    return p;
}

FMaterialInstance* FEngine::createMaterialInstance(const FMaterial* material,
        const char* name) noexcept {
    FMaterialInstance* p = mHeapAllocator.make<FMaterialInstance>(*this, material, name);
    if (UTILS_LIKELY(p)) {
        auto pos = mMaterialInstances.emplace(material, "MaterialInstance");
        pos.first->second.insert(p);
    }
    return p;
}

/*
 * Objects created without a Builder
 */

FScene* FEngine::createScene() noexcept {
    FScene* p = mHeapAllocator.make<FScene>(*this);
    if (UTILS_LIKELY(p)) {
        mScenes.insert(p);
    }
    return p;
}

FView* FEngine::createView() noexcept {
    FView* p = mHeapAllocator.make<FView>(*this);
    if (UTILS_LIKELY(p)) {
        mViews.insert(p);
    }
    return p;
}

FFence* FEngine::createFence() noexcept {
    FFence* p = mHeapAllocator.make<FFence>(*this);
    if (UTILS_LIKELY(p)) {
        LockGuard const guard(mFenceListLock);
        mFences.insert(p);
    }
    return p;
}

FSwapChain* FEngine::createSwapChain(void* nativeWindow, uint64_t flags) noexcept {
    if (UTILS_UNLIKELY(flags & backend::SWAP_CHAIN_CONFIG_APPLE_CVPIXELBUFFER)) {
        // If this flag is set, then the nativeWindow is a CVPixelBufferRef.
        // The call to setupExternalImage is synchronous, and allows the driver to take ownership of
        // the buffer on this thread.
        // For non-Metal backends, this is a no-op.
        getDriverApi().setupExternalImage(nativeWindow);
    }
    FSwapChain* p = mHeapAllocator.make<FSwapChain>(*this, nativeWindow, flags);
    if (UTILS_LIKELY(p)) {
        mSwapChains.insert(p);
    }
    return p;
}

FSwapChain* FEngine::createSwapChain(uint32_t width, uint32_t height, uint64_t flags) noexcept {
    FSwapChain* p = mHeapAllocator.make<FSwapChain>(*this, width, height, flags);
    if (UTILS_LIKELY(p)) {
        mSwapChains.insert(p);
    }
    return p;
}

FSync* FEngine::createSync() noexcept {
    FSync* p = mHeapAllocator.make<FSync>(*this);
    if (UTILS_LIKELY(p)) {
        LockGuard const guard(mSyncListLock);
        mSyncs.insert(p);
    }
    return p;
}

/*
 * Objects created with a component manager
 */


FCamera* FEngine::createCamera(Entity const entity) noexcept {
    return mCameraManager.create(*this, entity);
}

FCamera* FEngine::getCameraComponent(Entity const entity) noexcept {
    auto const ci = mCameraManager.getInstance(entity);
    return ci ? mCameraManager.getCamera(ci) : nullptr;
}

FCamera const* FEngine::getCameraComponent(Entity const entity) const noexcept {
    auto const ci = mCameraManager.getInstance(entity);
    return ci ? mCameraManager.getCamera(ci) : nullptr;
}

void FEngine::destroyCameraComponent(Entity const entity) noexcept {
    mCameraManager.destroy(entity, *this);
}


void FEngine::createRenderable(const RenderableManager::Builder& builder, Entity const entity) {
    mRenderableManager.create(builder, entity);
    auto& tcm = mTransformManager;
    // if this entity doesn't have a transform component, add one.
    if (!tcm.hasComponent(entity)) {
        tcm.create(entity, 0, mat4f());
    }
}

void FEngine::createLight(const LightManager::Builder& builder, Entity const entity) {
    mLightManager.create(builder, entity);
}

// -----------------------------------------------------------------------------------------------

template<typename T, typename = void>
struct HasIsCreationSettled : std::false_type {};

template<typename T>
struct HasIsCreationSettled<T, std::void_t<decltype(std::declval<T>().isCreationSettled())>>
        : std::true_type {};

template<typename T>
void FEngine::destroyOrDeferFrontendObject(T* p) {
    if constexpr (HasIsCreationSettled<T>::value) {
        // The presence of 'isCreationSettled' in type T implies it supports asynchronous creation.
        // While creation is in flight, the creation process holds references to the frontend object
        // to move `mCreationState` out of CREATING (see FTexture::FTexture), so freeing it now
        // would be a use-after-free on whichever thread runs the completion callback. In regular
        // (non-async) mode `isCreationSettled` always returns true, so nothing is deferred.
        if (!p->isCreationSettled()) {
            mDeferredAsyncObjectDestruction.push_back([this, p]() {
                if (!p->isCreationSettled()) {
                    return false;
                }
                mHeapAllocator.destroy(p);
                return true;
            });
            return;
        }
    }
    mHeapAllocator.destroy(p);
}

template<typename T>
UTILS_NOINLINE
void FEngine::cleanupResourceList(ResourceList<T>&& list) {
    if (UTILS_UNLIKELY(!list.empty())) {
#ifndef NDEBUG
        DLOG(INFO) << "cleaning up " << list.size() << " leaked "
                   << CallStack::typeName<T>().c_str();
#endif
        list.forEach([this](T* item) {
            item->terminate(*this);
            // Leaked asynchronous objects can still be referenced by an in-flight creation, so
            // this must defer just like terminateAndDestroy(). gcDeferredAsyncObjectDestruction()
            // in shutdown() drains whatever is deferred here.
            destroyOrDeferFrontendObject(item);
        });
        list.clear();
    }
}


// -----------------------------------------------------------------------------------------------

template<typename T>
UTILS_ALWAYS_INLINE
bool FEngine::isValid(const T* ptr, ResourceList<T> const& list) const {
    auto& l = const_cast<ResourceList<T>&>(list);
    return l.find(ptr) != l.end();
}

UTILS_NOINLINE
static void logDoubleFree(void const* ptr, const char* mangledName) {
#if UTILS_HAS_RTTI
    auto const typeName = CallStack::demangleTypeName(mangledName);
    const char* const typeNameCStr = typeName.c_str();
#else
    (void) mangledName;
    const char* const typeNameCStr = "<no-rtti>";
#endif
    ASSERT_PRECONDITION_NON_FATAL(false,
            "Object %s at %p doesn't exist (double free?)", typeNameCStr, ptr);
}

template<typename T>
UTILS_ALWAYS_INLINE
bool FEngine::terminateAndDestroy(const T* ptr, ResourceList<T>& list) {
    if (ptr == nullptr) return true;
    if (UTILS_UNLIKELY(!list.remove(ptr))) {
#if UTILS_HAS_RTTI
        logDoubleFree(ptr, typeid(T).name());
#else
        logDoubleFree(ptr, nullptr);
#endif
        return false;
    }

    T* p = const_cast<T*>(ptr);

    // Terminate the backend resources immediately as they're unnecessary from this point. The
    // frontend object itself may have to outlive this call, see destroyOrDeferFrontendObject().
    p->terminate(*this);
    destroyOrDeferFrontendObject(p);
    return true;
}



// -----------------------------------------------------------------------------------------------

UTILS_NOINLINE
bool FEngine::destroy(const FBufferObject* p) {
    return terminateAndDestroy(p, mBufferObjects);
}

UTILS_NOINLINE
bool FEngine::destroy(const FVertexBuffer* p) {
    return terminateAndDestroy(p, mVertexBuffers);
}

UTILS_NOINLINE
bool FEngine::destroy(const FIndexBuffer* p) {
    return terminateAndDestroy(p, mIndexBuffers);
}

UTILS_NOINLINE
bool FEngine::destroy(const FSkinningBuffer* p) {
    return terminateAndDestroy(p, mSkinningBuffers);
}

UTILS_NOINLINE
bool FEngine::destroy(const FMorphTargetBuffer* p) {
    return terminateAndDestroy(p, mMorphTargetBuffers);
}

UTILS_NOINLINE
bool FEngine::destroy(const FRenderer* p) {
    return terminateAndDestroy(p, mRenderers);
}

UTILS_NOINLINE
bool FEngine::destroy(const FScene* p) {
    return terminateAndDestroy(p, mScenes);
}

UTILS_NOINLINE
bool FEngine::destroy(const FSkybox* p) {
    return terminateAndDestroy(p, mSkyboxes);
}

UTILS_NOINLINE
bool FEngine::destroy(const FFramePacer* p) {
    return terminateAndDestroy(p, mFramePacers);
}

UTILS_NOINLINE
bool FEngine::destroy(const FColorGrading* p) {
    return terminateAndDestroy(p, mColorGradings);
}

UTILS_NOINLINE
bool FEngine::destroy(const FTexture* p) {
    return terminateAndDestroy(p, mTextures);
}

UTILS_NOINLINE
bool FEngine::destroy(const FRenderTarget* p) {
    return terminateAndDestroy(p, mRenderTargets);
}

UTILS_NOINLINE
bool FEngine::destroy(const FView* p) {
    return terminateAndDestroy(p, mViews);
}

UTILS_NOINLINE
bool FEngine::destroy(const FIndirectLight* p) {
    return terminateAndDestroy(p, mIndirectLights);
}

UTILS_NOINLINE
bool FEngine::destroy(const FFence* p) {
    LockGuard const lock(mFenceListLock);
    return terminateAndDestroy(p, mFences);
}

UTILS_NOINLINE
bool FEngine::destroy(const FSwapChain* p) {
    return terminateAndDestroy(p, mSwapChains);
}

UTILS_NOINLINE
bool FEngine::destroy(const FSync* p) {
    LockGuard const lock(mSyncListLock);
    return terminateAndDestroy(p, mSyncs);
}

UTILS_NOINLINE
bool FEngine::destroy(const FStream* p) {
    return terminateAndDestroy(p, mStreams);
}

UTILS_NOINLINE
bool FEngine::destroy(const FInstanceBuffer* p){
    return terminateAndDestroy(p, mInstanceBuffers);
}

UTILS_NOINLINE
bool FEngine::destroy(const FMaterial* p) {
    if (p == nullptr) return true;
    bool const success = terminateAndDestroy(p, mMaterials);
    if (UTILS_LIKELY(success)) {
        auto const pos = mMaterialInstances.find(p);
        if (UTILS_LIKELY(pos != mMaterialInstances.cend())) {
            mMaterialInstances.erase(pos);
        }
    }
    return success;
}

UTILS_NOINLINE
bool FEngine::destroy(const FMaterialInstance* p) {
    if (p == nullptr) return true;

    // Check that the material instance we're destroying is not in use in the RenderableManager
    // To do this, we currently need to inspect all render primitives in the RenderableManager
    if (features.engine.debug.assert_material_instance_in_use) {
        EntityManager const& em = mEntityManager;
        FRenderableManager const& rcm = mRenderableManager;
        Entity const* entities = rcm.getEntities();
        size_t const count = rcm.getComponentCount();
        for (size_t i = 0; i < count; i++) {
            Entity const entity = entities[i];
            RenderableManager::Instance const ri = rcm.getInstance(entity);
            size_t const primitiveCount = rcm.getPrimitiveCount(ri, 0);
            for (size_t j = 0; j < primitiveCount; j++) {
                auto const* const mi = rcm.getMaterialInstanceAt(ri, 0, j);
                if (UTILS_VERY_UNLIKELY(mi == p)) {
                    // if we have a match, we check again with the liveness of the entity
                    FILAMENT_CHECK_PRECONDITION(mi != p || !em.isAlive(entity))
                            << "destroying MaterialInstance \"" << mi->getName()
                            << "\" which is still in use by Renderable (entity=" << entity.getId()
                            << ", instance=" << ri.asValue() << ", index=" << j << ")";
                }
            }
        }
    }

    if (p->isDefaultInstance()) return false;
    auto const pos = mMaterialInstances.find(p->getMaterial());
    assert_invariant(pos != mMaterialInstances.cend());
    if (pos != mMaterialInstances.cend()) {
        return terminateAndDestroy(p, pos->second);
    }
    // this shouldn't happen, this would be double-free
    return false;
}

UTILS_NOINLINE
void FEngine::destroy(Entity const e) {
    mRenderableManager.destroy(e, getDriverApi());
    mLightManager.destroy(e);
    mTransformManager.destroy(e);
    mCameraManager.destroy(e, *this);
}

bool FEngine::isValid(const FBufferObject* p) const {
    return isValid(p, mBufferObjects);
}

bool FEngine::isValid(const FVertexBuffer* p) const {
    return isValid(p, mVertexBuffers);
}

bool FEngine::isValid(const FFence* p) const {
    LockGuard const lock(mFenceListLock);
    return isValid(p, mFences);
}

bool FEngine::isValid(const FSync* p) const {
    LockGuard const lock(mSyncListLock);
    return isValid(p, mSyncs);
}

bool FEngine::isValid(const FIndexBuffer* p) const {
    return isValid(p, mIndexBuffers);
}

bool FEngine::isValid(const FSkinningBuffer* p) const {
    return isValid(p, mSkinningBuffers);
}

bool FEngine::isValid(const FMorphTargetBuffer* p) const {
    return isValid(p, mMorphTargetBuffers);
}

bool FEngine::isValid(const FIndirectLight* p) const {
    return isValid(p, mIndirectLights);
}

bool FEngine::isValid(const FMaterial* p) const {
    return isValid(p, mMaterials);
}

bool FEngine::isValid(const FMaterial* m, const FMaterialInstance* p) const {
    // first make sure the material we're given is valid.
    if (!isValid(m)) {
        return false;
    }

    // then find the material instance list for that material
    auto const it = mMaterialInstances.find(m);
    if (it == mMaterialInstances.end()) {
        // this could happen if this material has no material instances at all
        return false;
    }

    // finally validate the material instance
    return isValid(p, it->second);
}

bool FEngine::isValidExpensive(const FMaterialInstance* p) const {
    return std::any_of(mMaterialInstances.cbegin(), mMaterialInstances.cend(),
            [this, p](auto&& entry) {
        return isValid(p, entry.second);
    });
}

bool FEngine::isValid(const FRenderer* p) const {
    return isValid(p, mRenderers);
}

bool FEngine::isValid(const FScene* p) const {
    return isValid(p, mScenes);
}

bool FEngine::isValid(const FSkybox* p) const {
    return isValid(p, mSkyboxes);
}

bool FEngine::isValid(const FColorGrading* p) const {
    return isValid(p, mColorGradings);
}

bool FEngine::isValid(const FSwapChain* p) const {
    return isValid(p, mSwapChains);
}

bool FEngine::isValid(const FStream* p) const {
    return isValid(p, mStreams);
}

bool FEngine::isValid(const FTexture* p) const {
    return isValid(p, mTextures);
}

bool FEngine::isValid(const FRenderTarget* p) const {
    return isValid(p, mRenderTargets);
}

bool FEngine::isValid(const FView* p) const {
    return isValid(p, mViews);
}

bool FEngine::isValid(const FInstanceBuffer* p) const {
    return isValid(p, mInstanceBuffers);
}

size_t FEngine::getBufferObjectCount() const noexcept { return mBufferObjects.size(); }
size_t FEngine::getViewCount() const noexcept { return mViews.size(); }
size_t FEngine::getSceneCount() const noexcept { return mScenes.size(); }
size_t FEngine::getSwapChainCount() const noexcept { return mSwapChains.size(); }
size_t FEngine::getStreamCount() const noexcept { return mStreams.size(); }
size_t FEngine::getIndexBufferCount() const noexcept { return mIndexBuffers.size(); }
size_t FEngine::getSkinningBufferCount() const noexcept { return mSkinningBuffers.size(); }
size_t FEngine::getMorphTargetBufferCount() const noexcept { return mMorphTargetBuffers.size(); }
size_t FEngine::getInstanceBufferCount() const noexcept { return mInstanceBuffers.size(); }
size_t FEngine::getVertexBufferCount() const noexcept { return mVertexBuffers.size(); }
size_t FEngine::getIndirectLightCount() const noexcept { return mIndirectLights.size(); }
size_t FEngine::getMaterialCount() const noexcept { return mMaterials.size(); }
size_t FEngine::getTextureCount() const noexcept { return mTextures.size(); }
size_t FEngine::getSkyboxeCount() const noexcept { return mSkyboxes.size(); }
size_t FEngine::getColorGradingCount() const noexcept { return mColorGradings.size(); }
size_t FEngine::getRenderTargetCount() const noexcept { return mRenderTargets.size(); }

AsyncCallId FEngine::runCommandAsync(Invocable<void()>&& command,
        CallbackHandler* handler, AsyncCompletionCallback onComplete, void* user) {

    struct RunCommandAsyncCallback {
        AsyncCompletionCallback userCallback;
        void* userParam;
        static void func(void* wrappedData, AsyncCallStatus const status) {
            auto const* const data = static_cast<RunCommandAsyncCallback*>(wrappedData);
            data->userCallback(data->userParam, status);
            delete data;
        }
    };
    auto* const wrappedData = new(std::nothrow) RunCommandAsyncCallback{
            std::move(onComplete), user };

    return getDriverApi().queueCommandAsync(std::move(command), handler, &RunCommandAsyncCallback::func,
            wrappedData);
}

bool FEngine::cancelAsyncCall(AsyncCallId const id) {
    return getDriver().cancelAsyncJob(id);
}

size_t FEngine::getMaxShadowMapCount() const noexcept {
    return features.engine.shadows.use_shadow_atlas ?
        CONFIG_MAX_SHADOWMAPS : CONFIG_MAX_SHADOW_LAYERS;
}

void* FEngine::streamAlloc(size_t const size, size_t const alignment) noexcept {
    // we allow this only for small allocations
    if (size > 65536) {
        return nullptr;
    }
    return getDriverApi().allocate(size, alignment);
}

bool FEngine::execute() {
    // wait until we get command buffers to be executed (or thread exit requested)
    auto const buffers = mCommandBufferQueue.waitForCommands();
    if (UTILS_UNLIKELY(buffers.empty())) {
        return false;
    }

    if (UTILS_VERY_UNLIKELY(mCommandBufferQueue.hasUnrecoverableError())) {
        for (auto& item : buffers) {
            mCommandBufferQueue.releaseBuffer(item);
        }
        return true;
    }


    // execute all command buffers
    auto& driver = getDriverApi();
    size_t i = 0;
#ifdef __EXCEPTIONS
    try {
#endif
        for (; i < buffers.size(); ++i) {
            auto& item = buffers[i];
            if (UTILS_LIKELY(item.begin)) {
                driver.execute(item.begin);
                mCommandBufferQueue.releaseBuffer(item);
            }
        }
#ifdef __EXCEPTIONS
    } catch (...) {
        mCommandBufferQueue.setUnrecoverableException(std::current_exception());
        mDriver->setUnrecoverableError();
        setFenceUnrecoverableError();
        // Release remaining buffers (including the one that failed)
        for (; i < buffers.size(); ++i) {
            mCommandBufferQueue.releaseBuffer(buffers[i]);
        }
    }
#endif

    return true;
}

void FEngine::destroy(FEngine* engine) {
    if (engine) {
        engine->shutdown();
        delete engine;
    }
}

bool FEngine::isPaused() const noexcept {
    return mCommandBufferQueue.isPaused();
}

void FEngine::setPaused(bool const paused) {
    mCommandBufferQueue.setPaused(paused);
}

void FEngine::setFenceUnrecoverableError() noexcept {
    LockGuard const lock(mFenceLock);
    mFenceHasUnrecoverableError = true;
    mFenceCondition.notify_all();
}

void FEngine::signalFence(FenceSignal& signal, FenceSignal::State s) noexcept {
    LockGuard const lock(mFenceLock);
    signal.mState = s;
    mFenceCondition.notify_all();
}

Fence::FenceStatus FEngine::waitFence(FenceSignal& signal, uint64_t const timeout) noexcept {
    UniqueLock lock(mFenceLock);
    while (signal.mState == FenceSignal::UNSIGNALED && !mFenceHasUnrecoverableError) {
        if (timeout == FENCE_WAIT_FOR_EVER) {
            mFenceCondition.wait(lock);
        } else {
            if (timeout == 0 ||
                    mFenceCondition.wait_for(lock, std::chrono::nanoseconds(timeout)) == std::cv_status::timeout) {
                if (mFenceHasUnrecoverableError) {
                    break;
                }
                return Fence::FenceStatus::TIMEOUT_EXPIRED;
            }
        }
    }
    if (UTILS_VERY_UNLIKELY(mFenceHasUnrecoverableError)) {
        return Fence::FenceStatus::ERROR;
    }
    if (signal.mState == FenceSignal::DESTROYED) {
        return Fence::FenceStatus::ERROR;
    }
    return Fence::FenceStatus::CONDITION_SATISFIED;
}

Engine::FeatureLevel FEngine::getSupportedFeatureLevel() const noexcept {
    DriverApi& driver = const_cast<FEngine*>(this)->getDriverApi();
    return driver.getFeatureLevel();
}

Engine::FeatureLevel FEngine::setActiveFeatureLevel(FeatureLevel featureLevel) {
    FILAMENT_CHECK_PRECONDITION(featureLevel <= getSupportedFeatureLevel())
            << "Feature level " << unsigned(featureLevel) << " not supported";
    FILAMENT_CHECK_PRECONDITION(mActiveFeatureLevel >= FeatureLevel::FEATURE_LEVEL_1)
            << "Cannot adjust feature level beyond 0 at runtime";
    return (mActiveFeatureLevel = std::max(mActiveFeatureLevel, featureLevel));
}

bool FEngine::isAsynchronousModeEnabled() const noexcept {
    DriverApi& driver = const_cast<FEngine*>(this)->getDriverApi();
    return driver.isAsynchronousModeEnabled();
}

#if defined(__EMSCRIPTEN__)
void FEngine::resetBackendState() noexcept {
    getDriverApi().resetState();
}
#endif

void FEngine::unprotected() noexcept {
    if (UTILS_UNLIKELY(!mUnprotectedDummySwapchain)) {
        mUnprotectedDummySwapchain = createSwapChain(1, 1, 0);
    }
    mUnprotectedDummySwapchain->makeCurrent(getDriverApi());
}

Slice<const Engine::FeatureFlag> FEngine::getFeatureFlags() const noexcept {
    // Engine::FeatureFlag and FeatureFlagManager::FeatureFlag are the same type
    Slice const r{ FeatureFlagManager::getFeatureFlags() };
    Slice const result{
        reinterpret_cast<Engine::FeatureFlag const*>(r.data()),
        r.size()
    };
    return result;
}

bool FEngine::setFeatureFlag(char const* name, bool const value) noexcept {
    return FeatureFlagManager::setFeatureFlag(name, value);
}

std::optional<bool> FEngine::getFeatureFlag(char const* name) const noexcept {
    return FeatureFlagManager::getFeatureFlag(name);
}

bool* FEngine::getFeatureFlagPtr(std::string_view name, bool const allowConstant) const noexcept {
    return FeatureFlagManager::getFeatureFlagPtr(name, allowConstant);
}

namespace {

FScene::LightingState evaluateViewLighting(FView const* view) noexcept {
    FScene const* const scene = view->getScene();
    return scene ? scene->evaluateLightingState() : FScene::LightingState{};
}

FixedCapacityVector<Variant> getMaterialCompileVariantsImpl(
        FView const* view,
        FMaterial const* material,
        tribool const skinning,
        FScene::LightingState const& lighting) noexcept {

    // the maximum possible is 8 variants (2 color + 2 depth + 2 depth moments + 2 motion vectors)
    auto variants = FixedCapacityVector<Variant>::with_capacity(8);

    // apply() iteratively expands the `variants` vector by mutating existing elements
    // in-place if `value` is determinate, or by duplicating them if `value` is indeterminate.
    //
    // @param start   The index in `variants` to begin the operation.
    // @param value   The tribool state (false, true, or indeterminate) of the feature.
    // @param setter  A pointer to a member function of Variant that sets the feature bit.
    auto apply = [&variants](size_t const start, tribool const value, auto setter) {
        if (value.is_indeterminate()) {
            size_t const count = variants.size();
            for (size_t i = start; i < count; ++i) {
                // To maintain permutations, we first grab a copy of the variant
                Variant v = variants[i];
                // Mutate the original in-place for the `false` state
                (variants[i].*setter)(false);
                // Set the `true` state on our copy and push it as a new permutation
                (v.*setter)(true);
                variants.push_back(v);
            }
        } else {
            // The feature is statically known, so just mutate all existing elements in-place
            bool const b = value.is_true();
            for (size_t i = start; i < variants.size(); ++i) {
                (variants[i].*setter)(b);
            }
        }
    };

    // isMaterialLit means shading != Shading::UNLIT || hasShadowMultiplier;
    const bool isMaterialLit = material->getDefinition().isVariantLit;
    Variant baseVariant{};
    baseVariant.setShadowSampler2D(isMaterialLit && (view->getShadowType() != ShadowType::PCF));
    baseVariant.setStereo(view->hasStereo());

    variants.push_back(baseVariant);
    apply(0, skinning, &Variant::setSkinning);

    auto addDepthVariants = [&](bool const depthMoments) {
        Variant depthVariant{ Variant::DEPTH_VARIANT };
        depthVariant.setDepthMoments(depthMoments);
        depthVariant.setStereo(view->hasStereo());

        size_t const depthStart = variants.size();
        variants.push_back(depthVariant);
        apply(depthStart, skinning, &Variant::setSkinning);
    };

    // Use options + live scene state rather than hasShadowing(), which is only latched by
    // FView::prepare(): warm-up typically happens before the first frame.
    bool const hasShadowPass =
            isMaterialLit && view->isShadowingEnabled() && lighting.hasShadowCaster;
    // This must match the shadow pass variant in FRenderer::renderJob().
    bool const useDepthMoments = view->hasVSM() || view->hasPCSS();

    // The structure pass needs the regular depth variant. Whether there is one is very hard to
    // tell because the logic exists only in the FrameGraph. For now, we assume that if postFx is
    // enabled, we'll need it.
    if (view->hasPostProcessPass() || (hasShadowPass && !useDepthMoments)) {
        addDepthVariants(false);
    }
    if (hasShadowPass && useDepthMoments) {
        addDepthVariants(true);
    }

    // Use the options-derived state rather than isMotionVectorsActive(), which is only latched
    // by prepare(): warm-up typically happens before the first frame. Only materials without a
    // motion vectors program are skipped: they're always drawn depth-only in the motion vectors
    // pass (see RenderPass). Translucent ones aren't, since their instances can write depth.
    if (view->evaluateMotionVectorsActive(material->getEngine()) &&
            material->hasMotionVectorsVariant()) {
        Variant motionVectorsVariant{ Variant::DEPTH_VARIANT };
        motionVectorsVariant.setMotionVectors(true);
        size_t const motionVectorsStart = variants.size();
        variants.push_back(motionVectorsVariant);
        apply(motionVectorsStart, skinning, &Variant::setSkinning);
    }

    return variants;
}

FixedCapacityVector<DynamicSpecConstKey> getMaterialCompileDynamicSpecConstKeyImpl(
        FView const* view,
        FMaterial const* material,
        tribool const shadowReceiver,
        FScene::LightingState const& lighting) noexcept {
    // Will add more as we turn more variants into spec constants
    // the maximum possible is 2 keys (with and without shadow receiving)
    auto keys = FixedCapacityVector<DynamicSpecConstKey>::with_capacity(2);
    DynamicSpecConstKey baseKey;
    const bool isMaterialLit = material->getDefinition().isVariantLit;
    // Use live scene state rather than FView::has*Lighting(), which default to false and are
    // only latched during FView::prepare(). Culling isn't known here, so frames where all the
    // positional lights are culled use a program that isn't precompiled.
    baseKey.setDynamicLighting(isMaterialLit && lighting.hasDynamicLighting);
    baseKey.setExtraDirectionalLights(isMaterialLit && lighting.hasExtraDirectionalLights);
    baseKey.setDirectionalLighting(isMaterialLit && lighting.hasDirectionalLighting);
    // Note: fog can also be disabled per renderable (RenderableManager::setFogEnabled()); like
    // the variant-based precompile before it, we only precompile the view-level choice here.
    baseKey.setFog(view->hasFog());

    // Only respect shadowReceiver when the shading model is lit or hasShadowMultiplier.
    if (isMaterialLit && shadowReceiver.is_indeterminate()) {
        DynamicSpecConstKey shadowReceiverKey = baseKey;
        shadowReceiverKey.setShadowReceiver(true);
        keys.push_back(baseKey);
        keys.push_back(shadowReceiverKey);
    } else {
        baseKey.setShadowReceiver(isMaterialLit && shadowReceiver.is_true());
        keys.push_back(baseKey);
    }

    return keys;
}

} // anonymous namespace

FixedCapacityVector<Variant> FEngine::getMaterialCompileVariants(
        FView const* view,
        FMaterial const* material,
        tribool const skinning) noexcept {
    FScene::LightingState const lighting =
            material->getDefinition().isVariantLit && view->isShadowingEnabled()
            ? evaluateViewLighting(view) : FScene::LightingState{};
    return getMaterialCompileVariantsImpl(view, material, skinning, lighting);
}

FixedCapacityVector<DynamicSpecConstKey> FEngine::getMaterialCompileDynamicSpecConstKey(
        FView const* view, FMaterial const* material, tribool const shadowReceiver) noexcept {
    FScene::LightingState const lighting = material->getDefinition().isVariantLit
            ? evaluateViewLighting(view) : FScene::LightingState{};
    return getMaterialCompileDynamicSpecConstKeyImpl(view, material, shadowReceiver, lighting);
}

void FEngine::compile(
        CompilerPriorityQueue const priority,
        FMaterial const* material,
        FView const* view,
        tribool const shadowReceiver,
        tribool const skinning,
        CallbackHandler* handler,
        Invocable<void(Material*)>&& callback) {
    FScene::LightingState const lighting = material->getDefinition().isVariantLit
            ? evaluateViewLighting(view) : FScene::LightingState{};
    auto const variants = getMaterialCompileVariantsImpl(view, material, skinning, lighting);
    auto const dynamicSpecConstKeys = getMaterialCompileDynamicSpecConstKeyImpl(
            view, material, shadowReceiver, lighting);
    const_cast<FMaterial*>(material)->compile(priority, variants, dynamicSpecConstKeys, handler,
            std::move(callback));
}

// ------------------------------------------------------------------------------------------------

Engine::Builder::Builder() noexcept = default;
Engine::Builder::~Builder() noexcept = default;
Engine::Builder::Builder(Builder const& rhs) noexcept = default;
Engine::Builder::Builder(Builder&& rhs) noexcept = default;
Engine::Builder& Engine::Builder::operator=(Builder const& rhs) noexcept = default;
Engine::Builder& Engine::Builder::operator=(Builder&& rhs) noexcept = default;

Engine::Builder& Engine::Builder::backend(Backend const backend) noexcept {
    mImpl->mBackend = backend;
    return *this;
}

Engine::Builder& Engine::Builder::platform(Platform* platform) noexcept {
    mImpl->mPlatform = platform;
    return *this;
}

Engine::Builder& Engine::Builder::config(Config const* config) noexcept {
    mImpl->mConfig = config ? *config : Config{};
    return *this;
}

Engine::Builder& Engine::Builder::featureLevel(FeatureLevel const featureLevel) noexcept {
    mImpl->mFeatureLevel = featureLevel;
    return *this;
}

Engine::Builder& Engine::Builder::sharedContext(void* sharedContext) noexcept {
    mImpl->mSharedContext = sharedContext;
    return *this;
}

Engine::Builder& Engine::Builder::paused(bool const paused) noexcept {
    mImpl->mPaused = paused;
    return *this;
}

Engine::Builder& Engine::Builder::feature(char const* name, bool const value) noexcept {
    mImpl->mFeatureFlags.emplace(name, value);
    return *this;
}

Engine::Builder& Engine::Builder::features(std::initializer_list<char const *> const list) noexcept {
    for (auto const name : list) {
        if (name) {
            feature(name, true);
        }
    }
    return *this;
}

Engine::Builder& Engine::Builder::colorGrading(ColorGrading::Builder const& colorGrading) noexcept {
    mImpl->mColorGradingBuilder = colorGrading;
    return *this;
}

#if UTILS_HAS_THREADING

void Engine::Builder::build(Invocable<void(void*)>&& callback) const {
    FEngine::create(*this, std::move(callback));
}

#endif

Engine* Engine::Builder::build() const {
    return FEngine::create(*this);
}

Engine::Config Engine::BuilderDetails::validateConfig(Config config) noexcept {
    // Rule of thumb: perRenderPassArenaMB must be roughly 1 MB larger than perFrameCommandsMB
    constexpr uint32_t COMMAND_ARENA_OVERHEAD = 1;
    constexpr uint32_t CONCURRENT_FRAME_COUNT = 3;

    // Use at least the defaults set by the build system
    config.minCommandBufferSizeMB = std::max(
            config.minCommandBufferSizeMB,
            uint32_t(FILAMENT_MIN_COMMAND_BUFFERS_SIZE_IN_MB)); // NOLINT(*-include-cleaner)

    config.perFrameCommandsSizeMB = std::max(
            config.perFrameCommandsSizeMB,
            uint32_t(FILAMENT_PER_FRAME_COMMANDS_SIZE_IN_MB)); // NOLINT(*-include-cleaner)

    config.perRenderPassArenaSizeMB = std::max(
            config.perRenderPassArenaSizeMB,
            uint32_t(FILAMENT_PER_RENDER_PASS_ARENA_SIZE_IN_MB)); // NOLINT(*-include-cleaner)

    config.commandBufferSizeMB = std::max(
            config.commandBufferSizeMB,
            config.minCommandBufferSizeMB * CONCURRENT_FRAME_COUNT);

    // Enforce pre-render-pass arena rule-of-thumb
    config.perRenderPassArenaSizeMB = std::max(
            config.perRenderPassArenaSizeMB,
            config.perFrameCommandsSizeMB + COMMAND_ARENA_OVERHEAD);

    // This value gets validated during driver creation, so pass it through
    config.driverHandleArenaSizeMB = config.driverHandleArenaSizeMB;

    if (config.stereoscopicType == StereoscopicType::INSTANCED) {
        LOG(WARNING) << "Instanced stereoscopic rendering is no longer supported; disabling stereo.";
        config.stereoscopicType = StereoscopicType::NONE;
    }

#ifndef FILAMENT_ENABLE_MULTIVIEW
    // Built-in materials have no stereo variants without this build option.
    if (config.stereoscopicType == StereoscopicType::MULTIVIEW) {
        LOG(WARNING) << "Multiview stereoscopic rendering requires building Filament with "
                        "FILAMENT_ENABLE_MULTIVIEW; disabling stereo.";
        config.stereoscopicType = StereoscopicType::NONE;
    }
#endif

    config.stereoscopicEyeCount =
            std::clamp(config.stereoscopicEyeCount, uint8_t(1), CONFIG_MAX_STEREOSCOPIC_EYES);

    return config;
}

} // namespace filament
