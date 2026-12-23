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

#include "metal/MetalDriver.h"

#include "CommandStreamDispatcher.h"
#include "MetalBlitter.h"
#include "MetalBufferPool.h"
#include "MetalContext.h"
#include "MetalDriverFactory.h"
#include "MetalEnums.h"
#include "MetalHandles.h"
#include "MetalState.h"
#include "MetalTimerQuery.h"
#include "MetalUtils.h"

#include <filament/SwapChain.h>

#include <private/backend/CommandStream.h>

#include <backend/platforms/PlatformMetal-ObjC.h>
#include <backend/platforms/PlatformMetal.h>
#include <backend/PresentCallable.h>

#include <private/utils/FeatureFlagManager.h>

#include <utils/CString.h>
#include <utils/ImmutableCString.h>
#include <utils/Invocable.h>
#include <utils/Logger.h>
#include <utils/Mutex.h>
#include <utils/Panic.h>
#include <utils/sstream.h>

#include <CoreVideo/CVMetalTexture.h>
#include <CoreVideo/CVPixelBuffer.h>
#include <Metal/Metal.h>
#include <QuartzCore/QuartzCore.h>
#include <TargetConditionals.h>

#include <algorithm>
#include <memory>

#ifndef FILAMENT_METAL_DEBUG_LOG
#define FILAMENT_METAL_DEBUG_LOG 0
#endif

#if FILAMENT_METAL_DEBUG_LOG == 1
#define DEBUG_LOG(x, ...) printf("[METAL DEBUG] " x, ##__VA_ARGS__)
#else
#define DEBUG_LOG(...)
#endif

namespace filament {
namespace backend {

Driver* MetalDriverFactory::create(PlatformMetal* const platform, const Platform::DriverConfig& driverConfig) {
#if 0
    // this is useful for development, but too verbose even for debug builds
    // For reference on a 64-bits machine in Release mode:
    //    MetalTimerQuery              :  16       few
    //    HwStream                     :  24       few
    //    MetalRenderPrimitive         :  24       many
    //    MetalVertexBuffer            :  32       moderate
    // -- less than or equal 32 bytes
    //    MetalFence                   :  48       few
    //    MetalIndexBuffer             :  56       moderate
    //    MetalBufferObject            :  64       many
    // -- less than or equal 64 bytes
    //    MetalProgram                 : 152       moderate
    //    MetalTexture                 : 152       moderate
    //    MetalSwapChain               : 208       few
    //    MetalRenderTarget            : 272       few
    //    MetalVertexBufferInfo        : 552       moderate
    // -- less than or equal to 552 bytes

    DLOG(INFO) << "MetalSwapChain: " << sizeof(MetalSwapChain);
    DLOG(INFO) << "MetalBufferObject: " << sizeof(MetalBufferObject);
    DLOG(INFO) << "MetalVertexBuffer: " << sizeof(MetalVertexBuffer);
    DLOG(INFO) << "MetalVertexBufferInfo: " << sizeof(MetalVertexBufferInfo);
    DLOG(INFO) << "MetalIndexBuffer: " << sizeof(MetalIndexBuffer);
    DLOG(INFO) << "MetalRenderPrimitive: " << sizeof(MetalRenderPrimitive);
    DLOG(INFO) << "MetalTexture: " << sizeof(MetalTexture);
    DLOG(INFO) << "MetalTimerQuery: " << sizeof(MetalTimerQuery);
    DLOG(INFO) << "HwStream: " << sizeof(HwStream);
    DLOG(INFO) << "MetalRenderTarget: " << sizeof(MetalRenderTarget);
    DLOG(INFO) << "MetalFence: " << sizeof(MetalFence);
    DLOG(INFO) << "MetalProgram: " << sizeof(MetalProgram);
#endif
    return MetalDriver::create(platform, driverConfig);
}

UTILS_NOINLINE
Driver* MetalDriver::create(PlatformMetal* const platform, const Platform::DriverConfig& driverConfig) {
    assert_invariant(platform);
    size_t defaultSize = FILAMENT_METAL_HANDLE_ARENA_SIZE_IN_MB * 1024U * 1024U;
    Platform::DriverConfig validConfig {driverConfig};
    validConfig.handleArenaSize = std::max(driverConfig.handleArenaSize, defaultSize);
    return new MetalDriver(platform, validConfig);
}

Dispatcher MetalDriver::getDispatcher() const noexcept {
    return ConcreteDispatcher<MetalDriver>::make();
}

MetalDriver::MetalDriver(PlatformMetal* platform,
        const Platform::DriverConfig& driverConfig) noexcept
        : DriverBase(driverConfig),
          mPlatform(*platform),
          mContext(new MetalContext),
          mHandleAllocator("Handles", driverConfig.handleArenaSize,
                  (driverConfig.featureFlagManager
                                  ? driverConfig.featureFlagManager->features.backend
                                            .disable_handle_use_after_free_check
                                  : false),
                  (driverConfig.featureFlagManager ? driverConfig.featureFlagManager->features
                                                             .backend.disable_heap_handle_tags
                                                   : false)),
          mAsynchronousMode(driverConfig.asynchronousMode) {
    mContext->driver = this;
    mContext->driverLifetimeTracker = std::make_shared<DriverLifetimeTracker>(this);

    TrackedMetalBuffer::setPlatform(platform);
    ScopedAllocationTimer::setPlatform(platform);

    MetalDevice device;
    device.device = nil;
    mPlatform.createDevice(device);
    mContext->device = device.device;
    FILAMENT_CHECK_POSTCONDITION(mContext->device) << "Could not obtain Metal device.";

    mContext->emptyBuffer = [mContext->device newBufferWithLength:16
                                                          options:MTLResourceStorageModePrivate];

    initializeSupportedGpuFamilies(mContext);

    LOG(INFO) << "Supported GPU families: ";
    if (mContext->highestSupportedGpuFamily.common > 0) {
        LOG(INFO) << "  MTLGPUFamilyCommon" << (int) mContext->highestSupportedGpuFamily.common;
    }
    if (mContext->highestSupportedGpuFamily.apple > 0) {
        LOG(INFO) << "  MTLGPUFamilyApple" << (int) mContext->highestSupportedGpuFamily.apple;
    }
    if (mContext->highestSupportedGpuFamily.mac > 0) {
        LOG(INFO) << "  MTLGPUFamilyMac" << (int) mContext->highestSupportedGpuFamily.mac;
    }
    LOG(INFO) << "Features:";
    LOG(INFO) << "  readWriteTextureSupport: " << (bool) mContext->device.readWriteTextureSupport;

    // In order to support texture swizzling, the GPU needs to support it and the system be running
    // iOS 13+.
    mContext->supportsTextureSwizzling = false;
    if (@available(iOS 13, *)) {
        mContext->supportsTextureSwizzling =
            mContext->highestSupportedGpuFamily.apple >= 1 ||   // all Apple GPUs
            mContext->highestSupportedGpuFamily.mac   >= 2;     // newer macOS GPUs
    }

    mContext->supportsDepthClamp = false;
#if !TARGET_OS_SIMULATOR
    if (@available(macOS 10.11, iOS 11.0, *)) {
        mContext->supportsDepthClamp = true;
    }
#endif

    // In order to support resolve store action on depth attachment, the GPU needs to support it.
    // Note that support for depth resolve implies support for stencil resolve using .sample0 resolve filter.
    // (Other resolve filters are supported starting .apple5 and .mac2 families).
    mContext->supportsAutoDepthResolve =
        mContext->highestSupportedGpuFamily.apple >= 3 ||
        mContext->highestSupportedGpuFamily.mac   >= 2;

    // In order to support memoryless render targets, an Apple GPU is needed.
    // Available starting macOS 11.0, the first version to run on Apple GPUs.
    // On iOS, it's available on all OS versions.
    mContext->supportsMemorylessRenderTargets = mContext->highestSupportedGpuFamily.apple >= 1;

    mContext->maxColorRenderTargets = 4;
    if (mContext->highestSupportedGpuFamily.apple >= 2 ||
        mContext->highestSupportedGpuFamily.mac >= 1) {
        mContext->maxColorRenderTargets = 8;
    }

    // Round requested sample counts down to the nearest device-supported sample count.
    auto& sc = mContext->sampleCountLookup;
    sc[0] = 1;
    for (uint32_t s = 1; s < sc.size(); s++) {
        sc[s] = [mContext->device supportsTextureSampleCount:s] ? s : sc[s - 1];
    }

    mContext->bugs.staticTextureTargetError =
            [mContext->device.name containsString:@"Apple A8X GPU"] ||
            [mContext->device.name containsString:@"Apple A8 GPU"] ||
            [mContext->device.name containsString:@"Apple A7 GPU"];

    MetalCommandQueue commandQueue;
    commandQueue.commandQueue = nil;
    mPlatform.createCommandQueue(device, commandQueue);
    FILAMENT_CHECK_POSTCONDITION(commandQueue.commandQueue)
            << "Could not create Metal command queue.";

    mContext->commandQueue = commandQueue.commandQueue;
    mContext->pipelineStateCache.setDevice(mContext->device);
    mContext->depthStencilStateCache.setDevice(mContext->device);
    mContext->samplerStateCache.setDevice(mContext->device);
    mContext->argumentEncoderCache.setDevice(mContext->device);
    mContext->bufferPool = new MetalBufferPool(*mContext);
    mContext->bumpAllocator =
            new MetalBumpAllocator(mContext->device, driverConfig.metalUploadBufferSizeBytes);
    mContext->blitter = new MetalBlitter(*mContext);

    mContext->timerQueryImpl = new MetalTimerQueryImpl(*mContext);

    CVReturn success = CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, mContext->device,
            nullptr, &mContext->textureCache);
    FILAMENT_CHECK_POSTCONDITION(success == kCVReturnSuccess)
            << "Could not create Metal texture cache.";

    if (@available(iOS 12, *)) {
        dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
        mContext->eventListener = [[MTLSharedEventListener alloc] initWithDispatchQueue:queue];
    }

    const MetalShaderCompiler::Mode compilerMode =
            (driverConfig.featureFlagManager ? driverConfig.featureFlagManager->features.backend
                                                       .disable_parallel_shader_compile
                                             : false)
                    ? MetalShaderCompiler::Mode::SYNCHRONOUS
                    : MetalShaderCompiler::Mode::ASYNCHRONOUS;
    mContext->shaderCompiler = new MetalShaderCompiler(mContext->device, *this, compilerMode);
    mContext->shaderCompiler->init();

    if (driverConfig.asynchronousMode != AsynchronousMode::NONE) {
        mJobQueue = JobQueue::create();

        bool const useThreadWorker =
                (driverConfig.asynchronousMode == AsynchronousMode::THREAD_PREFERRED) &&
                UTILS_HAS_THREADING;

        if (useThreadWorker) {
            ThreadWorker::Config threadWorkerConfig{
                "JobQueueThreadWorker", utils::JobSystem::Priority::NORMAL, []() {}, // onBegin
                []() {},                                                             // onEnd
                // This thread has no autorelease pool of its own, so anything a job autoreleases
                // would live until the thread exits. Resetting the job inside the pool releases
                // its captures there too.
                [](JobQueue::Job& job) {                                             // wrapJob
                    @autoreleasepool {
                        job();
                        job = nullptr;
                    }
                },
            };
            mJobWorker = ThreadWorker::create(mJobQueue, std::move(threadWorkerConfig));
        } else {
            mJobWorker = AmortizationWorker::create(mJobQueue,
                    driverConfig.asynchronousFrameBudget);
        }
    }

#if defined(FILAMENT_METAL_PROFILING)
    mContext->log = os_log_create("com.google.filament", "Metal");
    mContext->signpostId = os_signpost_id_generate(mContext->log);
    assert_invariant(mContext->signpostId != OS_SIGNPOST_ID_NULL);
#endif
}

MetalDriver::~MetalDriver() noexcept {
    // Notify any pending asynchronous MTLSharedEvent listener blocks that the MetalDriver
    // is being destroyed. This avoids executing blocks accessing a dangling driver pointer.
    {
        utils::LockGuard const lock(mContext->driverLifetimeTracker->mutex);
        mContext->driverLifetimeTracker->driver = nullptr;
    }
    TrackedMetalBuffer::setPlatform(nullptr);
    ScopedAllocationTimer::setPlatform(nullptr);
    mContext->device = nil;
    mContext->emptyTexture = nil;
    CFRelease(mContext->textureCache);
    delete mContext->bufferPool;
    delete mContext->bumpAllocator;
    delete mContext->blitter;
    delete mContext->timerQueryImpl;
    delete mContext->shaderCompiler;
    delete mContext;
}

void MetalDriver::tick(int) {
    executeTickOps();
    executeDeferredOps();

    // Notify platform of GPU errors.
    auto& platform = mPlatform;
    if (UTILS_UNLIKELY(!mContext->commandBufferErrors.isEmpty())) {
        mContext->commandBufferErrors.flush([&platform](NSError* error) {
            if (UTILS_VERY_UNLIKELY(!error)) {
                return;
            }
            const utils::CString errorString(error.localizedDescription.UTF8String);
            platform.debugUpdateStat("filament.metal.command_buffer_error", errorString);
        });
    }
}

void MetalDriver::beginFrame(int64_t monotonic_clock_ns,
        int64_t refreshIntervalNs, uint32_t frameId) {
    mContext->currentFrame = frameId;
    DEBUG_LOG("beginFrame(monotonic_clock_ns = %lld, refreshIntervalNs = %lld, frameId = %d)\n",
            monotonic_clock_ns, refreshIntervalNs, frameId);
#if defined(FILAMENT_METAL_PROFILING)
    os_signpost_interval_begin(mContext->log, mContext->signpostId, "Frame encoding", "%{public}d", frameId);
#endif
    if (mPlatform.hasDebugUpdateStatFunc()) {
        mPlatform.debugUpdateStat("filament.metal.alive_buffers", TrackedMetalBuffer::getAliveBuffers());
        mPlatform.debugUpdateStat("filament.metal.alive_buffers.generic",
                TrackedMetalBuffer::getAliveBuffers(TrackedMetalBuffer::Type::GENERIC));
        mPlatform.debugUpdateStat("filament.metal.alive_buffers.ring",
                TrackedMetalBuffer::getAliveBuffers(TrackedMetalBuffer::Type::RING));
        mPlatform.debugUpdateStat("filament.metal.alive_buffers.staging",
                TrackedMetalBuffer::getAliveBuffers(TrackedMetalBuffer::Type::STAGING));
        mPlatform.debugUpdateStat("filament.metal.alive_buffers.descriptor_set",
                TrackedMetalBuffer::getAliveBuffers(TrackedMetalBuffer::Type::DESCRIPTOR_SET));
    }
}

void MetalDriver::setFrameScheduledCallback(Handle<HwSwapChain> sch, CallbackHandler* handler,
        FrameScheduledCallback&& callback, uint64_t flags) {
    // Turn off the CALLBACK_DEFAULT_USE_METAL_COMPLETION_HANDLER flag if a custom handler is provided.
    if (handler) {
        flags &= ~SwapChain::CALLBACK_DEFAULT_USE_METAL_COMPLETION_HANDLER;
    }
    auto* swapChain = handle_cast<MetalSwapChain>(sch);
    swapChain->setFrameScheduledCallback(handler, std::move(callback), flags);
}

void MetalDriver::setFrameCompletedCallback(
        Handle<HwSwapChain> sch, CallbackHandler* handler, utils::Invocable<void(void)>&& callback) {
    auto* swapChain = handle_cast<MetalSwapChain>(sch);
    swapChain->setFrameCompletedCallback(handler, std::move(callback));
}

void MetalDriver::execute(std::function<void(void)> const& fn) {
    @autoreleasepool {
        fn();
    }
}

bool MetalDriver::isPresentationTimeSupported() {
    // Metal presents the drawable at a given time with -presentDrawable:atTime:, which is
    // available on all the platforms we support.
    return true;
}

void MetalDriver::setPresentationTime(int64_t monotonic_clock_ns) {
    assert_invariant(mContext->currentDrawSwapChain);
    mContext->currentDrawSwapChain->setPresentationTime(monotonic_clock_ns);
}

void MetalDriver::endFrame(uint32_t frameId) {
    DEBUG_LOG("endFrame(frameId = %d)\n", frameId);
    // If we haven't committed the command buffer (if the frame was canceled), do it now. There may
    // be commands in it (like fence signaling) that need to execute.
    submitPendingCommands(mContext);

    mContext->bufferPool->gc();

    // If we acquired a drawable for this frame, ensure that we release it here.
    if (mContext->currentDrawSwapChain) {
        mContext->currentDrawSwapChain->releaseDrawable();
    }

    CVMetalTextureCacheFlush(mContext->textureCache, 0);

    assert_invariant(mContext->groupMarkers.empty());

    // If we exceeded memoryless limits, turn it off for the rest of the lifetime of the driver.
    if (mContext->supportsMemorylessRenderTargets && mContext->memorylessLimitsReached) {
        for (MetalTexture* texture : mContext->textures) {
            // Release memoryless MTLTexture-s, which are currently only the MSAA sidecars.
            // Creation of new render targets is going to trigger the re-allocation of sidecars,
            // with private storage mode from now on. Here, at the end of the frame,
            // all render targets that have textures with sidecars are assumed to be destroyed.
            texture->msaaSidecar = nil;
        }
        mContext->supportsMemorylessRenderTargets = false;
    }

#if defined(FILAMENT_METAL_PROFILING)
    os_signpost_interval_end(mContext->log, mContext->signpostId, "Frame encoding");
#endif

    // Queued async jobs run after the frame's own work.
    if (getJobWorker()) {
        getJobWorker()->processFrame();
    }
}

void MetalDriver::skipFrame(SkipFrameFlags const flags) {
    assert_invariant(!(any(flags & SkipFrameFlags::KEEP_CACHES) &&
                       any(flags & SkipFrameFlags::EVICT_CACHES)));

    tick(0);
    submitPendingCommands(mContext);

    if (any(flags & SkipFrameFlags::EVICT_CACHES)) {
        mContext->bufferPool->evictAll();
        CVMetalTextureCacheFlush(mContext->textureCache, 0);
    } else if (none(flags & SkipFrameFlags::KEEP_CACHES)) {
        mContext->bufferPool->gc();
        CVMetalTextureCacheFlush(mContext->textureCache, 0);
    }

    if (none(flags & SkipFrameFlags::DEFER_ASYNC_WORK) && getJobWorker()) {
        getJobWorker()->processFrame();
    }
}

void MetalDriver::updateDescriptorSetBuffer(
        backend::DescriptorSetHandle dsh,
        backend::descriptor_binding_t binding,
        backend::BufferObjectHandle boh,
        uint32_t offset,
        uint32_t size) {
    ASSERT_PRECONDITION(!isInRenderPass(mContext),
            "updateDescriptorSetBuffer must be called outside of a render pass.");
    DEBUG_LOG(
            "updateDescriptorSetBuffer(dsh = %d, binding = %d, boh = %d, offset = %d, size = "
            "%d)\n",
            dsh.getId(), binding, boh.getId(), offset, size);

    auto* descriptorSet = handle_cast<MetalDescriptorSet>(dsh);
    auto* bo = handle_cast<MetalBufferObject>(boh);
    id<MTLBuffer> mtlBuffer = bo->getBuffer()->getGpuBufferForDraw();
    auto const& bindings = descriptorSet->layout->getBindings();
    auto found = std::find_if(bindings.begin(), bindings.end(),
            [binding](const auto& b) { return b.binding == binding; });
    // `binding` originates from the material file (see ChunkDescriptorBindingsInfo), which could
    // be malicious or broken, so this is not a programming error the way an assert would
    // suggest. Silently drop the update instead of dereferencing the end iterator below: the
    // descriptor simply won't be active for this set.
    if (UTILS_VERY_UNLIKELY(found == bindings.end())) {
        return;
    }

    descriptorSet->buffers[binding] = { mtlBuffer, offset, size };
    ShaderStageFlags stageFlags = found->stageFlags;
    if (any(stageFlags & ShaderStageFlags::VERTEX)) {
        descriptorSet->vertexResources.push_back(mtlBuffer);
    }
    if (any(stageFlags & ShaderStageFlags::FRAGMENT)) {
        descriptorSet->fragmentResources.push_back(mtlBuffer);
    }
}

void MetalDriver::updateDescriptorSetTexture(
        backend::DescriptorSetHandle dsh,
        backend::descriptor_binding_t binding,
        backend::TextureHandle th,
        SamplerParams params) {
    ASSERT_PRECONDITION(!isInRenderPass(mContext),
            "updateDescriptorSetTexture must be called outside of a render pass.");
    DEBUG_LOG("updateDescriptorSetTexture(dsh = %d, binding = %d, th = %d, params = {...})\n",
            dsh.getId(), binding, th.getId());

    auto* descriptorSet = handle_cast<MetalDescriptorSet>(dsh);
    auto* texture = handle_cast<MetalTexture>(th);

    auto const& bindings = descriptorSet->layout->getBindings();
    auto found = std::find_if(bindings.begin(), bindings.end(),
            [binding](const auto& b) { return b.binding == binding; });
    // As in updateDescriptorSetBuffer: `binding` originates from the material file and can be
    // malicious or broken, so drop the update instead of dereferencing the end iterator below.
    if (UTILS_VERY_UNLIKELY(found == bindings.end())) {
        return;
    }

    id<MTLTexture> mtlTexture = texture->getMtlTextureForRead();
    if (texture->target == SamplerType::SAMPLER_EXTERNAL) {
        auto externalImage = texture->getExternalImage();
        assert_invariant(externalImage != nil);
        descriptorSet->externalImages.push_back(externalImage);
    }
    assert_invariant(mtlTexture != nil);

    descriptorSet->textures[binding] = MetalDescriptorSet::TextureBinding { mtlTexture, params };

    ShaderStageFlags stageFlags = found->stageFlags;
    if (any(stageFlags & ShaderStageFlags::VERTEX)) {
        descriptorSet->vertexResources.push_back(mtlTexture);
    }
    if (any(stageFlags & ShaderStageFlags::FRAGMENT)) {
        descriptorSet->fragmentResources.push_back(mtlTexture);
    }
}

void MetalDriver::flush(int) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "flush must be called outside of a render pass.";
    submitPendingCommands(mContext);
}

