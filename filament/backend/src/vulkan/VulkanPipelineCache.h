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

#ifndef TNT_FILAMENT_BACKEND_VULKANPIPELINECACHE_H
#define TNT_FILAMENT_BACKEND_VULKANPIPELINECACHE_H

#include "CallbackManager.h"
#include "CompilerThreadPool.h"
#include "VulkanCommands.h"

#include <backend/DriverEnums.h>
#include <backend/TargetBufferInfo.h>

#include <bluevk/BlueVK.h>

#include <utils/bitset.h>
#include <utils/compiler.h>
#include <utils/CString.h>
#include <utils/Hash.h>

#include <tsl/robin_map.h>

#include <atomic>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace test {
struct SkipFrameTestPeer;
struct VulkanPipelineCacheTestPeer;
} // namespace test

namespace filament::backend {

struct VulkanProgram;
struct VulkanBufferObject;
struct VulkanRenderPass;
struct VulkanTexture;
class VulkanPlatform;

// VulkanPipelineCache manages a cache of descriptor sets and pipelines.
//
// Please note the following limitations:
// - Assumes that viewport and scissor should be dynamic. (not baked into VkPipeline)
class VulkanPipelineCache {
public:
    VulkanPipelineCache(VulkanPipelineCache const&) = delete;
    VulkanPipelineCache& operator=(VulkanPipelineCache const&) = delete;

    static constexpr uint32_t SHADER_MODULE_COUNT = 2;
    static constexpr uint32_t VERTEX_ATTRIBUTE_COUNT = MAX_VERTEX_ATTRIBUTE_COUNT;

#if defined(__clang__)
    #pragma clang diagnostic push
    #pragma clang diagnostic warning "-Wpadded"
#endif

    // The RasterState POD contains standard graphics-related state like blending, culling, etc.
    // The following states are omitted because Filament never changes them:
    // >>> depthClampEnable, rasterizerDiscardEnable, depthBoundsTestEnable, stencilTestEnable
    // >>> minSampleShading, alphaToOneEnable, sampleShadingEnable, minDepthBounds, maxDepthBounds,
    // >>> depthBiasClamp, polygonMode, lineWidth
    struct RasterState {
        VkCullModeFlags       cullMode : 2;
        VkFrontFace           frontFace : 2;
        VkBool32              depthBiasEnable : 1;
        VkBool32              blendEnable : 1;
        VkBool32              depthWriteEnable : 1;
        VkBool32              alphaToCoverageEnable : 1;
        VkBlendFactor         srcColorBlendFactor : 5; // offset = 1 byte
        VkBlendFactor         dstColorBlendFactor : 5;
        VkBlendFactor         srcAlphaBlendFactor : 5;
        VkBlendFactor         dstAlphaBlendFactor : 5;
        VkColorComponentFlags colorWriteMask : 4;
        uint8_t               rasterizationSamples : 4;// offset = 4 bytes
        uint8_t               depthClamp : 4;
        uint8_t               colorTargetCount;        // offset = 5 bytes
        BlendEquation         colorBlendOp : 4;        // offset = 6 bytes
        BlendEquation         alphaBlendOp : 4;
        SamplerCompareFunc    depthCompareOp;          // offset = 7 bytes
        float                 depthBiasConstantFactor; // offset = 8 bytes
        float                 depthBiasSlopeFactor;    // offset = 12 bytes
    };

    static_assert(std::is_trivially_copyable<RasterState>::value,
            "RasterState must be a POD for fast hashing.");

    static_assert(sizeof(RasterState) == 16, "RasterState must not have implicit padding.");

    /**
     * Creates a new instance of a pipeline cache for graphics pipelines.
     *
     * @param driver The driver this is being instantiated for. This is used only for construction of
     *               the callback manager, which references the driver for scheduling callbacks.
     * @param platform Provides the device that the pipelines will be created and run on. With
     *                 backend.vulkan.enable_pipeline_cache_persistence, its blob cache also
     *                 persists the driver's VkPipelineCache across runs: read here, so the blob
     *                 functions must be set before the Engine is created; written on the
     *                 compiler thread once gc() sees pipeline creation go quiet, and by
     *                 terminate().
     * @param context Information about the current instance of Vulkan, such as supported extensions,
     *                and enabled features.
     */
    VulkanPipelineCache(DriverBase& driver, VulkanPlatform& platform,
            VulkanContext const& context);

