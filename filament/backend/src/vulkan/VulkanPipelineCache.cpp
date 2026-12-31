/*
 * Copyright (C) 2022 The Android Open Source Project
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

#include "VulkanPipelineCache.h"

#include "DriverBase.h"
#include "VulkanConstants.h"
#include "VulkanHandles.h"

#include "vulkan/utils/Conversion.h"
#include "vulkan/utils/Image.h"

#include <backend/platforms/VulkanPlatform.h>

#include <private/utils/Tracing.h>

#include <utils/compiler.h>
#include <utils/JobSystem.h>
#include <utils/Log.h>
#include <utils/Panic.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#if defined(__clang__)
// Vulkan functions often immediately dereference pointers, so it's fine to pass in a pointer
// to a stack-allocated variable.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-stack-address"
#endif

using namespace bluevk;

namespace filament::backend {

namespace {

using utils::JobSystem;

// The blob-cache key the driver's VkPipelineCache is stored under. One entry: the data carries its
// own header (vendor, device and pipelineCacheUUID), checked before it is used. Engines on
// different devices in one application therefore replace each other's cache.
constexpr char PIPELINE_CACHE_KEY[] = "filament.vulkan.VkPipelineCache";

// Flush events without a new pipeline (on either thread) before gc() writes the cache. A scene's
// first frames create pipelines frame after frame, and writing inside that burst would only mean
// writing it again. Not left to terminate() alone because mobile applications are
// usually killed, not torn down. The write runs on the compiler thread, so neither the copy nor
// the application's insertBlob (typically a file write) stalls the driver thread.
constexpr uint64_t PIPELINE_CACHE_SAVE_QUIET = 120;

// Whether data is a pipeline cache written by this device and driver. The spec has a driver
// ignore anything else, but not every driver does.
bool isCompatiblePipelineCache(std::vector<uint8_t> const& data,
        VkPhysicalDeviceProperties const& properties) {
    if (data.size() < sizeof(VkPipelineCacheHeaderVersionOne)) {
        return false;
    }
    auto const* header = reinterpret_cast<VkPipelineCacheHeaderVersionOne const*>(data.data());
    return header->headerSize == sizeof(VkPipelineCacheHeaderVersionOne) &&
           header->headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           header->vendorID == properties.vendorID &&
           header->deviceID == properties.deviceID &&
           memcmp(header->pipelineCacheUUID, properties.pipelineCacheUUID, VK_UUID_SIZE) == 0;
}

enum DynamicStateBits : uint16_t {
    DIRTY_NONE                 = 0,
    DIRTY_DEPTH_BIAS           = 1 << 0,
    // VK_EXT_extended_dynamic_state
    DIRTY_CULL_MODE            = 1 << 1,
    DIRTY_DEPTH_COMPARE_OP     = 1 << 2,
    DIRTY_DEPTH_TEST_ENABLE    = 1 << 3,
    DIRTY_DEPTH_WRITE_ENABLE   = 1 << 4,
    DIRTY_FRONT_FACE           = 1 << 5,
    DIRTY_PRIMITIVE_TOPOLOGY   = 1 << 6,
    DIRTY_STENCIL_STATE        = 1 << 7,
    DIRTY_STENCIL_TEST_ENABLE  = 1 << 8,
    // VK_EXT_extended_dynamic_state2
    DIRTY_DEPTH_BIAS_ENABLE    = 1 << 9,
    // VK_EXT_vertex_input_dynamic_state
    DIRTY_VERTEX_INPUT         = 1 << 10,
    // VK_EXT_color_write_enable
    DIRTY_COLOR_WRITE_ENABLE   = 1 << 11,
};

constexpr bool isDepthTestEnabled(VulkanPipelineCache::RasterState const& raster) noexcept {
    return raster.depthCompareOp != SamplerCompareFunc::A || raster.depthWriteEnable;
}

constexpr bool isStencilTestEnabled(StencilState const& stencil) noexcept {
    return stencil.front.stencilFunc != StencilState::StencilFunction::A ||
           stencil.back.stencilFunc != StencilState::StencilFunction::A ||
           stencil.front.stencilOpDepthFail != StencilOperation::KEEP ||
           stencil.back.stencilOpDepthFail != StencilOperation::KEEP ||
           stencil.front.stencilOpStencilFail != StencilOperation::KEEP ||
           stencil.back.stencilOpStencilFail != StencilOperation::KEEP ||
           stencil.front.stencilOpDepthStencilPass != StencilOperation::KEEP ||
           stencil.back.stencilOpDepthStencilPass != StencilOperation::KEEP ||
           stencil.stencilWrite;
}

constexpr VkPrimitiveTopology getCanonicalPrimitiveTopology(VkPrimitiveTopology topology) noexcept {
    switch (topology) {
        case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:
            return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
        case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:
            return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:
        case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
        case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:
            return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        default:
            return topology;
    }
}

void setStencilOperation(VkCommandBuffer cmdbuffer, VkStencilFaceFlagBits faceMask, bool stencilWrite, StencilState::StencilOperations const& op) noexcept {
    vkCmdSetStencilOpEXT(cmdbuffer, faceMask, fvkutils::getStencilOp(op.stencilOpStencilFail),
            fvkutils::getStencilOp(op.stencilOpDepthStencilPass),
            fvkutils::getStencilOp(op.stencilOpDepthFail), fvkutils::getCompareOp(op.stencilFunc));
    vkCmdSetStencilCompareMask(cmdbuffer, faceMask, op.readMask);
    vkCmdSetStencilWriteMask(cmdbuffer, faceMask, stencilWrite ? op.writeMask : 0u);
    vkCmdSetStencilReference(cmdbuffer, faceMask, op.ref);
}


#if FVK_ENABLED(FVK_DEBUG_SHADER_MODULE)
void printPipelineFeedbackInfo(VkPipelineCreationFeedbackCreateInfo const& feedbackInfo) {
    VkPipelineCreationFeedback const& pipelineInfo = *feedbackInfo.pPipelineCreationFeedback;
    if (!(pipelineInfo.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT)) {
        return;
    }

    bool const isCacheHit =
            (pipelineInfo.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT);
    FVK_LOGD << "Pipeline build stats - Cache hit: " << isCacheHit
             << ", Time: " << pipelineInfo.duration / 1000000.0 << "ms";

    for (uint32_t i = 0; i < feedbackInfo.pipelineStageCreationFeedbackCount; ++i) {
        VkPipelineCreationFeedback const& stageInfo = feedbackInfo.pPipelineStageCreationFeedbacks[i];
        if (!(stageInfo.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT)) {
            continue;
        }

        bool const isVertexShader = (i == 0);
        bool const isCacheHit = (stageInfo.flags &
                                 VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT);
        FVK_LOGD << (isVertexShader ? "Vertex" : "Fragment")
                 << " shader build stats - Cache hit: " << isCacheHit
                 << ", Time: " << stageInfo.duration / 1000000.0 << "ms";
    }
}
#endif

static void releaseCapturedPipelineData(VkDevice device, VkPipeline pipeline) noexcept {
    if (device == VK_NULL_HANDLE ||
            pipeline == VK_NULL_HANDLE ||
            !vkReleaseCapturedPipelineDataKHR) {
        return;
    }

    VkReleaseCapturedPipelineDataInfoKHR releaseInfo = {
        .sType = VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR,
        .pNext = nullptr,
        .pipeline = pipeline,
    };
    vkReleaseCapturedPipelineDataKHR(device, &releaseInfo, VKALLOC);
}

static size_t queryPipelineBinarySize(VkDevice device, VkPipeline pipeline) noexcept {
    if (device == VK_NULL_HANDLE ||
            pipeline == VK_NULL_HANDLE ||
            !vkCreatePipelineBinariesKHR ||
            !vkGetPipelineBinaryDataKHR ||
            !vkDestroyPipelineBinaryKHR) {
        return 0;
    }

    VkPipelineBinaryCreateInfoKHR binaryCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR,
        .pNext = nullptr,
        .pKeysAndDataInfo = nullptr,
        .pipeline = pipeline,
        .pPipelineCreateInfo = nullptr,
    };

    VkPipelineBinaryHandlesInfoKHR handlesInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR,
        .pNext = nullptr,
        .pipelineBinaryCount = 0,
        .pPipelineBinaries = nullptr,
    };

    // Query the number of binaries associated with this pipeline.
    VkResult result = vkCreatePipelineBinariesKHR(
            device, &binaryCreateInfo, VKALLOC, &handlesInfo);
    if (result != VK_SUCCESS || handlesInfo.pipelineBinaryCount == 0) {
        releaseCapturedPipelineData(device, pipeline);
        return 0;
    }

    // Zero-initialize storage to VK_NULL_HANDLE and retrieve the binary handles.
    std::vector<VkPipelineBinaryKHR> binaries(handlesInfo.pipelineBinaryCount, VK_NULL_HANDLE);
    handlesInfo.pPipelineBinaries = binaries.data();

    result = vkCreatePipelineBinariesKHR(
            device, &binaryCreateInfo, VKALLOC, &handlesInfo);
    const bool querySucceeded = (result == VK_SUCCESS || result == VK_INCOMPLETE);

    // Query each binary's byte size and destroy all non-null handles.
    size_t totalSize = 0;
    for (VkPipelineBinaryKHR binary : binaries) {
        if (binary == VK_NULL_HANDLE) {
            continue;
        }

        if (querySucceeded) {
            VkPipelineBinaryDataInfoKHR dataInfo = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR,
                .pNext = nullptr,
                .pipelineBinary = binary,
            };

            // Required non-null output struct per VUID-vkGetPipelineBinaryDataKHR-pPipelineBinaryKey-parameter.
            VkPipelineBinaryKeyKHR binaryKey = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR,
                .pNext = nullptr,
            };

            size_t binarySize = 0;
            if (vkGetPipelineBinaryDataKHR(
                        device, &dataInfo, &binaryKey, &binarySize, nullptr) == VK_SUCCESS) {
                totalSize += binarySize;
            }
        }

        vkDestroyPipelineBinaryKHR(device, binary, VKALLOC);
    }

    // Free driver-retained captured binary blobs from the VkPipeline.
    releaseCapturedPipelineData(device, pipeline);

    return totalSize;
}


} // namespace

VulkanPipelineCache::VulkanPipelineCache(DriverBase& driver, VulkanPlatform& platform,
        VulkanContext const& context)
        : mDriver(driver),
          mDevice(platform.getDevice()),
          mPlatform(platform),
          mHasVertexInputDynamicState(context.isVertexInputDynamicStateSupported() && context.isPipelineDynamicStateEnabled()),
          mHasDynamicState(context.isExtendedDynamicStateSupported() && context.isPipelineDynamicStateEnabled()),
          mHasDynamicState2(context.isExtendedDynamicState2Supported() && context.isPipelineDynamicStateEnabled()),
          mHasColorWriteEnable(context.isColorWriteEnableSupported() && context.isPipelineDynamicStateEnabled()),
          mHasPipelineProtectedAccess(context.isPipelineProtectedAccessSupported()),
          mContext(context) {
    std::vector<uint8_t> initialData;
    if (mContext.isPipelineCachePersistenceEnabled() && mPlatform.hasRetrieveBlobFunc()) {
        uint8_t probe = 0;
        size_t const size = mPlatform.retrieveBlob(PIPELINE_CACHE_KEY, sizeof(PIPELINE_CACHE_KEY),
                &probe, 0);
        if (size > 0) {
            initialData.resize(size);
            if (mPlatform.retrieveBlob(PIPELINE_CACHE_KEY, sizeof(PIPELINE_CACHE_KEY),
                        initialData.data(), size) != size) {
                initialData.clear();
            }
        }
        if (!isCompatiblePipelineCache(initialData, mContext.getPhysicalDeviceProperties())) {
            initialData.clear();
        }
    }
    VkPipelineCacheCreateInfo createInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = initialData.size(),
        .pInitialData = initialData.data(),
    };
    VkPipelineCache cache = VK_NULL_HANDLE;
    VkResult result = vkCreatePipelineCache(mDevice, &createInfo, VKALLOC, &cache);
    if (result == VK_SUCCESS) {
        mSavedCacheSize = initialData.size();
    } else if (!initialData.empty()) {
        // A matching header does not guarantee the driver takes the data.
        createInfo.initialDataSize = 0;
        createInfo.pInitialData = nullptr;
        result = vkCreatePipelineCache(mDevice, &createInfo, VKALLOC, &cache);
    }
    if (result == VK_SUCCESS) {
        mPipelineCache = cache;
    }

    if (mContext.shouldUsePipelineCachePrewarming()) {
        if (mPlatform.getPhysicalDevice() != VK_NULL_HANDLE) {
            VkFormatProperties colorProps = {};
            vkGetPhysicalDeviceFormatProperties(mPlatform.getPhysicalDevice(),
                    VK_FORMAT_R16G16B16A16_SFLOAT, &colorProps);
            if (colorProps.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) {
                mPrewarmColorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
            }
        }
        fvkutils::VkFormatList const& depthStencilFormats =
                mContext.getAttachmentDepthStencilFormats();
        if (!depthStencilFormats.empty()) {
            VkFormat chosenDepth = VK_FORMAT_UNDEFINED;
            for (VkFormat const format : depthStencilFormats) {
                if (!fvkutils::isVkStencilFormat(format)) {
                    chosenDepth = format;
                    break;
                }
            }
            if (chosenDepth == VK_FORMAT_UNDEFINED) {
                chosenDepth = depthStencilFormats.front();
            }
            mPrewarmDepthFormat = chosenDepth;
            mPrewarmStencilFormat =
                    fvkutils::isVkStencilFormat(chosenDepth) ? chosenDepth : VK_FORMAT_UNDEFINED;
        }
    }

    if (mContext.shouldUsePipelineCachePrewarming() ||
            mContext.isPipelineCachePersistenceEnabled()) {
        uint32_t compilerThreadCount = 1;
        if (mContext.shouldUsePipelineCachePrewarming()) {
            uint32_t const hw = std::thread::hardware_concurrency();
            compilerThreadCount = std::clamp(hw / 2u, 2u, 4u);
        }
        mCompilerThreadPool.init(
            compilerThreadCount,
            []() {
                JobSystem::setThreadName("CompilerThreadPool");
                // Note: on Android Priority::DISPLAY maps above default priority so shader
                // prewarming finishes promptly; tune on-device if contending with frame threads.
                JobSystem::setThreadPriority(JobSystem::Priority::DISPLAY);
            }, []() {
                // No cleanup required.
            });
    }

#if FVK_ENABLED(FVK_DEBUG_SHADER_MODULE)
    FVK_LOGD << "Vertex input dynamic state supported: " << mHasVertexInputDynamicState;
    FVK_LOGD << "Extended dynamic state supported: " << mHasDynamicState;
    FVK_LOGD << "Extended dynamic state 2 supported: " << mHasDynamicState2;
    FVK_LOGD << "Color write enable supported: " << mHasColorWriteEnable;
    FVK_LOGD << "Pipeline protected access supported: " << mHasPipelineProtectedAccess;
#endif
}

void VulkanPipelineCache::bindLayout(VkPipelineLayout layout) noexcept {
    mStaticPipelineKey.layout = layout;
}

VulkanPipelineCache::PipelineCacheEntry* VulkanPipelineCache::getOrCreatePipeline() noexcept {
    // If a cached object exists, re-use it, otherwise create a new one.
    if (PipelineMap::iterator pipelineIter = mPipelines.find(mStaticPipelineKey);
            pipelineIter != mPipelines.end()) {
        auto& pipeline = pipelineIter.value();
        pipeline.lastUsed = mCurrentTime;
        FILAMENT_TRACING_EVENT(FILAMENT_TRACING_CATEGORY_FILAMENT,
                "Pipeline(Hit)", "program", mBoundProgram.c_str_safe());

        // if on, store the binary size. Note outBinarySize is allowed to be null
        // for the prewarm use case where we don't cache the info about the pipeline
        if ((pipeline.binarySize == 0) &&
            mContext.getPipelineCacheEvictionPolicy() == PipelineCacheEvictionPolicy::SIZE) {
            pipeline.binarySize = queryPipelineBinarySize(mDevice, pipeline.handle);
            mTotalPipelineBinarySize += pipeline.binarySize;
        }
        return &pipeline;
    }
    FILAMENT_TRACING_EVENT(FILAMENT_TRACING_CATEGORY_FILAMENT,
            "Pipeline(Miss)", "program", mBoundProgram.c_str_safe());
    PipelineCacheEntry cacheEntry {
        .handle = VK_NULL_HANDLE,
        .lastUsed = mCurrentTime,
    };
    cacheEntry.handle = createPipeline(mStaticPipelineKey, mBoundRenderPass, &cacheEntry.binarySize);

    assert_invariant(cacheEntry.handle != VK_NULL_HANDLE && "Pipeline handle is VK_NULL_HANDLE");
    return &mPipelines.emplace(mStaticPipelineKey, cacheEntry).first.value();
}

void VulkanPipelineCache::bindPipeline(VulkanCommandBuffer* commands) {
    VkCommandBuffer const cmdbuffer = commands->buffer();

    // "When a command buffer begins recording, all state in that command buffer is undefined."
    // Callers do not reliably reset the bound state when switching command buffers (e.g. between
    // the regular and the protected one, or after a flush), so detect the switch here. Ages are
    // unique across both command buffer pools.
    if (UTILS_UNLIKELY(commands->age() != mBoundAge)) {
        resetBoundPipeline();
        mBoundAge = commands->age();
    }

    // Pipelines that are restricted to protected (or unprotected) access can only be bound to
    // protected (or unprotected) command buffers, so the protection is part of the key.
    if (mHasPipelineProtectedAccess) {
        mStaticPipelineKey.protectedAccess = commands->isProtected() ? 1 : 0;
    }

    // The frontend's PipelineState may trigger a backend bindPipeline call due to dynamic
    // state changes (e.g. vertex buffer info, polygon offset, or raster state). However, when
    // dynamic extensions are enabled, mStaticPipelineKey remains unchanged across these calls.
    // By checking if mBoundPipeline matches mStaticPipelineKey first, we avoid expensive
    // MurmurHash calculations and hash map lookups on consecutive draws sharing the same static pipeline.
    static PipelineEqual equal;
    if (UTILS_UNLIKELY(!equal(mBoundPipeline, mStaticPipelineKey))) {
        PipelineCacheEntry* cacheEntry = getOrCreatePipeline();
        assert_invariant(cacheEntry != nullptr && "Failed to create/find pipeline");
        mBoundPipeline = mStaticPipelineKey;
        vkCmdBindPipeline(cmdbuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, cacheEntry->handle);
    }

    uint16_t const dirtyMask = computeDirtyDynamicState();
    if (dirtyMask == DIRTY_NONE) {
        return;
    }

    bindDynamicState(cmdbuffer, dirtyMask);
}

void VulkanPipelineCache::asyncPrewarmCache(
        resource_ptr<VulkanProgram> vprogram,
        VkPipelineLayout layout,
        StereoscopicType stereoscopicType,
        uint8_t stereoscopicViewCount,
        CompilerPriorityQueue priority) {
    PipelineKey key {
        .shaders = {
            vprogram->getVertexShader(),
            vprogram->getFragmentShader(),
        },
        // We're using dynamic rendering, so this should be empty.
        .compatibleRenderPassHash = 0,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        .subpassIndex = 0,
        // Prewarming targets unprotected rendering.
        .protectedAccess = 0,
        // Populated only when dynamic vertex input state is disabled (see below).
        .vertexAttributes = {},
        .vertexBuffers = {},
        // Match Filament's standard opaque pass raster and blend defaults so driver cache keys
        // align with draw-time pipelines.
        .rasterState = {
            .cullMode = VK_CULL_MODE_BACK_BIT,
            .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
            .depthBiasEnable = VK_FALSE,
            .blendEnable = VK_FALSE,
            .depthWriteEnable = VK_TRUE,
            .alphaToCoverageEnable = VK_FALSE,
            .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstColorBlendFactor = VK_BLEND_FACTOR_ZERO,
            .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
            .colorWriteMask = 0xf,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
            .depthClamp = VK_FALSE,
            .colorTargetCount = 1,
            .colorBlendOp = BlendEquation::ADD,
            .alphaBlendOp = BlendEquation::ADD,
            .depthCompareOp = SamplerCompareFunc::GE,
            .depthBiasConstantFactor = 0.f,
            .depthBiasSlopeFactor = 0.f,
        },
        .stencilState = {},
        .layout = layout,
    };

    // When dynamic vertex input state is disabled on draw pipelines, populate synthetic vertex
    // attributes and bindings so drivers that require non-empty vertex state can link.
    if (!mHasVertexInputDynamicState) {
        for (uint32_t i = 0; i < VERTEX_ATTRIBUTE_COUNT; ++i) {
            key.vertexAttributes[i].location = i;
            key.vertexAttributes[i].binding  = i;
            key.vertexAttributes[i].format   = VK_FORMAT_R8G8B8A8_UNORM;
            key.vertexAttributes[i].offset   = 0;
            key.vertexBuffers[i].binding     = i;
            key.vertexBuffers[i].stride      = sizeof(float) * 4; // vec4
            key.vertexBuffers[i].inputRate   = VK_VERTEX_INPUT_RATE_VERTEX;
        }
    }

    PipelineDynamicOptions dynamicOptions {
        .useDynamicVertexInputState = mHasVertexInputDynamicState,
        .useDynamicRenderPasses = true,
        .stereoscopicType = stereoscopicType,
        .stereoscopicViewCount = stereoscopicViewCount,
    };

    uint64_t jobId = 0;
    size_t const priorityIdx = static_cast<size_t>(priority);
    assert_invariant(priorityIdx < PRIORITY_COUNT);
    {
        utils::LockGuard const lock(mPrewarmCallbackLock);
        auto& tracker = mPrewarmTrackers[priorityIdx];
        jobId = tracker.submitted++;
        tracker.completed.push_back(false);
    }
    auto token = std::make_shared<ProgramToken>();
    // Note: we keep a ref to vprogram in this lambda so that the shader modules don't get
    // destroyed before we call createPipeline(). We can catch this in some cases, to avoid
    // compiling too many unnecessary already-destroyed-materials.
    mCompilerThreadPool.queue(
        priority, token, [this, vprogram, key, dynamicOptions, jobId, priority]() mutable {
            UTILS_UNUSED_WITHOUT_TRACING const CompilerPriorityQueue priorityQueue = priority;
            FILAMENT_TRACING_EVENT(FILAMENT_TRACING_CATEGORY_FILAMENT,
                    "asyncPrewarmCache(Job)",
                    "program", vprogram->programString.c_str_safe(),
                    "priority", static_cast<uint32_t>(priorityQueue));
            if (vprogram->isParallelCompilationCanceled()) {
                FVK_LOGD << "Skipping prewarm for a program that has been destroyed already.";
                // Mark the job retired even when canceled so ready callbacks waiting on this
                // watermark still fire.
                onPrewarmJobComplete(priority, jobId);
                return;
            }

            VkPipeline pipeline = createPipeline(key, VK_NULL_HANDLE, dynamicOptions, nullptr);
            onPrewarmJobComplete(priority, jobId);
            // We don't actually need this pipeline, we just wanted to force the
            // driver to cache the pipeline's information.
            if (pipeline != VK_NULL_HANDLE) {
                vkDestroyPipeline(mDevice, pipeline, VKALLOC);
            } else {
                FVK_LOGW << "Failed to create a pipeline during prewarming, draw-time pipeline "
                            "creation may fail.";
            }
        });
}

VkPipeline VulkanPipelineCache::createPipeline(const PipelineKey& key, VkRenderPass renderPass,
        const PipelineDynamicOptions& dynamicOptions, size_t* outBinarySize) noexcept {
    assert_invariant(key.shaders[0] && "Vertex shader is not bound.");
    assert_invariant(key.layout && "No pipeline layout specified");
    assert_invariant((dynamicOptions.useDynamicRenderPasses || renderPass != VK_NULL_HANDLE) &&
            "Render pass is required when dynamic rendering is not used.");

    VkPipelineShaderStageCreateInfo shaderStages[SHADER_MODULE_COUNT];
    shaderStages[0] = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT,
        .module = key.shaders[0],
        .pName = "main",
    };
    shaderStages[1] = shaderStages[0];
    shaderStages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    shaderStages[1].module = key.shaders[1];

    bool const hasFragmentShader = shaderStages[1].module != VK_NULL_HANDLE;

    VkPipelineColorBlendAttachmentState colorBlendAttachments[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT];
    VkPipelineColorBlendStateCreateInfo colorBlendState = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = key.rasterState.colorTargetCount,
        .pAttachments = colorBlendAttachments,
    };

    const bool hasVertexInputState = !dynamicOptions.useDynamicVertexInputState && !mHasVertexInputDynamicState;

    VkPipelineVertexInputStateCreateInfo vertexInputState;
    VkVertexInputAttributeDescription vertexAttributes[VERTEX_ATTRIBUTE_COUNT];
    VkVertexInputBindingDescription vertexBuffers[VERTEX_ATTRIBUTE_COUNT];
    if (hasVertexInputState) {
        uint32_t numVertexAttribs = 0;
        uint32_t numVertexBuffers = 0;

        for (uint32_t i = 0; i < VERTEX_ATTRIBUTE_COUNT; i++) {
            if (key.vertexAttributes[i].format > 0) {
                vertexAttributes[numVertexAttribs++] = key.vertexAttributes[i];
            }
            if (key.vertexBuffers[i].stride > 0) {
                vertexBuffers[numVertexBuffers++] = key.vertexBuffers[i];
            }
        }
        vertexInputState = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .vertexBindingDescriptionCount = numVertexBuffers,
            .pVertexBindingDescriptions = vertexBuffers,
            .vertexAttributeDescriptionCount = numVertexAttribs,
            .pVertexAttributeDescriptions = vertexAttributes,
        };
    }

    // When `VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT` is enabled, its only allowed
    // to change the state between the same topology class.
    VkPipelineInputAssemblyStateCreateInfo inputAssemblyState = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = mHasDynamicState
                            ? getCanonicalPrimitiveTopology((VkPrimitiveTopology) key.topology)
                            : (VkPrimitiveTopology) key.topology,
    };
    VkPipelineViewportStateCreateInfo viewportState = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };

    constexpr size_t maxDynamicStates = 17;
    size_t numDynamicStates = 2;
    VkDynamicState enabledDynamicStates[maxDynamicStates] = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
    };
    if (!hasVertexInputState) {
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
    }

    if (mHasDynamicState) {
        // VK_DYNAMIC_STATE_DEPTH_BIAS is always available but for now only use it with
        // VK_EXT_extended_dynamic_state.
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_DEPTH_BIAS;

        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_CULL_MODE_EXT;
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_FRONT_FACE_EXT;
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT;
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT;
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT;
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT;
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_STENCIL_OP_EXT;
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT;

        // These dynamic states are always available but only used with
        // VK_EXT_extended_dynamic_state because StencilState is tracked as a whole.
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK;
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
    }

    if (mHasDynamicState2) {
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE_EXT;
    }

    if (mHasColorWriteEnable && key.rasterState.colorTargetCount > 0) {
        enabledDynamicStates[numDynamicStates++] = VK_DYNAMIC_STATE_COLOR_WRITE_ENABLE_EXT;
    }

    VkPipelineDynamicStateCreateInfo dynamicState = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = static_cast<uint32_t>(numDynamicStates),
        .pDynamicStates = enabledDynamicStates,
    };

    auto const& raster = key.rasterState;
    VkPipelineRasterizationStateCreateInfo vkRaster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .depthClampEnable = raster.depthClamp,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = raster.cullMode,
        .frontFace = raster.frontFace,
        .depthBiasEnable = raster.depthBiasEnable,
        .depthBiasConstantFactor = raster.depthBiasConstantFactor,
        .depthBiasClamp = 0.0f,
        .depthBiasSlopeFactor = raster.depthBiasSlopeFactor,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo vkMs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = (VkSampleCountFlagBits) raster.rasterizationSamples,
        .sampleShadingEnable = VK_FALSE,
        .minSampleShading = 0.0f,
        .alphaToCoverageEnable = raster.alphaToCoverageEnable,
        .alphaToOneEnable = VK_FALSE,
    };
    bool const enableDepthTest = isDepthTestEnabled(raster);
    bool const enableStencilTest = isStencilTestEnabled(key.stencilState);
    auto const& stencil = key.stencilState;
    VkPipelineDepthStencilStateCreateInfo vkDs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = enableDepthTest ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = raster.depthWriteEnable,
        .depthCompareOp = fvkutils::getCompareOp(raster.depthCompareOp),
        .depthBoundsTestEnable = VK_FALSE,
        .stencilTestEnable = enableStencilTest ? VK_TRUE : VK_FALSE,
        .minDepthBounds = 0.0f,
        .maxDepthBounds = 0.0f,
    };
    vkDs.front = {
        .failOp = fvkutils::getStencilOp(stencil.front.stencilOpStencilFail),
        .passOp = fvkutils::getStencilOp(stencil.front.stencilOpDepthStencilPass),
        .depthFailOp = fvkutils::getStencilOp(stencil.front.stencilOpDepthFail),
        .compareOp = fvkutils::getCompareOp(stencil.front.stencilFunc),
        .compareMask = stencil.front.readMask,
        .writeMask = (uint32_t) (stencil.stencilWrite ? stencil.front.writeMask : 0u),
        .reference = (uint32_t) stencil.front.ref,
    };
    vkDs.back = {
        .failOp = fvkutils::getStencilOp(stencil.back.stencilOpStencilFail),
        .passOp = fvkutils::getStencilOp(stencil.back.stencilOpDepthStencilPass),
        .depthFailOp = fvkutils::getStencilOp(stencil.back.stencilOpDepthFail),
        .compareOp = fvkutils::getCompareOp(stencil.back.stencilFunc),
        .compareMask = stencil.back.readMask,
        .writeMask = (uint32_t) (stencil.stencilWrite ? stencil.back.writeMask : 0u),
        .reference = (uint32_t) stencil.back.ref,
    };

    VkGraphicsPipelineCreateInfo pipelineCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = hasFragmentShader ? SHADER_MODULE_COUNT : 1,
        .pStages = shaderStages,
        .pVertexInputState = hasVertexInputState ? &vertexInputState : nullptr,
        .pInputAssemblyState = &inputAssemblyState,
        .pViewportState = &viewportState,
        .pRasterizationState = &vkRaster,
        .pMultisampleState = &vkMs,
        .pDepthStencilState = &vkDs,
        .pColorBlendState = &colorBlendState,
        .pDynamicState = &dynamicState,
        .layout = key.layout,
        .renderPass = renderPass,
        .subpass = key.subpassIndex,
    };

    // Restrict the pipeline to protected or unprotected command buffers if possible. This allows
    // drivers to avoid the overhead of protected memory support in unprotected pipelines.
    if (mHasPipelineProtectedAccess) {
        pipelineCreateInfo.flags |= key.protectedAccess
                ? VK_PIPELINE_CREATE_PROTECTED_ACCESS_ONLY_BIT_EXT
                : VK_PIPELINE_CREATE_NO_PROTECTED_ACCESS_BIT_EXT;
    }

    // There are no color attachments if there is no bound fragment shader.  (e.g. shadow map gen)
    // TODO: This should be handled in a higher layer.
    if (!hasFragmentShader) {
        colorBlendState.attachmentCount = 0;
    } else {
        // Filament assumes consistent blend state across all color attachments.
        colorBlendAttachments[0] = {
            .blendEnable = raster.blendEnable,
            .srcColorBlendFactor = raster.srcColorBlendFactor,
            .dstColorBlendFactor = raster.dstColorBlendFactor,
            .colorBlendOp = (VkBlendOp) raster.colorBlendOp,
            .srcAlphaBlendFactor = raster.srcAlphaBlendFactor,
            .dstAlphaBlendFactor = raster.dstAlphaBlendFactor,
            .alphaBlendOp = (VkBlendOp) raster.alphaBlendOp,
            .colorWriteMask = raster.colorWriteMask,
        };
        for (uint32_t i = 1; i < colorBlendState.attachmentCount; ++i) {
            colorBlendAttachments[i] = colorBlendAttachments[0];
        }
    }

    VkPipelineRenderingCreateInfoKHR renderingInfo {};
    VkFormat pipelineRenderingColorFormats[] = { mPrewarmColorFormat };
    if (dynamicOptions.useDynamicRenderPasses) {
        renderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
        renderingInfo.pNext = pipelineCreateInfo.pNext;
        renderingInfo.depthAttachmentFormat = mPrewarmDepthFormat;
        renderingInfo.stencilAttachmentFormat = mPrewarmStencilFormat;
        // If multiview, create a bitmask with bits representing each enabled view set to 1;
        // otherwise, set the view mask to 0.
        renderingInfo.viewMask = dynamicOptions.stereoscopicType == StereoscopicType::MULTIVIEW ?
            (1 << dynamicOptions.stereoscopicViewCount) - 1 : 0;

        if (hasFragmentShader) {
            renderingInfo.colorAttachmentCount = 1;
            renderingInfo.pColorAttachmentFormats = pipelineRenderingColorFormats;
        } else {
            renderingInfo.colorAttachmentCount = 0;
            renderingInfo.pColorAttachmentFormats = nullptr;
        }

        pipelineCreateInfo.pNext = &renderingInfo;
    }

#if FVK_ENABLED(FVK_DEBUG_SHADER_MODULE)
    FVK_LOGD << "vkCreateGraphicsPipelines with shaders = (" << shaderStages[0].module << ", "
             << shaderStages[1].module << ")";

    VkPipelineCreationFeedback stageFeedbacks[SHADER_MODULE_COUNT] = {};
    VkPipelineCreationFeedback pipelineFeedback = {};
    VkPipelineCreationFeedbackCreateInfo feedbackInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO_EXT,
        .pNext = nullptr,
        .pPipelineCreationFeedback = &pipelineFeedback,
        .pipelineStageCreationFeedbackCount = hasFragmentShader ? SHADER_MODULE_COUNT : 1,
        .pPipelineStageCreationFeedbacks = stageFeedbacks,
    };

    if (mContext.pipelineCreationFeedbackSupported()) {
        feedbackInfo.pNext = pipelineCreateInfo.pNext;
        pipelineCreateInfo.pNext = &feedbackInfo;
    }
#endif
    VkPipeline pipeline;
    VkResult error = vkCreateGraphicsPipelines(mDevice, mPipelineCache, 1, &pipelineCreateInfo,
            VKALLOC, &pipeline);

#if FVK_ENABLED(FVK_DEBUG_SHADER_MODULE)
    FVK_LOGD << "vkCreateGraphicsPipelines with shaders = (" << shaderStages[0].module << ", "
             << shaderStages[1].module << ")";

    if (mContext.pipelineCreationFeedbackSupported()) {
        printPipelineFeedbackInfo(feedbackInfo);
    }
#endif

    assert_invariant(error == VK_SUCCESS);
    if (error != VK_SUCCESS) {
        FVK_LOGE << "vkCreateGraphicsPipelines error " << error;
        return VK_NULL_HANDLE;
    }

    // If outBinarySize is passed down, store the binary size. Note outBinarySize
    // is allowed to be null for the prewarm use case where we don't cache
    // the info about the pipeline.
    if ((outBinarySize != nullptr) &&
        mContext.getPipelineCacheEvictionPolicy() == PipelineCacheEvictionPolicy::SIZE) {
        *outBinarySize = queryPipelineBinarySize(mDevice, pipeline);
        mTotalPipelineBinarySize += *outBinarySize;
    }

    mPipelinesCreated.fetch_add(1, std::memory_order_relaxed);
    return pipeline;
}

void VulkanPipelineCache::bindProgram(fvkmemory::resource_ptr<VulkanProgram> program) noexcept {
    mStaticPipelineKey.shaders[0] = program->getVertexShader();
    mStaticPipelineKey.shaders[1] = program->getFragmentShader();
    mBoundProgram = program->programString;

    // If this is a debug build, validate the current shader.
#if FVK_ENABLED(FVK_DEBUG_SHADER_MODULE)
    if (mStaticPipelineKey.shaders[0] == VK_NULL_HANDLE ||
            mStaticPipelineKey.shaders[1] == VK_NULL_HANDLE) {
        FVK_LOGE << "Binding missing shader: " << program->name.c_str();
    }
#endif
}

void VulkanPipelineCache::bindRasterState(RasterState const& rasterState) noexcept {
    RasterState& dsTarget = mHasDynamicState ?
            mDynamicPipelineKey.rasterState : mStaticPipelineKey.rasterState;
    dsTarget.cullMode = rasterState.cullMode;
    dsTarget.frontFace = rasterState.frontFace;
    dsTarget.depthWriteEnable = rasterState.depthWriteEnable;
    dsTarget.depthCompareOp = rasterState.depthCompareOp;
    dsTarget.depthBiasConstantFactor = rasterState.depthBiasConstantFactor;
    dsTarget.depthBiasSlopeFactor = rasterState.depthBiasSlopeFactor;

    RasterState& ds2Target = mHasDynamicState2 ?
            mDynamicPipelineKey.rasterState : mStaticPipelineKey.rasterState;
    ds2Target.depthBiasEnable = rasterState.depthBiasEnable;

    // In the case color write enabled is supported, the write mask will always be
    // 0xF (write all channels) and the write is switched on/off in `bindPipeline`
    if (mHasColorWriteEnable) {
        mStaticPipelineKey.rasterState.colorWriteMask = 0xf;
        mDynamicPipelineKey.rasterState.colorWriteMask = rasterState.colorWriteMask;
    } else {
        mStaticPipelineKey.rasterState.colorWriteMask = rasterState.colorWriteMask;
    }


    mStaticPipelineKey.rasterState.blendEnable = rasterState.blendEnable;
    mStaticPipelineKey.rasterState.alphaToCoverageEnable = rasterState.alphaToCoverageEnable;
    mStaticPipelineKey.rasterState.srcColorBlendFactor = rasterState.srcColorBlendFactor;
    mStaticPipelineKey.rasterState.dstColorBlendFactor = rasterState.dstColorBlendFactor;
    mStaticPipelineKey.rasterState.srcAlphaBlendFactor = rasterState.srcAlphaBlendFactor;
    mStaticPipelineKey.rasterState.dstAlphaBlendFactor = rasterState.dstAlphaBlendFactor;
    mStaticPipelineKey.rasterState.rasterizationSamples = rasterState.rasterizationSamples;
    mStaticPipelineKey.rasterState.depthClamp = rasterState.depthClamp;
    mStaticPipelineKey.rasterState.colorTargetCount = rasterState.colorTargetCount;
    mStaticPipelineKey.rasterState.colorBlendOp = rasterState.colorBlendOp;
    mStaticPipelineKey.rasterState.alphaBlendOp = rasterState.alphaBlendOp;
}

void VulkanPipelineCache::bindStencilState(StencilState const& stencilState) noexcept {
    if (mHasDynamicState) {
        mDynamicPipelineKey.stencilState = stencilState;
    } else {
        mStaticPipelineKey.stencilState = stencilState;
    }
}

void VulkanPipelineCache::bindRenderPass(
        fvkmemory::resource_ptr<VulkanRenderPass> const& renderPass, int subpassIndex) noexcept {
    assert_invariant(renderPass);
    mBoundRenderPass = renderPass->getVkRenderPass();
    mStaticPipelineKey.compatibleRenderPassHash = renderPass->getCompatibleHash();
    assert_invariant(subpassIndex >= 0 && subpassIndex <= 0xff);
    mStaticPipelineKey.subpassIndex = uint8_t(subpassIndex);
}

void VulkanPipelineCache::unbindRenderPass() noexcept {
    mBoundRenderPass = VK_NULL_HANDLE;
}

void VulkanPipelineCache::bindPrimitiveTopology(VkPrimitiveTopology topology) noexcept {
    if (mHasDynamicState) {
        mDynamicPipelineKey.topology = topology;
        mStaticPipelineKey.topology = getCanonicalPrimitiveTopology(topology);
    } else {
        mStaticPipelineKey.topology = topology;
    }
}

void VulkanPipelineCache::bindVertexArray(VkVertexInputAttributeDescription const* attribDesc,
        VkVertexInputBindingDescription const* bufferDesc, uint8_t count) {
    PipelineKey& targetKey = mHasVertexInputDynamicState ?
            mDynamicPipelineKey : mStaticPipelineKey;
    for (size_t i = 0; i < VERTEX_ATTRIBUTE_COUNT; i++) {
        if (i < count) {
            targetKey.vertexAttributes[i] = attribDesc[i];
            targetKey.vertexBuffers[i] = bufferDesc[i];
        } else {
            targetKey.vertexAttributes[i] = VertexInputAttributeDescription{};
            targetKey.vertexBuffers[i] = VertexInputBindingDescription{};
        }
    }

    if (mHasVertexInputDynamicState) {
        // TODO: Hash only once in VulkanVertexBufferInfo to avoid recomputing every bind call.
        mDynamicVertexHash = utils::hash::murmur3(
            reinterpret_cast<const uint32_t*>(targetKey.vertexAttributes),
            (sizeof(targetKey.vertexAttributes) + sizeof(targetKey.vertexBuffers)) / 4,
            0);
    }
}

void VulkanPipelineCache::onPrewarmJobComplete(
        CompilerPriorityQueue priority, uint64_t jobId) noexcept {
    size_t const p = static_cast<size_t>(priority);
    assert_invariant(p < PRIORITY_COUNT);
    std::vector<PendingPrewarmCallback> ready;
    {
        utils::LockGuard const lock(mPrewarmCallbackLock);
        auto& tracker = mPrewarmTrackers[p];
        assert_invariant(jobId >= tracker.retired);
        size_t const idx = static_cast<size_t>(jobId - tracker.retired);
        assert_invariant(idx < tracker.completed.size());
        tracker.completed[idx] = true;
        while (!tracker.completed.empty() && tracker.completed.front()) {
            tracker.completed.pop_front();
            ++tracker.retired;
        }
        // Only callbacks with priority cp >= p wait on queue p.
        for (size_t cp = p; cp < PRIORITY_COUNT; ++cp) {
            auto& pending = mPendingPrewarmCallbacks[cp];
            while (!pending.empty()) {
                PendingPrewarmCallback const& cb = pending.front();
                bool satisfied = true;
                for (size_t q = 0; q <= cp; ++q) {
                    if (cb.targets[q] > mPrewarmTrackers[q].retired) {
                        satisfied = false;
                        break;
                    }
                }
                if (!satisfied) {
                    break;
                }
                ready.push_back(cb);
                pending.pop_front();
            }
        }
    }
    // Schedule outside mPrewarmCallbackLock so DriverBase locks never nest inside it.
    for (PendingPrewarmCallback const& cb : ready) {
        mDriver.scheduleCallback(cb.handler, cb.user, cb.callback);
    }
}

void VulkanPipelineCache::addCachePrewarmCallback(CompilerPriorityQueue priority,
                                                  CallbackHandler* handler,
                                                  const CallbackHandler::Callback callback,
                                                  void* user) {
    if (!callback) {
        return;
    }
    size_t const cp = static_cast<size_t>(priority);
    assert_invariant(cp < PRIORITY_COUNT);
    bool scheduleNow = false;
    {
        utils::LockGuard const lock(mPrewarmCallbackLock);
        PendingPrewarmCallback entry {
            .handler = handler,
            .callback = callback,
            .user = user,
        };
        bool satisfied = true;
        for (size_t q = 0; q <= cp; ++q) {
            entry.targets[q] = mPrewarmTrackers[q].submitted;
            if (entry.targets[q] > mPrewarmTrackers[q].retired) {
                satisfied = false;
            }
        }
        if (satisfied) {
            scheduleNow = true;
        } else {
            mPendingPrewarmCallbacks[cp].push_back(entry);
        }
    }
    if (scheduleNow) {
        mDriver.scheduleCallback(handler, user, callback);
    }
}

void VulkanPipelineCache::resetBoundDynamicState() noexcept {
    mForceDirtyDynamicState = true;
}

void VulkanPipelineCache::resetBoundPipeline() {
    mBoundPipeline = {};
    mBoundDynamicState = {};
    mForceDirtyDynamicState = true;
    mBoundVertexHash = 0;
}

void VulkanPipelineCache::terminate() noexcept {
    for (auto& iter : mPipelines) {
        vkDestroyPipeline(mDevice, iter.second.handle, VKALLOC);
    }
    mPipelines.clear();
    resetBoundPipeline();
    unbindRenderPass();

    std::array<std::deque<PendingPrewarmCallback>, PRIORITY_COUNT> pendingCallbacks;
    {
        utils::LockGuard const lock(mPrewarmCallbackLock);
        for (size_t p = 0; p < PRIORITY_COUNT; ++p) {
            std::swap(pendingCallbacks[p], mPendingPrewarmCallbacks[p]);
        }
    }
    for (auto const& queue : pendingCallbacks) {
        for (PendingPrewarmCallback const& cb : queue) {
            mDriver.scheduleCallback(cb.handler, cb.user, cb.callback);
        }
    }
    mCompilerThreadPool.terminate();

    // The pool dropped any queued save, so one is made here whenever this run created a pipeline
    // (the size check skips the write if it already happened). Nothing created means nothing to
    // add, and some drivers (e.g. SwiftShader) do not return loaded data unchanged.
    if (mPipelinesCreated.load(std::memory_order_relaxed) > 0) {
        savePipelineCache();
    }
    vkDestroyPipelineCache(mDevice, mPipelineCache, VKALLOC);
}

bool VulkanPipelineCache::savePipelineCache() noexcept {
    if (!mContext.isPipelineCachePersistenceEnabled() || !mPlatform.hasInsertBlobFunc() ||
            mPipelineCache == VK_NULL_HANDLE) {
        return true;
    }
    size_t size = 0;
    if (vkGetPipelineCacheData(mDevice, mPipelineCache, &size, nullptr) != VK_SUCCESS) {
        return false;
    }
    if (size == 0 || size == mSavedCacheSize) {
        return true;
    }
    // VK_INCOMPLETE if a pipeline was created since the size was read; the next save gets it.
    std::vector<uint8_t> data(size);
    if (vkGetPipelineCacheData(mDevice, mPipelineCache, &size, data.data()) != VK_SUCCESS) {
        return false;
    }
    mPlatform.insertBlob(PIPELINE_CACHE_KEY, sizeof(PIPELINE_CACHE_KEY), data.data(), size);
    mSavedCacheSize = size;
    return true;
}

void VulkanPipelineCache::gc() noexcept {
    // The timestamp associated with a given cache entry represents "time" as a count of flush
    // events since the cache was constructed. If any cache entry was most recently used over
    // FVK_MAX_PIPELINE_AGE flush events in the past, then we can be sure that it is no longer
    // being used by the GPU, and is therefore safe to destroy or reclaim.
    ++mCurrentTime;

    if (mContext.isPipelineCachePersistenceEnabled()) {
        uint32_t const created = mPipelinesCreated.load(std::memory_order_relaxed);
        if (created != mPipelinesSeen) {
            mPipelinesSeen = created;
            mPipelinesSeenAt = mCurrentTime;
            mPipelinesUnsaved.store(true, std::memory_order_release);
        }
        if (mPipelinesUnsaved.load(std::memory_order_acquire) &&
                mCurrentTime - mPipelinesSeenAt > PIPELINE_CACHE_SAVE_QUIET &&
                !mSaveInFlight.exchange(true, std::memory_order_acquire)) {
            // A failed save is retried after another quiet period, not on every flush.
            mPipelinesUnsaved.store(false, std::memory_order_relaxed);
            mPipelinesSeenAt = mCurrentTime;
            mCompilerThreadPool.queue(CompilerPriorityQueue::LOW, std::make_shared<ProgramToken>(),
                    [this]() {
                        bool const ok = savePipelineCache();
                        if (!ok) {
                            mPipelinesUnsaved.store(true, std::memory_order_release);
                        }
                        mSaveInFlight.store(false, std::memory_order_release);
                    });
        }
    }

    // The Vulkan spec says: "When a command buffer begins recording, all state in that command
    // buffer is undefined." Therefore, we need to clear all bindings at this time.
    resetBoundPipeline();

    auto policy = mContext.getPipelineCacheEvictionPolicy();

    if (policy != PipelineCacheEvictionPolicy::TTL_ONLY) {
        // Capacity based eviction (SIZE or COUNT)
        if (policy == PipelineCacheEvictionPolicy::SIZE) {
            if (mTotalPipelineBinarySize <= FVK_MAX_PIPELINE_CACHE_SIZE) {
                return;
            }
        } else {
            if (mPipelines.size() <= FVK_MAX_PIPELINE_COUNT) {
                return;
            }
        }

        // Figure out which pipelines have exceeded their time to live. Their keys are stored rather
        // than iterators because tsl::robin_map::erase() invalidates every iterator.
        struct ExpiredCandidate {
            Timestamp lastUsed;
            size_t binarySize;
            PipelineKey key;
        };
        using PipeIterator = decltype(mPipelines)::iterator;
        std::vector<ExpiredCandidate> expiredCandidates;
        expiredCandidates.reserve(mPipelines.size());

        for (PipeIterator iter = mPipelines.begin(); iter != mPipelines.end(); ++iter) {
            const PipelineCacheEntry& cacheEntry = iter.value();
            if (cacheEntry.lastUsed + FVK_MAX_PIPELINE_AGE < mCurrentTime) {
                expiredCandidates.push_back({
                    cacheEntry.lastUsed,
                    cacheEntry.binarySize,
                    iter->first,
                });
            }
        }

        // If all pipelines are still within the TTL window, do not evict anything.
        if (expiredCandidates.empty()) {
            return;
        }

        auto const oldestFirst = [](const ExpiredCandidate& a, const ExpiredCandidate& b) {
            return a.lastUsed < b.lastUsed;
        };

        if (policy == PipelineCacheEvictionPolicy::SIZE) {
            // Sort expired candidates oldest-first and evict enough to get back to
            // below FVK_MAX_PIPELINE_CACHE_SIZE
            std::sort(expiredCandidates.begin(), expiredCandidates.end(), oldestFirst);

            const size_t excessSize = mTotalPipelineBinarySize - FVK_MAX_PIPELINE_CACHE_SIZE;
            size_t reclaimedSize = 0;
            size_t evictCount = 0;
            for (const ExpiredCandidate& candidate : expiredCandidates) {
                reclaimedSize += candidate.binarySize;
                ++evictCount;
                if (reclaimedSize >= excessSize) {
                    break;
                }
            }
            expiredCandidates.erase(expiredCandidates.begin() + evictCount, expiredCandidates.end());
        } else {
            // Compute how many expired pipelines to evict to meet count capacity requirements.
            const size_t excessCount = mPipelines.size() - FVK_MAX_PIPELINE_COUNT;
            const size_t evictCount = std::min(excessCount, expiredCandidates.size());

            // Keep only the evictCount oldest candidates.
            std::partial_sort(expiredCandidates.begin(), expiredCandidates.begin() + evictCount,
                    expiredCandidates.end(), oldestFirst);
            expiredCandidates.erase(expiredCandidates.begin() + evictCount, expiredCandidates.end());
        }

        // Erase in place: the iterator returned by erase() is the only one that stays valid. It
        // refers to the entry that was shifted back into the erased bucket, so nothing is skipped.
        PipelineEqual const equal;
        for (PipeIterator iter = mPipelines.begin();
                iter != mPipelines.end() && !expiredCandidates.empty();) {
            auto const candidate = std::find_if(expiredCandidates.begin(), expiredCandidates.end(),
                    [&](const ExpiredCandidate& c) { return equal(c.key, iter->first); });
            if (candidate == expiredCandidates.end()) {
                ++iter;
                continue;
            }
            *candidate = expiredCandidates.back();
            expiredCandidates.pop_back();

            const size_t evictedSize = iter.value().binarySize;
            mTotalPipelineBinarySize = (mTotalPipelineBinarySize >= evictedSize)
                    ? (mTotalPipelineBinarySize - evictedSize)
                    : 0;

            vkDestroyPipeline(mDevice, iter.value().handle, VKALLOC);
            iter = mPipelines.erase(iter);
        }
    } else {
        // Revert back to the previous behavior (TTL_ONLY)
        using ConstPipeIterator = decltype(mPipelines)::const_iterator;
        for (ConstPipeIterator iter = mPipelines.begin(); iter != mPipelines.end();) {
            const PipelineCacheEntry& cacheEntry = iter.value();
            if (cacheEntry.lastUsed + FVK_MAX_PIPELINE_AGE < mCurrentTime) {
                const size_t evictedSize = cacheEntry.binarySize;
                mTotalPipelineBinarySize = (mTotalPipelineBinarySize >= evictedSize)
                        ? (mTotalPipelineBinarySize - evictedSize)
                        : 0;

                vkDestroyPipeline(mDevice, iter->second.handle, VKALLOC);
                iter = mPipelines.erase(iter);
            } else {
                ++iter;
            }
        }
    }

}

bool VulkanPipelineCache::PipelineEqual::operator()(const PipelineKey& k1,
        const PipelineKey& k2) const {
    return 0 == memcmp((const void*) &k1, (const void*) &k2, sizeof(k1));
}

uint16_t VulkanPipelineCache::computeDirtyDynamicState() noexcept {
    if (UTILS_UNLIKELY(mForceDirtyDynamicState)) {
       mForceDirtyDynamicState = false;
        uint16_t mask = DIRTY_NONE;
        if (mHasVertexInputDynamicState) {
            mask |= DIRTY_VERTEX_INPUT;
        }
        if (mHasDynamicState) {
            mask |= DIRTY_DEPTH_BIAS | DIRTY_CULL_MODE | DIRTY_FRONT_FACE | DIRTY_PRIMITIVE_TOPOLOGY |
                    DIRTY_DEPTH_TEST_ENABLE | DIRTY_DEPTH_WRITE_ENABLE | DIRTY_DEPTH_COMPARE_OP |
                    DIRTY_STENCIL_TEST_ENABLE | DIRTY_STENCIL_STATE;
        }
        if (mHasDynamicState2) {
            mask |= DIRTY_DEPTH_BIAS_ENABLE;
        }
        if (mHasColorWriteEnable && mStaticPipelineKey.rasterState.colorTargetCount > 0) {
            mask |= DIRTY_COLOR_WRITE_ENABLE;
        }
        return mask;
    }

    uint16_t dirty = DIRTY_NONE;

    if (mHasVertexInputDynamicState) {
        if (mDynamicVertexHash != mBoundVertexHash) {
            dirty |= DIRTY_VERTEX_INPUT;
        }
    }

    if (mHasDynamicState) {
        RasterState const& dyn = mDynamicPipelineKey.rasterState;
        RasterState const& bound = mBoundDynamicState.rasterState;
        if (dyn.depthBiasConstantFactor != bound.depthBiasConstantFactor ||
                dyn.depthBiasSlopeFactor != bound.depthBiasSlopeFactor) {
            dirty |= DIRTY_DEPTH_BIAS;
        }

        if (dyn.cullMode != bound.cullMode) dirty |= DIRTY_CULL_MODE;
        if (dyn.frontFace != bound.frontFace) dirty |= DIRTY_FRONT_FACE;
        if (mDynamicPipelineKey.topology != mBoundDynamicState.topology) dirty |= DIRTY_PRIMITIVE_TOPOLOGY;

        bool const enableDepth = isDepthTestEnabled(dyn);
        bool const prevEnableDepth = isDepthTestEnabled(bound);
        if (enableDepth != prevEnableDepth) dirty |= DIRTY_DEPTH_TEST_ENABLE;
        if (dyn.depthWriteEnable != bound.depthWriteEnable) dirty |= DIRTY_DEPTH_WRITE_ENABLE;
        if (dyn.depthCompareOp != bound.depthCompareOp) dirty |= DIRTY_DEPTH_COMPARE_OP;

        bool const enableStencil = isStencilTestEnabled(mDynamicPipelineKey.stencilState);
        bool const prevEnableStencil = isStencilTestEnabled(mBoundDynamicState.stencilState);
        if (enableStencil != prevEnableStencil) dirty |= DIRTY_STENCIL_TEST_ENABLE;
        if (memcmp(&mDynamicPipelineKey.stencilState, &mBoundDynamicState.stencilState,
                   sizeof(mDynamicPipelineKey.stencilState)) != 0) {
            dirty |= DIRTY_STENCIL_STATE;
        }
    }

    if (mHasDynamicState2) {
        if (mDynamicPipelineKey.rasterState.depthBiasEnable != mBoundDynamicState.rasterState.depthBiasEnable) {
            dirty |= DIRTY_DEPTH_BIAS_ENABLE;
        }
    }

    if (mHasColorWriteEnable && mStaticPipelineKey.rasterState.colorTargetCount > 0) {
        bool const isMaskDirty = mDynamicPipelineKey.rasterState.colorWriteMask !=
                                 mBoundDynamicState.rasterState.colorWriteMask;
        bool const isTargetCountDirty = mStaticPipelineKey.rasterState.colorTargetCount !=
                                        mBoundPipeline.rasterState.colorTargetCount;
        if (isMaskDirty || isTargetCountDirty) {
            dirty |= DIRTY_COLOR_WRITE_ENABLE;
        }
    }

    return dirty;
}

void VulkanPipelineCache::bindDynamicState(VkCommandBuffer cmdbuffer, uint16_t dirtyMask) {
    if (dirtyMask & DIRTY_VERTEX_INPUT) {
        uint32_t numVertexAttribs = 0;
        uint32_t numVertexBuffers = 0;
        VkVertexInputAttributeDescription2EXT vertexAttributes[VERTEX_ATTRIBUTE_COUNT];
        VkVertexInputBindingDescription2EXT vertexBuffers[VERTEX_ATTRIBUTE_COUNT];
        for (uint32_t i = 0; i < VERTEX_ATTRIBUTE_COUNT; i++) {
            if (mDynamicPipelineKey.vertexAttributes[i].format > 0) {
                vertexAttributes[numVertexAttribs++] = VkVertexInputAttributeDescription2EXT{
                    .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
                    .location = mDynamicPipelineKey.vertexAttributes[i].location,
                    .binding = mDynamicPipelineKey.vertexAttributes[i].binding,
                    .format = (VkFormat) mDynamicPipelineKey.vertexAttributes[i].format,
                    .offset = mDynamicPipelineKey.vertexAttributes[i].offset,
                };
            }
            if (mDynamicPipelineKey.vertexBuffers[i].stride > 0) {
                vertexBuffers[numVertexBuffers++] = VkVertexInputBindingDescription2EXT{
                    .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
                    .binding = mDynamicPipelineKey.vertexBuffers[i].binding,
                    .stride = mDynamicPipelineKey.vertexBuffers[i].stride,
                    .inputRate = (VkVertexInputRate) mDynamicPipelineKey.vertexBuffers[i].inputRate,
                    .divisor = 1,
                };
            }
        }
        mBoundVertexHash = mDynamicVertexHash;
        vkCmdSetVertexInputEXT(cmdbuffer, numVertexBuffers, vertexBuffers, numVertexAttribs, vertexAttributes);
    }

    if (dirtyMask & DIRTY_DEPTH_BIAS) {
        mBoundDynamicState.rasterState.depthBiasConstantFactor =
                mDynamicPipelineKey.rasterState.depthBiasConstantFactor;
        mBoundDynamicState.rasterState.depthBiasSlopeFactor =
                mDynamicPipelineKey.rasterState.depthBiasSlopeFactor;
        vkCmdSetDepthBias(cmdbuffer, mDynamicPipelineKey.rasterState.depthBiasConstantFactor,
                /*depthBiasClamp=*/0.0, mDynamicPipelineKey.rasterState.depthBiasSlopeFactor);
    }

    if (dirtyMask & DIRTY_CULL_MODE) {
        mBoundDynamicState.rasterState.cullMode = mDynamicPipelineKey.rasterState.cullMode;
        vkCmdSetCullModeEXT(cmdbuffer, mDynamicPipelineKey.rasterState.cullMode);
    }

    if (dirtyMask & DIRTY_FRONT_FACE) {
        mBoundDynamicState.rasterState.frontFace = mDynamicPipelineKey.rasterState.frontFace;
        vkCmdSetFrontFaceEXT(cmdbuffer, mDynamicPipelineKey.rasterState.frontFace);
    }

    if (dirtyMask & DIRTY_PRIMITIVE_TOPOLOGY) {
        mBoundDynamicState.topology = mDynamicPipelineKey.topology;
        vkCmdSetPrimitiveTopologyEXT(cmdbuffer, (VkPrimitiveTopology) mDynamicPipelineKey.topology);
    }

    if (dirtyMask & DIRTY_DEPTH_TEST_ENABLE) {
        bool const enableDepthTest = isDepthTestEnabled(mDynamicPipelineKey.rasterState);
        vkCmdSetDepthTestEnableEXT(cmdbuffer, enableDepthTest ? VK_TRUE : VK_FALSE);
    }

    if (dirtyMask & DIRTY_DEPTH_WRITE_ENABLE) {
        mBoundDynamicState.rasterState.depthWriteEnable = mDynamicPipelineKey.rasterState.depthWriteEnable;
        vkCmdSetDepthWriteEnableEXT(cmdbuffer, mDynamicPipelineKey.rasterState.depthWriteEnable);
    }

    if (dirtyMask & DIRTY_DEPTH_COMPARE_OP) {
        mBoundDynamicState.rasterState.depthCompareOp = mDynamicPipelineKey.rasterState.depthCompareOp;
        vkCmdSetDepthCompareOpEXT(cmdbuffer, fvkutils::getCompareOp(mDynamicPipelineKey.rasterState.depthCompareOp));
    }

    if (dirtyMask & DIRTY_STENCIL_TEST_ENABLE) {
        bool const enableStencilTest = isStencilTestEnabled(mDynamicPipelineKey.stencilState);
        vkCmdSetStencilTestEnableEXT(cmdbuffer, enableStencilTest ? VK_TRUE : VK_FALSE);
    }

    if (dirtyMask & DIRTY_STENCIL_STATE) {
        mBoundDynamicState.stencilState = mDynamicPipelineKey.stencilState;
        StencilState const& stencil = mDynamicPipelineKey.stencilState;
        setStencilOperation(cmdbuffer, VK_STENCIL_FACE_FRONT_BIT, stencil.stencilWrite, stencil.front);
        setStencilOperation(cmdbuffer, VK_STENCIL_FACE_BACK_BIT, stencil.stencilWrite, stencil.back);
    }

    if (dirtyMask & DIRTY_DEPTH_BIAS_ENABLE) {
        mBoundDynamicState.rasterState.depthBiasEnable = mDynamicPipelineKey.rasterState.depthBiasEnable;
        vkCmdSetDepthBiasEnableEXT(cmdbuffer, mDynamicPipelineKey.rasterState.depthBiasEnable);
    }

    if (dirtyMask & DIRTY_COLOR_WRITE_ENABLE) {
        mBoundDynamicState.rasterState.colorWriteMask =
                mDynamicPipelineKey.rasterState.colorWriteMask;
        VkBool32 const enableWrite =
                mDynamicPipelineKey.rasterState.colorWriteMask ? VK_TRUE : VK_FALSE;
        VkBool32 writeEnables[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT];
        for (int idx = 0; idx < mStaticPipelineKey.rasterState.colorTargetCount; ++idx) {
            writeEnables[idx] = enableWrite;
        }
        vkCmdSetColorWriteEnableEXT(cmdbuffer, mStaticPipelineKey.rasterState.colorTargetCount,
            writeEnables);
    }
}

} // namespace filament::backend

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