void MetalDriver::finish(int) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "finish must be called outside of a render pass.";

    if (getJobWorker()) {
        getJobWorker()->drain();
    }

    // Wait for all frames to finish by submitting and waiting on a dummy command buffer.
    submitPendingCommands(mContext);

    id<MTLCommandBuffer> oneOffBuffer = getPendingCommandBuffer(mContext);
    submitPendingCommands(mContext);
    [oneOffBuffer waitUntilCompleted];

    executeTickOps();
    executeDeferredOps();
}

void MetalDriver::createVertexBufferInfoR(Handle<HwVertexBufferInfo> vbih, uint8_t bufferCount,
        uint8_t attributeCount, AttributeArray attributes, utils::ImmutableCString&& tag) {
    construct_handle<MetalVertexBufferInfo>(vbih, *mContext,
            bufferCount, attributeCount, attributes);
    mHandleAllocator.associateTagToHandle(vbih.getId(), std::move(tag));
}

void MetalDriver::createVertexBufferR(Handle<HwVertexBuffer> vbh,
        uint32_t vertexCount, Handle<HwVertexBufferInfo> vbih, utils::ImmutableCString&& tag) {
    MetalVertexBufferInfo const* const vbi = handle_cast<const MetalVertexBufferInfo>(vbih);
    construct_handle<MetalVertexBuffer>(vbh, *mContext, vertexCount, vbi->bufferCount, vbih);
    mHandleAllocator.associateTagToHandle(vbh.getId(), std::move(tag));
    // No actual GPU memory is allocated here, so no need to check for allocation success.
}

void MetalDriver::createVertexBufferAsyncR(Handle<HwVertexBuffer> vbh,
        uint32_t vertexCount, Handle<HwVertexBufferInfo> vbih,
        CallbackHandler* handler, AsyncCallback callback,
        void* user, utils::ImmutableCString&& tag) {
    MetalVertexBufferInfo const* const vbi = handle_cast<const MetalVertexBufferInfo>(vbih);
    construct_handle<MetalVertexBuffer>(vbh, *mContext, vertexCount, vbi->bufferCount, vbih, true);
    mHandleAllocator.associateTagToHandle(vbh.getId(), std::move(tag));
    scheduleAsyncCallback(handler, callback, user, AsyncCallStatus::COMPLETED);
}

void MetalDriver::createIndexBufferR(Handle<HwIndexBuffer> ibh, ElementType elementType,
        uint32_t indexCount, BufferUsage usage, utils::ImmutableCString&& tag) {
    auto elementSize = (uint8_t)getElementTypeSize(elementType);
    auto* indexBuffer =
            construct_handle<MetalIndexBuffer>(ibh, *mContext, usage, elementSize, indexCount);
    auto& buffer = indexBuffer->buffer;
    FILAMENT_CHECK_POSTCONDITION(buffer.wasAllocationSuccessful())
            << "Could not allocate Metal index buffer of size " << buffer.getSize()
            << ", tag=" << tag.c_str_safe();
    buffer.setLabel(tag);
    mHandleAllocator.associateTagToHandle(ibh.getId(), std::move(tag));
}

void MetalDriver::createIndexBufferAsyncR(Handle<HwIndexBuffer> ibh, ElementType elementType,
        uint32_t indexCount, BufferUsage usage, CallbackHandler* handler,
        AsyncCallback callback, void* user, utils::ImmutableCString&& tag) {
    auto elementSize = (uint8_t) getElementTypeSize(elementType);
    auto* indexBuffer = construct_handle<MetalIndexBuffer>(ibh, *mContext, usage, elementSize,
            indexCount, true);
    auto& buffer = indexBuffer->buffer;
    FILAMENT_CHECK_POSTCONDITION(buffer.wasAllocationSuccessful())
            << "Could not allocate Metal index buffer of size " << buffer.getSize()
            << ", tag=" << tag.c_str_safe();
    buffer.setLabel(tag);
    mHandleAllocator.associateTagToHandle(ibh.getId(), std::move(tag));
    scheduleAsyncCallback(handler, callback, user, AsyncCallStatus::COMPLETED);
}

void MetalDriver::createBufferObjectR(Handle<HwBufferObject> boh, uint32_t byteCount,
        BufferObjectBinding bindingType, BufferUsage usage, utils::ImmutableCString&& tag) {
    auto* bufferObject =
            construct_handle<MetalBufferObject>(boh, *mContext, bindingType, usage, byteCount);
    FILAMENT_CHECK_POSTCONDITION(bufferObject->getBuffer()->wasAllocationSuccessful())
            << "Could not allocate Metal buffer of size " << byteCount
            << ", tag=" << tag.c_str_safe();
    bufferObject->getBuffer()->setLabel(tag);
    mHandleAllocator.associateTagToHandle(boh.getId(), std::move(tag));
}

void MetalDriver::createBufferObjectAsyncR(Handle<HwBufferObject> boh, uint32_t byteCount,
        BufferObjectBinding bindingType, BufferUsage usage, CallbackHandler* handler,
        AsyncCallback callback, void* user, utils::ImmutableCString&& tag) {
    auto* bufferObject = construct_handle<MetalBufferObject>(boh, *mContext, bindingType, usage,
            byteCount, true);
    FILAMENT_CHECK_POSTCONDITION(bufferObject->getBuffer()->wasAllocationSuccessful())
            << "Could not allocate Metal buffer of size " << byteCount
            << ", tag=" << tag.c_str_safe();
    bufferObject->getBuffer()->setLabel(tag);
    mHandleAllocator.associateTagToHandle(boh.getId(), std::move(tag));
    scheduleAsyncCallback(handler, callback, user, AsyncCallStatus::COMPLETED);
}

// fixme: TextureUsage is a bitfield
inline const char* stringify(TextureUsage usage) {
    switch (usage) {
        case TextureUsage::NONE: return "NONE";
        case TextureUsage::COLOR_ATTACHMENT: return "COLOR_ATTACHMENT";
        case TextureUsage::DEPTH_ATTACHMENT: return "DEPTH_ATTACHMENT";
        case TextureUsage::STENCIL_ATTACHMENT: return "STENCIL_ATTACHMENT";
        case TextureUsage::UPLOADABLE: return "UPLOADABLE";
        case TextureUsage::SAMPLEABLE: return "SAMPLEABLE";
        case TextureUsage::SUBPASS_INPUT: return "SUBPASS_INPUT";
        case TextureUsage::BLIT_SRC: return "BLIT_SRC";
        case TextureUsage::BLIT_DST: return "BLIT_DST";
        case TextureUsage::PROTECTED: return "PROTECTED";
        case TextureUsage::DEFAULT: return "DEFAULT";
        default: return "UNKNOWN";
    }
}

inline const char* stringify(SamplerType samplerType) {
    switch (samplerType) {
        case SamplerType::SAMPLER_2D: return "SAMPLER_2D";
        case SamplerType::SAMPLER_2D_ARRAY: return "SAMPLER_2D_ARRAY";
        case SamplerType::SAMPLER_CUBEMAP: return "SAMPLER_CUBEMAP";
        case SamplerType::SAMPLER_EXTERNAL: return "SAMPLER_EXTERNAL";
        case SamplerType::SAMPLER_3D: return "SAMPLER_3D";
        case SamplerType::SAMPLER_CUBEMAP_ARRAY: return "SAMPLER_CUBEMAP_ARRAY";
    }
    return "UNKNOWN";
}

void MetalDriver::createTextureR(Handle<HwTexture> th, SamplerType target, uint8_t levels,
        TextureFormat format, uint8_t samples, uint32_t width, uint32_t height,
        uint32_t depth, TextureUsage usage, utils::ImmutableCString&& tag) {
    // Clamp sample count to what the device supports.
    auto& sc = mContext->sampleCountLookup;
    samples = sc[std::min(MAX_SAMPLE_COUNT, samples)];

    MetalTexture* texture = construct_handle<MetalTexture>(th, *mContext, target, levels, format,
            samples, width, height, depth, usage);
    mContext->textures.insert(texture);

    texture->setLabel(tag);

    DEBUG_LOG(
            "createTextureR(th = %d, target = %s, levels = %d, format = ?, samples = %d, width = "
            "%d, height = %d, depth = %d, usage = %s)\n",
            th.getId(), stringify(target), levels, samples, width, height, depth, stringify(usage));

    mHandleAllocator.associateTagToHandle(th.getId(), std::move(tag));
}

void MetalDriver::createTextureAsyncR(Handle<HwTexture> th, SamplerType target, uint8_t levels,
        TextureFormat format, uint8_t samples, uint32_t width, uint32_t height, uint32_t depth,
        TextureUsage usage, CallbackHandler* handler, AsyncCallback callback,
        void* user, utils::ImmutableCString&& tag) {
    // Clamp sample count to what the device supports.
    auto& sc = mContext->sampleCountLookup;
    samples = sc[std::min(MAX_SAMPLE_COUNT, samples)];

    MetalTexture* texture = construct_handle<MetalTexture>(th, *mContext, target, levels, format,
            samples, width, height, depth, usage, true);
    mContext->textures.insert(texture);

    texture->setLabel(tag);

    DEBUG_LOG("createTextureAsyncR(th = %d, target = %s, levels = %d, format = ?, samples = %d, "
              "width = "
              "%d, height = %d, depth = %d, usage = %s)\n",
            th.getId(), stringify(target), levels, samples, width, height, depth, stringify(usage));

    mHandleAllocator.associateTagToHandle(th.getId(), std::move(tag));
    scheduleAsyncCallback(handler, callback, user, AsyncCallStatus::COMPLETED);
}

void MetalDriver::createTextureViewR(Handle<HwTexture> th, Handle<HwTexture> srch,
        uint8_t baseLevel, uint8_t levelCount, utils::ImmutableCString&& tag) {
    MetalTexture const* src = handle_cast<MetalTexture>(srch);
    MetalTexture* texture =
            construct_handle<MetalTexture>(th, *mContext, src, baseLevel, levelCount);
    mContext->textures.insert(texture);
    texture->setLabel(tag);
    DEBUG_LOG("createTextureViewR(th = %d, srch = %d, baseLevel = %d, levelCount = %d)\n",
            th.getId(), srch.getId(), baseLevel, levelCount);
    mHandleAllocator.associateTagToHandle(th.getId(), std::move(tag));
}

void MetalDriver::createTextureViewSwizzleR(Handle<HwTexture> th, Handle<HwTexture> srch,
        backend::TextureSwizzle r, backend::TextureSwizzle g, backend::TextureSwizzle b,
        backend::TextureSwizzle a, utils::ImmutableCString&& tag) {
    MetalTexture const* src = handle_cast<MetalTexture>(srch);
    MetalTexture* texture = construct_handle<MetalTexture>(th, *mContext, src, r, g, b, a);
    mContext->textures.insert(texture);
    texture->setLabel(tag);
    DEBUG_LOG("createTextureViewSwizzleR(th = %d, srch = %d, r = %d, g = %d, b = %d, a = %d)\n",
            th.getId(), srch.getId(), r, g, b, a);
    mHandleAllocator.associateTagToHandle(th.getId(), std::move(tag));
}

