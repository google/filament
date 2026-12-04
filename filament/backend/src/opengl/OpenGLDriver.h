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

#ifndef TNT_FILAMENT_BACKEND_OPENGL_OPENGLDRIVER_H
#define TNT_FILAMENT_BACKEND_OPENGL_OPENGLDRIVER_H

#include "DriverBase.h"
#include "OpenGLContext.h"
#include "OpenGLDriverBase.h"
#include "OpenGLTimerQuery.h"
#include "GLBufferObject.h"
#include "GLDescriptorSet.h"
#include "GLDescriptorSetLayout.h"
#include "GLMemoryMappedBuffer.h"
#include "GLTexture.h"
#include "JobQueue.h"
#include "ShaderCompilerService.h"
#include <utils/Mutex.h>

#include <backend/AcquiredImage.h>
#include <backend/CallbackHandler.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PipelineState.h>
#include <backend/Platform.h>
#include <backend/Program.h>
#include <backend/TargetBufferInfo.h>

#include "private/backend/Driver.h"
#include "private/backend/HandleAllocator.h"

#include <utils/bitset.h>
#include <utils/FixedCapacityVector.h>
#include <utils/compiler.h>
#include <utils/CString.h>
#include <utils/ImmutableCString.h>
#include <utils/debug.h>

#include <math/vec4.h>

#include <tsl/robin_map.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#include <unordered_map>

#include <stddef.h>
#include <stdint.h>

#ifndef FILAMENT_OPENGL_HANDLE_ARENA_SIZE_IN_MB
#    define FILAMENT_OPENGL_HANDLE_ARENA_SIZE_IN_MB 4
#endif

namespace filament::backend {

class OpenGLPlatform;
class OpenGLState;
class PixelBufferDescriptor;
struct TargetBufferInfo;
class OpenGLProgram;
class TimerQueryFactoryInterface;
struct PushConstantBundle;

class OpenGLDriver final : public OpenGLDriverBase {
    inline explicit OpenGLDriver(OpenGLPlatform* platform,
            const Platform::DriverConfig& driverConfig) noexcept;
    ~OpenGLDriver() noexcept override;
    Dispatcher getDispatcher() const noexcept override;
    void execute(std::function<void(void)> const& fn) final;

public:
    static OpenGLDriver* create(OpenGLPlatform* platform, void* sharedGLContext,
            const Platform::DriverConfig& driverConfig) noexcept;

    class DebugMarker {
        UTILS_UNUSED OpenGLDriver& driver;
    public:
        DebugMarker(OpenGLDriver& driver, const char* string) noexcept;
        ~DebugMarker() noexcept;
    };

    // OpenGLDriver specific fields

    struct GLSwapChain : public HwSwapChain {
        using HwSwapChain::HwSwapChain;
        TargetBufferFlags attachments{};
        bool rec709 = false;
        struct {
            CallbackHandler* handler = nullptr;
            std::shared_ptr<FrameScheduledCallback> callback = nullptr;
        } frameScheduled;
    };

    struct GLVertexBufferInfo : public HwVertexBufferInfo {
        GLVertexBufferInfo() noexcept = default;
        GLVertexBufferInfo(uint8_t bufferCount, uint8_t attributeCount,
                AttributeArray const& attributes)
                : HwVertexBufferInfo(bufferCount, attributeCount),
                  attributes(attributes) {
        }
        AttributeArray attributes;
    };

    struct GLVertexBuffer : public HwVertexBuffer {
        GLVertexBuffer() noexcept = default;
        GLVertexBuffer(uint32_t vertexCount, Handle<HwVertexBufferInfo> vbih, bool async = false)
                : HwVertexBuffer(vertexCount, async), vbih(vbih) {
        }
        Handle<HwVertexBufferInfo> vbih;
        struct {
            // 4 * MAX_VERTEX_ATTRIBUTE_COUNT bytes
            std::array<GLuint, MAX_VERTEX_ATTRIBUTE_COUNT> buffers{};
        } gl;
    };

    struct GLIndexBuffer : public HwIndexBuffer {
        using HwIndexBuffer::HwIndexBuffer;
        struct {
            GLuint buffer{};
        } gl;
    };

