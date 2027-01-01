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

#include "details/Renderer.h"

#include "Allocators.h"
#include "DebugRegistry.h"
#include "FrameHistory.h"
#include "PostProcessManager.h"
#include "RendererUtils.h"
#include "RenderPass.h"
#include "TextureCache.h"

#include "details/Engine.h"
#include "details/Fence.h"
#include "details/MaterialInstance.h"
#include "details/Scene.h"
#include "details/SwapChain.h"
#include "details/Texture.h"
#include "details/View.h"

#include "ds/MotionVectorsDescriptorSet.h"
#include "ds/StructureDescriptorSet.h"

#include "fg/FrameGraph.h"
#include "fg/FrameGraphId.h"
#include "fg/FrameGraphResources.h"
#include "fg/FrameGraphTexture.h"

#include <private/filament/EngineEnums.h>
#include <private/filament/Variant.h>

#include <filament/Camera.h>
#include <filament/Fence.h>
#include <filament/FrameHistoryStream.h>
#include <filament/Options.h>
#include <filament/Renderer.h>

#include <backend/DriverApiForward.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PixelBufferDescriptor.h>

#include <private/utils/Tracing.h>

#include <utils/Allocator.h>
#include <utils/architecture.h>
#include <utils/bitset.h>
#include <utils/compiler.h>
#include <utils/debug.h>
#include <utils/JobSystem.h>
#include <utils/Logger.h>
#include <utils/Panic.h>

#include <math/mat4.h>
#include <math/vec2.h>
#include <math/vec3.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <thread>
#include <utility>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include <stddef.h>
#include <stdint.h>

// this helps visualize what dynamic-scaling is doing
#define DEBUG_DYNAMIC_SCALING false

using namespace filament::math;
using namespace utils;

namespace filament {

using namespace backend;

FRenderer::FRenderer(FEngine& engine) :
        mEngine(engine),
        mFrameSkipper(),
        mRenderTargetHandle(engine.getDefaultRenderTarget()),
        mFrameInfoManager(engine, engine.getDriverApi()),
#if FILAMENT_LOG_FRAME_INFO
        mFrameHistoryStream(this),
#endif
        mHdrTranslucent(TextureFormat::RGBA16F),
        mHdrQualityMedium(TextureFormat::R11F_G11F_B10F),
        mHdrQualityHigh(TextureFormat::RGB16F),
        mFeatureLevel(FeatureLevel::FEATURE_LEVEL_0),
        mIsRGB8Supported(false),
        mIsFrameBufferFetchSupported(false),
        mIsFrameBufferFetchMultiSampleSupported(false),
        mIsAutoDepthResolveSupported(false),
        mIsPresentationTimeSupported(false),
        mUserEpoch(engine.getEngineEpoch()),
        mResourceAllocator(std::make_unique<TextureCache>(
                engine.getSharedResourceAllocatorDisposer(),
                engine.getConfig(),
                engine.getDriverApi()))
{
    FDebugRegistry& debugRegistry = engine.getDebugRegistry();
    debugRegistry.registerProperty("d.renderer.doFrameCapture",
            &engine.debug.renderer.doFrameCapture);
    debugRegistry.registerProperty("d.renderer.disable_buffer_padding",
            &engine.debug.renderer.disable_buffer_padding);
    debugRegistry.registerProperty("d.renderer.disable_subpasses",
            &engine.debug.renderer.disable_subpasses);
    // Motion vectors debug view: displays the full motion vectors (reconstructed from the depth
    // buffer and the object motion vectors), or only the object motion vectors
    // ("objectMotionVectors") with _object_only, of the Views that have motion vectors active, over
    // a dimmed grayscale image of the View:
    //  - the hue is the screen-space direction of the motion, from the previous position to the
    //    current one: red is right, chartreuse up, cyan left and violet down;
    //  - the brightness is the length of the motion, in fractions of the viewport per frame,
    //    multiplied by _scale and saturated to 1; the image shows through where it's dark;
    //  - pixels without a valid previous position (|v| >= 1) are a black and white checkerboard.
    // The colors are the same on all backends. Note that the object motion vectors are in the
    // previous frame's render-target UV space, which differs only with dynamic resolution.
    debugRegistry.registerProperty("d.renderer.display_motion_vectors",
            &engine.debug.renderer.display_motion_vectors);
    debugRegistry.registerProperty("d.renderer.display_motion_vectors_scale",
            &engine.debug.renderer.display_motion_vectors_scale);
    debugRegistry.registerProperty("d.renderer.display_motion_vectors_object_only",
            &engine.debug.renderer.display_motion_vectors_object_only);
    debugRegistry.registerProperty("d.shadowmap.display_shadow_texture",
            &engine.debug.shadowmap.display_shadow_texture);
    debugRegistry.registerProperty("d.shadowmap.display_shadow_texture_scale",
            &engine.debug.shadowmap.display_shadow_texture_scale);
    debugRegistry.registerProperty("d.shadowmap.display_shadow_texture_layer",
            &engine.debug.shadowmap.display_shadow_texture_layer);
    debugRegistry.registerProperty("d.shadowmap.display_shadow_texture_level",
            &engine.debug.shadowmap.display_shadow_texture_level);
    debugRegistry.registerProperty("d.shadowmap.display_shadow_texture_channel",
            &engine.debug.shadowmap.display_shadow_texture_channel);
    debugRegistry.registerProperty("d.shadowmap.display_shadow_texture_layer_count",
            &engine.debug.shadowmap.display_shadow_texture_layer_count);
    debugRegistry.registerProperty("d.shadowmap.display_shadow_texture_level_count",
            &engine.debug.shadowmap.display_shadow_texture_level_count);
    debugRegistry.registerProperty("d.shadowmap.display_shadow_texture_power",
            &engine.debug.shadowmap.display_shadow_texture_power);
    debugRegistry.registerProperty("d.stereo.combine_multiview_images",
        &engine.debug.stereo.combine_multiview_images);

    DriverApi& driver = engine.getDriverApi();

    mFeatureLevel = driver.getFeatureLevel();
    mIsRGB8Supported = driver.isRenderTargetFormatSupported(TextureFormat::RGB8);
    mIsFrameBufferFetchSupported = driver.isFrameBufferFetchSupported();
    mIsFrameBufferFetchMultiSampleSupported = driver.isFrameBufferFetchMultiSampleSupported();
    mIsAutoDepthResolveSupported = driver.isAutoDepthResolveSupported();
    mIsPresentationTimeSupported = driver.isPresentationTimeSupported();

    // our default HDR translucent format, fallback to LDR if not supported by the backend
    if (!driver.isRenderTargetFormatSupported(TextureFormat::RGBA16F)) {
        // this will clip all HDR data, but we don't have a choice
        mHdrTranslucent = TextureFormat::RGBA8;
    }

    // our default opaque low/medium quality HDR format, fallback to LDR if not supported
    if (!driver.isRenderTargetFormatSupported(mHdrQualityMedium)) {
        // this will clip all HDR data, but we don't have a choice
        mHdrQualityMedium = TextureFormat::RGB8;
    }

    // our default opaque high quality HDR format, fallback to RGBA, then medium, then LDR
    // if not supported
    if (!driver.isRenderTargetFormatSupported(mHdrQualityHigh)) {
        mHdrQualityHigh = TextureFormat::RGBA16F;
    }
    if (!driver.isRenderTargetFormatSupported(mHdrQualityHigh)) {
        mHdrQualityHigh = TextureFormat::R11F_G11F_B10F;
    }
    if (!driver.isRenderTargetFormatSupported(mHdrQualityHigh)) {
        // this will clip all HDR data, but we don't have a choice
        mHdrQualityHigh = TextureFormat::RGB8;
    }
}

FRenderer::~FRenderer() noexcept {
    // There shouldn't be any resource left when we get here, but if there is, make sure
    // to free what we can (it would probably mean something when wrong).
    size_t const wm = getCommandsHighWatermark();
    size_t const wmpct = wm / (mEngine.getPerFrameCommandsSize() / 100);
    DLOG(INFO) << "Renderer: Commands High watermark " << wm / 1024 << " KiB (" << wmpct << "%), "
               << wm / sizeof(Command) << " commands, " << sizeof(Command) << " bytes/command";
}

void FRenderer::terminate(FEngine& engine) {
    // Here we would cleanly free resources we've allocated, or we own, in particular we would
    // shut down threads if we created any.
    DriverApi& driver = engine.getDriverApi();

    // Before we can destroy this Renderer's resources, we must make sure
    // that all pending commands have been executed (as they could reference data in this
    // instance, e.g. Fences, Callbacks, etc...)
    if constexpr (UTILS_HAS_THREADING) {
        Fence::waitAndDestroy(engine.createFence());
    } else {
        // In single threaded mode, allow recently-created objects (e.g. no-op fences in Skipper)
        // to initialize themselves, otherwise the engine tries to destroy invalid handles.
        engine.execute();
    }

    mFrameInfoManager.terminate(engine);
    mFrameSkipper.terminate(driver);
    mResourceAllocator->terminate();
}

void FRenderer::setMaterialTimeEpoch(int64_t const monotonic_clock_ns) {
    setMaterialTimeEpoch(std::chrono::steady_clock::time_point(std::chrono::nanoseconds(monotonic_clock_ns)));
}

void FRenderer::setMaterialTimeEpoch(std::chrono::steady_clock::time_point const monotonic_clock) {
    mUserEpoch = monotonic_clock;
}

void FRenderer::pauseRenderThread(uint64_t const duration_ns) {
    mEngine.getDriverApi().queueCommand([duration_ns]() {
        std::this_thread::sleep_for(std::chrono::nanoseconds(duration_ns));
    });
}

TextureFormat FRenderer::getHdrFormat(const FView& view, bool const translucent) const noexcept {
    if (translucent) {
        return mHdrTranslucent;
    }
    switch (view.getRenderQuality().hdrColorBuffer) {
        case QualityLevel::LOW:
        case QualityLevel::MEDIUM:
            return mHdrQualityMedium;
        case QualityLevel::HIGH:
        case QualityLevel::ULTRA: {
            return mHdrQualityHigh;
        }
    }
    return mHdrQualityMedium;
}

TextureFormat FRenderer::getLdrFormat(bool const translucent) const noexcept {
    return (translucent || !mIsRGB8Supported) ? TextureFormat::RGBA8 : TextureFormat::RGB8;
}

std::pair<Handle<HwRenderTarget>, TargetBufferFlags>
        FRenderer::getRenderTarget(FView const& view) const noexcept {
    Handle<HwRenderTarget> outTarget = view.getRenderTargetHandle();
    TargetBufferFlags outAttachmentMask = view.getRenderTargetAttachmentMask();
    if (!outTarget) {
        outTarget = mRenderTargetHandle;
        outAttachmentMask = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
        if (mSwapChain->hasStencilBuffer()) {
            outAttachmentMask |= TargetBufferFlags::STENCIL;
        }
    }
    return { outTarget, outAttachmentMask };
}

TargetBufferFlags FRenderer::getClearFlags() const noexcept {
    return (mClearOptions.clear ? TargetBufferFlags::COLOR : TargetBufferFlags::NONE)
           | TargetBufferFlags::DEPTH_AND_STENCIL;
}

void FRenderer::initializeClearFlags() noexcept {
    // We always discard and clear the depth+stencil buffers -- we don't allow sharing these
    // across views (clear implies discard)
    mDiscardStartFlags = ((mClearOptions.discard || mClearOptions.clear) ?
                          TargetBufferFlags::COLOR : TargetBufferFlags::NONE)
                         | TargetBufferFlags::DEPTH_AND_STENCIL;

    mClearFlags = getClearFlags();
}

void FRenderer::setPresentationTime(int64_t const monotonic_clock_ns) noexcept {
    using namespace std::chrono;
    setPresentationTime(steady_clock::time_point(nanoseconds(monotonic_clock_ns)));
}

void FRenderer::setPresentationTime(
        std::chrono::steady_clock::time_point const monotonic_clock) noexcept {
    // Backends and platforms that can't honor a presentation time never enter paced mode; we
    // drop the request here so that beginFrame() doesn't see a presentation time at all.
    if (UTILS_UNLIKELY(!mIsPresentationTimeSupported ||
                       mEngine.debug.renderer.disable_set_presentation_time)) {
        return;
    }
    mPresentationTime = monotonic_clock;
}

void FRenderer::setDesiredPresentationTime(int64_t const monotonic_clock_ns) noexcept {
    using namespace std::chrono;
    mDesiredPresentationTime = steady_clock::time_point(nanoseconds(monotonic_clock_ns));
}

void FRenderer::setDesiredPresentationTime(std::chrono::steady_clock::time_point const monotonic_clock) noexcept {
    mDesiredPresentationTime = monotonic_clock;
}

void FRenderer::setRenderingDeadline(int64_t const monotonic_clock_ns) noexcept {
    setRenderingDeadline(std::chrono::steady_clock::time_point(std::chrono::nanoseconds(monotonic_clock_ns)));
}

void FRenderer::setRenderingDeadline(std::chrono::steady_clock::time_point const monotonic_clock) noexcept {
    mRenderingDeadline = monotonic_clock;
}

void FRenderer::setFrameScheduleTime(std::chrono::steady_clock::time_point const time) noexcept {
    mFrameScheduleTime = time;
}

void FRenderer::setVsyncTime(uint64_t const steadyClockTimeNano) noexcept {
    mVsyncSteadyClockTimeNano = steadyClockTimeNano;
}

std::pair<float, float2> FRenderer::prepareUpscaler(float2 const scale,
        TemporalAntiAliasingOptions const& taaOptions,
        DynamicResolutionOptions const& dsrOptions) {
    float bias = 0.0f;
    float2 derivativesScale{ 1.0f };
    if (dsrOptions.enabled && dsrOptions.quality >= QualityLevel::HIGH) {
        bias = std::log2(std::min(scale.x, scale.y));
    }
    if (taaOptions.enabled) {
        bias += taaOptions.lodBias;
        if (taaOptions.upscaling > 1.0f) {
            // Rasterization happens at render resolution while the frame is presented at
            // `upscaling` times that, so the texture footprint per rasterized pixel is
            // `upscaling` times the footprint per presented pixel -- one mip too blurry per
            // doubling. This is the same term dynamic resolution applies above, for the same
            // reason, and it is a correctness term rather than a sharpening one.
            //
            // derivativesScale below does NOT cover it: that scales the normal derivatives
            // geometric specular antialiasing filters over (see normalFiltering() in
            // surface_shading_lit.fs), which has nothing to do with mip selection.
            bias -= std::log2(taaOptions.upscaling);
            derivativesScale = 1.0f / taaOptions.upscaling;
        }
    }
    return { bias, derivativesScale };
}

FRenderer::SkipFramePolicy FRenderer::getSkipFramePolicy(SkipFrameHint const hint) noexcept {
    switch (hint) {
        case SkipFrameHint::IDLE:
            return {
                .cachePolicy = TextureCache::CachePolicy::AGE,
                .skipFlags = backend::SkipFrameFlags::NONE,
            };
        case SkipFrameHint::SPURIOUS:
            return {
                .cachePolicy = TextureCache::CachePolicy::KEEP,
                .skipFlags = backend::SkipFrameFlags::KEEP_CACHES,
            };
        case SkipFrameHint::DISPLAY_STUFFED:
            return {
                .cachePolicy = TextureCache::CachePolicy::KEEP,
                .skipFlags = backend::SkipFrameFlags::KEEP_CACHES |
                             backend::SkipFrameFlags::DEFER_ASYNC_WORK,
            };
        case SkipFrameHint::RECLAIM_MEMORY:
            return {
                .cachePolicy = TextureCache::CachePolicy::EVICT_ALL,
                .skipFlags = backend::SkipFrameFlags::EVICT_CACHES,
            };
    }
    return {
        .cachePolicy = TextureCache::CachePolicy::AGE,
        .skipFlags = backend::SkipFrameFlags::NONE,
    };
}

void FRenderer::skipFrame(uint64_t const vsyncSteadyClockTimeNano, SkipFrameHint const hint) {
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);