void MetalDriver::createTextureViewSwizzleAsyncR(Handle<HwTexture> th, Handle<HwTexture> srch,
        backend::TextureSwizzle r, backend::TextureSwizzle g, backend::TextureSwizzle b,
        backend::TextureSwizzle a, CallbackHandler* handler,
        AsyncCallback const callback, void* user, utils::ImmutableCString&& tag) {
    MetalTexture const* src = handle_cast<MetalTexture>(srch);
    MetalTexture* texture = construct_handle<MetalTexture>(th, *mContext, src, r, g, b, a, true);
    mContext->textures.insert(texture);
    texture->setLabel(tag);
    DEBUG_LOG(
            "createTextureViewSwizzleAsyncR(th = %d, srch = %d, r = %d, g = %d, b = %d, a = %d)\n",
            th.getId(), srch.getId(), r, g, b, a);
    scheduleAsyncCallback(handler, callback, user, AsyncCallStatus::COMPLETED);
    mHandleAllocator.associateTagToHandle(th.getId(), std::move(tag));
}

void MetalDriver::createTextureExternalImage2R(Handle<HwTexture> th,
        backend::SamplerType target,
        backend::TextureFormat format,
        uint32_t width, uint32_t height, backend::TextureUsage usage,
        Platform::ExternalImageHandleRef image, utils::ImmutableCString&& tag) {
    CVPixelBufferRef const pixelBuffer = (CVPixelBufferRef) mPlatform.getExternalImage(image);
    MetalTexture* texture = construct_handle<MetalTexture>(th, *mContext, format, width, height,
            usage, pixelBuffer);
    mContext->textures.insert(texture);
    texture->setLabel(tag);
    // This release matches the retain call in setupExternalImage2. The MetalTexture will have
    // retained the buffer by now.
    CVPixelBufferRelease(pixelBuffer);
    mHandleAllocator.associateTagToHandle(th.getId(), std::move(tag));
}

void MetalDriver::createTextureExternalImageR(Handle<HwTexture> th, backend::SamplerType target,
        backend::TextureFormat format, uint32_t width, uint32_t height, backend::TextureUsage usage,
        void* image, utils::ImmutableCString&& tag) {
    MetalTexture* texture = construct_handle<MetalTexture>(th, *mContext, format, width, height,
            usage, (CVPixelBufferRef) image);
    mContext->textures.insert(texture);
    texture->setLabel(tag);
    // This release matches the retain call in setupExternalImage. The MetalTexture will have
    // retained the buffer by now.
    CVPixelBufferRelease((CVPixelBufferRef)image);
    mHandleAllocator.associateTagToHandle(th.getId(), std::move(tag));
}

void MetalDriver::createTextureExternalImagePlaneR(Handle<HwTexture> th,
        backend::TextureFormat format, uint32_t width, uint32_t height, backend::TextureUsage usage,
        void* image, uint32_t plane, utils::ImmutableCString&& tag) {
    MetalTexture* texture = construct_handle<MetalTexture>(th, *mContext, format, width, height,
            usage, (CVPixelBufferRef) image, plane);
    mContext->textures.insert(texture);
    texture->setLabel(tag);
    // This release matches the retain call in setupExternalImage. The MetalTexture will have
    // retained the buffer by now.
    CVPixelBufferRelease((CVPixelBufferRef)image);
    mHandleAllocator.associateTagToHandle(th.getId(), std::move(tag));
}

void MetalDriver::importTextureR(Handle<HwTexture> th, intptr_t i,
        SamplerType target, uint8_t levels,
        TextureFormat format, uint8_t samples, uint32_t width, uint32_t height,
        uint32_t depth, TextureUsage usage, utils::ImmutableCString&& tag) {
    id<MTLTexture> metalTexture = (id<MTLTexture>) CFBridgingRelease((void*) i);
    FILAMENT_CHECK_PRECONDITION(metalTexture.width == width)
            << "Imported id<MTLTexture> width (" << metalTexture.width
            << ") != Filament texture width (" << width << ")";
    FILAMENT_CHECK_PRECONDITION(metalTexture.height == height)
            << "Imported id<MTLTexture> height (" << metalTexture.height
            << ") != Filament texture height (" << height << ")";
    FILAMENT_CHECK_PRECONDITION(metalTexture.mipmapLevelCount == levels)
            << "Imported id<MTLTexture> levels (" << metalTexture.mipmapLevelCount
            << ") != Filament texture levels (" << levels << ")";
    MTLTextureType filamentMetalType = getMetalType(target);
    FILAMENT_CHECK_PRECONDITION(metalTexture.textureType == filamentMetalType)
            << "Imported id<MTLTexture> type (" << metalTexture.textureType
            << ") != Filament texture type (" << filamentMetalType << ")";
    MetalTexture* texture = construct_handle<MetalTexture>(th, *mContext, target, levels, format,
            samples, width, height, depth, usage, metalTexture);
    mContext->textures.insert(texture);
    texture->setLabel(tag);
    mHandleAllocator.associateTagToHandle(th.getId(), std::move(tag));
}

void MetalDriver::importTextureAsyncR(Handle<HwTexture> th, intptr_t i, SamplerType target,
        uint8_t levels, TextureFormat format, uint8_t samples, uint32_t width, uint32_t height,
        uint32_t depth, TextureUsage usage, CallbackHandler* handler,
        AsyncCallback callback, void* user, utils::ImmutableCString&& tag) {
    importTextureR(th, i, target, levels, format, samples, width, height, depth, usage,
            std::move(tag));
    scheduleAsyncCallback(handler, callback, user, AsyncCallStatus::COMPLETED);
}

void MetalDriver::createRenderPrimitiveR(Handle<HwRenderPrimitive> rph,
        Handle<HwVertexBuffer> vbh, Handle<HwIndexBuffer> ibh,
        PrimitiveType pt, utils::ImmutableCString&& tag) {
    construct_handle<MetalRenderPrimitive>(rph);
    MetalDriver::setRenderPrimitiveBuffer(rph, pt, vbh, ibh);
    mHandleAllocator.associateTagToHandle(rph.getId(), std::move(tag));
}

void MetalDriver::createProgramR(Handle<HwProgram> rph, Program&& program, utils::ImmutableCString&& tag) {
#if FILAMENT_METAL_DEBUG_LOG
    auto handleId = rph.getId();
    DEBUG_LOG("createProgramR(rph = %d, program = ", handleId);
    DLOG(INFO) << program;
#endif
    construct_handle<MetalProgram>(rph, *mContext, std::move(program));
    mHandleAllocator.associateTagToHandle(rph.getId(), std::move(tag));
}

void MetalDriver::createDefaultRenderTargetR(Handle<HwRenderTarget> rth, utils::ImmutableCString&& tag) {
    construct_handle<MetalRenderTarget>(rth, mContext);
    mHandleAllocator.associateTagToHandle(rth.getId(), std::move(tag));
}

void MetalDriver::createRenderTargetR(Handle<HwRenderTarget> rth,
        TargetBufferFlags targetBufferFlags, uint32_t width, uint32_t height,
        uint8_t samples, uint8_t layerCount, MRT color,
        TargetBufferInfo depth, TargetBufferInfo stencil, utils::ImmutableCString&& tag) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "createRenderTarget must be called outside of a render pass.";
    // Clamp sample count to what the device supports.
    auto& sc = mContext->sampleCountLookup;
    samples = sc[std::min(MAX_SAMPLE_COUNT, samples)];

    using AttachmentInfo = MetalRenderTarget::AttachmentInfo;

    AttachmentInfo colorAttachments[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT] = { {} };
    for (size_t i = 0; i < MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT; i++) {
        if (none(targetBufferFlags & getTargetBufferFlagsAt(i))) {
            continue;
        }
        const auto& buffer = color[i];
        FILAMENT_CHECK_PRECONDITION(buffer.handle)
                << "The COLOR" << i << " flag was specified, but invalid color handle provided.";
        auto colorTexture = handle_cast<MetalTexture>(buffer.handle);
        FILAMENT_CHECK_PRECONDITION(colorTexture->getMtlTextureForWrite())
                << "Color texture passed to render target has no texture allocation";
        colorAttachments[i] = { colorTexture, color[i].level, color[i].layer };
    }

    AttachmentInfo depthAttachment = {};
    if (any(targetBufferFlags & TargetBufferFlags::DEPTH)) {
        FILAMENT_CHECK_PRECONDITION(depth.handle)
                << "The DEPTH flag was specified, but invalid depth handle provided.";
        auto depthTexture = handle_cast<MetalTexture>(depth.handle);
        FILAMENT_CHECK_PRECONDITION(depthTexture->getMtlTextureForWrite())
                << "Depth texture passed to render target has no texture allocation.";
        depthAttachment = { depthTexture, depth.level, depth.layer };
    }

    AttachmentInfo stencilAttachment = {};
    if (any(targetBufferFlags & TargetBufferFlags::STENCIL)) {
        FILAMENT_CHECK_PRECONDITION(stencil.handle)
                << "The STENCIL flag was specified, but invalid stencil handle provided.";
        auto stencilTexture = handle_cast<MetalTexture>(stencil.handle);
        FILAMENT_CHECK_PRECONDITION(stencilTexture->getMtlTextureForWrite())
                << "Stencil texture passed to render target has no texture allocation.";
        stencilAttachment = { stencilTexture, stencil.level, stencil.layer };
    }

    construct_handle<MetalRenderTarget>(rth, mContext, width, height, samples,
            colorAttachments, depthAttachment, stencilAttachment);

    mHandleAllocator.associateTagToHandle(rth.getId(), std::move(tag));
}

void MetalDriver::createFenceR(Handle<HwFence> fh, utils::ImmutableCString&& tag) {
    auto* fence = handle_cast<MetalFence>(fh);
    fence->encode();
    mHandleAllocator.associateTagToHandle(fh.getId(), std::move(tag));
}

void MetalDriver::createSwapChainR(Handle<HwSwapChain> sch, void* nativeWindow, uint64_t flags,
        utils::ImmutableCString&& tag) {
    if (UTILS_UNLIKELY(flags & SWAP_CHAIN_CONFIG_APPLE_CVPIXELBUFFER)) {
        CVPixelBufferRef pixelBuffer = (CVPixelBufferRef) nativeWindow;
        construct_handle<MetalSwapChain>(sch, *mContext, mPlatform, pixelBuffer, flags);
        // This release matches the retain call in setupExternalImage. The MetalSwapchain will have
        // retained the buffer by now.
        CVPixelBufferRelease((CVPixelBufferRef)pixelBuffer);
    } else {
        auto* metalLayer = (__bridge CAMetalLayer*) nativeWindow;
        construct_handle<MetalSwapChain>(sch, *mContext, mPlatform, metalLayer, flags);
    }
    mHandleAllocator.associateTagToHandle(sch.getId(), std::move(tag));
}

void MetalDriver::createSwapChainHeadlessR(Handle<HwSwapChain> sch,
        uint32_t width, uint32_t height, uint64_t flags, utils::ImmutableCString&& tag) {
    construct_handle<MetalSwapChain>(sch, *mContext, mPlatform, width, height, flags);
    mHandleAllocator.associateTagToHandle(sch.getId(), std::move(tag));
}

void MetalDriver::createSyncR(Handle<HwSync> sh, utils::ImmutableCString&& tag) {
    // TODO: Ensure sync is active, and then invoke and clear all pending
    // callbacks.
    mHandleAllocator.associateTagToHandle(sh.getId(), std::move(tag));
}

void MetalDriver::createTimerQueryR(Handle<HwTimerQuery> tqh, utils::ImmutableCString&& tag) {
    // nothing to do, timer query was constructed in createTimerQueryS
    mHandleAllocator.associateTagToHandle(tqh.getId(), std::move(tag));
}

UTILS_UNUSED
static utils::CString toString(ShaderStageFlags flags) {
    utils::CString result;
    if (any(flags & ShaderStageFlags::VERTEX)) {
        result.append("VERTEX");
    }
    if (any(flags & ShaderStageFlags::FRAGMENT)) {
        if (!result.empty()) {
            result.append(" | ");
        }
        result.append("FRAGMENT");
    }
    if (any(flags & ShaderStageFlags::COMPUTE)) {
        if (!result.empty()) {
            result.append(" | ");
        }
        result.append("COMPUTE");
    }
    if (result.empty()) {
        return "NONE";
    }
    return result;
}

const char* toString(DescriptorFlags flags) {
    if (flags == DescriptorFlags::DYNAMIC_OFFSET) {
        return "DYNAMIC_OFFSET";
    }
    return "NONE";
}

const char* toString(DescriptorType type) {
#define DESCRIPTOR_TYPE_CASE(TYPE)                                                                 \
    case DescriptorType::TYPE: {                                                                   \
        return #TYPE;                                                                              \
    }
    switch (type) {
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_FLOAT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_INT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_UINT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_DEPTH)
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_ARRAY_FLOAT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_ARRAY_INT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_ARRAY_UINT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_ARRAY_DEPTH)
        DESCRIPTOR_TYPE_CASE(SAMPLER_CUBE_FLOAT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_CUBE_INT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_CUBE_UINT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_CUBE_DEPTH)
        DESCRIPTOR_TYPE_CASE(SAMPLER_CUBE_ARRAY_FLOAT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_CUBE_ARRAY_INT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_CUBE_ARRAY_UINT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_CUBE_ARRAY_DEPTH)
        DESCRIPTOR_TYPE_CASE(SAMPLER_3D_FLOAT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_3D_INT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_3D_UINT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_MS_FLOAT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_MS_INT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_MS_UINT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_MS_ARRAY_FLOAT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_MS_ARRAY_INT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_2D_MS_ARRAY_UINT)
        DESCRIPTOR_TYPE_CASE(SAMPLER_EXTERNAL)
        DESCRIPTOR_TYPE_CASE(UNIFORM_BUFFER)
        DESCRIPTOR_TYPE_CASE(SHADER_STORAGE_BUFFER)
        DESCRIPTOR_TYPE_CASE(INPUT_ATTACHMENT)
    }
#undef DESCRIPTOR_TYPE_CASE
    return "UNKNOWN";
}

void MetalDriver::createDescriptorSetLayoutR(
        Handle<HwDescriptorSetLayout> dslh, DescriptorSetLayout&& info, utils::ImmutableCString&& tag) {
#if FILAMENT_METAL_DEBUG_LOG == 1
    const char* labelStr = "";
    std::visit([&labelStr](auto&& arg) {
        using T = std::decay_t<decltype(arg)>;
        if constexpr (std::is_same_v<T, utils::ImmutableCString> || std::is_same_v<T, utils::StaticString>) {
            labelStr = arg.c_str();
        }
    }, info.label);
    std::sort(info.descriptors.begin(), info.descriptors.end(),
            [](const auto& a, const auto& b) { return a.binding < b.binding; });
    DEBUG_LOG("createDescriptorSetLayoutR(dslh = %d, info = { label = %s,\n", dslh.getId(),
            labelStr);
    for (size_t i = 0; i < info.descriptors.size(); i++) {
        DEBUG_LOG("    {binding = %d, type = %s, count = %d, stage = %s, flags = %s},\n",
                info.descriptors[i].binding, toString(info.descriptors[i].type),
                info.descriptors[i].count, toString(info.descriptors[i].stageFlags).c_str_safe(),
                toString(info.descriptors[i].flags));
    }
    DEBUG_LOG("})\n");
#endif
    construct_handle<MetalDescriptorSetLayout>(dslh, std::move(info));
    mHandleAllocator.associateTagToHandle(dslh.getId(), std::move(tag));
}

void MetalDriver::createDescriptorSetR(
        Handle<HwDescriptorSet> dsh, Handle<HwDescriptorSetLayout> dslh, utils::ImmutableCString&& tag) {
    DEBUG_LOG("createDescriptorSetR(dsh = %d, dslh = %d)\n", dsh.getId(), dslh.getId());
    MetalDescriptorSetLayout* layout = handle_cast<MetalDescriptorSetLayout>(dslh);
    MetalDescriptorSet* ds = construct_handle<MetalDescriptorSet>(dsh, layout);
    ds->setLabel(tag);
    mHandleAllocator.associateTagToHandle(dsh.getId(), std::move(tag));
}

Handle<HwVertexBufferInfo> MetalDriver::createVertexBufferInfoS() noexcept {
    return alloc_handle<MetalVertexBufferInfo>();
}

Handle<HwVertexBuffer> MetalDriver::createVertexBufferS() noexcept {
    return alloc_handle<MetalVertexBuffer>();
}

Handle<HwVertexBuffer> MetalDriver::createVertexBufferAsyncS() noexcept {
    return alloc_handle<MetalVertexBuffer>();
}

Handle<HwIndexBuffer> MetalDriver::createIndexBufferS() noexcept {
    return alloc_handle<MetalIndexBuffer>();
}

Handle<HwIndexBuffer> MetalDriver::createIndexBufferAsyncS() noexcept {
    return alloc_handle<MetalIndexBuffer>();
}