    struct GLRenderPrimitive : public HwRenderPrimitive {
        using HwRenderPrimitive::HwRenderPrimitive;
        OpenGLContext::RenderPrimitive gl;
        Handle<HwVertexBufferInfo> vbih;
    };

    using GLBufferObject = filament::backend::GLBufferObject;

    using GLTexture = filament::backend::GLTexture;

    using GLTimerQuery = filament::backend::GLTimerQuery;

    using GLDescriptorSetLayout = filament::backend::GLDescriptorSetLayout;

    using GLDescriptorSet = filament::backend::GLDescriptorSet;

    using GLMemoryMappedBuffer = filament::backend::GLMemoryMappedBuffer;

    struct GLStream : public HwStream {
        using HwStream::HwStream;
        struct Info {
            GLuint width = 0;
            GLuint height = 0;
        };
        /*
         * The fields below are accessed from the main application thread
         * (not the GL thread)
         */
        struct {
            int64_t timestamp = 0;
            uint8_t cur = 0;
            AcquiredImage acquired;
            AcquiredImage pending;
            math::mat3f transform;
        } user_thread;

         math::mat3f transform;
    };

    // Cached classification of each color attachment's clear semantics. Computed once when the
    // attachment is bound to the render target and used on the clear path.
    enum class ColorClearKind : uint8_t { Float, SignedInt, UnsignedInt };

    struct GLRenderTarget : public HwRenderTarget {
        using HwRenderTarget::HwRenderTarget;
        struct {
            // field ordering to optimize size on 64-bits
            GLTexture* color[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT];
            GLTexture* depth;
            GLTexture* stencil;
            GLuint fbo = 0;
            mutable GLuint fbo_read = 0;
            mutable TargetBufferFlags resolve = TargetBufferFlags::NONE; // attachments in fbo_draw to resolve
            ColorClearKind colorClearKind[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT] = {};
            uint8_t samples = 1;
            bool isDefault = false;
        } gl;
        TargetBufferFlags targets = {};
    };

    struct GLFence : public HwFence {
        using HwFence::HwFence;
        struct State {
            FenceStatus status{ FenceStatus::TIMEOUT_EXPIRED };
        };
        std::shared_ptr<State> state{ std::make_shared<State>() };
    };

    // Note: named "GLSyncFence" to avoid confusion with the GL handle,
    // "GLsync" (lowercase S)
    struct GLSyncFence : public HwSync {
        struct CallbackData {
            CallbackHandler* handler;
            Platform::SyncCallback cb;
            Platform::Sync* sync;
            void* userData;
        };
        utils::Mutex lock;
        std::vector<std::unique_ptr<CallbackData>> conversionCallbacks;
    };

    OpenGLDriver(OpenGLDriver const&) = delete;
    OpenGLDriver& operator=(OpenGLDriver const&) = delete;

    using DriverBase::scheduleDestroy;

private:
    OpenGLPlatform& mPlatform;
    OpenGLContext mContext;
    OpenGLState* mBackendState = nullptr; // owned by backend thread
    OpenGLState* mWorkerState = nullptr;  // owned by worker thread (initialized for async mode)
    ShaderCompilerService mShaderCompilerService;

    friend class TimerQueryFactory;
    friend class TimerQueryNativeFactory;
    OpenGLContext& getContext() noexcept { return mContext; }
    OpenGLState& getBackendState() const noexcept {
        // mBackendState should always be available.
        assert_invariant(mBackendState);
        return *mBackendState;
    }
    OpenGLState& getWorkerState() const noexcept {
        // mWorkerState should be available only when the asynchronous mode is enabled.
        // Ideally, this method should be called within asynchronous jobs.
        assert_invariant(mWorkerState);
        return *mWorkerState;
    }
    // Call only from async jobs. Reading mWorkerState elsewhere races with the worker's init.
    void syncIfSharedContext() noexcept;

    // Call only from the backend thread.
    void waitIfWorkerSyncPending() noexcept;
    void deleteLastWorkerSync() noexcept;