    // Loads a fake pipeline into memory on a separate thread, with the intent of
    // preloading the Vulkan cache with enough information to have a cache hit when
    // compiling the pipeline on the main thread at draw time. This is very dependent
    // on the implementation of the driver on the current device; it's expected to work
    // on devices with VK_EXT_vertex_input_dynamic_state and VK_KHR_dynamic_rendering.
    void asyncPrewarmCache(resource_ptr<VulkanProgram> vprogram, VkPipelineLayout layout,
                           StereoscopicType stereoscopicType, uint8_t stereoscopicViewCount,
                           CompilerPriorityQueue priority);

    // Notifies the callback once all in-flight async cache prewarm jobs are complete.
    // This typically signals that it is safe to use a material at draw time without
    // hitching.
    void addCachePrewarmCallback(CallbackHandler* handler,
                                 const CallbackHandler::Callback callback,
                                 void* user);

    // Creates a new pipeline if necessary and binds it using vkCmdBindPipeline.
    void bindPipeline(VulkanCommandBuffer* commands);

    // Registers a vertex input layout and returns its canonical deduplicated ID.
    // ID 0 is reserved for empty (attribute-less) vertex input. Backend-thread only.
    uint32_t registerVertexInput(
            VkVertexInputAttributeDescription const* attribDesc, uint32_t attribCount,
            VkVertexInputBindingDescription const* bufferDesc, uint32_t bindingCount);

    // Each of the following methods are fast and do not make Vulkan calls.
    void bindLayout(VkPipelineLayout layout) noexcept;
    void bindProgram(fvkmemory::resource_ptr<VulkanProgram> program) noexcept;
    void bindRasterState(RasterState const& rasterState) noexcept;
    void bindStencilState(StencilState const& stencilState) noexcept;
    void bindRenderPass(fvkmemory::resource_ptr<VulkanRenderPass> const& renderPass,
            int subpassIndex) noexcept;
    void unbindRenderPass() noexcept;
    void bindPrimitiveTopology(VkPrimitiveTopology topology) noexcept;
    void bindVertexInput(uint32_t vertexInputId) noexcept;

    // Force recording all the dynamic state on the next bindPipeline call by setting
    // all the dynamic states as dirty.
    void resetBoundDynamicState() noexcept;

    // Set the current bindings for the pipeline and descriptor sets back to empty.
    void resetBoundPipeline();

    // Destroys all managed Vulkan objects. This should be called before changing the VkDevice.
    void terminate() noexcept;
    void gc() noexcept;

private:
    friend struct ::test::SkipFrameTestPeer;
    friend struct ::test::VulkanPipelineCacheTestPeer;

    // PIPELINE CACHE KEY
    // ------------------

    // Equivalent to VkVertexInputAttributeDescription but half as big.
    struct VertexInputAttributeDescription {
        VertexInputAttributeDescription& operator=(const VkVertexInputAttributeDescription& that) {
            assert_invariant(that.location <= 0xffu);
            assert_invariant(that.binding <= 0xffu);
            assert_invariant(uint32_t(that.format) <= 0xffffu);
            location = that.location;
            binding = that.binding;
            format = that.format;
            offset = that.offset;
            return *this;
        }
        operator VkVertexInputAttributeDescription() const {
            return { location, binding, VkFormat(format), offset };
        }
        uint8_t     location;
        uint8_t     binding;
        uint16_t    format;
        uint32_t    offset;
    };

    // Equivalent to VkVertexInputBindingDescription but not as big.
    struct VertexInputBindingDescription {
        VertexInputBindingDescription& operator=(const VkVertexInputBindingDescription& that) {
            assert_invariant(that.binding <= 0xffffu);
            binding = that.binding;
            stride = that.stride;
            inputRate = that.inputRate;
            return *this;
        }
        operator VkVertexInputBindingDescription() const {
            return { binding, stride, (VkVertexInputRate) inputRate };
        }
        uint16_t binding;
        uint16_t inputRate;
        uint32_t stride;
    };

    // Canonical, zero-padded vertex input layout key used for deduplication.
    struct VertexInputDescription {
        VertexInputAttributeDescription attributes[VERTEX_ATTRIBUTE_COUNT];
        VertexInputBindingDescription bindings[VERTEX_ATTRIBUTE_COUNT];
        uint8_t attributeCount;
        uint8_t bindingCount;
        uint8_t padding[2];
    };

    static_assert(std::is_trivially_copyable<VertexInputDescription>::value,
            "VertexInputDescription must be trivially copyable for fast hashing.");
    static_assert(sizeof(VertexInputDescription) == 260,
            "VertexInputDescription must not have implicit padding.");
    static_assert(sizeof(VertexInputDescription) % 4 == 0,
            "VertexInputDescription size must be a multiple of 4 for murmur hashing.");