Handle<HwBufferObject> MetalDriver::createBufferObjectS() noexcept {
    return alloc_handle<MetalBufferObject>();
}

Handle<HwBufferObject> MetalDriver::createBufferObjectAsyncS() noexcept {
    return alloc_handle<MetalBufferObject>();
}

Handle<HwTexture> MetalDriver::createTextureS() noexcept {
    return alloc_handle<MetalTexture>();
}

Handle<HwTexture> MetalDriver::createTextureAsyncS() noexcept {
    return alloc_handle<MetalTexture>();
}

Handle<HwTexture> MetalDriver::createTextureViewS() noexcept {
    return alloc_handle<MetalTexture>();
}

Handle<HwTexture> MetalDriver::createTextureViewSwizzleS() noexcept {
    return alloc_handle<MetalTexture>();
}

Handle<HwTexture> MetalDriver::createTextureViewSwizzleAsyncS() noexcept {
    return alloc_handle<MetalTexture>();
}

Handle<HwTexture> MetalDriver::createTextureExternalImage2S() noexcept {
    return alloc_handle<MetalTexture>();
}

Handle<HwTexture> MetalDriver::createTextureExternalImageS() noexcept {
    return alloc_handle<MetalTexture>();
}

Handle<HwTexture> MetalDriver::createTextureExternalImagePlaneS() noexcept {
    return alloc_handle<MetalTexture>();
}

Handle<HwTexture> MetalDriver::importTextureS() noexcept {
    return alloc_handle<MetalTexture>();
}

Handle<HwTexture> MetalDriver::importTextureAsyncS() noexcept {
    return alloc_handle<MetalTexture>();
}

AsyncCallId MetalDriver::update3DImageAsyncS() noexcept {
    assert_invariant(getJobQueue());
    return getJobQueue()->issueJobId();
}

AsyncCallId MetalDriver::setVertexBufferObjectAsyncS() noexcept {
    assert_invariant(getJobQueue());
    return getJobQueue()->issueJobId();
}

AsyncCallId MetalDriver::updateBufferObjectAsyncS() noexcept {
    assert_invariant(getJobQueue());
    return getJobQueue()->issueJobId();
}

AsyncCallId MetalDriver::updateIndexBufferAsyncS() noexcept {
    assert_invariant(getJobQueue());
    return getJobQueue()->issueJobId();
}

Handle<HwRenderPrimitive> MetalDriver::createRenderPrimitiveS() noexcept {
    return alloc_handle<MetalRenderPrimitive>();
}

Handle<HwProgram> MetalDriver::createProgramS() noexcept {
    return alloc_handle<MetalProgram>();
}

Handle<HwRenderTarget> MetalDriver::createDefaultRenderTargetS() noexcept {
    return alloc_handle<MetalRenderTarget>();
}

Handle<HwRenderTarget> MetalDriver::createRenderTargetS() noexcept {
    return alloc_handle<MetalRenderTarget>();
}

Handle<HwFence> MetalDriver::createFenceS() noexcept {
    // The handle must be constructed here, as a synchronous call to wait might happen before
    // createFenceR is executed.
    return alloc_and_construct_handle<MetalFence, HwFence>(*mContext);
}

Handle<HwSwapChain> MetalDriver::createSwapChainS() noexcept {
    return alloc_handle<MetalSwapChain>();
}

Handle<HwSwapChain> MetalDriver::createSwapChainHeadlessS() noexcept {
    return alloc_handle<MetalSwapChain>();
}

Handle<HwSync> MetalDriver::createSyncS() noexcept {
    return alloc_handle<MetalSync>();
}

Handle<HwTimerQuery> MetalDriver::createTimerQueryS() noexcept {
    // The handle must be constructed here, as a synchronous call to getTimerQueryValue might happen
    // before createTimerQueryR is executed.
    return alloc_and_construct_handle<MetalTimerQuery, HwTimerQuery>();
}

Handle<HwDescriptorSetLayout> MetalDriver::createDescriptorSetLayoutS() noexcept {
    return alloc_handle<MetalDescriptorSetLayout>();
}

Handle<HwDescriptorSet> MetalDriver::createDescriptorSetS() noexcept {
    return alloc_handle<MetalDescriptorSet>();
}

AsyncCallId MetalDriver::queueCommandAsyncS() noexcept {
    assert_invariant(getJobQueue());
    return getJobQueue()->issueJobId();
}

void MetalDriver::destroyVertexBufferInfo(Handle<HwVertexBufferInfo> vbih) {
    if (vbih) {
        destruct_handle<MetalVertexBufferInfo>(vbih);
    }
}

void MetalDriver::destroyVertexBuffer(Handle<HwVertexBuffer> vbh) {
    if (UTILS_UNLIKELY(!vbh)) {
        return;
    }
    auto* vb = handle_cast<MetalVertexBuffer>(vbh);
    if (vb->asynchronous) {
        getJobQueue()->push([this, vbh]() mutable { destruct_handle<MetalVertexBuffer>(vbh); });
    } else {
        destruct_handle<MetalVertexBuffer>(vbh);
    }
}

void MetalDriver::destroyIndexBuffer(Handle<HwIndexBuffer> ibh) {
    if (UTILS_UNLIKELY(!ibh)) {
        return;
    }
    auto* ib = handle_cast<MetalIndexBuffer>(ibh);
    if (ib->asynchronous) {
        getJobQueue()->push([this, ibh]() mutable { destruct_handle<MetalIndexBuffer>(ibh); });
    } else {
        destruct_handle<MetalIndexBuffer>(ibh);
    }
}

void MetalDriver::destroyBufferObject(Handle<HwBufferObject> boh) {
    if (UTILS_UNLIKELY(!boh)) {
        return;
    }
    auto* bo = handle_cast<MetalBufferObject>(boh);
    if (bo->asynchronous) {
        getJobQueue()->push([this, boh]() mutable { destruct_handle<MetalBufferObject>(boh); });
    } else {
        destruct_handle<MetalBufferObject>(boh);
    }
}

void MetalDriver::destroyRenderPrimitive(Handle<HwRenderPrimitive> rph) {
    if (rph) {
        destruct_handle<MetalRenderPrimitive>(rph);
    }
}

void MetalDriver::destroyProgram(Handle<HwProgram> ph) {
    if (UTILS_UNLIKELY(!ph)) {
        return;
    }
    // Remove any cached pipeline states that refer to these programs.
    auto* metalProgram = handle_cast<MetalProgram>(ph);
    const auto& functions = metalProgram->getFunctionsIfPresent();
    if (UTILS_LIKELY(functions.isRaster())) { // only raster pipelines are cached
        const auto& raster = functions.getRasterFunctions();
        mContext->pipelineStateCache.removeIf([&](const MetalPipelineState& state) {
            const auto& [fragment, vertex] = raster;
            return state.fragmentFunction == fragment || state.vertexFunction == vertex;
        });
    }
    destruct_handle<MetalProgram>(ph);
}

void MetalDriver::destroyTexture(Handle<HwTexture> th) {
    DEBUG_LOG("destroyTexture(th = %d)\n", th.getId());
    if (!th) {
        return;
    }

    auto* metalTexture = handle_cast<MetalTexture>(th);
    mContext->textures.erase(metalTexture);

    if (metalTexture->asynchronous) {
        getJobQueue()->push([this, th]() mutable { destruct_handle<MetalTexture>(th); });
    } else {
        destruct_handle<MetalTexture>(th);
    }
}

void MetalDriver::destroyRenderTarget(Handle<HwRenderTarget> rth) {
    if (rth) {
        destruct_handle<MetalRenderTarget>(rth);
    }
}

void MetalDriver::destroySwapChain(Handle<HwSwapChain> sch) {
    if (UTILS_UNLIKELY(!sch)) {
        return;
    }
    auto* swapChain = handle_cast<MetalSwapChain>(sch);
    if (mContext->currentDrawSwapChain == swapChain) {
        mContext->currentDrawSwapChain = nullptr;
    }
    if (mContext->currentReadSwapChain == swapChain) {
        mContext->currentReadSwapChain = nullptr;
    }
    // If the SwapChain is a pixel buffer, we need to wait for the current command buffer to
    // complete before destroying it. This is because pixel buffer SwapChains hold a
    // MetalExternalImage that could still being rendered into.
    if (UTILS_UNLIKELY(swapChain->isPixelBuffer())) {
        executeAfterCurrentCommandBufferCompletes(
                [this, sch]() mutable { destruct_handle<MetalSwapChain>(sch); });
    } else {
        destruct_handle<MetalSwapChain>(sch);
    }
}

void MetalDriver::setFrameRate(Handle<HwSwapChain>, float const,
        Platform::FrameRateCompatibility const,
        Platform::ChangeFrameRateStrategy const) {
}

void MetalDriver::destroyStream(Handle<HwStream> sh) {
    // no-op
}

void MetalDriver::destroyTimerQuery(Handle<HwTimerQuery> tqh) {
    if (tqh) {
        destruct_handle<MetalTimerQuery>(tqh);
    }
}

void MetalDriver::destroyDescriptorSetLayout(Handle<HwDescriptorSetLayout> dslh) {
    DEBUG_LOG("destroyDescriptorSetLayout(dslh = %d)\n", dslh.getId());
    if (dslh) {
        destruct_handle<MetalDescriptorSetLayout>(dslh);
    }
}

void MetalDriver::destroyDescriptorSet(Handle<HwDescriptorSet> dsh) {
    DEBUG_LOG("destroyDescriptorSet(dsh = %d)\n", dsh.getId());
    if (!dsh) {
        return;
    }

    // Unbind this descriptor set.
    auto* descriptorSet = handle_cast<MetalDescriptorSet>(dsh);
    for (size_t i = 0; i < MAX_DESCRIPTOR_SET_COUNT; i++) {
        if (UTILS_UNLIKELY(mContext->currentDescriptorSets[i] == descriptorSet)) {
            mContext->currentDescriptorSets[i] = nullptr;
        }
    }

    executeAfterCurrentCommandBufferCompletes(
            [this, dsh]() mutable { destruct_handle<MetalDescriptorSet>(dsh); });
}

void MetalDriver::terminate() {
    // finish() will flush the pending command buffer and will ensure all GPU work has finished.
    // This must be done before calling bufferPool->reset() to ensure no buffers are in flight.
    finish();

    mContext->bufferPool->reset();
    mContext->commandQueue = nil;

    MetalExternalImage::shutdown(*mContext);
    mContext->blitter->shutdown();
    mContext->shaderCompiler->terminate();

    // Flush all pending asynchronous tasks. Some tasks may end up posting follow-up operations to
    // the `ServiceThread` (e.g., via CountdownCallbackHandler or any user-provided handlers). So we
    // early stop the ServiceThread to ensure these are processed as well. Tasks posted to the main
    // thread (due to no user handler) during this process are handled later by `Driver::purge`
    // within `FEngine::shutdown`.
    if (getJobWorker()) {
        getJobWorker()->terminate();
    }
    if constexpr (UTILS_HAS_THREADING) {
        // Flush any callbacks the drained jobs posted via scheduleCallback().
        stopServiceThread();
    }
}

ShaderModel MetalDriver::getShaderModel() const noexcept {
#if defined(FILAMENT_IOS)
    return ShaderModel::MOBILE;
#else
    return ShaderModel::DESKTOP;
#endif
}

utils::FixedCapacityVector<ShaderLanguage> MetalDriver::getShaderLanguages(
        ShaderLanguage preferredLanguage) const noexcept {
    if (preferredLanguage == backend::ShaderLanguage::MSL) {
        return { backend::ShaderLanguage::MSL, backend::ShaderLanguage::METAL_LIBRARY };
    }
    return { backend::ShaderLanguage::METAL_LIBRARY, backend::ShaderLanguage::MSL };
}

Handle<HwStream> MetalDriver::createStreamNative(void* stream, utils::ImmutableCString tag) {
    return {};
}

Handle<HwStream> MetalDriver::createStreamAcquired(utils::ImmutableCString tag) {
    return {};
}

void MetalDriver::setAcquiredImage(Handle<HwStream> sh, void* image, const math::mat3f& transform,
        CallbackHandler* handler, StreamCallback cb, void* userData) {
}

void MetalDriver::setStreamDimensions(Handle<HwStream> stream, uint32_t width,
        uint32_t height) {

}

int64_t MetalDriver::getStreamTimestamp(Handle<HwStream> stream) {
    return 0;
}

void MetalDriver::updateStreams(DriverApi* driver) {

}

void MetalDriver::destroyFence(Handle<HwFence> fh) {
    if (fh) {
        // note: it's invalid to call this during a fenceWait(fh) on another thread. For this
        // reason there is no point signaling the waiters. There should be no waiters.
        destruct_handle<MetalFence>(fh);
    }
}

void MetalDriver::fenceCancel(FenceHandle const fh) {
    // Even though this is a synchronous call, the fence handle must be (and stay) valid
    assert_invariant(fh);
    auto* fence = handle_cast<MetalFence>(fh);
    fence->cancel();
}

FenceStatus MetalDriver::getFenceStatus(Handle<HwFence> fh) {
    return fenceWait(fh, 0);
}

FenceStatus MetalDriver::fenceWait(FenceHandle fh, uint64_t const timeout) {
    // Even though this is a synchronous call, the fence handle must be (and stay) valid
    assert_invariant(fh);
    auto* fence = handle_cast<MetalFence>(fh);
    return fence->wait(timeout);
}

void MetalDriver::destroySync(Handle<HwSync> sh) {
    if (sh) {
        destruct_handle<MetalSync>(sh);
    }
}

void MetalDriver::getPlatformSync(Handle<HwSync> sh, CallbackHandler* handler,
        Platform::SyncCallback cb, void* userData) {
    // TODO: If the sync has been inserted into the command stream, execute
    // the callback. Otherwise, enqueue it.
}


bool MetalDriver::isTextureFormatSupported(TextureFormat format) {
    return MetalTexture::decidePixelFormat(mContext, format) != MTLPixelFormatInvalid;
}

bool MetalDriver::isTextureSwizzleSupported() {
    return mContext->supportsTextureSwizzling;
}

bool MetalDriver::isTextureFormatMipmappable(TextureFormat format) {
    // Derived from the Metal 3.0 Feature Set Tables.
    // In order for a format to be mipmappable, it must be color-renderable and filterable.
    MTLPixelFormat metalFormat = MetalTexture::decidePixelFormat(mContext, format);
    switch (metalFormat) {
        // Mipmappable across all devices:
        case MTLPixelFormatR8Unorm:
        case MTLPixelFormatR8Snorm:
        case MTLPixelFormatR16Float:
        case MTLPixelFormatRG8Unorm:
        case MTLPixelFormatRG8Snorm:
        case MTLPixelFormatRG16Float:
        case MTLPixelFormatRGBA8Unorm:
        case MTLPixelFormatRGBA8Unorm_sRGB:
        case MTLPixelFormatRGBA8Snorm:
        case MTLPixelFormatRGB10A2Unorm:
        case MTLPixelFormatRG11B10Float:
        case MTLPixelFormatRGBA16Float:
            return true;

#if !defined(FILAMENT_IOS)
        // Mipmappable only on desktop:
        case MTLPixelFormatR32Float:
        case MTLPixelFormatRG32Float:
        case MTLPixelFormatRGBA32Float:
            return true;
#endif

#if defined(FILAMENT_IOS)
        // Mipmappable only on iOS:
        case MTLPixelFormatRGB9E5Float:
            return true;
#endif

        default:
            return false;
    }
}

bool MetalDriver::isTextureFormatFilterable(TextureFormat format) {
    if (isFp32ColorFormat(format)) {
        if (@available(macOS 11.0, iOS 14.0, *)) {
            return mContext->device.supports32BitFloatFiltering;
        }
        return mContext->highestSupportedGpuFamily.apple >= 7 ||
               mContext->highestSupportedGpuFamily.mac >= 1;
    }
    if (isUnsignedIntFormat(format) || isSignedIntFormat(format) ||
        isDepthFormat(format) || isStencilFormat(format)) {
        return false;
    }
    return true;
}

bool MetalDriver::isRenderTargetFormatSupported(TextureFormat format) {
    MTLPixelFormat mtlFormat = getMetalFormat(mContext, format);
    // RGB9E5 isn't supported on Mac as a color render target.
    return mtlFormat != MTLPixelFormatInvalid && mtlFormat != MTLPixelFormatRGB9E5Float;
}

bool MetalDriver::isFrameBufferFetchSupported() {
    // FrameBuffer fetch is achievable via "programmable blending" in Metal, and only supported on
    // Apple GPUs with readWriteTextureSupport.
    // On macOS, framebuffer fetch requires MSL 2.3, which is only available with macOS 11.0.
    return mContext->highestSupportedGpuFamily.apple >= 1 &&
           mContext->device.readWriteTextureSupport;
}