    FILAMENT_CHECK_PRECONDITION(!mSwapChain) <<
            "skipFrame() can't be called between beginFrame() and endFrame()";

    if (!vsyncSteadyClockTimeNano) {
        mVsyncSteadyClockTimeNano = 0;
    }

    mFrameId++;
    FILAMENT_TRACING_FRAME_ID(FILAMENT_TRACING_CATEGORY_FILAMENT, mFrameId);

    FEngine& engine = mEngine;
    FEngine::DriverApi& driver = engine.getDriverApi();

    mFrameInfoManager.updateUserHistory(nullptr, driver);

    SkipFramePolicy const policy = getSkipFramePolicy(hint);

    // Run TextureCache GC before driver.skipFrame() and engine.flush() so any destroyTexture()
    // commands enter the command stream before the backend executes its handle/cache GC.
    mResourceAllocator->gc(policy.cachePolicy);

    driver.skipFrame(policy.skipFlags);

    engine.flush();     // flush command stream

    // Run GC
    engine.gc();

    mFrameSkipper.frameSkipped();
}

bool FRenderer::hasGpuFallenBehind() const noexcept {
    if (UTILS_VERY_UNLIKELY(mEngine.hasExceptionBeenRethrown())) {
        return false;
    }
    FEngine& engine = mEngine;
    FEngine::DriverApi& driver = engine.getDriverApi();
    return !mFrameSkipper.shouldRenderFrame(driver);
}

bool FRenderer::shouldRenderFrame() const noexcept {
    if (UTILS_VERY_UNLIKELY(mEngine.hasExceptionBeenRethrown())) {
        return false;
    }
    FEngine& engine = mEngine;
    FEngine::DriverApi& driver = engine.getDriverApi();
    bool const renderFrame = mFrameSkipper.shouldRenderFrame(driver);
    if (renderFrame && engine.features.engine.skip_frame_when_cpu_ahead_of_display) {
        auto history = mFrameInfoManager.getFrameInfoHistorySlice();
        if (mBufferStuffingDetector.shouldSkipFrame(history, mLastSubmittedFrameId)) {
            DLOG(INFO) << "skip frame " << mFrameId << " because of buffer stuffing";
            return false;
        }
    }
    return renderFrame;
}

bool FRenderer::beginFrame(FSwapChain* swapChain, uint64_t vsyncSteadyClockTimeNano) {
    FILAMENT_CHECK_PRECONDITION(swapChain) << "swapChain cannot be null.";

    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT, "frameId", (mFrameId + 1));

    if (UTILS_VERY_UNLIKELY(mEngine.hasExceptionBeenRethrown())) {
        return false;
    }

#if FILAMENT_LOG_FRAME_INFO
    for (auto fi : mFrameHistoryStream.getNewFrames()) {
        if (fi) {
            LOG(INFO)
                    << fi->frameId << ", "
                    << fi->vsync << ", "
                    << fi->displayPresentInterval << ", "
                    << fi->gpuFrameDuration << ", "
                    << (fi->frameScheduleTime - fi->vsync) << ", "
                    << (fi->beginFrame - fi->vsync) << ", "
                    << (fi->endFrame - fi->vsync) << ", "
                    << (fi->backendBeginFrame - fi->vsync) << ", "
                    << (fi->backendEndFrame - fi->vsync) << ", "
                    << (fi->gpuFrameComplete - fi->vsync) << ", "
                    << ((fi->displayPresent > 0) ? (fi->displayPresent - fi->vsync) : -1) << ", "
                    << ((fi->presentDeadline > 0) ? (fi->presentDeadline - fi->vsync) : -1) << ", "
                    << ((fi->expectedPresentLatency > 0) ? (fi->expectedPresentLatency) : -1)
                    ;
        } else {
            LOG(INFO) << fi.getMissingId();
        }
    }
