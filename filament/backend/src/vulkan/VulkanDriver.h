/*
 * Copyright (C) 2018 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKANDRIVER_H
#define TNT_FILAMENT_BACKEND_VULKANDRIVER_H

#include "VulkanBlitter.h"
#include "VulkanBufferCache.h"
#include "VulkanConstants.h"
#include "VulkanContext.h"
#include "VulkanFboCache.h"
#include "VulkanHandles.h"
#include "VulkanMemory.h"
#include "VulkanPipelineCache.h"
#include "VulkanQueryManager.h"
#include "VulkanReadPixels.h"
#include "VulkanSamplerCache.h"
#include "VulkanSemaphoreManager.h"
#include "VulkanSmallImagePool.h"
#include "VulkanStagePool.h"
#include "VulkanYcbcrConversionCache.h"
#include "vulkan/VulkanDescriptorSetCache.h"
#include "vulkan/VulkanDescriptorSetLayoutCache.h"
#include "vulkan/VulkanExternalImageManager.h"
#include "vulkan/VulkanStreamedImageManager.h"
#include "vulkan/VulkanPipelineLayoutCache.h"
#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/Definitions.h"

#include "backend/DriverEnums.h"

#include "DriverBase.h"
#include "JobQueue.h"
#include "private/backend/Driver.h"

#include <utils/FixedCapacityVector.h>
#include <utils/Allocator.h>
#include <utils/compiler.h>

namespace test {
struct SkipFrameTestPeer;
} // namespace test

namespace filament::backend {

class VulkanPlatform;

// The maximum number of attachments for any renderpass (color + resolve + depth)
constexpr uint8_t MAX_RENDERTARGET_ATTACHMENT_TEXTURES =
        MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT * 2 + 1;

class VulkanDriver final : public DriverBase {
public:
    static Driver* create(VulkanPlatform* platform, VulkanContext& context,
            Platform::DriverConfig const& driverConfig);

private:
    friend struct ::test::SkipFrameTestPeer;
    template<typename D>
    using resource_ptr = fvkmemory::resource_ptr<D>;

    static constexpr uint8_t MAX_SAMPLER_BINDING_COUNT = Program::SAMPLER_BINDING_COUNT;

    void debugCommandBegin(CommandStream* cmds, bool synchronous,
            const char* methodName) noexcept override;

    VulkanDriver(VulkanPlatform* platform, VulkanContext& context,
            Platform::DriverConfig const& driverConfig);

    ~VulkanDriver() noexcept override;

    Dispatcher getDispatcher() const noexcept final;

    ShaderModel getShaderModel() const noexcept final;
    utils::FixedCapacityVector<ShaderLanguage> getShaderLanguages(
            ShaderLanguage preferredLanguage) const noexcept final;

    template<typename T>
    friend class ConcreteDispatcher;

#define DECL_DRIVER_API(methodName, paramsDecl, params)                                            \
    UTILS_ALWAYS_INLINE inline void methodName(paramsDecl);

#define DECL_DRIVER_API_SYNCHRONOUS(RetType, methodName, paramsDecl, params)                       \
    RetType methodName(paramsDecl) override;

#define DECL_DRIVER_API_RETURN(RetType, methodName, paramsDecl, params)                            \
    RetType methodName##S() noexcept override;                                                     \
    UTILS_ALWAYS_INLINE inline void methodName##R(RetType, paramsDecl);

#include "private/backend/DriverAPI.inc"

    VulkanDriver(VulkanDriver const&) = delete;
    VulkanDriver& operator=(VulkanDriver const&) = delete;

private:
    void collectGarbage();
    void bindPipelineImpl(PipelineState const& pipelineState, VkPipelineLayout pipelineLayout,
            fvkutils::DescriptorSetMask descriptorSetMask);

    // Common methods shared by the synchronous and asynchronous variants of the driver API.
    void createVertexBufferCommon(Handle<HwVertexBuffer> vbh, uint32_t vertexCount,
            Handle<HwVertexBufferInfo> vbih, bool asynchronous, utils::ImmutableCString&& tag);
    void createIndexBufferCommon(Handle<HwIndexBuffer> ibh, ElementType elementType,
            uint32_t indexCount, bool asynchronous, utils::ImmutableCString&& tag);
    void createBufferObjectCommon(Handle<HwBufferObject> boh, uint32_t byteCount,
            BufferObjectBinding bindingType, BufferUsage usage, bool asynchronous,
            utils::ImmutableCString&& tag);
    void createTextureCommon(Handle<HwTexture> th, SamplerType target, uint8_t levels,
            TextureFormat format, uint8_t samples, uint32_t w, uint32_t h, uint32_t depth,
            TextureUsage usage, bool asynchronous, utils::ImmutableCString&& tag);
    void createTextureViewSwizzleCommon(Handle<HwTexture> th, Handle<HwTexture> srch,
            backend::TextureSwizzle r, backend::TextureSwizzle g, backend::TextureSwizzle b,
            backend::TextureSwizzle a, utils::ImmutableCString&& tag);
    void importTextureCommon(Handle<HwTexture> th, intptr_t id, SamplerType target, uint8_t levels,
            TextureFormat format, uint8_t samples, uint32_t w, uint32_t h, uint32_t depth,
            TextureUsage usage, utils::ImmutableCString&& tag);
    void setVertexBufferObjectCommon(resource_ptr<VulkanVertexBuffer> vb, uint32_t index,
            resource_ptr<VulkanBufferObject> bo);
    void updateIndexBufferCommon(resource_ptr<VulkanIndexBuffer> ib, BufferDescriptor&& p,
            uint32_t byteOffset);
    void updateBufferObjectCommon(resource_ptr<VulkanBufferObject> bo, BufferDescriptor&& bd,
            uint32_t byteOffset);
    void update3DImageCommon(resource_ptr<VulkanTexture> texture, uint32_t level, uint32_t xoffset,
            uint32_t yoffset, uint32_t zoffset, uint32_t width, uint32_t height, uint32_t depth,
            PixelBufferDescriptor&& data);

    // Builds information about a render pass based on the render target, and begins it.
    // - commandBuffer: the command buffer being written
    // - params: information about the render pass being started, including things like clear,
    //           discard flags, etc.
    // - rpKey: an adjusted key for the render pass that has information about color targets, etc.
    //          may differ from the renderTarget's rpKey
    // - renderTarget: information about what the render pass is writing to
    // - swapchain: If a swapchain is the render target, the swapchain we are writing to.
    void beginStaticRenderPass(VulkanCommandBuffer* commandBuffer, RenderPassParams const& params,
            VulkanFboCache::RenderPassKey const& rpKey,
            resource_ptr<VulkanRenderTarget> const& renderTarget, VulkanSwapChain* swapchain);

    // Begins a dynamic rendering block based on a render target.
    // - commandBuffer: the command buffer being written
    // - params: information about the render pass being started, including things like clear,
    //           discard flags, etc.
    // - rpKey: an adjusted key for the render pass that has information about color targets, etc.
    //          may differ from the renderTarget's rpKey
    // - renderTarget: information about what the render pass is writing to
    void beginDynamicRendering(VulkanCommandBuffer* commandBuffer, RenderPassParams const& params,
            VulkanFboCache::RenderPassKey const& rpKey,
            resource_ptr<VulkanRenderTarget> const& renderTarget);

    // Common preamble for indexed and non-indexed draws: handles deferred pipeline-layout
    // binding (for external samplers) and commits descriptor sets.
    void prepareDraw();

    // Flushes the current command buffer and resets the states whose scope is at the command
    // buffer level.
    void endCommandRecording();

    // Invalidates all the states whose scope is at the command buffer level
    // (pipeline, descriptor sets, etc..).
    void invalidateBoundState();

    // Returns whether the acquire was successful
    bool acquireNextSwapchainImage();

    bool skipDueToEmptyRenderPass() const {
        return !bool(mCurrentRenderPass.renderTarget);
    }

    resource_ptr<VulkanTexture> getOrCreateFallbackExternalTexture();

    JobQueue* getJobQueue() const noexcept { return mJobQueue.get(); }
    JobWorker* getJobWorker() const noexcept { return mJobWorker.get(); }

    VulkanPlatform* mPlatform = nullptr;
    fvkmemory::ResourceManager mResourceManager;

    resource_ptr<VulkanSwapChain> mCurrentSwapChain;
    resource_ptr<VulkanRenderTarget> mDefaultRenderTarget;
    resource_ptr<VulkanTexture> mFallbackExternalTexture;
    VulkanRenderPassContext mCurrentRenderPass = {};
    VmaAllocator mAllocator = VK_NULL_HANDLE;
    VkDebugReportCallbackEXT mDebugCallback = VK_NULL_HANDLE;

    VulkanContext& mContext;

    VulkanSemaphoreManager mSemaphoreManager;
    VulkanCommands mCommands;
    VulkanPipelineLayoutCache mPipelineLayoutCache;
    VulkanPipelineCache mPipelineCache;
    VulkanStagePool mStagePool;
    VulkanBufferCache mBufferCache;
    VulkanSmallImagePool mSmallImagePool;
    VulkanFboCache mFramebufferCache;
    VulkanYcbcrConversionCache mYcbcrConversionCache;
    VulkanSamplerCache mSamplerCache;
    VulkanBlitter mBlitter;
    VulkanReadPixels mReadPixels;
    VulkanDescriptorSetLayoutCache mDescriptorSetLayoutCache;
    VulkanDescriptorSetCache mDescriptorSetCache;
    VulkanQueryManager mQueryManager;
    VulkanExternalImageManager mExternalImageManager;
    VulkanStreamedImageManager mStreamedImageManager;

    // This maps a VulkanSwapchain to a native swapchain. VulkanSwapchain should have a copy of the
    // Platform::Swapchain pointer, but queryFrameTimestamps() and queryCompositorTiming() are
    // synchronous calls, making access to VulkanSwapchain unsafe (this difference vs other backends
    // is due to the ref-counting of vulkan resources).
    struct {
        utils::Mutex lock;
        std::unordered_map<HandleId, Platform::SwapChain*> nativeSwapchains UTILS_GUARDED_BY(lock);
    } mTiming;

    // This is necessary for us to write to push constants after binding a pipeline.
    using DescriptorSetLayoutHandleList = std::array<resource_ptr<VulkanDescriptorSetLayout>,
            VulkanDescriptorSetLayout::UNIQUE_DESCRIPTOR_SET_COUNT>;

    struct BindInDrawBundle {
        PipelineState pipelineState = {};
        fvkutils::DescriptorSetMask descriptorSetMask = {};
        resource_ptr<VulkanProgram> program = {};
    };

    struct {
        // For push constant
        resource_ptr<VulkanProgram> program = {};
        // For push commiting dynamic ubos in draw()
        VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
        fvkutils::DescriptorSetMask descriptorSetMask = {};

        std::pair<bool, BindInDrawBundle> bindInDraw = {false, {}};
    } mPipelineState {};

    struct {
        // This tracks whether the app has seen external samplers bound to a the descriptor set.
        // This will force bindPipeline to take a slow path.
        bool hasExternalSamplerLayouts = false;
        bool hasBoundExternalImages = false;

        bool hasExternalSamplers() const noexcept {
            return hasExternalSamplerLayouts && hasBoundExternalImages;
        }
    } mAppState {};

    struct {
        // Indicates whether a render primitive has been bound for draw.
        bool bound = false;
    } mRenderPrimitiveState {};

    bool const mIsSRGBSwapChainSupported;
    bool const mIsMSAASwapChainSupported;
    bool const mAcquireSwapChainInMakeCurrent;
    backend::StereoscopicType const mStereoscopicType;
    uint8_t const mStereoscopicEyeCount;
    backend::AsynchronousMode const mAsynchronousMode;

    JobQueue::Ptr mJobQueue;
    JobWorker::Ptr mJobWorker;

    // setAcquiredImage is a DECL_DRIVER_API_SYNCHRONOUS_N which means we don't necessarily have the
    // data to process it at call time. So we store it and process it during updateStreams.
    std::vector<resource_ptr<VulkanStream>> mStreamsWithPendingAcquiredImage;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANDRIVER_H