    using VertexInputHashFn = utils::hash::MurmurHashFn<VertexInputDescription>;

    // The pipeline key is a POD that represents all currently bound states that form the immutable
    // VkPipeline object. The size:offset comments below are expressed in bytes.
    struct PipelineKey {                                // size : offset
        VkShaderModule shaders[SHADER_MODULE_COUNT];    //  16  : 0
        uint64_t compatibleRenderPassHash;              //   8  : 16
        VkPipelineLayout layout;                        //   8  : 24
        RasterState rasterState;                        //  16  : 32
        StencilState stencilState;                      //  12  : 48
        uint32_t vertexInputId;                         //   4  : 60
        uint16_t topology;                              //   2  : 64
        uint8_t subpassIndex;                           //   1  : 66
        // Non-zero if the pipeline is used in a protected command buffer. Only meaningful if
        // VK_EXT_pipeline_protected_access is enabled, otherwise it is always zero.
        uint8_t protectedAccess;                        //   1  : 67
        uint32_t padding;                               //   4  : 68
    };

    // Provides information about any dynamic state that should be used in creation of the
    // pipeline (if supported).
    struct PipelineDynamicOptions {
        // Requires `VK_EXT_vertex_input_dynamic_state` to enable.
        bool useDynamicVertexInputState = false;
        // Requires `VK_KHR_dynamic_rendering` to enable.
        bool useDynamicRenderPasses = false;
        // Only used if `useDynamicRenderPasses` is true.
        StereoscopicType stereoscopicType = StereoscopicType::NONE;
        // Only used if `stereoscopicType` is `StereoscopicType::MULTIVIEW`.
        uint8_t stereoscopicViewCount = 2;
    };

    static_assert(std::is_trivially_copyable<PipelineKey>::value,
            "PipelineKey must be trivially copyable for fast hashing.");
    static_assert(sizeof(PipelineKey) == 72, "PipelineKey must not have implicit padding.");
    static_assert(sizeof(PipelineKey) % 4 == 0,
            "PipelineKey size must be a multiple of 4 for murmur hashing.");

    using PipelineHashFn = utils::hash::MurmurHashFn<PipelineKey>;

    struct PipelineEqual {
        bool operator()(const PipelineKey& k1, const PipelineKey& k2) const;
    };

#if defined(__clang__)
    #pragma clang diagnostic pop
#endif

    // Ready-to-pass static createPipeline() vertex-input arrays.
    struct VertexInputEntry {
        VkVertexInputAttributeDescription attributes[VERTEX_ATTRIBUTE_COUNT];
        VkVertexInputBindingDescription bindings[VERTEX_ATTRIBUTE_COUNT];
        uint32_t attributeCount = 0;
        uint32_t bindingCount = 0;
    };

    // Ready-to-pass vkCmdSetVertexInputEXT() arrays, allocated only when
    // mHasVertexInputDynamicState is true.
    struct DynamicVertexInputEntry {
        VkVertexInputAttributeDescription2EXT attributes[VERTEX_ATTRIBUTE_COUNT];
        VkVertexInputBindingDescription2EXT bindings[VERTEX_ATTRIBUTE_COUNT];
    };

    static VertexInputEntry const& getPrewarmVertexInput() noexcept;

    // The timestamp associated with a given cache entry represents time as a count of flush
    // events since the cache was constructed. If any cache entry was most recently used over
    // FVK_MAX_PIPELINE_AGE flushes in the past, then we can be sure that it is no longer
    // being used by the GPU, and is therefore safe to destroy or reclaim.
    using Timestamp = uint64_t;
    Timestamp mCurrentTime = 0;

    struct PipelineCacheEntry {
        VkPipeline handle;
        Timestamp lastUsed;
        size_t binarySize = 0;
    };

    using PipelineMap = tsl::robin_map<PipelineKey, PipelineCacheEntry,
            PipelineHashFn, PipelineEqual>;

    PipelineCacheEntry* getOrCreatePipeline() noexcept;

    PipelineMap mPipelines;

    // Backend-thread-only canonical vertex input layout registry. Index 0 is reserved for empty
    // (attribute-less) vertex input. mVertexInputHashes stores the Murmur3 hash of each entry's
    // canonical VertexInputDescription for fast deduplication without instantiating a second
    // robin_map. mDynamicVertexInputEntries is populated in parallel with mVertexInputEntries
    // only when mHasVertexInputDynamicState is true.
    std::vector<VertexInputEntry> mVertexInputEntries;
    std::vector<uint32_t> mVertexInputHashes;
    std::vector<DynamicVertexInputEntry> mDynamicVertexInputEntries;