#endif

    mEngine.propagateBackendException();

    if (!vsyncSteadyClockTimeNano) {
        vsyncSteadyClockTimeNano = mVsyncSteadyClockTimeNano;
        mVsyncSteadyClockTimeNano = 0;
    }

    mFrameId++;
    FILAMENT_TRACING_FRAME_ID(FILAMENT_TRACING_CATEGORY_FILAMENT, mFrameId);

    // get the timestamp as soon as possible
    using namespace std::chrono;
    const steady_clock::time_point now{ steady_clock::now() };
    const steady_clock::time_point userVsync{ steady_clock::duration(vsyncSteadyClockTimeNano) };
    const time_point appVsync(vsyncSteadyClockTimeNano ? userVsync : now);

    FEngine& engine = mEngine;
    FEngine::DriverApi& driver = engine.getDriverApi();

    // start a frame capture, if requested.
    if (UTILS_UNLIKELY(engine.debug.renderer.doFrameCapture)) {
        driver.startCapture();
    }

    mPreviousRenderTargets.clear();

    mBeginFrameInternal = {};

    mSwapChain = swapChain;
    swapChain->makeCurrent(driver);

    if (UTILS_UNLIKELY(engine.getBackend() == Backend::VULKAN &&
            engine.features.backend.vulkan.enable_swapchain_pre_transform &&
            !engine.isPaused())) {
        // Synchronize with the backend thread (CPU-only, no GPU wait) so makeCurrent()'s swapchain
        // acquire and any rotation/resize recreate finish before renderJob() reads preTransform.
        if constexpr (UTILS_HAS_THREADING) {
            FFence::waitAndDestroy(engine.createFence(), FFence::Mode::FLUSH);
        } else {
            engine.flush();
        }
    }

    // NOTE: this makes synchronous calls to the driver
    driver.updateStreams(&driver);

    // Gives the backend a chance to execute periodic tasks. This must be called before
    // the frame skipper.
    driver.tick();

    /*
    * From this point, we can't do any more work in beginFrame() because the user could choose
    * to ignore the return value and render the frame anyway -- which is perfectly fine.
    * The remaining work will be done when the first render() call is made.
    */
    auto beginFrameInternal = [this, appVsync, swapChain] {
        FEngine& engine = mEngine;
        FEngine::DriverApi& driver = engine.getDriverApi();

        // we need to re-set mSwapChain here because if a frame was marked as "skip" but the
        // user ignored us, we'd still want mSwapChain to be set.
        mSwapChain = swapChain;

        driver.beginFrame(
                appVsync.time_since_epoch().count(),
                mDisplayInfo.refreshRate == 0.0 ? 0 : int64_t(
                        1'000'000'000.0 / mDisplayInfo.refreshRate),
                mFrameId);

        auto const presentationTime = mPresentationTime;
        auto const desiredPresentationTime = mDesiredPresentationTime;
        auto const renderingDeadline = mRenderingDeadline;
        mPresentationTime = {};
        mDesiredPresentationTime = {};
        mRenderingDeadline = {};

        if (presentationTime.time_since_epoch().count()) {
            // setPresentationTime() is a no-op if the backend doesn't support it, so the
            // presentation time can only be set if it is supported.
            assert_invariant(mIsPresentationTimeSupported);
            driver.setPresentationTime(std::chrono::duration_cast<nanoseconds>(
                    presentationTime.time_since_epoch()).count());
        }

        auto const shaderTimePoint = desiredPresentationTime.time_since_epoch().count() > 0 ?
                desiredPresentationTime : appVsync;
        std::chrono::duration<double> const time(shaderTimePoint - mUserEpoch);
        float const h = float(time.count());
        float const l = float(time.count() - h);
        mShaderUserTime = { h, l, 0, 0 };

        // This need to occur after the backend beginFrame() because some backends need to start
        // a command buffer before creating a fence.

        mFrameInfoManager.updateUserHistory(swapChain, driver);
        mFrameInfoManager.beginFrame(swapChain, driver, {
            .historySize = mFrameRateOptions.history
        }, mFrameId, appVsync, renderingDeadline, desiredPresentationTime, mFrameScheduleTime);
        mFrameScheduleTime = {};

        mLastSubmittedFrameId = mFrameId;

        // ask the engine to do what it needs to (e.g. updates light buffer, materials...)
        engine.prepare(driver);
    };

    // mPresentationTime is only ever set when the backend supports it, so we can't be in paced
    // mode on a backend or platform that ignores the presentation time.
    bool const isPacedMode = mPresentationTime.time_since_epoch().count() != 0;
    if (isPacedMode || shouldRenderFrame()) {
        // if beginFrame() returns true, we are expecting a call to endFrame(),
        // so do the beginFrame work right now, instead of requiring a call to render()
        beginFrameInternal();
        return true;
    }

    // however, if we return false, the user is allowed to ignore us and render a frame anyway,
    // so we need to delay this work until that happens.
    mBeginFrameInternal = beginFrameInternal;

    // clear mSwapChain because the frame should be skipped (it will be re-set if the user
    // ignores the skip)
    mSwapChain = nullptr;

    // we need to flush in this case, to make sure the tick() call is executed at some point
    engine.flush();

    // we cannot detect more until we reach at least this frame
    mBufferStuffingDetector.setLastFrameId(mLastSubmittedFrameId);
    mFrameSkipper.frameSkipped();
    return false;
}

void FRenderer::endFrame() {
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);

    mEngine.propagateBackendException();

    if (UTILS_UNLIKELY(mBeginFrameInternal)) {
        mBeginFrameInternal();
        mBeginFrameInternal = {};
    }

    FEngine& engine = mEngine;
    FEngine::DriverApi& driver = engine.getDriverApi();

    if constexpr (UTILS_HAS_THREADING) {
        // on debug builds this helps to catch cases where we're writing to
        // the buffer form another thread, which is currently not allowed.
        driver.debugThreading();
    }

    FILAMENT_CHECK_PRECONDITION(mSwapChain && engine.isValid(mSwapChain))
            << "SwapChain must remain valid until endFrame is called.";

    // mSwapChain cannot be null by construction
    mSwapChain->commit(driver);
    mSwapChain = nullptr;

    mFrameInfoManager.endFrame(driver);
    mFrameSkipper.submitFrame(driver);

    engine.submitFrame();

    driver.endFrame(mFrameId);

    // gives the backend a chance to execute periodic tasks
    driver.tick();

    // stop the frame capture, if one was requested
    if (UTILS_UNLIKELY(engine.debug.renderer.doFrameCapture)) {
        driver.stopCapture();
        engine.debug.renderer.doFrameCapture = false;
    }

    // do this before engine.flush()
    mResourceAllocator->gc();

    engine.flush();     // flush command stream

    // Run GC
    engine.gc();
}

void FRenderer::readPixels(
        uint32_t const xoffset, uint32_t const yoffset,
        uint32_t const width, uint32_t const height,
        PixelBufferDescriptor&& buffer) {

    const bool withinFrame = mSwapChain != nullptr;
    FILAMENT_CHECK_PRECONDITION(withinFrame)
            << "readPixels() on a SwapChain must be called after "
               "beginFrame() and before endFrame().";

    RendererUtils::readPixels(mEngine.getDriverApi(), mRenderTargetHandle,
            xoffset, yoffset, width, height, std::move(buffer));
}

void FRenderer::readPixels(FRenderTarget const* renderTarget,
        uint32_t const xoffset, uint32_t const yoffset,
        uint32_t const width, uint32_t const height,
        PixelBufferDescriptor&& buffer) {

    // TODO: change the following to an assert when client call sites have addressed the issue.
    if (!renderTarget->supportsReadPixels()) {
        LOG(WARNING) << "readPixels() must be called with a renderTarget with COLOR0 created with "
                        "TextureUsage::BLIT_SRC. This precondition will be asserted in a later "
                        "release of Filament.";
    }

    RendererUtils::readPixels(mEngine.getDriverApi(), renderTarget->getHwHandle(),
            xoffset, yoffset, width, height, std::move(buffer));
}

void FRenderer::copyFrame(FSwapChain* dstSwapChain, filament::Viewport const& dstViewport,
        filament::Viewport const& srcViewport, CopyFrameFlag const flags) {
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);

    assert_invariant(mSwapChain);
    assert_invariant(dstSwapChain);
    FEngine& engine = mEngine;
    FEngine::DriverApi& driver = engine.getDriverApi();

    // Set the current swap chain as the read surface, and the destination
    // swap chain as the draw surface so that blitting between default render
    // targets results in a frame copy from the current frame to the
    // destination.
    driver.makeCurrent(dstSwapChain->getHwHandle(), mSwapChain->getHwHandle());

    // Clear color to black if the CLEAR flag is set.
    if (flags & CLEAR) {
        RenderPassParams params = {};
        params.clearColor = ClearColorValue{ 0.f, 0.f, 0.f, 1.f };
        params.flags.clear = TargetBufferFlags::COLOR;
        params.flags.discardStart = TargetBufferFlags::ALL;
        params.flags.discardEnd = TargetBufferFlags::NONE;
        params.viewport.left = 0;
        params.viewport.bottom = 0;
        params.viewport.width = std::numeric_limits<uint32_t>::max();
        params.viewport.height = std::numeric_limits<uint32_t>::max();
        driver.beginRenderPass(mRenderTargetHandle, params);
        driver.endRenderPass();
    }

    // Verify that the source swap chain is readable.
    assert_invariant(mSwapChain->isReadable());
    driver.blitDEPRECATED(TargetBufferFlags::COLOR, mRenderTargetHandle,
            dstViewport, mRenderTargetHandle, srcViewport, SamplerMagFilter::LINEAR);

    if (flags & SET_PRESENTATION_TIME) {
        // TODO: Implement this properly, see https://github.com/google/filament/issues/633
    }

    if (flags & COMMIT) {
        dstSwapChain->commit(driver);
    }

    // Reset the context and read/draw surface to the current surface so that
    // frame rendering can continue or complete.
    mSwapChain->makeCurrent(driver);
}

void FRenderer::renderStandaloneView(FView const* view) {
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);

    using namespace std::chrono;

    FILAMENT_CHECK_PRECONDITION(view->getRenderTarget())
            << "View \"" << view->getName() << "\" must have a RenderTarget associated";

    FILAMENT_CHECK_PRECONDITION(!mSwapChain)
            << "renderStandaloneView() must be called outside of beginFrame() / endFrame()";

    if (UTILS_LIKELY(view->getScene())) {
        mPreviousRenderTargets.clear();

        // ask the engine to do what it needs to (e.g. updates light buffer, materials...)
        FEngine& engine = mEngine;
        FEngine::DriverApi& driver = engine.getDriverApi();

        engine.prepare(driver);

        driver.beginFrame(
                steady_clock::now().time_since_epoch().count(),
                mDisplayInfo.refreshRate == 0.0 ? 0 : int64_t(
                        1'000'000'000.0 / mDisplayInfo.refreshRate), 0);

        // because we don't have a "present" call, we use flush so the driver can submit
        // the command buffer; we do this before driver.endFrame() to mimic what would
        // happen with Renderer::beginFrame/endFrame.
        renderInternal(driver, view, true);

        engine.submitFrame();

        driver.endFrame(0);

        // engine.flush() has already been called by renderInternal(), but we need an extra one
        // for endFrame() above. This operation in actually not too heavy, it just kicks the
        // driver thread, which is most likely already running.
        engine.flush();
    }
}

void FRenderer::render(FView const* view) {
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);

    mEngine.propagateBackendException();

    if (UTILS_UNLIKELY(mBeginFrameInternal)) {
        // This is unlikely to happen, the user should not call render() if we returned false from
        // beginFrame(). But because this is allowed, we handle it gracefully.
        mBeginFrameInternal();
        mBeginFrameInternal = {};
    }

    // after beginFrame() is called, mSwapChain should be true
    assert_invariant(mSwapChain);

    if (UTILS_LIKELY(view && view->getScene() && view->hasCamera())) {
        renderInternal(mEngine.getDriverApi(), view, false);
    }
}