bool MetalDriver::isFrameBufferFetchMultiSampleSupported() {
    return isFrameBufferFetchSupported();
}

bool MetalDriver::isFrameTimeSupported() {
    return true;
}

bool MetalDriver::isAutoDepthResolveSupported() {
    return mContext->supportsAutoDepthResolve;
}

bool MetalDriver::isSRGBSwapChainSupported() {
    // the SWAP_CHAIN_CONFIG_SRGB_COLORSPACE flag is not supported
    return false;
}

bool MetalDriver::isMSAASwapChainSupported(uint32_t) {
    return true;
}

bool MetalDriver::isProtectedContentSupported() {
    // TODO: Protected content is not supported on Metal yet.
    return false;
}


bool MetalDriver::isStereoSupported() {
    // Multiview is not supported on Metal yet.
    return false;
}

bool MetalDriver::isParallelShaderCompileSupported() {
    return mContext->shaderCompiler->isParallelShaderCompileSupported();
}

bool MetalDriver::isDepthStencilResolveSupported() {
    return false;
}

bool MetalDriver::isDepthStencilBlitSupported(TextureFormat format) {
    return true;
}

bool MetalDriver::isProtectedTexturesSupported() {
    // TODO: Protected textures are not supported on Metal yet.
    return false;
}

bool MetalDriver::isDepthClampSupported() {
    return mContext->supportsDepthClamp;
}

bool MetalDriver::isAsynchronousModeEnabled() {
    return getJobQueue() != nullptr;
}

bool MetalDriver::isWorkaroundNeeded(Workaround workaround) {
    switch (workaround) {
        case Workaround::SPLIT_EASU:
            return false;
        case Workaround::ALLOW_READ_ONLY_ANCILLARY_FEEDBACK_LOOP:
            return true;
        case Workaround::ADRENO_UNIFORM_ARRAY_CRASH:
            return false;
        case Workaround::METAL_STATIC_TEXTURE_TARGET_ERROR:
            return mContext->bugs.staticTextureTargetError;
        case Workaround::DISABLE_BLIT_INTO_TEXTURE_ARRAY:
            return false;
        default:
            return false;
    }
    return false;
}

FeatureLevel MetalDriver::getFeatureLevel() {
    // FEATURE_LEVEL_3 requires >= 31 textures, which all Metal devices support. However, older
    // Metal devices only support 16 unique samplers. We could get around this in the future by
    // virtualizing samplers.
    if (mContext->highestSupportedGpuFamily.apple >= 6 ||
            mContext->highestSupportedGpuFamily.mac >= 2) {
        return FeatureLevel::FEATURE_LEVEL_3;
    }
    return FeatureLevel::FEATURE_LEVEL_2;
}

math::float2 MetalDriver::getClipSpaceParams() {
    // virtual and physical z-coordinate of clip-space is in [-w, 0]
    // Note: this is actually never used (see: surface_main.vs), but it's a backend API so we
    // implement it properly.
    return math::float2{ 1.0f, 0.0f };
}

uint8_t MetalDriver::getMaxDrawBuffers() {
    return std::min(mContext->maxColorRenderTargets, MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT);
}

size_t MetalDriver::getMaxUniformBufferSize() {
    return 256 * 1024 * 1024;   // TODO: return the actual size instead of hardcoding the minspec
}

size_t MetalDriver::getMaxTextureSize(SamplerType type) {
    if (type == SamplerType::SAMPLER_3D) {
        return 2048;
    }
    if (mContext->highestSupportedGpuFamily.apple >= 3 ||
            mContext->highestSupportedGpuFamily.mac >= 2) {
        return 16384;
    } else if (mContext->highestSupportedGpuFamily.apple >= 2) {
        return 8192;
    }
    return 4096;
}

size_t MetalDriver::getMaxArrayTextureLayers() {
    // TODO: return the actual size instead of hardcoding the minspec
    return 256;
}

size_t MetalDriver::getMaxTextureCount(ShaderStage) {
    // Textures accessible per stage from an argument buffer, per the Metal Feature Set Tables:
    // https://developer.apple.com/metal/Metal-Feature-Set-Tables.pdf
    auto const& family = mContext->highestSupportedGpuFamily;
    if (family.apple >= 6 || family.mac >= 2) {
        return 1'000'000;   // "1M" in the tables. Mac2 is from the 2023 version.
    }
    if (family.apple >= 4) {
        return 96;
    }
    return 31;              // Apple2-3
}

size_t MetalDriver::getMaxSamplerCount(ShaderStage) {
    // Samplers accessible per stage from an argument buffer, per the Metal Feature Set Tables:
    // https://developer.apple.com/metal/Metal-Feature-Set-Tables.pdf
    auto const& family = mContext->highestSupportedGpuFamily;
    if (family.apple >= 7) {
        return 996;     // Apple7-8. Apple9+ allows 500K, but we don't detect families above 7.
    }
    if (family.apple >= 6) {
        return 128;
    }
    if (family.mac >= 2) {
        return 1024;    // Not in the current tables; from the 2023 version.
    }
    return 16;          // Apple2-5 (argument buffers tier 1)
}

size_t MetalDriver::getExternalTextureCost() {
    // External images are bound as a single (converted) texture.
    return 1;
}

size_t MetalDriver::getExternalSamplerCost() {
    return 1;
}

size_t MetalDriver::getUniformBufferOffsetAlignment() {
    return ::filament::backend::getUniformBufferOffsetAlignment();
}

void MetalDriver::updateIndexBuffer(Handle<HwIndexBuffer> ibh, BufferDescriptor&& data,
        uint32_t byteOffset) {
    FILAMENT_CHECK_PRECONDITION(data.buffer)
            << "updateIndexBuffer called with a null buffer.";
    auto* ib = handle_cast<MetalIndexBuffer>(ibh);
    id<MTLCommandBuffer> cmdBuffer = getPendingCommandBuffer(mContext);
    ib->buffer.copyIntoBuffer(cmdBuffer, data.buffer, data.size, byteOffset,
            [&]() { return mHandleAllocator.getHandleTag(ibh.getId()).c_str_safe(); });
    scheduleDestroy(std::move(data));
}

void MetalDriver::updateIndexBufferAsyncR(AsyncCallId jobId, Handle<HwIndexBuffer> ibh,
        BufferDescriptor&& data, uint32_t byteOffset, CallbackHandler* handler,
        AsyncCallback const callback, void* user) {
    FILAMENT_CHECK_PRECONDITION(data.buffer)
            << "updateIndexBufferAsyncR called with a null buffer.";

    auto* ib = promoteToAsync(handle_cast<MetalIndexBuffer>(ibh));
    auto tag = mHandleAllocator.getHandleTag(ibh.getId());

    // The completion callback fires from the command buffer's completed handler, an Objective-C
    // block. A block copies what it captures, and AsyncCompletion is move-only because two copies
    // could each fire the callback, so the job and the block share ownership of one instead. If
    // the job is canceled or dropped, its reference is the last one and the destructor reports
    // CANCELED; otherwise the block outlives the job and reports COMPLETED once the GPU is done.
    //
    // The job takes its command buffer when it runs. The queue hands out a limited number of
    // command buffers that are not yet committed, and blocks once they are all out; the
    // AmortizationWorker runs the jobs on this thread, so command buffers taken here, one per
    // queued job, would block it before it got to the jobs that commit them.
    getJobQueue()->push(
            [this, ib, byteOffset,
                    bufferRelease = AsyncBufferRelease(this, std::move(data)),
                    completion = std::make_shared<AsyncCompletion>(this, handler, callback, user),
                    tag = std::move(tag)]() mutable {
                id<MTLCommandBuffer> cmdBuffer = [mContext->commandQueue commandBuffer];
                BufferDescriptor&& data = bufferRelease.detach();
                ib->buffer.copyIntoBuffer(cmdBuffer, data.buffer, data.size, byteOffset,
                        [&tag]() { return tag.c_str_safe(); });

                std::weak_ptr<DriverLifetimeTracker> weakDriverLifetime =
                        mContext->driverLifetimeTracker;
                [cmdBuffer addCompletedHandler:^(id<MTLCommandBuffer> cb) {
                  if (auto driverTracker = weakDriverLifetime.lock()) {
                      utils::LockGuard const lock(driverTracker->mutex);
                      if (driverTracker->driver) {
                          completion->schedule(AsyncCallStatus::COMPLETED);
                          return;
                      }
                  }
                  completion->abandon();
                }];

                [cmdBuffer commit];
                scheduleDestroy(std::move(data));
            },
            jobId);
}

void MetalDriver::updateBufferObject(Handle<HwBufferObject> boh, BufferDescriptor&& data,
        uint32_t byteOffset) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "updateBufferObject must be called outside of a render pass. tag="
            << mHandleAllocator.getHandleTag(boh.getId()).c_str_safe();
    FILAMENT_CHECK_PRECONDITION(data.buffer)
            << "updateBufferObject called with a null buffer. tag="
            << mHandleAllocator.getHandleTag(boh.getId()).c_str_safe();
    auto* bo = handle_cast<MetalBufferObject>(boh);

    bo->updateBuffer(data.buffer, data.size, byteOffset,
            [&]() { return mHandleAllocator.getHandleTag(boh.getId()).c_str_safe(); });
    scheduleDestroy(std::move(data));
}

void MetalDriver::updateBufferObjectAsyncR(AsyncCallId jobId, Handle<HwBufferObject> boh,
        BufferDescriptor&& data, uint32_t byteOffset, CallbackHandler* handler,
        AsyncCallback const callback, void* user) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "updateBufferObjectAsyncR must be called outside of a render pass. tag="
            << mHandleAllocator.getHandleTag(boh.getId()).c_str_safe();
    FILAMENT_CHECK_PRECONDITION(data.buffer)
            << "updateBufferObjectAsyncR called with a null buffer. tag="
            << mHandleAllocator.getHandleTag(boh.getId()).c_str_safe();

    auto* bo = promoteToAsync(handle_cast<MetalBufferObject>(boh));
    auto tag = mHandleAllocator.getHandleTag(boh.getId());

    // The completion is shared with the completed handler, and the job takes its command buffer
    // when it runs, see updateIndexBufferAsyncR.
    getJobQueue()->push(
            [this, bo, byteOffset,
                    bufferRelease = AsyncBufferRelease(this, std::move(data)),
                    completion = std::make_shared<AsyncCompletion>(this, handler, callback, user),
                    tag = std::move(tag)]() mutable {
                id<MTLCommandBuffer> cmdBuffer = [mContext->commandQueue commandBuffer];
                BufferDescriptor&& data = bufferRelease.detach();
                bo->getBuffer()->copyIntoBuffer(cmdBuffer, data.buffer, data.size, byteOffset,
                        [&tag]() { return tag.c_str_safe(); });

                std::weak_ptr<DriverLifetimeTracker> weakDriverLifetime =
                        mContext->driverLifetimeTracker;
                [cmdBuffer addCompletedHandler:^(id<MTLCommandBuffer> cb) {
                  if (auto driverTracker = weakDriverLifetime.lock()) {
                      utils::LockGuard const lock(driverTracker->mutex);
                      if (driverTracker->driver) {
                          completion->schedule(AsyncCallStatus::COMPLETED);
                          return;
                      }
                  }
                  completion->abandon();
                }];

                [cmdBuffer commit];
                scheduleDestroy(std::move(data));
            },
            jobId);
}

void MetalDriver::updateBufferObjectUnsynchronized(Handle<HwBufferObject> boh,
        BufferDescriptor&& data, uint32_t byteOffset) {
    auto* bo = handle_cast<MetalBufferObject>(boh);
    bo->updateBufferUnsynchronized(data.buffer, data.size, byteOffset,
            [&]() { return mHandleAllocator.getHandleTag(boh.getId()).c_str_safe(); });
    scheduleDestroy(std::move(data));
}

void MetalDriver::resetBufferObject(Handle<HwBufferObject> boh) {
    // TODO: implement resetBufferObject(). This is equivalent to calling
    // destroyBufferObject() followed by createBufferObject() keeping the same handle.
    // It is actually okay to keep a no-op implementation, the intention here is to "orphan" the
    // buffer (and possibly return it to a pool) and allocate a new one (or get it from a pool),
    // so that no further synchronization with the GPU is needed.
    // This is only useful if updateBufferObjectUnsynchronized() is implemented unsynchronizedly.
}

void MetalDriver::setVertexBufferObject(Handle<HwVertexBuffer> vbh, uint32_t index,
        Handle<HwBufferObject> boh) {
    auto* vertexBuffer = handle_cast<MetalVertexBuffer>(vbh);
    auto* bufferObject = handle_cast<MetalBufferObject>(boh);
    assert_invariant(index < vertexBuffer->buffers.size());
    vertexBuffer->buffers[index] = bufferObject->getBuffer();
}

void MetalDriver::setVertexBufferObjectAsyncR(AsyncCallId jobId, Handle<HwVertexBuffer> vbh,
        uint32_t index, Handle<HwBufferObject> boh, CallbackHandler* handler,
        AsyncCallback const callback, void* user) {
    // No GPU work, only a pointer to set, which the draws read.
    runAsyncCallNow(getJobQueue(), jobId, handler, callback, user,
            [&] { setVertexBufferObject(vbh, index, boh); });
}

void MetalDriver::update3DImage(Handle<HwTexture> th, uint32_t level,
        uint32_t xoffset, uint32_t yoffset, uint32_t zoffset,
        uint32_t width, uint32_t height, uint32_t depth,
        PixelBufferDescriptor&& data) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "update3DImage must be called outside of a render pass.";
    auto tex = handle_cast<MetalTexture>(th);
    id<MTLCommandBuffer> cmdBuffer = getPendingCommandBuffer(mContext);
    tex->loadImage(cmdBuffer, level,
            MTLRegionMake3D(xoffset, yoffset, zoffset, width, height, depth), data);
    scheduleDestroy(std::move(data));

    DEBUG_LOG(
            "update3DImage(th = %d, level = %d, xoffset = %d, yoffset = %d, zoffset = %d, width = "
            "%d, height = %d, depth = %d, data = ?)\n",
            th.getId(), level, xoffset, yoffset, zoffset, width, height, depth);
}

void MetalDriver::update3DImageAsyncR(AsyncCallId jobId, Handle<HwTexture> th, uint32_t level,
        uint32_t xoffset, uint32_t yoffset, uint32_t zoffset, uint32_t width, uint32_t height,
        uint32_t depth, PixelBufferDescriptor&& data, CallbackHandler* handler,
        AsyncCallback const callback, void* user) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "update3DImageAsyncR must be called outside of a render pass.";
    FILAMENT_CHECK_PRECONDITION(data.buffer) << "update3DImageAsyncR called with a null buffer.";

    auto* tex = promoteToAsync(handle_cast<MetalTexture>(th));
    auto tag = mHandleAllocator.getHandleTag(th.getId());

    DEBUG_LOG("update3DImageAsyncR(th = %d, level = %d, xoffset = %d, yoffset = %d, zoffset = %d, "
              "width = "
              "%d, height = %d, depth = %d, data = ?)\n",
            th.getId(), level, xoffset, yoffset, zoffset, width, height, depth);

    // The completion is shared with the completed handler, and the job takes its command buffer
    // when it runs, see updateIndexBufferAsyncR.
    getJobQueue()->push(
            [this, tex, level, xoffset, yoffset, zoffset, width, height, depth,
                    bufferRelease = AsyncBufferRelease(this, std::move(data)),
                    completion = std::make_shared<AsyncCompletion>(this, handler, callback, user),
                    tag = std::move(tag)]() mutable {
                id<MTLCommandBuffer> cmdBuffer = [mContext->commandQueue commandBuffer];
                PixelBufferDescriptor&& data = bufferRelease.detach();
                tex->loadImage(cmdBuffer, level,
                        MTLRegionMake3D(xoffset, yoffset, zoffset, width, height, depth), data);

                std::weak_ptr<DriverLifetimeTracker> weakDriverLifetime =
                        mContext->driverLifetimeTracker;
                [cmdBuffer addCompletedHandler:^(id<MTLCommandBuffer> cb) {
                  if (auto driverTracker = weakDriverLifetime.lock()) {
                      utils::LockGuard const lock(driverTracker->mutex);
                      if (driverTracker->driver) {
                          completion->schedule(AsyncCallStatus::COMPLETED);
                          return;
                      }
                  }
                  completion->abandon();
                }];

                [cmdBuffer commit];
                scheduleDestroy(std::move(data));
            },
            jobId);
}

void MetalDriver::setupExternalImage2(Platform::ExternalImageHandleRef image) {
    CVPixelBufferRef const pixelBuffer = (CVPixelBufferRef) mPlatform.getExternalImage(image);
    CVPixelBufferRetain(pixelBuffer);
}