    // Creates a pipeline, with all optional dynamic pipeline states disabled.
    // Note - because PipelineDynamicOptions is defined within VulkanPipelineCache,
    // we cannot define the function with a default arg for it explicitly.
    inline VkPipeline createPipeline(const PipelineKey& key, VkRenderPass renderPass,
            VertexInputEntry const* vertexInput, size_t* outBinarySize) noexcept {
        return createPipeline(key, renderPass, vertexInput, {}, outBinarySize);
    }

    // These helpers all return unstable pointers that should not be stored.
    VkPipeline createPipeline(const PipelineKey& key, VkRenderPass renderPass,
            VertexInputEntry const* vertexInput, const PipelineDynamicOptions& dynamicOptions,
            size_t* outBinarySize) noexcept;

    uint16_t computeDirtyDynamicState() noexcept;

    void bindDynamicState(VkCommandBuffer cmdbuffer, uint16_t dirtyMask);

    // Writes mPipelineCache to the platform's blob cache if its size changed. Returns false if the
    // data could not be read. Runs on the compiler thread, or in terminate() once it has stopped.
    bool savePipelineCache() noexcept;

    // Immutable state.
    VkDevice mDevice = VK_NULL_HANDLE;

    // Vuklan Driver pipeline cache handle. In the cases a pipeline has been  evicted by the `gc`,
    // recreating the same pipeline is cheaper, helping with frame stalling.
    VkPipelineCache mPipelineCache = VK_NULL_HANDLE;

    VulkanPlatform& mPlatform;

    // Pipelines created so far, by the driver thread or the prewarm thread.
    std::atomic<uint32_t> mPipelinesCreated = 0;

    // gc()'s last reading of mPipelinesCreated, the flush event at which it last moved (or a save
    // was queued), and whether pipelines have been created since the cache was last saved. The
    // compiler thread sets the last one back when a save fails.
    uint32_t mPipelinesSeen = 0;
    Timestamp mPipelinesSeenAt = 0;
    std::atomic<bool> mPipelinesUnsaved = false;

    // Size of the data last read or written, so a save that finds the cache the same size writes
    // nothing. Only savePipelineCache() uses it after construction.
    size_t mSavedCacheSize = 0;

    // Static state used for VkPipeline creation and cache lookup.
    // Dynamically handled fields are set to 0 during binding.
    PipelineKey mStaticPipelineKey = {};

    // Currently active VkRenderPass handle, kept out-of-band from PipelineKey so compatible render
    // passes share cached VkPipelines. Only accessed on the driver thread and passed explicitly to
    // createPipeline() on cache misses.
    VkRenderPass mBoundRenderPass = VK_NULL_HANDLE;

    // Dynamic state populated by bind* methods.
    PipelineKey mDynamicPipelineKey = {};

    // Current bindings for the pipeline.
    PipelineKey mBoundPipeline = {};

    // Dynamic state currently recorded in the active command buffer.
    PipelineKey mBoundDynamicState = {};

    // Dynamic vertex input ID staged by bindVertexInput() and recorded in the command buffer.
    uint32_t mDynamicVertexInputId = 0;
    uint32_t mBoundVertexInputId = UINT32_MAX;

    // Set to true on command buffer resets to force all dynamic states to emit on the first draw.
    bool mForceDirtyDynamicState = true;

    // Age of the command buffer that mBoundPipeline, mBoundDynamicState and mBoundVertexInputId
    // were recorded into. Bound state does not carry over to another command buffer, so
    // bindPipeline() discards it when the age changes. Age 0 is never handed out, so the initial
    // value never matches.
    uint64_t mBoundAge = 0;

    // Thread pool that allows us to "prewarm" the pipeline cache, reducing draw-time
    // pipeline compilation time.
    CompilerThreadPool mCompilerThreadPool;

    // Callback manager that allows us to notify the frontend when a set of pipelines have
    // been prewarmed, signifying that it is safe to compile pipelines at draw time.
    CallbackManager mCallbackManager;

    // Cached context capabilities for dynamic state extensions
    bool const mHasVertexInputDynamicState;
    bool const mHasDynamicState;
    bool const mHasDynamicState2;
    bool const mHasColorWriteEnable;
    bool const mHasPipelineProtectedAccess;

    // Total accumulated binary size (in bytes) of all entries currently in mPipelines.
    size_t mTotalPipelineBinarySize = 0;

    [[maybe_unused]] VulkanContext const& mContext;

    // Name of the bound program, used for perfetto tracing.
    utils::CString mBoundProgram;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANPIPELINECACHE_H