    ShaderCompilerService& getShaderCompilerService() noexcept {
        return mShaderCompilerService;
    }

    ShaderModel getShaderModel() const noexcept override;
    utils::FixedCapacityVector<ShaderLanguage> getShaderLanguages(
            ShaderLanguage preferredLanguage) const noexcept override;

    /*
     * OpenGLDriver interface
     */

    utils::CString getVendorString() const noexcept override {
        return utils::CString{ mContext.vendor };
    }

    utils::CString getRendererString() const noexcept override {
        return utils::CString{ mContext.renderer };
    }

    utils::CString getVersionString() const noexcept override {
        return utils::CString{ mContext.version };
    }

    JobQueue* getJobQueue() const noexcept { return mJobQueue.get(); }
    JobWorker* getJobWorker() const noexcept { return mJobWorker.get(); }

    template<typename T>
    friend class ConcreteDispatcher;

#define DECL_DRIVER_API(methodName, paramsDecl, params) \
    UTILS_ALWAYS_INLINE inline void methodName(paramsDecl);

#define DECL_DRIVER_API_SYNCHRONOUS(RetType, methodName, paramsDecl, params) \
    RetType methodName(paramsDecl) override;

#define DECL_DRIVER_API_RETURN(RetType, methodName, paramsDecl, params) \
    RetType methodName##S() noexcept override; \
    UTILS_ALWAYS_INLINE inline void methodName##R(RetType, paramsDecl);

#include "private/backend/DriverAPI.inc"

    // Memory management...

    // See also the explicit template instantiation in HandleAllocator.cpp
    HandleAllocatorGL mHandleAllocator;

    template<typename D, typename ... ARGS>
    Handle<D> initHandle(ARGS&& ... args) {
        return mHandleAllocator.allocateAndConstruct<D>(std::forward<ARGS>(args) ...);
    }

    template<typename D, typename B, typename ... ARGS>
    std::enable_if_t<std::is_base_of_v<B, D>, D>*
    construct(Handle<B> const& handle, ARGS&& ... args) {
        return mHandleAllocator.destroyAndConstruct<D, B>(handle, std::forward<ARGS>(args) ...);
    }

    template<typename B, typename D,
            typename = std::enable_if_t<std::is_base_of_v<B, D>, D>>
    void destruct(Handle<B>& handle, D const* p) noexcept {
        return mHandleAllocator.deallocate(handle, p);
    }

    template<typename Dp, typename B>
    std::enable_if_t<
            std::is_pointer_v<Dp> &&
            std::is_base_of_v<B, std::remove_pointer_t<Dp>>, Dp>
    handle_cast(Handle<B>& handle) {
        return mHandleAllocator.handle_cast<Dp, B>(handle);
    }

    template<typename B>
    bool is_valid(Handle<B>& handle) {
        return mHandleAllocator.is_valid(handle);
    }

    template<typename Dp, typename B>
    std::enable_if_t<
            std::is_pointer_v<Dp> &&
            std::is_base_of_v<B, std::remove_pointer_t<Dp>>, Dp>
    handle_cast(Handle<B> const& handle) {
        return mHandleAllocator.handle_cast<Dp, B>(handle);
    }

    friend class OpenGLProgram;
    friend class ShaderCompilerService;

    /* Extension management... */

    using MustCastToRightType = void (*)();
    using GetProcAddressType = MustCastToRightType (*)(const char* name);
    GetProcAddressType getProcAddress = nullptr;

    /* Misc... */

    void updateVertexArrayObject(GLRenderPrimitive* rp, GLVertexBuffer const* vb);

    void framebufferTexture(TargetBufferInfo const& binfo,
            GLRenderTarget const* rt, GLenum attachment, uint8_t layerCount) noexcept;

    void setRasterState(RasterState rs) noexcept;

    void setStencilState(StencilState ss) noexcept;

    void setTextureData(OpenGLState& gl, GLTexture const* t,
            uint32_t level,
            uint32_t xoffset, uint32_t yoffset, uint32_t zoffset,
            uint32_t width, uint32_t height, uint32_t depth,
            PixelBufferDescriptor&& p);