void MetalDriver::setupExternalImage(void* image) {
    // setupExternalImage is called on the Filament thread when creating a Texture or SwapChain from
    // a CVPixelBuffer external image. Here we take ownership of the passed in buffer by calling
    // CVPixelBufferRetain. This keeps the buffer alive until the driver thread processes it (inside
    // createTextureExternalImage or createSwapChain), allowing the application to free their
    // reference to the buffer.
    CVPixelBufferRef pixelBuffer = (CVPixelBufferRef) image;
    CVPixelBufferRetain(pixelBuffer);
}

void MetalDriver::setExternalStream(Handle<HwTexture> th, Handle<HwStream> sh) {
}

TimerQueryResult MetalDriver::getTimerQueryValue(Handle<HwTimerQuery> tqh, uint64_t* elapsedTime) {
    auto* tq = handle_cast<MetalTimerQuery>(tqh);
    return mContext->timerQueryImpl->getQueryResult(tq, elapsedTime) ?
           TimerQueryResult::AVAILABLE : TimerQueryResult::NOT_READY;
}

void MetalDriver::generateMipmaps(Handle<HwTexture> th) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "generateMipmaps must be called outside of a render pass.";
    auto tex = handle_cast<MetalTexture>(th);
    tex->generateMipmaps();

    DEBUG_LOG("generateMipmaps(th = %d)\n", th.getId());
}

void MetalDriver::compilePrograms(CompilerPriorityQueue priority,
        CallbackHandler* handler, CallbackHandler::Callback callback, void* user) {
    if (callback) {
        mContext->shaderCompiler->notifyWhenAllProgramsAreReady(handler, callback, user);
    }
}

void MetalDriver::beginRenderPass(Handle<HwRenderTarget> rth,
        const RenderPassParams& params) {
    DEBUG_LOG("beginRenderPass(rth = %d, params = {...})\n", rth.getId());

#if defined(FILAMENT_METAL_PROFILING)
    const char* renderPassName = "Unknown";
    if (!mContext->groupMarkers.empty()) {
        renderPassName = mContext->groupMarkers.top();
    }
    os_signpost_interval_begin(mContext->log, OS_SIGNPOST_ID_EXCLUSIVE, "Render pass", "%s",
            renderPassName);
#endif

    auto renderTarget = handle_cast<MetalRenderTarget>(rth);
    mContext->currentRenderTarget = renderTarget;
    mContext->currentRenderPassFlags = params.flags;

    MTLRenderPassDescriptor* descriptor = [MTLRenderPassDescriptor renderPassDescriptor];
    renderTarget->setUpRenderPassAttachments(descriptor, params);

    if (renderTarget->involvesAbandonedSwapChain()) {
        mContext->currentRenderPassAbandoned = true;
        return;
    } else {
        mContext->currentRenderPassAbandoned = false;
    }

    mContext->currentRenderPassEncoder =
            [getPendingCommandBuffer(mContext) renderCommandEncoderWithDescriptor:descriptor];
    if (!mContext->groupMarkers.empty()) {
        mContext->currentRenderPassEncoder.label =
                [NSString stringWithCString:mContext->groupMarkers.top()
                                   encoding:NSUTF8StringEncoding];
    }

    MTLViewport metalViewport =
            renderTarget->getViewportFromClientViewport(params.viewport,
                    params.depthRange.near,
                    params.depthRange.far);
    [mContext->currentRenderPassEncoder setViewport:metalViewport];
    mContext->currentViewport = metalViewport;

    // Metal requires a new command encoder for each render pass, and they cannot be reused.
    // We must bind certain states for each command encoder, so we dirty the states here to force a
    // rebinding at the first the draw call of this pass.
    mContext->pipelineState.invalidate();
    mContext->depthStencilState.invalidate();
    mContext->cullModeState.invalidate();
    mContext->windingState.invalidate();
    mContext->scissorRectState.invalidate();
    mContext->depthClampState.invalidate();
    mContext->currentPolygonOffset = {0.0f, 0.0f};

    mContext->finalizedDescriptorSets.clear();
    mContext->vertexDescriptorBindings.invalidate();
    mContext->fragmentDescriptorBindings.invalidate();
    mContext->computeDescriptorBindings.invalidate();
    mContext->dynamicOffsets.setDirty(true);

    // Finalize any descriptor sets that were bound before the render pass.
    for (size_t i = 0; i < MAX_DESCRIPTOR_SET_COUNT; i++) {
        auto* descriptorSet = mContext->currentDescriptorSets[i];
        if (!descriptorSet) {
            continue;
        }
        descriptorSet->finalize(this);
        mContext->finalizedDescriptorSets.insert(descriptorSet);
    }

    // Bind descriptor sets.
    mContext->vertexDescriptorBindings.bindBuffers(
            mContext->currentRenderPassEncoder, DESCRIPTOR_SET_BINDING_START);
    mContext->fragmentDescriptorBindings.bindBuffers(
            mContext->currentRenderPassEncoder, DESCRIPTOR_SET_BINDING_START);

    for (auto& pc : mContext->currentPushConstants) {
        pc.clear();
    }
}

void MetalDriver::nextSubpass(int dummy) {}

void MetalDriver::endRenderPass(int dummy) {
    DEBUG_LOG("endRenderPass()\n");
#if defined(FILAMENT_METAL_PROFILING)
    os_signpost_interval_end(mContext->log, OS_SIGNPOST_ID_EXCLUSIVE, "Render pass");
#endif

    if (UTILS_UNLIKELY(mContext->currentRenderPassAbandoned)) {
        return;
    }

    [mContext->currentRenderPassEncoder endEncoding];

    // Command encoders are one time use. Set it to nil to release the encoder and ensure we don't
    // accidentally use it again.
    mContext->currentRenderPassEncoder = nil;
}

void MetalDriver::setRenderPrimitiveBuffer(Handle<HwRenderPrimitive> rph, PrimitiveType pt,
        Handle<HwVertexBuffer> vbh, Handle<HwIndexBuffer> ibh) {
    auto primitive = handle_cast<MetalRenderPrimitive>(rph);
    auto vertexBuffer = handle_cast<MetalVertexBuffer>(vbh);
    // ibh is permitted to be null for non-indexed (attribute-less) primitives.
    auto indexBuffer = ibh ? handle_cast<MetalIndexBuffer>(ibh) : nullptr;
    primitive->vertexBuffer = vertexBuffer;
    primitive->indexBuffer = indexBuffer;
    primitive->type = pt;
}

bool MetalDriver::isCompositorTimingSupported() {
    return false;
}

bool MetalDriver::queryCompositorTiming(backend::SwapChainHandle swapChain,
        CompositorTiming* outCompositorTiming) {
    return false;
}

bool MetalDriver::queryFrameTimestamps(SwapChainHandle swapChain, uint64_t frameId,
        FrameTimestamps* outFrameTimestamps) {
    return false;
}

void MetalDriver::makeCurrent(Handle<HwSwapChain> schDraw, Handle<HwSwapChain> schRead) {
    ASSERT_PRECONDITION_NON_FATAL(schDraw, "A draw SwapChain must be set.");
    auto* drawSwapChain = handle_cast<MetalSwapChain>(schDraw);
    mContext->currentDrawSwapChain = drawSwapChain;

    if (schRead) {
        auto* readSwapChain = handle_cast<MetalSwapChain>(schRead);
        mContext->currentReadSwapChain = readSwapChain;
    }
}

void MetalDriver::commit(Handle<HwSwapChain> sch) {
    auto* swapChain = handle_cast<MetalSwapChain>(sch);
    swapChain->present();
    submitPendingCommands(mContext);
    swapChain->releaseDrawable();
}

void MetalDriver::setPushConstant(backend::ShaderStage stage, uint8_t index,
        backend::PushConstantVariant value) {
    if (UTILS_UNLIKELY(mContext->currentRenderPassAbandoned)) {
        return;
    }
    FILAMENT_CHECK_PRECONDITION(isInRenderPass(mContext))
            << "setPushConstant must be called inside a render pass.";
    assert_invariant(static_cast<size_t>(stage) < mContext->currentPushConstants.size());
    MetalPushConstantBuffer& pushConstants =
            mContext->currentPushConstants[static_cast<size_t>(stage)];
    pushConstants.setPushConstant(value, index);
}

void MetalDriver::insertEventMarker(const char* string) {

}

void MetalDriver::pushGroupMarker(const char* string) {
    mContext->groupMarkers.push(string);
}

void MetalDriver::popGroupMarker(int) {
    assert_invariant(!mContext->groupMarkers.empty());
    mContext->groupMarkers.pop();
}

void MetalDriver::startCapture(int) {
    // Submit any pending command buffers. Metal will only capture command buffers created and
    // submitted during the capture period.
    submitPendingCommands(mContext);
    if (@available(iOS 13, *)) {
        MTLCaptureDescriptor* descriptor = [MTLCaptureDescriptor new];
        descriptor.captureObject = mContext->device;
#if defined(FILAMENT_IOS)
        descriptor.destination = MTLCaptureDestinationDeveloperTools;
#else
        descriptor.destination = MTLCaptureDestinationGPUTraceDocument;
        descriptor.outputURL = [[NSURL alloc] initFileURLWithPath:@"filament.gputrace"];
#endif
        NSError* error = nil;
        [[MTLCaptureManager sharedCaptureManager] startCaptureWithDescriptor:descriptor
                                                                           error:&error];
        if (error) {
            NSLog(@"%@", [error localizedDescription]);
        }
    } else {
        // This compile-time check is used to silence deprecation warnings when compiling for the
        // iOS simulator, which only supports Metal on iOS 13.0+.
#if (TARGET_OS_IOS && __IPHONE_OS_VERSION_MIN_REQUIRED < __IPHONE_13_0)
        [[MTLCaptureManager sharedCaptureManager] startCaptureWithDevice:mContext->device];
#endif
    }
}

void MetalDriver::stopCapture(int) {
    // Submit any pending command buffers. Metal will only capture command buffers created and
    // submitted during the capture period.
    submitPendingCommands(mContext);
    [[MTLCaptureManager sharedCaptureManager] stopCapture];
}

void MetalDriver::readPixels(Handle<HwRenderTarget> src, uint32_t x, uint32_t y, uint32_t width,
        uint32_t height, PixelBufferDescriptor&& data) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "readPixels must be called outside of a render pass.";

    auto srcTarget = handle_cast<MetalRenderTarget>(src);
    // We always readPixels from the COLOR0 attachment.
    MetalAttachment color = srcTarget->getDrawColorAttachment(0);
    id<MTLTexture> srcTexture = color.getTexture();
    size_t miplevel = color.getLevel();
    size_t layer = color.getLayer();

    // Clamp height and width to actual texture's height and width
    MTLSize srcTextureSize = MTLSizeMake(srcTexture.width >> miplevel, srcTexture.height >> miplevel, 1);
    height = std::min(static_cast<uint32_t>(srcTextureSize.height), height);
    width = std::min(static_cast<uint32_t>(srcTextureSize.width), width);

    readTextureCommon(srcTexture, miplevel, layer, x, y, width, height, std::move(data));
}

void MetalDriver::readTexture(Handle<HwTexture> src, uint8_t level, uint16_t layer, uint32_t x,
        uint32_t y, uint32_t width, uint32_t height, PixelBufferDescriptor&& p) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "readTexture must be called outside of a render pass.";

    auto srcTexture = handle_cast<MetalTexture>(src);
    id<MTLTexture> texture = srcTexture->getMtlTextureForWrite();

    // Clamp height and width to actual texture's height and width
    MTLSize srcTextureSize = MTLSizeMake(texture.width >> level, texture.height >> level, 1);
    height = std::min(static_cast<uint32_t>(srcTextureSize.height), height);
    width = std::min(static_cast<uint32_t>(srcTextureSize.width), width);

    readTextureCommon(texture, level, layer, x, y, width, height, std::move(p));
}

void MetalDriver::readTextureCommon(id<MTLTexture> srcTexture, uint8_t level, uint16_t layer,
        uint32_t x, uint32_t y, uint32_t width, uint32_t height, PixelBufferDescriptor&& data) {
    const MTLPixelFormat format = getMetalFormat(data.format, data.type);
    FILAMENT_CHECK_PRECONDITION(format != MTLPixelFormatInvalid)
            << "The chosen combination of PixelDataFormat (" << (int)data.format
            << ") and PixelDataType (" << (int)data.type
            << ") is not supported for "
               "readPixels.";

    // Clamp height and width to actual texture's height and width
    MTLSize levelSize = MTLSizeMake(std::max(1lu, srcTexture.width >> level),
            std::max(1lu, srcTexture.height >> level), 1);

    MTLTextureDescriptor* textureDescriptor =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                               width:levelSize.width
                                                              height:levelSize.height
                                                           mipmapped:NO];
#if defined(FILAMENT_IOS)
    textureDescriptor.storageMode = MTLStorageModeShared;
#else
    textureDescriptor.storageMode = MTLStorageModeManaged;
#endif
    textureDescriptor.usage = MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    id<MTLTexture> readPixelsTexture = [mContext->device newTextureWithDescriptor:textureDescriptor];

    MetalBlitter::BlitArgs args{};
    args.filter = SamplerMagFilter::NEAREST;
    args.source.level = level;
    args.source.slice = layer;
    args.source.region = MTLRegionMake2D(0, 0, levelSize.width, levelSize.height);
    args.source.texture = srcTexture;
    args.destination.level = 0;
    args.destination.slice = 0;
    args.destination.region = MTLRegionMake2D(0, 0, readPixelsTexture.width, readPixelsTexture.height);
    args.destination.texture = readPixelsTexture;

    mContext->blitter->blit(getPendingCommandBuffer(mContext), args, "readTexture blit");

#if !defined(FILAMENT_IOS)
    // Managed textures on macOS require explicit synchronization between GPU / CPU.
    id <MTLBlitCommandEncoder> blitEncoder = [getPendingCommandBuffer(mContext) blitCommandEncoder];
    [blitEncoder synchronizeResource:readPixelsTexture];
    [blitEncoder endEncoding];
#endif

    PixelBufferDescriptor* p = new PixelBufferDescriptor(std::move(data));
    std::weak_ptr<DriverLifetimeTracker> weakDriverLifetime = mContext->driverLifetimeTracker;
    [getPendingCommandBuffer(mContext) addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        const size_t stride = p->stride ? p->stride : width;
        const size_t bpp = PixelBufferDescriptor::computeDataSize(p->format, p->type, 1, 1, 1);
        const size_t bpr = PixelBufferDescriptor::computeDataSize(
                p->format, p->type, stride, 1, p->alignment);
        // Metal's texture coordinates have (0, 0) at the top-left of the texture, but
        // readPixels assumes (0, 0) at bottom-left.
        const MTLRegion srcRegion =
                MTLRegionMake2D(x, readPixelsTexture.height - y - height, width, height);
        const uint8_t* const bufferStart =
                (const uint8_t*) p->buffer + (p->left * bpp) + (p->top * bpr);
        [readPixelsTexture getBytes:(void*) bufferStart
                        bytesPerRow:bpr
                         fromRegion:srcRegion
                        mipmapLevel:0];
        if (auto driverTracker = weakDriverLifetime.lock()) {
            utils::LockGuard const lock(driverTracker->mutex);
            if (driverTracker->driver) {
                driverTracker->driver->scheduleDestroy(std::move(*p));
            }
        }
        delete p;
    }];
}

void MetalDriver::readBufferSubData(backend::BufferObjectHandle boh,
        uint32_t offset, uint32_t size, backend::BufferDescriptor&& p) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "readBufferSubData must be called outside of a render pass.";
    if (UTILS_UNLIKELY(size == 0 || !p.buffer || p.size == 0)) {
        scheduleDestroy(std::move(p));
        return;
    }

    auto* bo = handle_cast<MetalBufferObject>(boh);
    id<MTLBuffer> srcBuffer = bo->getBuffer()->getGpuBufferForDraw();
    assert_invariant(srcBuffer != nil);
    FILAMENT_CHECK_PRECONDITION(offset <= srcBuffer.length && size <= srcBuffer.length - offset)
            << "readBufferSubData out of bounds.";

    id<MTLBuffer> stagingBuffer =
            [mContext->device newBufferWithLength:size options:MTLResourceStorageModeShared];
    FILAMENT_CHECK_POSTCONDITION(stagingBuffer != nil)
            << "readBufferSubData unable to allocate staging buffer of size " << size;

    id<MTLCommandBuffer> cmdBuffer = getPendingCommandBuffer(mContext);
    id<MTLBlitCommandEncoder> blitEncoder = [cmdBuffer blitCommandEncoder];
    blitEncoder.label = @"readBufferSubData blit";
    [blitEncoder copyFromBuffer:srcBuffer
                   sourceOffset:offset
                       toBuffer:stagingBuffer
              destinationOffset:0
                           size:size];
    [blitEncoder endEncoding];

    BufferDescriptor* bd = new BufferDescriptor(std::move(p));
    std::weak_ptr<DriverLifetimeTracker> weakDriverLifetime = mContext->driverLifetimeTracker;
    [cmdBuffer addCompletedHandler:^(id<MTLCommandBuffer>) {
        if (auto driverTracker = weakDriverLifetime.lock()) {
            utils::LockGuard const lock(driverTracker->mutex);
            if (driverTracker->driver) {
                memcpy(bd->buffer, stagingBuffer.contents,
                        std::min(static_cast<size_t>(size), bd->size));
                driverTracker->driver->scheduleDestroy(std::move(*bd));
            }
        }
        delete bd;
    }];
}