void FRenderer::renderInternal(DriverApi& driver, FView const* view, bool const flush) {
    FEngine& engine = mEngine;

    FILAMENT_CHECK_PRECONDITION(!view->hasPostProcessPass() ||
            engine.hasFeatureLevel(FeatureLevel::FEATURE_LEVEL_1))
                    << "post-processing is not supported at FEATURE_LEVEL_0";

    // per-renderpass data
    auto& arena = engine.getPerRenderPassArena();
    ArenaScope const scope(arena);

    // create a root job so no other job can escape
    JobSystem& js = engine.getJobSystem();
    auto *rootJob = js.setRootJob(js.createJob());

    // execute the render pass
    renderJob(driver, arena, const_cast<FView&>(*view));

    if (flush) {
        driver.flush();
    }

    // make sure to flush the command buffer
    engine.flush();

    // and wait for all jobs to finish as a safety (this should be a no-op)
    js.runAndWait(rootJob);
}

void FRenderer::renderJob(DriverApi& driver, LinearAllocatorArena& arena, FView& view) {
    FEngine& engine = mEngine;
    JobSystem& js = engine.getJobSystem();
    PostProcessManager& ppm = engine.getPostProcessManager();
    ppm.resetForRender();
    ppm.setFrameUniforms(driver, view.getFrameUniforms());

    // DEBUG: driver commands must all happen from the same thread. Enforce that on debug builds.
    driver.debugThreading();

    bool hasPostProcess = view.hasPostProcessPass();
    bool hasScreenSpaceRefraction = false;
    bool isScreenSpaceRefractionEnabled = view.isScreenSpaceRefractionEnabled();
    bool hasColorGrading = hasPostProcess;
    bool hasDithering = view.getDithering() == Dithering::TEMPORAL;
    bool hasFXAA = view.getAntiAliasing() == AntiAliasing::FXAA;
    float2 scale = view.updateScale(engine, mFrameInfoManager.getLastFrameInfo(), mFrameRateOptions, mDisplayInfo);
    auto msaaOptions = view.getMultiSampleAntiAliasingOptions();
    auto dsrOptions = view.getDynamicResolutionOptions();
    auto bloomOptions = view.getBloomOptions();
    auto dofOptions = view.getDepthOfFieldOptions();
    auto aoOptions = view.getAmbientOcclusionOptions();
    auto taaOptions = view.getTemporalAntiAliasingOptions();
    auto vignetteOptions = view.getVignetteOptions();
    auto ssReflectionsOptions = view.getScreenSpaceReflectionsOptions();
    auto guardBandOptions = view.getGuardBandOptions();
    const bool isRenderingMultiview = view.hasStereo() &&
            engine.getConfig().stereoscopicType == StereoscopicType::MULTIVIEW;
    // FIXME: This is to override some settings that are not supported for multiview at the moment.
    // Remove this when all features are supported.
    if (isRenderingMultiview) {
        hasPostProcess = false;
        msaaOptions.enabled = false;
        ssReflectionsOptions.enabled = false;
        isScreenSpaceRefractionEnabled = false;

        // Picking is not supported for multiview rendering. Clear any pending picking queries.
        view.clearPickingQueries();
    }
    const uint8_t msaaSampleCount = msaaOptions.enabled ? msaaOptions.sampleCount : 1u;

    if (!hasPostProcess) {
        // disable all effects that are part of post-processing
        dofOptions.enabled = false;
        bloomOptions.enabled = false;
        vignetteOptions.enabled = false;
        taaOptions.enabled = false;
        hasColorGrading = false;
        hasDithering = false;
        hasFXAA = false;
        scale = 1.0f;
    } else {
        // Note: the TAA material is configured after FView::prepare(), see below.
        if (taaOptions.enabled) {
            if (taaOptions.upscaling > 1.0f) {
                // for now TAA upscaling is incompatible with regular dsr
                dsrOptions.enabled = false;
                // also, upscaling doesn't work well with quater-resolution SSAO
                aoOptions.resolution = 1.0;
                // Currently we only support a fixed TAA upscaling ratio
                scale = 1.0f / taaOptions.upscaling;
            }
        }
    }

    const bool blendModeTranslucent = view.getBlendMode() == BlendMode::TRANSLUCENT;
    // If the swap-chain is transparent or if we blend into it, we need to allocate our intermediate
    // buffers with an alpha channel.
    const bool needsAlphaChannel =
            (mSwapChain && mSwapChain->isTransparent()) || blendModeTranslucent;

    const bool isProtectedContent =  mSwapChain && mSwapChain->isProtected();

    // Conditions to meet to be able to use the sub-pass rendering path. This is regardless of
    // whether the backend supports subpasses (or if they are disabled in the debugRegistry).
    const bool isSubpassPossible =
             msaaSampleCount <= 1 &&
             hasColorGrading &&
             !bloomOptions.enabled && !dofOptions.enabled && !taaOptions.enabled;

    // whether we're scaled at all
    bool scaled = any(notEqual(scale, float2(1.0f)));

    // asSubpass is disabled with TAA (although it's supported) because performance was degraded
    // on qualcomm hardware -- we might need a backend dependent toggle at some point
    const PostProcessManager::ColorGradingConfig colorGradingConfig{
            .asSubpass =
                    isSubpassPossible &&
                    mIsFrameBufferFetchSupported &&
                    !engine.debug.renderer.disable_subpasses,
            .customResolve =
                    msaaSampleCount > 1 &&
                    mIsFrameBufferFetchMultiSampleSupported &&
                    msaaOptions.customResolve &&
                    hasColorGrading &&
                    !engine.debug.renderer.disable_subpasses,
            .translucent = needsAlphaChannel,
            .outputLuminance = hasFXAA || scaled, // ignored by translucent variants (false)
            .dithering = hasDithering,
            .ldrFormat = (hasColorGrading && (hasFXAA || scaled)) ?
                    TextureFormat::RGBA8 : getLdrFormat(needsAlphaChannel)
    };

    // by construction (msaaSampleCount) both asSubpass and customResolve can't be true
    assert_invariant(colorGradingConfig.asSubpass + colorGradingConfig.customResolve < 2);

    // vp is the user defined viewport within the View
    filament::Viewport const& vp = view.getViewport();

    // svp is the "rendering" viewport. That is the viewport after dynamic-resolution is applied
    // as well as other adjustment, such as the guard band.
    filament::Viewport svp = {
            0, 0, // this is ignored
            uint32_t(float(vp.width ) * scale.x),
            uint32_t(float(vp.height) * scale.y)
    };
    if (svp.empty()) {
        return;
    }

    FColorGrading const* const colorGrading = hasColorGrading ? view.getColorGrading() : nullptr;

    // xvp is the viewport relative to svp containing the "interesting" rendering
    filament::Viewport xvp = svp;

    CameraInfo cameraInfo = view.computeCameraInfo(engine);

    // If fxaa and scaling are not enabled, we're essentially in a very fast rendering path -- in
    // this case, we would need an extra blit to "resolve" the buffer padding (because there are no
    // other pass that can do it as a side effect). In this case, it is better to skip the padding,
    // which won't be helping much.
    const bool noBufferPadding = (isSubpassPossible &&
            !hasFXAA && !scaled) || engine.debug.renderer.disable_buffer_padding;

    // guardBand must be a multiple of 16 to guarantee the same exact rendering up to 4 mip levels.
    float const guardBand = guardBandOptions.enabled ? 16.0f : 0.0f;

    if (hasPostProcess && !noBufferPadding) {
        // We always pad the rendering viewport to dimensions multiple of 16, this guarantees
        // that up to 4 mipmap levels are possible with an exact 1:2 scale. This also helps
        // with memory allocations and quad-shading when dynamic-resolution is enabled.
        // There is a small performance cost for dimensions that are not already multiple of 16.
        // But, this a no-op in common resolutions, in particular in 720p.
        // The origin of rendering is not modified, the padding is added to the right/top.
        //
        // TODO: Should we enable when we don't have post-processing?
        //       Without post-processing, we usually draw directly into
        //       the SwapChain, and we might want to keep it this way.

        auto ceil16 = [](uint32_t const x) {
            constexpr uint32_t rounding = 16u;
            return (x + (rounding - 1u)) & ~(rounding - 1u);
        };

        // compute the new rendering width and height, multiple of 16.
        const float width  = float(ceil16(svp.width )) + 2.0f * guardBand;
        const float height = float(ceil16(svp.height)) + 2.0f * guardBand;

        // scale the field-of-view up, so it covers exactly the extra pixels
        const float3 clipSpaceScaling{
                float(svp.width)  / width,
                float(svp.height) / height,
                1.0f };

        // add the extra-pixels on the right/top of the viewport
        // the translation comes from (same for height): 2*((width - svp.width)/2) / width
        // i.e. we offset by half the width/height delta and the 2* comes from the fact that
        // clip-space has width/height of 2.
        // note: this creates an asymmetric frustum -- but we eventually copy only the
        // left/bottom part, which is a symmetric region.
        const float2 clipSpaceTranslation{
                1.0f - clipSpaceScaling.x - 2.0f * guardBand / width,
                1.0f - clipSpaceScaling.y - 2.0f * guardBand / height
        };

        mat4f ts = mat4f::scaling(clipSpaceScaling);
        ts[3].xy = -clipSpaceTranslation;

        // update the camera projection
        cameraInfo.projection = highPrecisionMultiply(ts, cameraInfo.projection);

        // VERTEX_DOMAIN_DEVICE doesn't apply the projection, but it still needs this
        // clip transform, so we apply it separately (see surface_main.vs)
        cameraInfo.clipTransform = { ts[0][0], ts[1][1], ts[3].x, ts[3].y };

        // adjust svp to the new, larger, rendering dimensions
        svp.width  = uint32_t(width);
        svp.height = uint32_t(height);
        xvp.left   = int32_t(guardBand);
        xvp.bottom = int32_t(guardBand);
    }

    // The taaCameraInfo is the taa-jittered cameraInfo. It must be used for the color pass.
    // TODO: what's unclear is whether it should be used for other passes (e.g. SSR, DoF,
    //       structure). For now it's only used for the color pass, but should revisit.
    auto taaCameraInfo = cameraInfo;
    if (UTILS_UNLIKELY(taaOptions.enabled)) {
        // Apply the TAA jitter to everything after the structure pass, starting with the color pass.
        ppm.TaaJitterCamera(svp, taaOptions, view.getFrameHistory(),
                &FrameHistoryEntry::taa, &taaCameraInfo);
    }

    /*
     * Frame graph
     */
    FrameGraph fg(arena, FRAMEGRAPH_ARENA_SIZE,
        *mResourceAllocator,
        isProtectedContent ? FrameGraph::Mode::PROTECTED : FrameGraph::Mode::UNPROTECTED);

#if FILAMENT_ENABLE_FGVIEWER
    if (UTILS_LIKELY(engine.debug.fgviewer)) {
        fg.setFgviewerData(engine.debug.fgviewer, &view);
    }
#endif

    auto& blackboard = fg.getBlackboard();

    PostProcessManager::ScreenSpaceRefConfig const ssrConfig = PostProcessManager::prepareMipmapSSR(
            fg, svp.width, svp.height,
            ssReflectionsOptions.enabled ? TextureFormat::RGBA16F : TextureFormat::R11F_G11F_B10F,
            view.getCameraUser().getFieldOfView(Camera::Fov::VERTICAL), scale);

    /*
     * Update the PER_VIEW UBO used for the color, ssr and postfx passes. This UBO is never
     * updated again during the frame.
     */

    auto [bias, derivativeScale] = prepareUpscaler(scale, taaOptions, dsrOptions);
    view.prepare(engine, driver, arena, svp, taaCameraInfo, getShaderUserTime(), needsAlphaChannel);
    view.prepareLodBias(bias, derivativeScale);
    view.prepareSSAO(aoOptions);
    view.prepareSSR(engine, cameraInfo, ssrConfig.lodOffset, ssReflectionsOptions);
    view.prepareShadowMapping();
    // There might be a bug here with svp's origin; normally the origin could offset when the
    // target is the swapchain (width/height are the same though). This would mean that we'd have
    // to wait for the color pass to execute to set the viewport. For now, I wasn't able to
    // get into such a case though.
    view.prepareViewport(svp, xvp);
    view.commitUniforms(driver);

    /*
     * Update the PER_VIEW UBO use for the structure pass. It never updated again after this point.
     */

    // Set the PER_VIEW UBO for the passes that use the user materials, but are not the color pass
    // (e.g. structure, ssao). The PER_VIEW UBO may be different because these passes don't run
    // at the same resolution. We set only the values that are relevant to both user-materials
    // and the concerned passes. The PER_VIEW UBO contains data that is needed by the user
    // materials public APIs.
    { // the scope helps to guarantee that we're not modifying the descriptor-set later
        StructureDescriptorSet& ds = ppm.getStructureDescriptorSet();
        ds.prepareCamera(engine, cameraInfo);
        ds.prepareTime(engine, getShaderUserTime());
        ds.prepareViewport(svp, {
            int32_t(float(xvp.left) * aoOptions.resolution),
            int32_t(float(xvp.bottom) * aoOptions.resolution),
            uint32_t(float(xvp.width) * aoOptions.resolution),
            uint32_t(float(xvp.height) * aoOptions.resolution) });
        ds.prepareLodBias(bias, derivativeScale);
        ds.prepareMaterialGlobals(view.getMaterialGlobals());
    }

    // This configures post-process materials by setting constant parameters. This must happen
    // after FView::prepare(), which latches the motion vectors state for this frame.
    if (taaOptions.enabled) {
        ppm.configureTemporalAntiAliasingMaterial(driver, taaOptions,
                view.isMotionVectorsActive());
    }

    /*
     * Motion vectors: record this render's camera, and update the PER_VIEW UBO of the object
     * motion vectors pass. It's never updated again after this point.
     */

    bool hasObjectMotionVectorsPass = false;
    if (view.isMotionVectorsActive()) {
        FrameHistory& frameHistory = view.getFrameHistory();
        auto const& previous = frameHistory.getPrevious().motionVectors;

        // The unjittered clip-from-user-world matrix, which is also TAA's projection.
        frameHistory.getCurrent().motionVectors = {
                .projection = cameraInfo.projection * cameraInfo.getUserViewMatrix(),
                .clipTransform = cameraInfo.clipTransform,
                .valid = true };

        // Without a previous render, or when nothing moved, the object motion vectors are all
        // zero, so the pass is skipped.
        hasObjectMotionVectorsPass = previous.valid && view.hasMovingRenderables();
        if (hasObjectMotionVectorsPass) {
            MotionVectorsDescriptorSet& ds = ppm.getMotionVectorsDescriptorSet();
            // The coverage must match the color pass's depth buffer, which TAA samples, so this
            // uses the jittered camera and the same viewport as the color pass.
            ds.prepareCamera(engine, taaCameraInfo);
            ds.prepareTime(engine, getShaderUserTime());
            ds.prepareViewport(svp, xvp);
            ds.prepareLodBias(bias, derivativeScale);
            ds.prepareMaterialGlobals(view.getMaterialGlobals());
            // the previous projection, re-expressed in this frame's shader world space
            ds.prepareMotionVectors(
                    mat4f{ previous.projection * inverse(cameraInfo.worldTransform) });
        }
    }

    /*
     * Allocate command buffer
     */

    // Allocate some space for our commands in the per-frame Arena, and use that space as
    // an Arena for commands. All this space is released when we exit this method.
    size_t const perFrameCommandsSize = engine.getPerFrameCommandsSize();
    void* const arenaBegin = arena.alloc(perFrameCommandsSize, CACHELINE_SIZE);
    void* const arenaEnd = pointermath::add(arenaBegin, perFrameCommandsSize);

    // This arena *must* stay valid until all commands have been processed
    RenderPass::Arena commandArena("Command Arena", { arenaBegin, arenaEnd });

    RenderPass::RenderFlags renderFlags = 0;
    if (view.hasShadowing())                renderFlags |= RenderPass::HAS_SHADOWING;
    if (view.isFrontFaceWindingInverted())  renderFlags |= RenderPass::HAS_INVERSE_FRONT_FACES;
    if (UTILS_UNLIKELY(view.hasFog() && engine.features.material.enable_fog_as_postprocess)) {
        renderFlags |= RenderPass::HAS_FOG_AS_POSTPROCESS;
    }

    RenderPassBuilder passBuilder(commandArena);
    passBuilder.renderFlags(renderFlags);

    DynamicSpecConstKey specKey{0};
    specKey.setDynamicLighting(view.hasDynamicLighting());
    specKey.setExtraDirectionalLights(view.hasExtraDirectionalLights());
    specKey.setDirectionalLighting(view.hasDirectionalLighting());
    specKey.setFog(view.hasFog());
    passBuilder.dynamicSpecConstKey(specKey);

    Variant variant;
    variant.setShadowSampler2D(view.getShadowType() != ShadowType::PCF);
    variant.setStereo(view.hasStereo());

    /*
     * Shadow pass
     */

    if (view.needsShadowMap()) {
        Variant shadowVariant(Variant::DEPTH_VARIANT);
        shadowVariant.setDepthMoments(view.hasVSM() || view.hasPCSS());

        auto shadows = view.renderShadowMaps(engine, fg, cameraInfo, getShaderUserTime(),
                RenderPassBuilder{ commandArena }
                    .renderFlags(renderFlags)
                    .variant(shadowVariant));
        blackboard["shadows"] = shadows;
    }

    // When we don't have a custom RenderTarget, customRenderTarget below is nullptr and is
    // recorded in the list of targets already rendered into -- this ensures that
    // initializeClearFlags() is called only once for the default RenderTarget.
    auto& previousRenderTargets = mPreviousRenderTargets;
    FRenderTarget* const customRenderTarget = downcast(view.getRenderTarget());
    if (UTILS_LIKELY(
            previousRenderTargets.find(customRenderTarget) == previousRenderTargets.end())) {
        previousRenderTargets.insert(customRenderTarget);
        initializeClearFlags();
    }

    // Note:  it is not well-defined what colorspace this clearColor is defined into. This leads
    //        to inconsistent colors depending on enabled features. When the clear is performed
    //        into a temporary buffer (common case), the clearColor is color-graded. A problem
    //        arises when transparent views are used, in this case the clear color is not
    //        color-graded.
    const ClearColorValue clearColor = mClearOptions.clearColor;

    const uint8_t clearStencil = mClearOptions.clearStencil;
    const TargetBufferFlags clearFlags = mClearFlags;
    const TargetBufferFlags discardStartFlags = mDiscardStartFlags;
    const TargetBufferFlags keepOverrideStartFlags = TargetBufferFlags::ALL & ~discardStartFlags;
    TargetBufferFlags keepOverrideEndFlags = TargetBufferFlags::NONE;

    if (customRenderTarget) {
        // For custom RenderTarget, we look at each attachment flag and if they have their
        // SAMPLEABLE usage bit set, we assume they must not be discarded after the render pass.
        keepOverrideEndFlags |= customRenderTarget->getSampleableAttachmentsMask();
    }

    // Renderer's ClearOptions apply once at the beginning of the frame (not for each View),
    // however, it's implemented as part of executing a render pass on the current render target,
    // and that happens for each View. So we need to disable clearing after the 1st View has
    // been processed.
    mDiscardStartFlags &= ~TargetBufferFlags::COLOR;
    mClearFlags &= ~TargetBufferFlags::COLOR;

    // the clearFlags and clearColor set below are "sticky" to the imported target, meaning
    // they will apply anytime we render into this target, THIS INCLUDES when this target
    // is "replacing" another one. E.g. typically when the color pass ends-up drawing directly
    // here.
    auto [viewRenderTarget, attachmentMask] = getRenderTarget(view);
    FrameGraphId<FrameGraphTexture> const fgViewRenderTarget = fg.import("viewRenderTarget", {
            .attachments = attachmentMask,
            .viewport = DEBUG_DYNAMIC_SCALING ? svp : vp,
            .clearColor = clearColor,
            .samples = 0,
            .clearFlags = clearFlags,
            .keepOverrideStart = keepOverrideStartFlags,
            .keepOverrideEnd = keepOverrideEndFlags
    }, viewRenderTarget);

    const TextureFormat hdrFormat = getHdrFormat(view, needsAlphaChannel);

    // the clearFlags and clearColor specified below will only apply when rendering into the
    // temporary color buffer. In particular, they won't apply when rendering into the main
    // swapchain (imported render target above)
    RendererUtils::ColorPassConfig const config{
            .physicalViewport = svp,
            .logicalViewport = xvp,
            .scale = scale,
            .hdrFormat = hdrFormat,
            .msaa = msaaSampleCount,
            .clearFlags = getClearFlags(),
            .clearColor = clearColor,
            .clearStencil = clearStencil,
            .hasContactShadows = view.hasContactShadows(),
            // at this point we don't know if we have refraction, but that's handled later
            .hasScreenSpaceReflectionsOrRefractions = ssReflectionsOptions.enabled,
            .enabledStencilBuffer = view.isStencilBufferEnabled(),
            .featureLevel = mFeatureLevel,
            .isAutoDepthResolveSupported = mIsAutoDepthResolveSupported,
            .fogAsPostProcess = view.hasFog() && engine.features.material.enable_fog_as_postprocess,
    };

    /*
     * Depth + Color passes
     */


    passBuilder.camera(cameraInfo.getPosition(), cameraInfo.getForwardVector());
    passBuilder.geometry(view.getRenderableData(), view.getVisibleRenderables());

    // --------------------------------------------------------------------------------------------
    // structure pass -- automatically culled if not used
    // Currently it consists of a simple depth pass.
    // This is normally used by SSAO and contact-shadows.
    // Also, picking is handled here if transparent picking is disabled.

    // TODO: the scaling should depends on all passes that need the structure pass
    const auto [structure, picking_] = ppm.structure(fg,
            passBuilder, renderFlags, svp.width, svp.height, {
            .scale = aoOptions.resolution,
            .picking = view.hasPicking() && !view.isTransparentPickingEnabled()
    });
    auto picking = picking_;

    // --------------------------------------------------------------------------------------------
    // Picking pass -- automatically culled if not used
    // Picking is handled here if transparent picking is enabled.

    if (view.hasPicking()) {
        if (view.isTransparentPickingEnabled()) {
            picking = ppm.transparentPicking(fg,
                    passBuilder, renderFlags, svp.width, svp.height, aoOptions.resolution);
        }

        struct PickingResolvePassData {
            FrameGraphId<FrameGraphTexture> picking;
        };
        fg.addPass<PickingResolvePassData>("Picking Resolve Pass",
                [&](FrameGraph::Builder& builder, auto& data) {
                    // Note that BLIT_SRC is needed because this texture will be read later (via
                    // readPixels()).
                    data.picking = builder.read(picking,
                            FrameGraphTexture::Usage::COLOR_ATTACHMENT |
                            FrameGraphTexture::Usage::BLIT_SRC);
                    builder.declareRenderPass("Picking Resolve Target", {
                            .attachments = { .color = { data.picking }}
                    });
                    // This pass' output is the result of the picking query (via readPixels),
                    // which exists outside the FrameGraph. So it needs to declare a side effect.
                    builder.sideEffect();
                },
                [=, &view](FrameGraphResources const& resources, auto&, DriverApi& driver) mutable {
                    auto [target, params] = resources.getRenderPassInfo();
                    view.executePickingQueries(driver, target, scale * aoOptions.resolution);
                });
    }

    // --------------------------------------------------------------------------------------------
    // SSAO pass

    if (aoOptions.enabled) {
        // we could rely on FrameGraph culling, but this creates unnecessary CPU work
        auto ssao = ppm.screenSpaceAmbientOcclusion(fg, svp, cameraInfo, structure, aoOptions);
        blackboard["ssao"] = ssao;
    }

    // --------------------------------------------------------------------------------------------
    // screen-space reflections pass

    if (ssReflectionsOptions.enabled) {
        auto reflections = ppm.ssr(fg, passBuilder,
                view.getFrameHistory(), view.getFrameUniforms(), structure,
                { .width = svp.width, .height = svp.height });

        if (UTILS_LIKELY(reflections)) {
            // generate the mipchain
            PostProcessManager::generateMipmapSSR(ppm, fg,
                    reflections, ssrConfig.reflection, false, ssrConfig);
        }
    }

    // --------------------------------------------------------------------------------------------
    // Prepare Color passes

    FrameGraphTexture::Descriptor const colorBufferDesc = [&] {
        FrameGraphTexture::Descriptor desc{
            .width = config.physicalViewport.width,
            .height = config.physicalViewport.height,
            .format = config.hdrFormat
        };
        // Set the depth to the number of layers if we're rendering multiview.
        if (isRenderingMultiview) {
            desc.depth = engine.getConfig().stereoscopicEyeCount;
            desc.type = SamplerType::SAMPLER_2D_ARRAY;
        }
        return desc;
    }();

    // a non-drawing pass to prepare everything that need to be before the color passes execute
    fg.addPass<FrameGraph::Empty>("Prepare Color Passes",
            [](FrameGraph::Builder& builder) {
                // FIXME: use a dummy resource instead
                builder.sideEffect();
            },
            [=, &arena, &js, &view, &ppm](auto&, auto&, DriverApi& driver) {
                // prepare color grading as subpass material
                if (colorGradingConfig.asSubpass) {
                    ppm.colorGradingPrepareSubpass(driver,
                            colorGrading, colorGradingConfig, vignetteOptions,
                            colorBufferDesc.width, colorBufferDesc.height);
                } else if (colorGradingConfig.customResolve) {
                    ppm.customResolvePrepareSubpass(driver,
                            PostProcessManager::CustomResolveOp::COMPRESS);
                }

                if (view.getChannelDepthClearMask().any()) {
                    Variant::type_t variant = isRenderingMultiview ? Variant::STE : 0;
                    ppm.clearAncillaryBuffersPrepare(driver, variant);
                }

                // We use a framegraph pass to wait for froxelization to finish (so it can be done
                // in parallel with .compile()
                if (auto sync = view.getFroxelizerSync()) {
                    js.waitAndRelease(sync);
                    view.commitFroxels(driver, arena);
                }
            });

    // --------------------------------------------------------------------------------------------
    // Color passes

    // Save the base RenderPassBuilder before mutating it for the color pass, so the object motion
    // vectors pass can use it without the color pass's custom commands and descriptor sets.
    RenderPassBuilder motionVectorsPassBuilder = passBuilder;

    // This one doesn't need to be a FrameGraph pass because it always happens by construction
    // (i.e. it won't be culled, unless everything is culled), so no need to complexify things.
    passBuilder.variant(variant);

    // We need to specify the ColorPassDescriptorSet (which is in fact a collection of descriptor
    // sets) because the layout can change based on the material used, and that's only known
    // at execution time.
    passBuilder.colorPassDescriptorSet(&view.getColorPassDescriptorSet());

    // generate custom commands to clear the depth buffer before each channel
    // TODO: don't generate this command if there are no content in this channel or if it's the
    //       first channel.
    bitset32 const channelDepthClearMask = view.getChannelDepthClearMask();
    if (channelDepthClearMask.any() && hasObjectMotionVectorsPass) {
        motionVectorsPassBuilder.commandTypeFlags(
                RenderPass::CommandTypeFlags::MOTION_VECTORS_CHANNEL_DEPTH_CLEAR);
    }
    channelDepthClearMask.forEachSetBit([&](size_t const channel) {
        passBuilder.customCommand(channel,
            RenderPass::Pass::DEPTH,
            RenderPass::CustomCommand::PROLOGUE,
            0, [&ppm, &driver, &view, isRenderingMultiview] {
                // set the per-view descriptor set (always unlit, no ssr, no fog, no vsm)
                auto const& ds = view.getColorPassDescriptorSet(ShadowType::PCF)[
                        ColorPassDescriptorSet::getIndex(false, false, false)];
                ds.bind(driver, DescriptorSetBindingPoints::PER_VIEW);

                Variant::type_t variant = isRenderingMultiview ? Variant::STE : 0;
                ppm.clearAncillaryBuffers(driver, TargetBufferFlags::DEPTH, variant);
            });
        if (hasObjectMotionVectorsPass) {
            motionVectorsPassBuilder.customCommand(channel,
                RenderPass::Pass::DEPTH,
                RenderPass::CustomCommand::PROLOGUE,
                0, [&ppm, &driver, &view] {
                    // set the per-view descriptor set (always unlit, no ssr, no fog, no vsm)
                    auto const& ds = view.getColorPassDescriptorSet(ShadowType::PCF)[
                            ColorPassDescriptorSet::getIndex(false, false, false)];
                    ds.bind(driver, DescriptorSetBindingPoints::PER_VIEW);

                    ppm.clearAncillaryBuffers(driver, TargetBufferFlags::DEPTH, 0);

                    // restore the motion vectors per-view descriptor set for subsequent draws
                    ppm.getMotionVectorsDescriptorSet().bind(driver);
                });
        }
    });

    // color-grading as subpass is done either by the color pass or the TAA pass if any
    auto colorGradingConfigForColor = colorGradingConfig;
    colorGradingConfigForColor.asSubpass = colorGradingConfigForColor.asSubpass && !taaOptions.enabled;

    if (config.fogAsPostProcess) {
        // append for command at the end of the opaque pass

        passBuilder.customCommand(CONFIG_RENDERPASS_CHANNEL_COUNT - 1, // should be user defined
                RenderPass::Pass::COLOR,
                RenderPass::CustomCommand::EPILOGUE,
                0, [&ppm, &driver, &view]() {
                    // set the per-view descriptor set (always unlit, no ssr, no fog, no vsm)
                    auto const& ds = view.getColorPassDescriptorSet(ShadowType::PCF)[
                            ColorPassDescriptorSet::getIndex(false, false, false)];
                    ds.bind(driver, DescriptorSetBindingPoints::PER_VIEW);
                    ppm.fog(driver);
                });
    }

    if (colorGradingConfigForColor.asSubpass) {
        // append color grading subpass after all other passes
        passBuilder.customCommand(CONFIG_RENDERPASS_CHANNEL_COUNT - 1,
                RenderPass::Pass::BLENDED,
                RenderPass::CustomCommand::EPILOGUE,
                0, [&ppm, &driver, colorGradingConfigForColor] {
                    ppm.colorGradingSubpass(driver, colorGradingConfigForColor);
                });
    } else if (colorGradingConfig.customResolve) {
        // append custom resolve subpass after all other passes
        passBuilder.customCommand(CONFIG_RENDERPASS_CHANNEL_COUNT - 1,
                RenderPass::Pass::BLENDED,
                RenderPass::CustomCommand::EPILOGUE,
                0, [&ppm, &driver] {
                    ppm.customResolveSubpass(driver);
                });
    }

    passBuilder.commandTypeFlags(RenderPass::CommandTypeFlags::COLOR);

    // create the pass, which generates all its commands (this is a heavy operation)
    RenderPass const pass{ passBuilder.build(engine, driver) };

    // now that we have the commands we can figure out if we have refraction commands
    auto* const firstRefractionCommand = [isScreenSpaceRefractionEnabled](RenderPass const& pass) {
        RenderPass::Command const* p = nullptr;
        if (UTILS_UNLIKELY(isScreenSpaceRefractionEnabled && !pass.empty())) {
            p = RendererUtils::getFirstRefractionCommand(pass);
        }
        return p;
    }(pass);

    hasScreenSpaceRefraction = firstRefractionCommand != nullptr;

    const bool isRenderingToSwapChain = (customRenderTarget == nullptr) && (mSwapChain != nullptr);
    const backend::SurfaceTransform swapChainPreTransform =
            (isRenderingToSwapChain && !isRenderingMultiview)
                    ? driver.getSwapChainPreTransform(mSwapChain->getHwHandle())
                    : backend::SurfaceTransform::IDENTITY;
    const bool needsPreTransform = swapChainPreTransform != backend::SurfaceTransform::IDENTITY;

    // this makes the viewport relative to xvp
    // FIXME: we should use 'vp' when rendering directly into the swapchain, but that's hard to
    //        know at this point. This will usually be the case when post-process is disabled.
    // FIXME: we probably should take the dynamic scaling into account too
    // if MSAA is enabled, we end-up rendering in an intermediate buffer. This is the only case where
    // "!hasPostProcess" doesn't guarantee rendering into the swapchain.
    const bool useIntermediateBuffer = hasPostProcess || msaaOptions.enabled ||
            ssReflectionsOptions.enabled || hasScreenSpaceRefraction ||
            needsPreTransform ||
            (isRenderingMultiview && engine.debug.stereo.
            combine_multiview_images);

    // this is slightly ugly, but conceptually `pass` is const; it's just that we can't set
    // the scissor viewport during construction
    const_cast<RenderPass&>(pass).setScissorViewport(useIntermediateBuffer ? xvp : vp);

    const_cast<RenderPass&>(pass).finalize(engine, driver);

    // the color pass itself + color-grading as subpass if needed
    auto colorPassOutput = RendererUtils::colorPass(fg, "Color Pass", mEngine, view, {
                .shadows = blackboard.get<FrameGraphTexture>("shadows"),
                .ssao = blackboard.get<FrameGraphTexture>("ssao"),
                .ssr = ssrConfig.ssr,
                .structure = structure
            },
            colorBufferDesc, config, colorGradingConfigForColor, pass.getExecutor());

    if (UTILS_UNLIKELY(hasScreenSpaceRefraction)) {
        // This cancels the colorPass() call above if refraction is active.
        // The color pass + refraction + color-grading as subpass if needed
        colorPassOutput = RendererUtils::refractionPass(fg, mEngine, view, {
                        .shadows = blackboard.get<FrameGraphTexture>("shadows"),
                        .ssao = blackboard.get<FrameGraphTexture>("ssao"),
                        .ssr = ssrConfig.ssr,
                .structure = structure
            }, config, ssrConfig, colorGradingConfigForColor,
             pass, firstRefractionCommand);
    }

    if (colorGradingConfig.customResolve) {
        assert_invariant(fg.getDescriptor(colorPassOutput.linearColor).samples <= 1);
        // TODO: we have to "uncompress" (i.e. detonemap) the color buffer here because it's used
        //       by many other passes (Bloom, TAA, DoF, etc...). We could make this more
        //       efficient by using ARM_shader_framebuffer_fetch. We use a load/store (i.e.
        //       subpass) here because it's more convenient.
        colorPassOutput.linearColor =
                ppm.customResolveUncompressPass(fg, colorPassOutput.linearColor);
    }

    // export the color buffer if screen-space reflections are enabled
    if (ssReflectionsOptions.enabled) {
        struct ExportSSRHistoryData {
            FrameGraphId<FrameGraphTexture> history;
        };
        // FIXME: should we use the TAA-modified cameraInfo here or not? (we are).
        mat4 const projection = cameraInfo.projection * cameraInfo.getUserViewMatrix();
        fg.addPass<ExportSSRHistoryData>("Export SSR history",
                [&](FrameGraph::Builder& builder, auto& data) {
                    // We need to use sideEffect here to ensure this pass won't be culled.
                    // The "output" of this pass is going to be used during the next frame as
                    // an "import".
                    builder.sideEffect();

                    // we can't use colorPassOutput here because it could be tonemapped
                    data.history = builder.sample(colorPassOutput.linearColor); // FIXME: an access must be declared for detach(), why?
                }, [&view, projection](FrameGraphResources const& resources, auto const& data) {
                    auto& history = view.getFrameHistory();
                    auto& current = history.getCurrent();
                    current.ssr.projection = projection;
                    resources.detach(data.history, &current.ssr.color, &current.ssr.desc);
                });
    }

    // this is the output of the color pass / input to post processing,
    // this is only used later for comparing it with the output after post-processing
    FrameGraphId<FrameGraphTexture> const postProcessInput = colorGradingConfig.asSubpass ?
                                                             colorPassOutput.tonemappedColor :
                                                             colorPassOutput.linearColor;

    // input can change below
    FrameGraphId<FrameGraphTexture> input = postProcessInput;

    // Resolve depth -- which might be needed because of TAA or DoF. This pass will be culled
    // if the depth is not used below or if the depth is not MS (e.g. it could have been
    // auto-resolved).
    // In practice, this is used on Vulkan and older Metal devices.
    auto depth = ppm.resolve(fg, "Resolved Depth Buffer", colorPassOutput.depth, { .levels = 1 });

    // The depth and object motion vectors have the layout of the color pass's buffers (for the
    // debug view, before TAA's upscaling changes svp and xvp).
    filament::Viewport const motionVectorsSvp = svp;
    filament::Viewport const motionVectorsXvp = xvp;

    // --------------------------------------------------------------------------------------------
    // Object motion vectors pass -- automatically culled if not used

    if (view.isMotionVectorsActive()) {
        FrameGraphId<FrameGraphTexture> objectMotionVectors;
        if (hasObjectMotionVectorsPass) {
            // Reuse the color pass's depth buffer unless MSAA is enabled (where resolved depth
            // takes sample 0's sub-pixel depth rather than the pixel center's depth) or a channel
            // clears the depth buffer mid-pass.
            auto const motionVectorsDepth = msaaSampleCount == 1 && channelDepthClearMask.none() ?
                    colorPassOutput.depth : FrameGraphId<FrameGraphTexture>{};
            objectMotionVectors = ppm.motionVectors(fg, motionVectorsPassBuilder, renderFlags,
                    motionVectorsDepth, svp, xvp);
        } else {
            // Nothing moved, or there is no previous render: the zero texture means that there
            // is no object motion.
            objectMotionVectors = fg.import("Object Motion Vectors (none)", {
                    .width = 1, .height = 1, .format = TextureFormat::RGBA8
            }, FrameGraphTexture::Usage::SAMPLEABLE,
                    FrameGraphTexture{ .handle = engine.getZeroTexture() });
        }
        // See PostProcessManager::motionVectors() for the contents of this texture.
        blackboard["objectMotionVectors"] = objectMotionVectors;

        // for testing only
        auto const& readback = view.getMotionVectorsReadback();
        if (UTILS_UNLIKELY(readback.texture)) {
            ppm.readbackMotionVectors(fg, objectMotionVectors, hasObjectMotionVectorsPass, xvp,
                    readback.texture->getHwHandle(), {
                            uint32_t(readback.texture->getWidth()),
                            uint32_t(readback.texture->getHeight()) });
        }
    }

    // Debug: CSM visualisation
    if (UTILS_UNLIKELY(engine.debug.shadowmap.visualize_cascades &&
                       view.hasShadowing() && view.hasDirectionalLighting())) {
        input = ppm.debugShadowCascades(fg, view.getShadowMapManager(), input, depth);
    }

    // TODO: DoF should be applied here, before TAA -- but if we do this it'll result in a lot of
    //       fireflies due to the instability of the highlights. This can be fixed with a
    //       dedicated TAA pass for the DoF, as explained in
    //       "Life of a Bokeh" by Guillaume Abadie, SIGGRAPH 2018

    // TAA for color pass
    if (taaOptions.enabled) {
        // null unless a visible renderable moved while motion vectors are active
        auto const objectMotionVectors = hasObjectMotionVectorsPass ?
                blackboard.get<FrameGraphTexture>("objectMotionVectors") :
                FrameGraphId<FrameGraphTexture>{};
        input = ppm.taa(fg, input, depth, objectMotionVectors, xvp, vp,
                view.getFrameHistory(), &FrameHistoryEntry::taa,
                taaOptions, colorGradingConfig);
        if (taaOptions.upscaling > 1.0f) {
            scale = 1.0f;
            scaled = false;

            // xvp = vp;
            // xvp.left = xvp.bottom = 0;
            // svp = xvp;

            UTILS_UNUSED_IN_RELEASE auto const& inputDesc = fg.getDescriptor(input);
            svp.width = inputDesc.width;
            svp.height = inputDesc.height;
            // FIXME: this rounds xvp incorrectly

            xvp.left   *= taaOptions.upscaling;
            xvp.bottom *= taaOptions.upscaling;
            xvp.width  *= taaOptions.upscaling;
            xvp.height *= taaOptions.upscaling;
        }
    }

    // --------------------------------------------------------------------------------------------
    // Post Processing...

    UTILS_UNUSED_IN_RELEASE auto const& inputDesc = fg.getDescriptor(input);
    assert_invariant(inputDesc.width == svp.width);
    assert_invariant(inputDesc.height == svp.height);

    const bool hasDebugOverlay =
            (engine.debug.renderer.display_motion_vectors && view.isMotionVectorsActive()) ||
            engine.debug.shadowmap.display_shadow_texture;
    const bool colorGradingHandlesPreTransform = needsPreTransform && hasPostProcess &&
            hasColorGrading && !colorGradingConfig.asSubpass &&
            !hasFXAA && !scaled && !blendModeTranslucent && !hasDebugOverlay &&
            !(isRenderingMultiview && engine.debug.stereo.combine_multiview_images);
    const bool fxaaHandlesPreTransform = needsPreTransform && hasPostProcess &&
            hasFXAA && !scaled && !blendModeTranslucent && !hasDebugOverlay &&
            !(isRenderingMultiview && engine.debug.stereo.combine_multiview_images);
    const bool needsFinalPreTransformBlit = needsPreTransform &&
            !colorGradingHandlesPreTransform && !fxaaHandlesPreTransform;

    bool mightNeedFinalBlit = true;
    if (hasPostProcess) {
        if (dofOptions.enabled) {
            // The bokeh height is always correct regardless of the dynamic resolution scaling.
            // (because the CoC is calculated w.r.t. the height), so we only need to adjust
            // the width.
            float const aspect = (scale.x / scale.y) * dofOptions.cocAspectRatio;
            float2 const bokehScale{
                aspect < 1.0f ? aspect : 1.0f,
                aspect > 1.0f ? 1.0f / aspect : 1.0f
            };
            input = ppm.dof(fg, input, depth, cameraInfo, needsAlphaChannel,
                    bokehScale, dofOptions);
        }

        FrameGraphId<FrameGraphTexture> bloom, flare;
        if (bloomOptions.enabled) {
            // Generate the bloom buffer, which is stored in the blackboard as "bloom". This is
            // consumed by the colorGrading pass and will be culled if colorGrading is disabled.
            auto [bloom_, flare_] = ppm.bloom(fg, input, TextureFormat::R11F_G11F_B10F,
                    bloomOptions, taaOptions, scale);
            bloom = bloom_;
            flare = flare_;
        }

        if (hasColorGrading) {
            if (!colorGradingConfig.asSubpass) {
                input = ppm.colorGrading(fg, input, xvp,
                        bloom, flare,
                        colorGrading, colorGradingConfig,
                        bloomOptions, vignetteOptions,
                        colorGradingHandlesPreTransform ? swapChainPreTransform
                                                        : backend::SurfaceTransform::IDENTITY);
                // the padded buffer is resolved now
                xvp.left = xvp.bottom = 0;
                svp = xvp;
            }
        }

        if (hasFXAA) {
            bool const preserveAlphaChannel =
                    // we're transparent -- alpha channel has user data
                    needsAlphaChannel ||
                    // the color-grading pass outputted the luminance channel, and we have an upscaling pass
                    (hasColorGrading && colorGradingConfig.outputLuminance && scaled);
            input = ppm.fxaa(fg, input, xvp, colorGradingConfig.ldrFormat, preserveAlphaChannel,
                    fxaaHandlesPreTransform ? swapChainPreTransform
                                            : backend::SurfaceTransform::IDENTITY);
            // the padded buffer is resolved now
            xvp.left = xvp.bottom = 0;
            svp = xvp;
        }

        if (scaled) {
            // upscale() below always performs the final blending if needed (View in `TRANSLUCENT`
            // mode), unless a final pre-transform blit will perform both blending and rotation.
            mightNeedFinalBlit = needsFinalPreTransformBlit;
            auto viewport = DEBUG_DYNAMIC_SCALING ? xvp : vp;
            bool const sourceHasLuminance = !needsAlphaChannel &&
                    (hasColorGrading && colorGradingConfig.outputLuminance);
            // When a final pre-transform blit follows, upscale renders into an uncleared
            // intermediate texture; preserve alpha without blending so stale texture contents do
            // not ghost, and let the final blit blend into the swapchain if needed.
            bool const upscaleBlend = needsAlphaChannel && !needsFinalPreTransformBlit;
            input = ppm.upscale(fg, needsAlphaChannel, upscaleBlend, sourceHasLuminance, dsrOptions,
                    input, xvp, {
                .width = viewport.width, .height = viewport.height,
                .format = colorGradingConfig.ldrFormat }, SamplerMagFilter::LINEAR);
            // scaling has been applied, and offset removed
            xvp = viewport;
            xvp.left = xvp.bottom = 0;
            svp = xvp;
        }
    }

    // Debug: combine the array texture for multiview into a single image.
    if (UTILS_UNLIKELY(isRenderingMultiview && engine.debug.stereo.combine_multiview_images)) {
        input = ppm.debugCombineArrayTexture(fg, blendModeTranslucent, input, xvp, {
                        .width = vp.width, .height = vp.height,
                        .format = colorGradingConfig.ldrFormat },
                        SamplerMagFilter::NEAREST, SamplerMinFilter::NEAREST);
    }

    if (UTILS_UNLIKELY((input == postProcessInput && viewRenderTarget == mRenderTargetHandle) &&
            view.isStencilBufferEnabled())) {
        // FIXME: I think this check is incomplete, if we're rendering into a custom rendertarget
        //        we need to check that it (not the swapchain) has a stencil buffer.
        assert_invariant(mSwapChain);
        FILAMENT_CHECK_PRECONDITION(mSwapChain->hasStencilBuffer())
                << "View has stencil buffer enabled, but SwapChain does not have "
                   "SwapChain::CONFIG_HAS_STENCIL_BUFFER flag set.";
    }

    /*
     * Here we're ready to present the output of the framegraph, which is held in `input`.
     * The presentation itself happens by forwarding `input` to the render target, which can
     * either be the SwapChain's or the View's custom render target. This is done below with
     * `forwardResource()`.
     *
     * There are however a few situations where `input` cannot be forwarded in this manner, and
     * an intermediate buffer is needed instead.
     *
     * 1. Blending is needed (blendModeTranslucent)
     * 2. Dimensions don't match, e.g.: because we have guard bands (xvp != svp)
     * 3. MRT is needed (colorGradingConfig.asSubpass)
     * 4. Frame history is needed (hasScreenSpaceRefraction)
     * 5. Refraction is used because how clear flags work (ssReflectionsOptions.enabled)
     * 6. `input` and the render target are not compatible:
     *      - MSAA doesn't match. Note: auto-resolve could work if the SwapChain was configured
     *        this way.
     *
     * One complication is that post-processing passes handle some of these issues automatically:
     * - each post-processing pass will create an intermediate buffer, which takes care of
     *      - MSAA (because of auto-resolve)
     *      - MRT is needed
     *      - Frame history is needed
     *      - Refraction
     * - the upscaling pass takes care of all the above plus blending and dimensions mismatch.
     *
     * TODO: we could make this work with custom render targets because we can access the texture
     *       for those and it could behave just like a regular resource. This would lift
     *       some (but not all) of those limitations. For instance we could use MRTs.
     */

    if (mightNeedFinalBlit) {
        assert_invariant(!scaled || needsFinalPreTransformBlit);
        // Determine if our `input` is in fact the output of the color pass, in which case
        // many of the caveat above apply.
        bool const inputIsColorPass = (input == postProcessInput);
        bool const applyPreTransformHere = needsFinalPreTransformBlit && !hasDebugOverlay;
        bool const blendHere = blendModeTranslucent && !(needsFinalPreTransformBlit && hasDebugOverlay);
        if (blendHere ||
            xvp != svp ||
            applyPreTransformHere ||
            (inputIsColorPass &&
                    (msaaSampleCount > 1 ||
                    colorGradingConfig.asSubpass ||
                    hasScreenSpaceRefraction ||
                    ssReflectionsOptions.enabled))) {
#ifdef FILAMENT_ENABLE_MULTIVIEW
            if (isRenderingMultiview && !engine.debug.stereo.combine_multiview_images) {
                // blit() reads and writes a single layer, so multiview needs a blit that copies
                // every eye's layer. Multiview has no post-processing, so `input` matches `vp`.
                assert_invariant(xvp == svp);
                input = ppm.blitMultiview(fg, blendModeTranslucent, input, {
                                .width = vp.width, .height = vp.height,
                                .depth = engine.getConfig().stereoscopicEyeCount,
                                .type = SamplerType::SAMPLER_2D_ARRAY,
                                .format = colorGradingConfig.ldrFormat },
                        view.getColorPassDescriptorSet());
            } else
#endif
            {
                input = ppm.blit(fg, blendHere, input, xvp, {
                                .width = vp.width, .height = vp.height,
                                .format = colorGradingConfig.ldrFormat },
                        SamplerMagFilter::NEAREST, SamplerMinFilter::NEAREST,
                        applyPreTransformHere ? swapChainPreTransform
                                              : backend::SurfaceTransform::IDENTITY);
            }
        }
    }

    // Debug: motion vectors visualization, see FRenderer::FRenderer()
    if (UTILS_UNLIKELY(engine.debug.renderer.display_motion_vectors &&
                       view.isMotionVectorsActive())) {
        auto const objectMotionVectors = blackboard.get<FrameGraphTexture>("objectMotionVectors");
        input = ppm.debugDisplayMotionVectors(fg, input, depth, objectMotionVectors,
                motionVectorsSvp, motionVectorsXvp, view.getFrameHistory(),
                engine.debug.renderer.display_motion_vectors_object_only,
                engine.debug.renderer.display_motion_vectors_scale);
    }

    if (UTILS_UNLIKELY(engine.debug.shadowmap.display_shadow_texture)) {
        auto shadowmap = blackboard.get<FrameGraphTexture>("shadowmap");
        input = ppm.debugDisplayShadowTexture(fg, input, shadowmap,
                engine.debug.shadowmap.display_shadow_texture_scale,
                engine.debug.shadowmap.display_shadow_texture_layer,
                engine.debug.shadowmap.display_shadow_texture_level,
                engine.debug.shadowmap.display_shadow_texture_channel,
                engine.debug.shadowmap.display_shadow_texture_power);
    }

    if (UTILS_UNLIKELY(needsFinalPreTransformBlit && hasDebugOverlay)) {
        input = ppm.blit(fg, blendModeTranslucent, input, { 0, 0, vp.width, vp.height }, {
                        .width = vp.width, .height = vp.height,
                        .format = colorGradingConfig.ldrFormat },
                SamplerMagFilter::NEAREST, SamplerMinFilter::NEAREST, swapChainPreTransform);
    }

//    auto debug = structure
//    fg.forwardResource(fgViewRenderTarget, debug ? debug : input);

    fg.forwardResource(fgViewRenderTarget, input);
    fg.present(fgViewRenderTarget);

    fg.compile();

    //utils::io::sstream graphviz;
    //fg.export_graphviz(graphviz, view.getName());
    //DLOG(INFO) << graphviz.c_str();

    fg.execute(driver, view.getName());

    // save the current history entry and destroy the oldest entry
    view.commitFrameHistory(engine);
    view.finish(arena);

    recordHighWatermark(commandArena.getListener().getHighWatermark());

    // return the memory used for commandArena to the main arena
    arena.free(arenaBegin, perFrameCommandsSize);
}

} // namespace filament