    void setCompressedTextureData(OpenGLState& gl, GLTexture const* t,
            uint32_t level,
            uint32_t xoffset, uint32_t yoffset, uint32_t zoffset,
            uint32_t width, uint32_t height, uint32_t depth,
            PixelBufferDescriptor&& p);

    void renderBufferStorage(GLuint rbo, GLenum internalformat, uint32_t width,
            uint32_t height, uint8_t samples) const noexcept;

    void textureStorage(OpenGLState& gl, GLTexture* t, uint32_t width, uint32_t height,
            uint32_t depth, bool useProtectedMemory) noexcept;

    /* State tracking GL wrappers... */

           void bindTexture(GLuint unit, GLTexture const* t) noexcept;
           void bindSampler(GLuint unit, GLuint sampler) noexcept;
    inline bool useProgram(OpenGLProgram* p) noexcept;

    enum class ResolveAction { LOAD, STORE };
    void resolvePass(ResolveAction action, GLRenderTarget const* rt,
            TargetBufferFlags discardFlags) noexcept;

    using AttachmentArray = std::array<GLenum, MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT + 2>;
    static GLsizei getAttachments(AttachmentArray& attachments, TargetBufferFlags buffers,
            bool isDefaultFramebuffer) noexcept;

    // Common methods
    void readPixelsFromBoundFramebuffer(uint32_t x, uint32_t y, uint32_t width, uint32_t height,
            PixelBufferDescriptor&& p);
    void createTextureCommon(OpenGLState& gl, Handle<HwTexture> th, SamplerType target, uint8_t levels,
            TextureFormat format, uint8_t samples, uint32_t width, uint32_t height, uint32_t depth,
            TextureUsage usage, utils::ImmutableCString&& tag);
    void update3DImageCommon(OpenGLState& gl, Handle<HwTexture> th,
            uint32_t level, uint32_t xoffset, uint32_t yoffset, uint32_t zoffset,
            uint32_t width, uint32_t height, uint32_t depth,
            PixelBufferDescriptor&& data);
    void ensureTextureRef(GLTexture const* src);
    void createTextureViewSwizzleCommon(Handle<HwTexture> th, Handle<HwTexture> srch,
            TextureSwizzle r, TextureSwizzle g, TextureSwizzle b,
            TextureSwizzle a, utils::ImmutableCString&& tag);
    void importTextureCommon(OpenGLState& gl, Handle<HwTexture> th, intptr_t id, SamplerType target, uint8_t levels,
            TextureFormat format, uint8_t samples, uint32_t width, uint32_t height, uint32_t depth,
            TextureUsage usage, utils::ImmutableCString&& tag);
    void createBufferObjectName(Handle<HwBufferObject> boh, BufferObjectBinding bindingType);
    void createBufferObjectCommon(OpenGLState& gl, Handle<HwBufferObject> boh, uint32_t byteCount,
            BufferObjectBinding bindingType, BufferUsage usage, utils::ImmutableCString&& tag);
    void setVertexBufferObjectCommon(Handle<HwVertexBuffer> vbh, uint32_t index,
            Handle<HwBufferObject> boh);
    void updateBufferObjectCommon(OpenGLState& gl, Handle<HwBufferObject> boh, BufferDescriptor&& bd,
            uint32_t byteOffset);
    void createIndexBufferCommon(OpenGLState& gl, Handle<HwIndexBuffer> ibh, ElementType const elementType,
            uint32_t indexCount, BufferUsage const usage, utils::ImmutableCString&& tag);
    void updateIndexBufferCommon(OpenGLState& gl, Handle<HwIndexBuffer> ibh, BufferDescriptor&& p,
            uint32_t const byteOffset);
    void destroyTextureCommon(OpenGLState& gl, Handle<HwTexture> th);
    void destroyBufferObjectCommon(OpenGLState& gl, Handle<HwBufferObject> boh);
    void destroyIndexBufferCommon(OpenGLState& gl, Handle<HwIndexBuffer> ibh);
    void destroyVertexBufferCommon(Handle<HwVertexBuffer> vbh);