void MetalDriver::resolve(
        Handle<HwTexture> dst, uint8_t srcLevel, uint8_t srcLayer,
        Handle<HwTexture> src, uint8_t dstLevel, uint8_t dstLayer) {
    auto* const srcTexture = handle_cast<MetalTexture>(src);
    auto* const dstTexture = handle_cast<MetalTexture>(dst);
    assert_invariant(srcTexture);
    assert_invariant(dstTexture);

    FILAMENT_CHECK_PRECONDITION(mContext->currentRenderPassEncoder == nil)
            << "resolve() cannot be invoked inside a render pass.";

    FILAMENT_CHECK_PRECONDITION(
            dstTexture->width == srcTexture->width && dstTexture->height == srcTexture->height)
            << "invalid resolve: src and dst sizes don't match";

    FILAMENT_CHECK_PRECONDITION(srcTexture->samples > 1 && dstTexture->samples == 1)
            << "invalid resolve: src.samples=" << +srcTexture->samples
            << ", dst.samples=" << +dstTexture->samples;

    FILAMENT_CHECK_PRECONDITION(srcTexture->format == dstTexture->format)
            << "src and dst texture format don't match";

    FILAMENT_CHECK_PRECONDITION(!isDepthFormat(srcTexture->format))
            << "can't resolve depth formats";

    FILAMENT_CHECK_PRECONDITION(!isStencilFormat(srcTexture->format))
            << "can't resolve stencil formats";

    FILAMENT_CHECK_PRECONDITION(any(dstTexture->usage & TextureUsage::BLIT_DST))
            << "texture doesn't have BLIT_DST";

    FILAMENT_CHECK_PRECONDITION(any(srcTexture->usage & TextureUsage::BLIT_SRC))
            << "texture doesn't have BLIT_SRC";

    // FIXME: on metal the blit() call below always take the slow path (using a shader)

    blit(   dst, dstLevel, dstLayer, {},
            src, srcLevel, srcLayer, {},
            { dstTexture->width, dstTexture->height });
}

void MetalDriver::blit(
        Handle<HwTexture> dst, uint8_t srcLevel, uint8_t srcLayer, math::uint2 dstOrigin,
        Handle<HwTexture> src, uint8_t dstLevel, uint8_t dstLayer, math::uint2 srcOrigin,
        math::uint2 size) {


    auto isBlitableTextureType = [](MTLTextureType t) -> bool {
        return t == MTLTextureType2D || t == MTLTextureType2DMultisample ||
               t == MTLTextureType2DArray;
    };

    auto* const srcTexture = handle_cast<MetalTexture>(src);
    auto* const dstTexture = handle_cast<MetalTexture>(dst);
    assert_invariant(srcTexture);
    assert_invariant(dstTexture);

    FILAMENT_CHECK_PRECONDITION(mContext->currentRenderPassEncoder == nil)
            << "blit() cannot be invoked inside a render pass.";

    FILAMENT_CHECK_PRECONDITION(any(dstTexture->usage & TextureUsage::BLIT_DST))
            << "texture doesn't have BLIT_DST";

    FILAMENT_CHECK_PRECONDITION(any(srcTexture->usage & TextureUsage::BLIT_SRC))
            << "texture doesn't have BLIT_SRC";

    FILAMENT_CHECK_PRECONDITION(srcTexture->format == dstTexture->format)
            << "src and dst texture format don't match";

    FILAMENT_CHECK_PRECONDITION(
            isBlitableTextureType(srcTexture->getMtlTextureForRead().textureType) &&
            isBlitableTextureType(dstTexture->getMtlTextureForWrite().textureType))
            << "Metal does not support blitting to/from non-2D textures.";

    MetalBlitter::BlitArgs args{};
    args.filter = SamplerMagFilter::NEAREST;
    args.source.region = MTLRegionMake2D(
            (NSUInteger)srcOrigin.x,
            std::max(srcTexture->height - (int64_t)srcOrigin.y - size.y, (int64_t)0),
            size.x,  size.y);
    args.destination.region = MTLRegionMake2D(
            (NSUInteger)dstOrigin.x,
            std::max(dstTexture->height - (int64_t)dstOrigin.y - size.y, (int64_t)0),
            size.x,  size.y);

    // FIXME: we shouldn't need to know the type here. This is an artifact of using the old API.

    args.source.texture = srcTexture->getMtlTextureForRead();
    args.destination.texture = dstTexture->getMtlTextureForWrite();
    args.source.level = srcLevel;
    args.source.slice = srcLayer;
    args.destination.level = dstLevel;
    args.destination.slice = dstLayer;

    // TODO: The blit() call below always take the fast path.

    mContext->blitter->blit(getPendingCommandBuffer(mContext), args, "blit/resolve");

    DEBUG_LOG(
            "blit(dst = %d, srcLevel = %d, srcLayer = %d, dstOrigin = (%d, %d), src = %d, dstLevel "
            "= %d, dstLayer = %d, srcOrigin = (%d, %d), size = (%d, %d))\n",
            dst.getId(), srcLevel, srcLayer, dstOrigin.x, dstOrigin.y, src.getId(), dstLevel,
            dstLayer, srcOrigin.x, srcOrigin.y, size.x, size.y);
}

void MetalDriver::blitDEPRECATED(TargetBufferFlags buffers,
        Handle<HwRenderTarget> dst, Viewport dstRect,
        Handle<HwRenderTarget> src, Viewport srcRect,
        SamplerMagFilter filter) {

    // Note: blitDEPRECATED is only used by Renderer::copyFrame
    // It is called between beginFrame and endFrame, but should never be called in the middle of
    // a render pass.

    FILAMENT_CHECK_PRECONDITION(mContext->currentRenderPassEncoder == nil)
            << "blitDEPRECATED() cannot be invoked inside a render pass.";

    auto srcTarget = handle_cast<MetalRenderTarget>(src);
    auto dstTarget = handle_cast<MetalRenderTarget>(dst);

    if (UTILS_UNLIKELY(srcTarget->involvesAbandonedSwapChain() ||
                dstTarget->involvesAbandonedSwapChain())) {
        return;
    }

    FILAMENT_CHECK_PRECONDITION(buffers == TargetBufferFlags::COLOR0)
            << "blitDEPRECATED only supports COLOR0";

    FILAMENT_CHECK_PRECONDITION(
            srcRect.left >= 0 && srcRect.bottom >= 0 && dstRect.left >= 0 && dstRect.bottom >= 0)
            << "Source and destination rects must be positive.";

    auto isBlitableTextureType = [](MTLTextureType t) {
        return t == MTLTextureType2D || t == MTLTextureType2DMultisample ||
               t == MTLTextureType2DArray;
    };

    // We always blit from/to the COLOR0 attachment.
    MetalAttachment const srcColorAttachment = srcTarget->getReadColorAttachment(0);
    MetalAttachment const dstColorAttachment = dstTarget->getDrawColorAttachment(0);

    if (srcColorAttachment && dstColorAttachment) {
        FILAMENT_CHECK_PRECONDITION(
                isBlitableTextureType(srcColorAttachment.getTexture().textureType) &&
                isBlitableTextureType(dstColorAttachment.getTexture().textureType))
                << "Metal does not support blitting to/from non-2D textures.";

        MetalBlitter::BlitArgs args{};
        args.filter = filter;
        args.source.region = srcTarget->getRegionFromClientRect(srcRect);
        args.source.texture = srcColorAttachment.getTexture();
        args.source.level = srcColorAttachment.getLevel();
        args.source.slice = srcColorAttachment.getLayer();

        args.destination.region = dstTarget->getRegionFromClientRect(dstRect);
        args.destination.texture = dstColorAttachment.getTexture();
        args.destination.level = dstColorAttachment.getLevel();
        args.destination.slice = dstColorAttachment.getLayer();

        mContext->blitter->blit(getPendingCommandBuffer(mContext), args, "blitDEPRECATED");
    }
}

void MetalDriver::bindPipeline(PipelineState const& ps) {
    if (UTILS_UNLIKELY(mContext->currentRenderPassAbandoned)) {
        return;
    }
    FILAMENT_CHECK_PRECONDITION(mContext->currentRenderPassEncoder != nullptr)
            << "bindPipeline() without a valid command encoder.";
    DEBUG_LOG("bindPipeline(ps = { program = %d }))\n", ps.program.getId());

    MetalVertexBufferInfo const* const vbi =
            handle_cast<MetalVertexBufferInfo>(ps.vertexBufferInfo);

    auto program = handle_cast<MetalProgram>(ps.program);
    const auto& rs = ps.rasterState;

    // This might block until the shader compilation has finished.
    auto functions = program->getFunctions();

    // If the material debugger is enabled, avoid fatal (or cascading) errors and that can occur
    // during the draw call when the program is invalid. The shader compile error has already been
    // dumped to the console at this point, so it's fine to simply return early.
    if (FILAMENT_ENABLE_MATDBG && UTILS_UNLIKELY(!functions)) {
        mContext->validPipelineBound = false;
        return;
    }

    functions.validate();

    auto [fragment, vertex] = functions.getRasterFunctions();

    // Pipeline state
    MetalRenderTarget* const rt = mContext->currentRenderTarget;
    MTLPixelFormat colorPixelFormat[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT] = { MTLPixelFormatInvalid };
    for (size_t i = 0; i < MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT; i++) {
        const auto& attachment = rt->getDrawColorAttachment(i);
        if (!attachment) {
            continue;
        }
        colorPixelFormat[i] = attachment.getPixelFormat();
        assert_invariant(attachment.getSampleCount() == rt->getSampleCount());
    }
    MTLPixelFormat depthPixelFormat = MTLPixelFormatInvalid;
    const auto& depthAttachment = rt->getDepthAttachment();
    if (depthAttachment) {
        depthPixelFormat = depthAttachment.getPixelFormat();
        assert_invariant(depthAttachment.getSampleCount() == rt->getSampleCount());
    }
    MTLPixelFormat stencilPixelFormat = MTLPixelFormatInvalid;
    const auto& stencilAttachment = rt->getStencilAttachment();
    if (stencilAttachment) {
        stencilPixelFormat = stencilAttachment.getPixelFormat();
        assert_invariant(isMetalFormatStencil(stencilPixelFormat));
        assert_invariant(stencilAttachment.getSampleCount() == rt->getSampleCount());
    }
    MetalPipelineState const pipelineState {
        .vertexFunction = vertex,
        .fragmentFunction = fragment,
        .vertexDescription = vbi->vertexDescription,
        .colorAttachmentPixelFormat = {
            colorPixelFormat[0],
            colorPixelFormat[1],
            colorPixelFormat[2],
            colorPixelFormat[3],
            colorPixelFormat[4],
            colorPixelFormat[5],
            colorPixelFormat[6],
            colorPixelFormat[7]
        },
        .depthAttachmentPixelFormat = depthPixelFormat,
        .stencilAttachmentPixelFormat = stencilPixelFormat,
        .sampleCount = rt->getSampleCount(),
        .blendState = BlendState {
            .alphaBlendOperation = getMetalBlendOperation(rs.blendEquationAlpha),
            .rgbBlendOperation = getMetalBlendOperation(rs.blendEquationRGB),
            .destinationAlphaBlendFactor = getMetalBlendFactor(rs.blendFunctionDstAlpha),
            .destinationRGBBlendFactor = getMetalBlendFactor(rs.blendFunctionDstRGB),
            .sourceAlphaBlendFactor = getMetalBlendFactor(rs.blendFunctionSrcAlpha),
            .sourceRGBBlendFactor = getMetalBlendFactor(rs.blendFunctionSrcRGB),
            .blendingEnabled = rs.hasBlending(),
        },
        .colorWrite = rs.colorWrite,
        .alphaToCoverage = rs.alphaToCoverage
    };
    mContext->pipelineState.updateState(pipelineState);
    if (mContext->pipelineState.stateChanged()) {
        id<MTLRenderPipelineState> pipeline =
                mContext->pipelineStateCache.getOrCreateState(pipelineState);
        assert_invariant(pipeline != nil);
        [mContext->currentRenderPassEncoder setRenderPipelineState:pipeline];
    }

    // Cull mode
    MTLCullMode cullMode = getMetalCullMode(rs.culling);
    mContext->cullModeState.updateState(cullMode);
    if (mContext->cullModeState.stateChanged()) {
        [mContext->currentRenderPassEncoder setCullMode:cullMode];
    }

    // Front face winding
    MTLWinding winding = rs.inverseFrontFaces ? MTLWindingClockwise : MTLWindingCounterClockwise;
    mContext->windingState.updateState(winding);
    if (mContext->windingState.stateChanged()) {
        [mContext->currentRenderPassEncoder setFrontFacingWinding:winding];
    }

    // depth clip mode
    if (mContext->supportsDepthClamp) {
        MTLDepthClipMode depthClipMode = rs.depthClamp ? MTLDepthClipModeClamp : MTLDepthClipModeClip;
        mContext->depthClampState.updateState(depthClipMode);
        if (mContext->depthClampState.stateChanged()) {
            [mContext->currentRenderPassEncoder setDepthClipMode:depthClipMode];
        }
    }

    // Set the depth-stencil state, if a state change is needed.
    DepthStencilState depthState;
    if (depthAttachment) {
        depthState.depthCompare = getMetalCompareFunction(rs.depthFunc);
        depthState.depthWriteEnabled = rs.depthWrite;
    }
    if (stencilAttachment) {
        const auto& ss = ps.stencilState;

        auto& front = depthState.front;
        front.stencilCompare = getMetalCompareFunction(ss.front.stencilFunc);
        front.stencilOperationStencilFail = getMetalStencilOperation(ss.front.stencilOpStencilFail);
        front.stencilOperationDepthFail = getMetalStencilOperation(ss.front.stencilOpDepthFail);
        front.stencilOperationDepthStencilPass =
                getMetalStencilOperation(ss.front.stencilOpDepthStencilPass);
        front.readMask = ss.front.readMask;
        front.writeMask = ss.front.writeMask;

        auto& back = depthState.back;
        back.stencilCompare = getMetalCompareFunction(ss.back.stencilFunc);
        back.stencilOperationStencilFail = getMetalStencilOperation(ss.back.stencilOpStencilFail);
        back.stencilOperationDepthFail = getMetalStencilOperation(ss.back.stencilOpDepthFail);
        back.stencilOperationDepthStencilPass =
                getMetalStencilOperation(ss.back.stencilOpDepthStencilPass);
        back.readMask = ss.back.readMask;
        back.writeMask = ss.back.writeMask;

        depthState.stencilWriteEnabled = ss.stencilWrite;
        [mContext->currentRenderPassEncoder setStencilFrontReferenceValue:ss.front.ref
                                                       backReferenceValue:ss.back.ref];
    }
    mContext->depthStencilState.updateState(depthState);
    if (mContext->depthStencilState.stateChanged()) {
        id<MTLDepthStencilState> state =
                mContext->depthStencilStateCache.getOrCreateState(depthState);
        assert_invariant(state != nil);
        [mContext->currentRenderPassEncoder setDepthStencilState:state];
    }

    if (ps.polygonOffset.constant != mContext->currentPolygonOffset.constant ||
        ps.polygonOffset.slope != mContext->currentPolygonOffset.slope) {
        [mContext->currentRenderPassEncoder setDepthBias:ps.polygonOffset.constant
                                              slopeScale:ps.polygonOffset.slope
                                                   clamp:0.0];
        mContext->currentPolygonOffset = ps.polygonOffset;
    }

    mContext->validPipelineBound = true;
}