    // state required to represent the current render pass
    Handle<HwRenderTarget> mRenderPassTarget;
    RenderPassParams mRenderPassParams;
    GLboolean mRenderPassColorWrite{};
    GLboolean mRenderPassDepthWrite{};
    GLboolean mRenderPassStencilWrite{};

    GLRenderPrimitive const* mBoundRenderPrimitive = nullptr;
    OpenGLProgram* mBoundProgram = nullptr;
    bool mValidProgram = false;
    utils::bitset8 mInvalidDescriptorSetBindings;
    utils::bitset8 mInvalidDescriptorSetBindingOffsets;
    void updateDescriptors(utils::bitset8 invalidDescriptorSets) noexcept;

    struct {
        DescriptorSetHandle dsh;
        std::array<uint32_t, CONFIG_UNIFORM_BINDING_COUNT> offsets;
#ifndef NDEBUG
        utils::ImmutableCString tag;
#endif
    } mBoundDescriptorSets[MAX_DESCRIPTOR_SET_COUNT] = {};

    void clearWithRasterPipe(TargetBufferFlags clearFlags,
            ClearColorValue const& clearColor, GLfloat depth, GLint stencil) noexcept;

    void setScissor(Viewport const& scissor) noexcept;

    void draw2GLES2(uint32_t indexOffset, uint32_t indexCount, uint32_t instanceCount);

    // ES2 only. Uniform buffer emulation binding points.
    // Atomic because buffer objects can be created either on the driver thread or, when the
    // creation is asynchronous, on the job worker thread.
    std::atomic<GLuint> mLastAssignedEmulatedUboId{ 0 };

    // this must be accessed from the driver thread only
    std::vector<GLTexture*> mTexturesWithStreamsAttached;

    // the must be accessed from the user thread only
    std::vector<GLStream*> mStreamsWithPendingAcquiredImage;

    void attachStream(GLTexture* t, GLStream* stream);
    void detachStream(GLTexture* t) noexcept;
    void replaceStream(GLTexture* t, GLStream* stream) noexcept;
    math::mat3f getStreamTransformMatrix(Handle<HwStream> sh);

#ifndef FILAMENT_SILENCE_NOT_SUPPORTED_BY_ES2
    // tasks executed on the main thread after the fence signaled
    void whenGpuCommandsComplete(const std::function<void()>& fn);
    // When afterFinish is true, the caller has just issued glFinish(), so every fence is known to
    // have signaled even if the context does not report it yet (WebGL only updates sync status
    // between browser tasks), and all pending ops are executed.
    void executeGpuCommandsCompleteOps(bool afterFinish = false) noexcept;
    std::vector<std::pair<GLsync, std::function<void()>>> mGpuCommandCompleteOps;

    void whenFrameComplete(const std::function<void()>& fn);
    std::vector<std::function<void()>> mFrameCompleteOps;

    // Latest fence from the shared worker context, handed off to the backend thread.
    std::atomic<GLsync> mPendingWorkerSync{ nullptr };
    // Backend-owned latest worker fence, deleted on replacement, finish(), or terminate().
    GLsync mLastWorkerSync = nullptr;
    // Bitmask indexed by OpenGLState::contextIndex of backend contexts that waited on mLastWorkerSync.
    uint8_t mLastWorkerSyncWaitedMask = 0;
#endif
    // Triggers backend rebind when the worker falls back to glFinish().
    std::atomic<bool> mPendingWorkerRebind{ false };

    // tasks regularly executed on the main thread at until they return true
    void runEveryNowAndThen(std::function<bool()> fn);
    void executeEveryNowAndThenOps() noexcept;
    std::vector<std::function<bool()>> mEveryNowAndThenOps;

    // for ES2 sRGB support
    GLSwapChain* mCurrentDrawSwapChain = nullptr;
    bool mRec709OutputColorspace = false;

    PushConstantBundle* mCurrentPushConstants = nullptr;
    PipelineLayout::SetLayout mCurrentSetLayout;

    JobQueue::Ptr mJobQueue;
    JobWorker::Ptr mJobWorker;
};

// ------------------------------------------------------------------------------------------------


} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_OPENGL_OPENGLDRIVER_H