void MetalDriver::bindRenderPrimitive(Handle<HwRenderPrimitive> rph) {
    if (UTILS_UNLIKELY(mContext->currentRenderPassAbandoned)) {
        return;
    }
    FILAMENT_CHECK_PRECONDITION(mContext->currentRenderPassEncoder != nullptr)
            << "bindRenderPrimitive() without a valid command encoder.";

    // Bind the user vertex buffers.
    MetalBuffer* vertexBuffers[MAX_VERTEX_BUFFER_COUNT] = {};
    size_t vertexBufferOffsets[MAX_VERTEX_BUFFER_COUNT] = {};
    size_t maxBufferIndex = 0;

    MetalRenderPrimitive const* const primitive = handle_cast<MetalRenderPrimitive>(rph);
    MetalVertexBufferInfo const* const vbi =
            handle_cast<MetalVertexBufferInfo>(primitive->vertexBuffer->vbih);

    mContext->currentRenderPrimitive = rph;

    auto vb = primitive->vertexBuffer;
    for (auto m : vbi->bufferMapping) {
        assert_invariant(
                m.bufferArgumentIndex >= USER_VERTEX_BUFFER_BINDING_START &&
                m.bufferArgumentIndex < USER_VERTEX_BUFFER_BINDING_START + MAX_VERTEX_BUFFER_COUNT);
        size_t const vertexBufferIndex = m.bufferArgumentIndex - USER_VERTEX_BUFFER_BINDING_START;
        vertexBuffers[vertexBufferIndex] = vb->buffers[m.sourceBufferIndex];
        maxBufferIndex = std::max(maxBufferIndex, vertexBufferIndex);
    }

    // For attribute-less primitives `vbi->bufferMapping` is empty, in which case the loop above
    // never runs. Don't bind a phantom buffer in that case (would otherwise be a 1-slot bind of
    // a nil pointer).
    if (UTILS_LIKELY(!vbi->bufferMapping.empty())) {
        const auto bufferCount = maxBufferIndex + 1;
        MetalBuffer::bindBuffers(getPendingCommandBuffer(mContext),
                mContext->currentRenderPassEncoder, USER_VERTEX_BUFFER_BINDING_START,
                MetalBuffer::Stage::VERTEX, vertexBuffers, vertexBufferOffsets, bufferCount);
    }

    // Bind the zero buffer, used for missing vertex attributes.
    static const char bytes[16] = { 0 };
    [mContext->currentRenderPassEncoder setVertexBytes:bytes
                                                length:16
                                               atIndex:ZERO_VERTEX_BUFFER_BINDING];
}

void MetalDriver::bindDescriptorSet(
        backend::DescriptorSetHandle dsh,
        backend::descriptor_set_t set,
        backend::DescriptorSetOffsetArray&& offsets) {

    if (UTILS_UNLIKELY(!dsh)) {
        DEBUG_LOG("bindDescriptorSet(dsh = null, set = %d, offsets = [])\n", set);
        mContext->currentDescriptorSets[set] = nullptr;
        mContext->vertexDescriptorBindings.setBuffer(nil, 0, set);
        mContext->fragmentDescriptorBindings.setBuffer(nil, 0, set);
        mContext->dynamicOffsets.setOffsets(set, nullptr, 0);
        return;
    }

    auto descriptorSet = handle_cast<MetalDescriptorSet>(dsh);
    const size_t dynamicBindings = descriptorSet->layout->getDynamicOffsetCount();
    utils::FixedCapacityVector<size_t> offsetsVector(dynamicBindings, 0);
#if FILAMENT_METAL_DEBUG_LOG == 1
    printf("[METAL DEBUG] bindDescriptorSet(dsh = %d, set = %d, offsets = [", dsh.getId(), set);
    for (size_t i = 0; i < dynamicBindings; i++) {
        printf("%d", offsets[i]);
        if (i < dynamicBindings - 1) {
            printf(", ");
        }

        offsetsVector[i] = offsets[i];
    }
    printf("])\n");
#endif

    // Bind the descriptor set.
    mContext->currentDescriptorSets[set] = descriptorSet;
    mContext->vertexDescriptorBindings.setBuffer(
            descriptorSet->finalizeAndGetBuffer(this, ShaderStage::VERTEX), 0, set);
    mContext->fragmentDescriptorBindings.setBuffer(
            descriptorSet->finalizeAndGetBuffer(this, ShaderStage::FRAGMENT), 0, set);
    mContext->dynamicOffsets.setOffsets(set, offsets.data(), dynamicBindings);

    // If we're inside a render pass, we should also finalize the descriptor set and update the
    // argument buffers. Otherwise, we'll do this the next time we enter a render pass.
    if (isInRenderPass(mContext)) {
        auto found = mContext->finalizedDescriptorSets.find(descriptorSet);
        if (found == mContext->finalizedDescriptorSets.end()) {
            descriptorSet->finalize(this);
            mContext->finalizedDescriptorSets.insert(descriptorSet);
        }
        mContext->vertexDescriptorBindings.bindBuffers(
                mContext->currentRenderPassEncoder, DESCRIPTOR_SET_BINDING_START);
        mContext->fragmentDescriptorBindings.bindBuffers(
                mContext->currentRenderPassEncoder, DESCRIPTOR_SET_BINDING_START);
    }
}

void MetalDriver::draw2(uint32_t indexOffset, uint32_t indexCount, uint32_t instanceCount) {
    if (UTILS_UNLIKELY(mContext->currentRenderPassAbandoned)) {
        return;
    }

    FILAMENT_CHECK_PRECONDITION(mContext->currentRenderPassEncoder != nullptr)
            << "draw() without a valid command encoder.";
    DEBUG_LOG("draw2(...)\n");

    if (FILAMENT_ENABLE_MATDBG && UTILS_UNLIKELY(!mContext->validPipelineBound)) {
        return;
    }

    // Bind the offset data.
    if (UTILS_UNLIKELY(mContext->dynamicOffsets.isDirty())) {
        const auto [size, data] = mContext->dynamicOffsets.getOffsets();
        if (size > 0) {
            [mContext->currentRenderPassEncoder setFragmentBytes:data
                                                          length:size * sizeof(uint32_t)
                                                         atIndex:DYNAMIC_OFFSET_BINDING];
            [mContext->currentRenderPassEncoder setVertexBytes:data
                                                        length:size * sizeof(uint32_t)
                                                       atIndex:DYNAMIC_OFFSET_BINDING];
        }
        mContext->dynamicOffsets.setDirty(false);
    }

    // Update push constants.
    for (size_t i = 0; i < Program::SHADER_TYPE_COUNT; i++) {
        auto& pushConstants = mContext->currentPushConstants[i];
        if (UTILS_UNLIKELY(pushConstants.isDirty())) {
            pushConstants.setBytes(mContext->currentRenderPassEncoder, static_cast<ShaderStage>(i));
        }
    }

    auto primitive = handle_cast<MetalRenderPrimitive>(mContext->currentRenderPrimitive);

    MetalIndexBuffer* indexBuffer = primitive->indexBuffer;

    id<MTLBuffer> metalIndexBuffer = indexBuffer->buffer.getGpuBufferForDraw();
    [mContext->currentRenderPassEncoder drawIndexedPrimitives:getMetalPrimitiveType(primitive->type)
                                                   indexCount:indexCount
                                                    indexType:getIndexType(indexBuffer->elementSize)
                                                  indexBuffer:metalIndexBuffer
                                            indexBufferOffset:indexOffset * primitive->indexBuffer->elementSize
                                                instanceCount:instanceCount];
}

void MetalDriver::drawArrays(uint32_t vertexOffset, uint32_t vertexCount,
        uint32_t instanceCount) {
    if (UTILS_UNLIKELY(mContext->currentRenderPassAbandoned)) {
        return;
    }

    FILAMENT_CHECK_PRECONDITION(mContext->currentRenderPassEncoder != nullptr)
            << "drawArrays() without a valid command encoder.";
    DEBUG_LOG("drawArrays(...)\n");

    if (FILAMENT_ENABLE_MATDBG && UTILS_UNLIKELY(!mContext->validPipelineBound)) {
        return;
    }

    // Bind the offset data.
    if (UTILS_UNLIKELY(mContext->dynamicOffsets.isDirty())) {
        const auto [size, data] = mContext->dynamicOffsets.getOffsets();
        if (size > 0) {
            [mContext->currentRenderPassEncoder setFragmentBytes:data
                                                          length:size * sizeof(uint32_t)
                                                         atIndex:DYNAMIC_OFFSET_BINDING];
            [mContext->currentRenderPassEncoder setVertexBytes:data
                                                        length:size * sizeof(uint32_t)
                                                       atIndex:DYNAMIC_OFFSET_BINDING];
        }
        mContext->dynamicOffsets.setDirty(false);
    }

    // Update push constants.
    for (size_t i = 0; i < Program::SHADER_TYPE_COUNT; i++) {
        auto& pushConstants = mContext->currentPushConstants[i];
        if (UTILS_UNLIKELY(pushConstants.isDirty())) {
            pushConstants.setBytes(mContext->currentRenderPassEncoder, static_cast<ShaderStage>(i));
        }
    }

    auto primitive = handle_cast<MetalRenderPrimitive>(mContext->currentRenderPrimitive);
    [mContext->currentRenderPassEncoder drawPrimitives:getMetalPrimitiveType(primitive->type)
                                           vertexStart:vertexOffset
                                           vertexCount:vertexCount
                                         instanceCount:instanceCount];
}

void MetalDriver::draw(PipelineState ps, Handle<HwRenderPrimitive> rph,
        uint32_t const indexOffset, uint32_t const indexCount, uint32_t const instanceCount) {
    if (UTILS_UNLIKELY(mContext->currentRenderPassAbandoned)) {
        return;
    }
    MetalRenderPrimitive const* const rp = handle_cast<MetalRenderPrimitive>(rph);
    ps.primitiveType = rp->type;
    ps.vertexBufferInfo = rp->vertexBuffer->vbih;
    bindPipeline(ps);
    bindRenderPrimitive(rph);
    draw2(indexOffset, indexCount, instanceCount);
}

void MetalDriver::dispatchCompute(Handle<HwProgram> program, math::uint3 workGroupCount) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "dispatchCompute must be called outside of a render pass.";

    auto mtlProgram = handle_cast<MetalProgram>(program);

    // This might block until the shader compilation has finished.
    auto functions = mtlProgram->getFunctions();

    // If the material debugger is enabled, avoid fatal (or cascading) errors and that can occur
    // during the draw call when the program is invalid. The shader compile error has already been
    // dumped to the console at this point, so it's fine to simply return early.
    if (FILAMENT_ENABLE_MATDBG && UTILS_UNLIKELY(!functions)) {
        return;
    }

    auto compute = functions.getComputeFunction();

    assert_invariant(bool(functions) && compute);

    id<MTLComputeCommandEncoder> computeEncoder =
            [getPendingCommandBuffer(mContext) computeCommandEncoder];

    NSError* error = nil;
    id<MTLComputePipelineState> computePipelineState =
            [mContext->device newComputePipelineStateWithFunction:compute
                                                            error:&error];
    if (error) {
        auto description = [error.localizedDescription cStringUsingEncoding:NSUTF8StringEncoding];
        LOG(ERROR) << description;
    }
    FILAMENT_CHECK_POSTCONDITION(computePipelineState != nil)
            << "Unable to create Metal compute pipeline state.";

    [computeEncoder setComputePipelineState:computePipelineState];

    MTLSize threadgroupsPerGrid = MTLSizeMake(workGroupCount.x, workGroupCount.y, workGroupCount.z);
    // FIXME: the threadgroup size should be specified in the Program
    MTLSize threadsPerThreadgroup = MTLSizeMake(16u, 1u, 1u);
    [computeEncoder dispatchThreadgroups:threadgroupsPerGrid
                   threadsPerThreadgroup:threadsPerThreadgroup];

    [computeEncoder endEncoding];
}

void MetalDriver::scissor(Viewport scissorBox) {
    // Set scissor-rectangle.
    // In order to do this, we compute the intersection between:
    //  1. the scissor rectangle
    //  2. the render target attachment dimensions (important, as the scissor can't be set larger)
    // fmax/min are used below to guard against NaN and because the MTLViewport/MTLRegion
    // coordinates are doubles.
    MTLRegion scissor = mContext->currentRenderTarget->getRegionFromClientRect(scissorBox);
    const float sleft = scissor.origin.x, sright = scissor.origin.x + scissor.size.width;
    const float stop = scissor.origin.y, sbottom = scissor.origin.y + scissor.size.height;

    // Attachment extent
    const auto attachmentSize = mContext->currentRenderTarget->getAttachmentSize();
    const float aleft = 0.0f, atop = 0.0f;
    const float aright = static_cast<float>(attachmentSize.x);
    const float abottom = static_cast<float>(attachmentSize.y);

    const auto left   = std::fmax(sleft, aleft);
    const auto right  = std::fmin(sright, aright);
    const auto top    = std::fmax(stop, atop);
    const auto bottom = std::fmin(sbottom, abottom);

    MTLScissorRect scissorRect = {
            .x      = static_cast<NSUInteger>(left),
            .y      = static_cast<NSUInteger>(top),
            .width  = static_cast<NSUInteger>(right  - left),
            .height = static_cast<NSUInteger>(bottom - top)
    };

    auto& srs = mContext->scissorRectState;
    srs.updateState(scissorRect);
    if (srs.stateChanged()) {
        [mContext->currentRenderPassEncoder setScissorRect:scissorRect];
    }
}

void MetalDriver::beginTimerQuery(Handle<HwTimerQuery> tqh) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "beginTimerQuery must be called outside of a render pass.";
    auto* tq = handle_cast<MetalTimerQuery>(tqh);
    mContext->timerQueryImpl->beginTimeElapsedQuery(tq);
}

void MetalDriver::endTimerQuery(Handle<HwTimerQuery> tqh) {
    FILAMENT_CHECK_PRECONDITION(!isInRenderPass(mContext))
            << "endTimerQuery must be called outside of a render pass.";
    auto* tq = handle_cast<MetalTimerQuery>(tqh);
    mContext->timerQueryImpl->endTimeElapsedQuery(tq);
}

void MetalDriver::resetState(int) {
}

void MetalDriver::runAtNextTick(const std::function<void()>& fn) noexcept {
    mTickOps.push_back(fn);
}

void MetalDriver::executeTickOps() noexcept {
    std::vector<std::function<void()>> ops;
    std::swap(ops, mTickOps);
    for (const auto& f : ops) {
        f();
    }
}

void MetalDriver::executeAfterCurrentCommandBufferCompletes(utils::Invocable<void()>&& fn) noexcept {
    mDeferredTasks.emplace_back(mContext->pendingCommandBufferId, std::move(fn));
}

void MetalDriver::executeDeferredOps() noexcept {
    for (; !mDeferredTasks.empty(); mDeferredTasks.pop_front()) {
        const auto& task = mDeferredTasks.front();
        if (task.commandBufferId <= mContext->latestCompletedCommandBufferId) {
            task.fn();
        } else {
            break;
        }
    }
}

MemoryMappedBufferHandle MetalDriver::mapBufferS() noexcept {
    return alloc_handle<MetalMemoryMappedBuffer>();
}

void MetalDriver::mapBufferR(MemoryMappedBufferHandle mmbh,
        BufferObjectHandle boh, size_t offset,
        size_t size, MapBufferAccessFlags access, utils::ImmutableCString&& tag) {
    assert_invariant(boh);
    MetalBufferObject* bo = mHandleAllocator.handle_cast<MetalBufferObject*>(boh);
    assert_invariant(bo);
    construct_handle<MetalMemoryMappedBuffer>(mmbh, bo, offset, size, access);
    mHandleAllocator.associateTagToHandle(mmbh.getId(), std::move(tag));
}

void MetalDriver::unmapBuffer(MemoryMappedBufferHandle mmbh) {
    if (UTILS_UNLIKELY(!mmbh)) {
        return;
    }

    auto* mmb = handle_cast<MetalMemoryMappedBuffer>(mmbh);
    mmb->unmap();
    destruct_handle<MetalMemoryMappedBuffer>(mmbh);
}

void MetalDriver::copyToMemoryMappedBuffer(MemoryMappedBufferHandle mmbh, size_t offset,
        BufferDescriptor&& data) {
    auto* mmb = handle_cast<MetalMemoryMappedBuffer>(mmbh);
    mmb->copy(*this, offset, std::move(data));
}

void MetalDriver::queueCommandAsyncR(AsyncCallId jobId, utils::Invocable<void()>&& command,
        CallbackHandler* handler, AsyncCallback const callback, void* user) {
    assert_invariant(getJobQueue());
    getJobQueue()->push(
            [command = std::move(command),
                    completion = AsyncCompletion(this, handler, callback, user)]() mutable {
                if (command) {
                    command();
                }
                completion.schedule(AsyncCallStatus::COMPLETED);
            },
            jobId);
}

bool MetalDriver::cancelAsyncJob(AsyncCallId jobId) {
    assert_invariant(getJobQueue());
    return getJobQueue()->cancel(jobId);
}

// explicit instantiation of the Dispatcher
template class ConcreteDispatcher<MetalDriver>;

} // namespace backend
} // namespace filament
