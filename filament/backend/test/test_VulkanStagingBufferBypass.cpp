/*
 * Copyright (C) 2026 The Android Open Source Project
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

#include "BackendTest.h"
#include "Lifetimes.h"
#include "ShaderGenerator.h"
#include "Skip.h"
#include "Workarounds.h"

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/VulkanCommands.h"
#include "vulkan/VulkanDescriptorSetCache.h"
#include "vulkan/VulkanDescriptorSetLayoutCache.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanHandles.h"

#include <backend/BufferDescriptor.h>
#include <backend/DescriptorSetOffsetArray.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PipelineState.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>
#include <backend/Program.h>

#include <bluevk/BlueVK.h>

#include <private/utils/FeatureFlagManager.h>

#include <utils/FixedCapacityVector.h>

#include <math/vec2.h>
#include <math/vec4.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <set>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

struct VulkanStagingBufferTestPeer {
    static VulkanCommands& commands(VulkanDriver& driver) { return driver.mCommands; }

    static VulkanDescriptorSetCache& descriptorSetCache(VulkanDriver& driver) {
        return driver.mDescriptorSetCache;
    }

    static VulkanDescriptorSetLayoutCache& layoutCache(VulkanDriver& driver) {
        return driver.mDescriptorSetLayoutCache;
    }

    static VkSampler getSampler(VulkanDriver& driver, SamplerParams params) {
        return driver.mSamplerCache.getSampler({ .sampler = params });
    }

    template<typename T, typename H>
    static fvkmemory::resource_ptr<T> cast(VulkanDriver& driver, Handle<H> handle) {
        return fvkmemory::resource_ptr<T>::cast(&driver.mResourceManager, handle);
    }
};

namespace {

constexpr uint32_t kTargetSize = 8;

struct FullScreenTriangle {
    BufferObjectHandle vbo;
    VertexBufferInfoHandle vbi;
    VertexBufferHandle vb;
    IndexBufferHandle ib;
    RenderPrimitiveHandle rp;
};

BufferDescriptor makeBufferDescriptor(void const* src, size_t numBytes) {
    void* copy = std::malloc(numBytes);
    std::memcpy(copy, src, numBytes);
    return BufferDescriptor(copy, numBytes, [](void* buffer, size_t, void*) { std::free(buffer); });
}

template<typename T>
void uploadRawBuffer(DriverApi& api, BufferObjectHandle bo, T const* data, size_t count,
        uint32_t byteOffset = 0) {
    api.updateBufferObject(bo, makeBufferDescriptor(data, sizeof(T) * count), byteOffset);
}

template<typename T>
void uploadBuffer(DriverApi& api, BufferObjectHandle bo, T const& data, uint32_t byteOffset = 0) {
    uploadRawBuffer(api, bo, &data, 1, byteOffset);
}

void uploadIndices(DriverApi& api, IndexBufferHandle ib, uint32_t const* indices, size_t count,
        uint32_t byteOffset = 0) {
    api.updateIndexBuffer(ib, makeBufferDescriptor(indices, sizeof(uint32_t) * count), byteOffset);
}

FullScreenTriangle createFullScreenTriangle(DriverApi& api, Cleanup& cleanup) {
    AttributeArray attributes = {};
    attributes[0] = Attribute{
        .offset = 0,
        .stride = sizeof(float2),
        .buffer = 0,
        .type = ElementType::FLOAT2,
        .flags = 0,
    };

    static constexpr float2 kVertices[3] = {
        { -1.0f, -1.0f },
        {  3.0f, -1.0f },
        { -1.0f,  3.0f },
    };
    static constexpr uint32_t kIndices[3] = { 0, 1, 2 };

    auto vbo = cleanup.add(api.createBufferObject(
            sizeof(kVertices), BufferObjectBinding::VERTEX, BufferUsage::STATIC));
    auto vbi = cleanup.add(api.createVertexBufferInfo(1, 1, attributes));
    auto vb = cleanup.add(api.createVertexBuffer(3, vbi));
    api.setVertexBufferObject(vb, 0, vbo);
    uploadRawBuffer(api, vbo, kVertices, 3);

    auto ib = cleanup.add(api.createIndexBuffer(ElementType::UINT, 3, BufferUsage::STATIC));
    uploadIndices(api, ib, kIndices, 3);

    auto rp = cleanup.add(api.createRenderPrimitive(vb, ib, PrimitiveType::TRIANGLES));
    return { vbo, vbi, vb, ib, rp };
}

struct OffscreenTarget {
    TextureHandle color;
    RenderTargetHandle rt;
};

OffscreenTarget createOffscreenTarget(DriverApi& api, Cleanup& cleanup) {
    auto color = cleanup.add(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kTargetSize, kTargetSize, 1,
            TextureUsage::COLOR_ATTACHMENT TEXTURE_USAGE_READ_PIXELS));
    auto rt = cleanup.add(api.createRenderTarget(TargetBufferFlags::COLOR0, kTargetSize,
            kTargetSize, 1, 1, { { color } }, {}, {}));
    return { color, rt };
}

struct ReadbackResult {
    std::vector<uint8_t> pixels;
    bool completed = false;
};

void queueReadback(DriverApi& api, RenderTargetHandle rt, ReadbackResult& out) {
    out.pixels.assign(size_t(kTargetSize) * kTargetSize * 4, 0);
    out.completed = false;
    PixelBufferDescriptor pbd(out.pixels.data(), out.pixels.size(),
            PixelDataFormat::RGBA, PixelDataType::UBYTE,
            [](void*, size_t, void* user) {
                static_cast<ReadbackResult*>(user)->completed = true;
            },
            &out);
    api.readPixels(rt, 0, 0, kTargetSize, kTargetSize, std::move(pbd));
}

void expectSolidColor(ReadbackResult const& result, std::array<uint8_t, 4> expected,
        char const* label) {
    ASSERT_TRUE(result.completed) << label;
    for (size_t i = 0; i < result.pixels.size(); i += 4) {
        EXPECT_NEAR(result.pixels[i + 0], expected[0], 1) << label << " pixel " << (i / 4) << " R";
        EXPECT_NEAR(result.pixels[i + 1], expected[1], 1) << label << " pixel " << (i / 4) << " G";
        EXPECT_NEAR(result.pixels[i + 2], expected[2], 1) << label << " pixel " << (i / 4) << " B";
        EXPECT_NEAR(result.pixels[i + 3], expected[3], 1) << label << " pixel " << (i / 4) << " A";
    }
}

DescriptorSetLayoutHandle createLayout(DriverApi& api, Cleanup& cleanup,
        std::initializer_list<DescriptorSetLayoutDescriptor> descriptors) {
    DescriptorSetLayout dsl;
    dsl.descriptors.reserve(descriptors.size());
    for (auto const& d : descriptors) {
        dsl.descriptors.push_back(d);
    }
    return cleanup.add(api.createDescriptorSetLayout(std::move(dsl)));
}

const char* const kFullscreenVs = R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy, 0.0, 1.0);
#if defined(TARGET_VULKAN_ENVIRONMENT)
    gl_Position.y = -gl_Position.y;
#endif
})";

// Records some of the Vulkan calls made while in scope.
class VulkanCallRecorder {
public:
    enum class Type : uint8_t {
        COPY,         // vkCmdCopyBuffer
        BARRIER,      // vkCmdPipelineBarrier, unless it only has image barriers
        BEGIN_PASS,   // vkCmdBeginRenderPass
        END_COMMANDS, // vkEndCommandBuffer
    };

    struct Call {
        Type type;
        VkPipelineStageFlags srcStages = 0;
        VkPipelineStageFlags dstStages = 0;
        VkAccessFlags srcAccess = 0;
        VkAccessFlags dstAccess = 0;
    };

    VulkanCallRecorder() {
        sCalls.clear();
        sUniformBuffers.clear();
        sPoolCount = 0;
        sSetCount = 0;
        sDynamicWriteCount = 0;
        sCopyBuffer = std::exchange(bluevk::vkCmdCopyBuffer, copyBuffer);
        sPipelineBarrier = std::exchange(bluevk::vkCmdPipelineBarrier, pipelineBarrier);
        sBeginRenderPass = std::exchange(bluevk::vkCmdBeginRenderPass, beginRenderPass);
        sEndCommandBuffer = std::exchange(bluevk::vkEndCommandBuffer, endCommandBuffer);
        sCreateDescriptorPool =
                std::exchange(bluevk::vkCreateDescriptorPool, createDescriptorPool);
        sAllocateDescriptorSets =
                std::exchange(bluevk::vkAllocateDescriptorSets, allocateDescriptorSets);
        sUpdateDescriptorSets =
                std::exchange(bluevk::vkUpdateDescriptorSets, updateDescriptorSets);
    }

    ~VulkanCallRecorder() {
        bluevk::vkCmdCopyBuffer = sCopyBuffer;
        bluevk::vkCmdPipelineBarrier = sPipelineBarrier;
        bluevk::vkCmdBeginRenderPass = sBeginRenderPass;
        bluevk::vkEndCommandBuffer = sEndCommandBuffer;
        bluevk::vkCreateDescriptorPool = sCreateDescriptorPool;
        bluevk::vkAllocateDescriptorSets = sAllocateDescriptorSets;
        bluevk::vkUpdateDescriptorSets = sUpdateDescriptorSets;
    }

    VulkanCallRecorder(VulkanCallRecorder const&) = delete;
    VulkanCallRecorder& operator=(VulkanCallRecorder const&) = delete;

    // Returns the calls since the last time that this was called.
    std::vector<Call> take() { return std::exchange(sCalls, {}); }

    size_t copyCount() const {
        return std::count_if(sCalls.begin(), sCalls.end(),
                [](Call const& call) { return call.type == Type::COPY; });
    }

    // The distinct buffers that were written into descriptor sets.
    std::set<VkBuffer>& uniformBuffers() { return sUniformBuffers; }

    // The number of writes of uniform buffers with a dynamic offset into descriptor sets.
    size_t dynamicWriteCount() const { return sDynamicWriteCount; }

    // The layout of the last VkDescriptorSet that was allocated.
    VkDescriptorSetLayout lastLayout() const { return sLastLayout; }

    size_t descriptorPoolCount() const { return sPoolCount; }
    size_t descriptorSetCount() const { return sSetCount; }

private:
    static VKAPI_ATTR void VKAPI_CALL copyBuffer(VkCommandBuffer commands, VkBuffer src,
            VkBuffer dst, uint32_t regionCount, VkBufferCopy const* regions) {
        sCalls.push_back({ Type::COPY });
        sCopyBuffer(commands, src, dst, regionCount, regions);
    }

    static VKAPI_ATTR void VKAPI_CALL pipelineBarrier(VkCommandBuffer commands,
            VkPipelineStageFlags srcStages, VkPipelineStageFlags dstStages,
            VkDependencyFlags flags, uint32_t memoryCount, VkMemoryBarrier const* memory,
            uint32_t bufferCount, VkBufferMemoryBarrier const* buffers, uint32_t imageCount,
            VkImageMemoryBarrier const* images) {
        if (memoryCount + bufferCount > 0) {
            Call call{ Type::BARRIER, srcStages, dstStages };
            for (uint32_t i = 0; i < memoryCount; i++) {
                call.srcAccess |= memory[i].srcAccessMask;
                call.dstAccess |= memory[i].dstAccessMask;
            }
            for (uint32_t i = 0; i < bufferCount; i++) {
                call.srcAccess |= buffers[i].srcAccessMask;
                call.dstAccess |= buffers[i].dstAccessMask;
            }
            sCalls.push_back(call);
        }
        sPipelineBarrier(commands, srcStages, dstStages, flags, memoryCount, memory, bufferCount,
                buffers, imageCount, images);
    }

    static VKAPI_ATTR void VKAPI_CALL beginRenderPass(VkCommandBuffer commands,
            VkRenderPassBeginInfo const* info, VkSubpassContents contents) {
        sCalls.push_back({ Type::BEGIN_PASS });
        sBeginRenderPass(commands, info, contents);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL endCommandBuffer(VkCommandBuffer commands) {
        sCalls.push_back({ Type::END_COMMANDS });
        return sEndCommandBuffer(commands);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createDescriptorPool(VkDevice device,
            VkDescriptorPoolCreateInfo const* info, VkAllocationCallbacks const* allocator,
            VkDescriptorPool* pool) {
        sPoolCount++;
        return sCreateDescriptorPool(device, info, allocator, pool);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL allocateDescriptorSets(VkDevice device,
            VkDescriptorSetAllocateInfo const* info, VkDescriptorSet* sets) {
        sSetCount += info->descriptorSetCount;
        sLastLayout = info->pSetLayouts[info->descriptorSetCount - 1];
        return sAllocateDescriptorSets(device, info, sets);
    }

    static VKAPI_ATTR void VKAPI_CALL updateDescriptorSets(VkDevice device, uint32_t writeCount,
            VkWriteDescriptorSet const* writes, uint32_t copyCount,
            VkCopyDescriptorSet const* copies) {
        for (uint32_t i = 0; i < writeCount; i++) {
            if (writes[i].pBufferInfo) {
                sUniformBuffers.insert(writes[i].pBufferInfo->buffer);
            }
            if (writes[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
                sDynamicWriteCount++;
            }
        }
        sUpdateDescriptorSets(device, writeCount, writes, copyCount, copies);
    }

    static inline std::vector<Call> sCalls;
    static inline std::set<VkBuffer> sUniformBuffers;
    static inline size_t sPoolCount = 0;
    static inline size_t sSetCount = 0;
    static inline size_t sDynamicWriteCount = 0;
    static inline VkDescriptorSetLayout sLastLayout = VK_NULL_HANDLE;
    static inline PFN_vkCmdCopyBuffer sCopyBuffer = nullptr;
    static inline PFN_vkCmdPipelineBarrier sPipelineBarrier = nullptr;
    static inline PFN_vkCmdBeginRenderPass sBeginRenderPass = nullptr;
    static inline PFN_vkEndCommandBuffer sEndCommandBuffer = nullptr;
    static inline PFN_vkCreateDescriptorPool sCreateDescriptorPool = nullptr;
    static inline PFN_vkAllocateDescriptorSets sAllocateDescriptorSets = nullptr;
    static inline PFN_vkUpdateDescriptorSets sUpdateDescriptorSets = nullptr;
};

VKAPI_ATTR void VKAPI_CALL ignoreBindDescriptorSets(VkCommandBuffer, VkPipelineBindPoint,
        VkPipelineLayout, uint32_t, uint32_t, VkDescriptorSet const*, uint32_t, uint32_t const*) {}

using Call = VulkanCallRecorder::Type;

std::vector<Call> getTypes(std::vector<VulkanCallRecorder::Call> const& calls) {
    std::vector<Call> types;
    for (auto const& call: calls) {
        types.push_back(call.type);
    }
    return types;
}

constexpr VkPipelineStageFlags SHADER_STAGES =
        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;

char const* const kUniformColorFs = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Params {
    vec4 colorA;
    vec4 colorB;
    vec4 colorC;
} params;
void main() {
    fragColor = vec4(params.colorA.r, params.colorB.g, params.colorC.b, 1.0);
})";

} // namespace

class VulkanStagingBufferBypassTest : public BackendTest {
protected:
    explicit VulkanStagingBufferBypassTest(bool enableBypass = true)
            : BackendTest(makeDriverConfig(enableBypass)) {}

    // What kUniformColorFs reads.
    struct ThreeColors {
        float4 colorA;
        float4 colorB;
        float4 colorC;
    };

    // Creates what is needed to draw a full screen triangle with kUniformColorFs, except for the
    // uniform buffer.
    struct UniformColorScene {
        FullScreenTriangle triangle;
        DescriptorSetHandle descriptorSet;
        PipelineState pipeline;
    };

    UniformColorScene createUniformColorScene(BufferObjectHandle ubo) {
        auto& api = getDriverApi();
        auto swapChain = addCleanup(createSwapChain());
        api.makeCurrent(swapChain, swapChain);

        UniformColorScene scene;
        scene.triangle = createFullScreenTriangle(api, *mCleanup);
        auto dsl = createLayout(api, *mCleanup, {
            { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 },
        });
        scene.descriptorSet = addCleanup(api.createDescriptorSet(dsl));
        api.updateDescriptorSetBuffer(scene.descriptorSet, 0, ubo, 0, sizeof(ThreeColors));

        scene.pipeline = getColorWritePipelineState();
        scene.pipeline.program = makeVulkanProgram(kUniformColorFs, {
            { 0, { { "Params", DescriptorType::UNIFORM_BUFFER, 0 } } },
        });
        scene.pipeline.primitiveType = PrimitiveType::TRIANGLES;
        scene.pipeline.vertexBufferInfo = scene.triangle.vbi;
        scene.pipeline.pipelineLayout.setLayout[0] = { dsl };
        return scene;
    }

    // Creates a uniform buffer and an index buffer, uploads into each of them, and returns how many
    // staging copies that took. The buffers are then destroyed, so that the next call can reuse
    // them if their memory is suitable.
    size_t countCopiesOfIdleBuffers(BufferUsage usage) {
        auto& api = getDriverApi();
        VulkanCallRecorder recorder;
        auto ubo = api.createBufferObject(sizeof(float4), BufferObjectBinding::UNIFORM, usage);
        uploadBuffer(api, ubo, float4(1.0f));
        api.destroyBufferObject(ubo);
        uint32_t const indices[3] = { 0, 1, 2 };
        auto ib = api.createIndexBuffer(ElementType::UINT, 3, usage);
        uploadIndices(api, ib, indices, 3);
        api.destroyIndexBuffer(ib);
        flushAndWait();
        api.skipFrame(SkipFrameFlags::KEEP_CACHES);
        api.skipFrame(SkipFrameFlags::KEEP_CACHES);
        flushAndWait();
        return recorder.copyCount();
    }

    // Returns true if there is memory that is fast for the GPU and that the CPU can write into.
    // On a discrete GPU, this requires at least a small BAR.
    bool hasMappableDeviceMemory() {
        auto const properties = getMemoryProperties();
        constexpr VkMemoryPropertyFlags FLAGS = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        return std::any_of(properties.memoryTypes,
                properties.memoryTypes + properties.memoryTypeCount,
                [](VkMemoryType const& type) { return (type.propertyFlags & FLAGS) == FLAGS; });
    }

    bool isUnifiedMemoryArchitecture() {
        auto const properties = getMemoryProperties();
        return std::all_of(properties.memoryHeaps,
                properties.memoryHeaps + properties.memoryHeapCount, [](VkMemoryHeap const& heap) {
                    return bool(heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT);
                });
    }

    VkPhysicalDeviceMemoryProperties getMemoryProperties() {
        VkPhysicalDeviceMemoryProperties properties;
        bluevk::vkGetPhysicalDeviceMemoryProperties(
                static_cast<VulkanPlatform*>(getPlatform())->getPhysicalDevice(), &properties);
        return properties;
    }

    void drawToTarget(RenderTargetHandle rt, PipelineState const& ps, RenderPrimitiveHandle rp,
            double4 clearColor = double4(0, 0, 0, 1)) {
        auto& api = getDriverApi();
        RenderPassParams params = getClearColorDepthRenderPass(clearColor);
        params.viewport = { 0, 0, kTargetSize, kTargetSize };
        api.beginRenderPass(rt, params);
        api.bindPipeline(ps);
        api.bindRenderPrimitive(rp);
        api.draw2(0, 3, 1);
        api.endRenderPass();
    }

    ProgramHandle makeVulkanProgram(char const* fs,
            std::initializer_list<std::pair<descriptor_set_t,
                    std::initializer_list<Program::Descriptor>>> sets) {
        auto& api = getDriverApi();
        ShaderGenerator shaderGen(kFullscreenVs, fs, sBackend, sIsMobilePlatform);
        Program prog = shaderGen.getProgram(api);
        for (auto const& [setIndex, bindings] : sets) {
            Program::DescriptorBindingsInfo info(bindings.size());
            size_t i = 0;
            for (auto const& b : bindings) {
                info[i++] = b;
            }
            prog.descriptorBindings(setIndex, info);
        }
        return addCleanup(api.createProgram(std::move(prog)));
    }

private:
    static Platform::DriverConfig makeDriverConfig(bool enableBypass) {
        static utils::FeatureFlagManager featureFlags;
        featureFlags.features.backend.vulkan.enable_staging_buffer_bypass = enableBypass;
        Platform::DriverConfig config = getDriverConfig();
        config.featureFlagManager = &featureFlags;
        return config;
    }
};

// Like VulkanStagingBufferBypassTest, but every update goes through a staging buffer, except for
// the buffers with BufferUsage::SHARED_WRITE_BIT.
class VulkanStagingBufferTest : public VulkanStagingBufferBypassTest {
protected:
    VulkanStagingBufferTest() : VulkanStagingBufferBypassTest(false) {}
};

TEST_F(VulkanStagingBufferBypassTest, PartialUpdateWhileInFlightPreservesPreviousDraw) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan staging buffer bypass");

    struct TwoColors {
        float4 colorA;
        float4 colorB;
    };

    static const char* const fs = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Params {
    vec4 colorA;
    vec4 colorB;
} params;
void main() {
    fragColor = vec4(params.colorA.rgb + params.colorB.rgb, 1.0);
})";

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto dsl = createLayout(api, *mCleanup, {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 },
    });
    auto ds = addCleanup(api.createDescriptorSet(dsl));
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(TwoColors), BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    api.updateDescriptorSetBuffer(ds, 0, ubo, 0, sizeof(TwoColors));

    auto program = makeVulkanProgram(fs, {
        { 0, { { "Params", DescriptorType::UNIFORM_BUFFER, 0 } } },
    });

    PipelineState ps = getColorWritePipelineState();
    ps.program = program;
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = tri.vbi;
    ps.pipelineLayout.setLayout[0] = { dsl };

    auto rt1 = createOffscreenTarget(api, *mCleanup);
    auto rt2 = createOffscreenTarget(api, *mCleanup);
    auto rt3 = createOffscreenTarget(api, *mCleanup);

    uploadBuffer(api, ubo, TwoColors{
        .colorA = float4(1.0f, 0.0f, 0.0f, 1.0f),
        .colorB = float4(0.0f, 0.0f, 0.0f, 0.0f),
    });

    // Pass 1 reads { RED, BLACK } -> RED.
    api.beginFrame(0, 0, 0);
    api.bindDescriptorSet(ds, 0, {});
    drawToTarget(rt1.rt, ps, tri.rp);

    // Partial update while Pass 1 is in the same recording command buffer: cannot orphan, so it
    // must take the staging path with a barrier rather than overwriting colorB via memcpy.
    uploadBuffer(api, ubo, float4(0.0f, 1.0f, 0.0f, 0.0f), offsetof(TwoColors, colorB));
    drawToTarget(rt2.rt, ps, tri.rp);

    // Flush without waiting, then do another partial update while command buffer 1 is in flight.
    api.flush();
    executeCommands();

    uploadBuffer(api, ubo, float4(0.0f, 0.0f, 1.0f, 0.0f), offsetof(TwoColors, colorB));
    api.bindDescriptorSet(ds, 0, {});
    drawToTarget(rt3.rt, ps, tri.rp);
    api.commit(swapChain);
    api.endFrame(0);

    ReadbackResult r1, r2, r3;
    queueReadback(api, rt1.rt, r1);
    queueReadback(api, rt2.rt, r2);
    queueReadback(api, rt3.rt, r3);
    flushAndWait();

    expectSolidColor(r1, { 255, 0, 0, 255 }, "Pass 1 (RED)");
    expectSolidColor(r2, { 255, 255, 0, 255 }, "Pass 2 (YELLOW)");
    expectSolidColor(r3, { 255, 0, 255, 255 }, "Pass 3 (MAGENTA)");
}

TEST_F(VulkanStagingBufferBypassTest, VertexAndIndexBufferInFlightSynchronization) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan staging buffer bypass");

    static const char* const fs = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(1.0, 1.0, 1.0, 1.0);
})";

    static constexpr float2 kFullScreenVerts[3] = {
        { -1.0f, -1.0f },
        {  3.0f, -1.0f },
        { -1.0f,  3.0f },
    };
    static constexpr float2 kOffscreenVerts[3] = {
        { 2.0f, 2.0f },
        { 3.0f, 2.0f },
        { 2.0f, 3.0f },
    };
    static constexpr uint32_t kValidIndices[3] = { 0, 1, 2 };
    static constexpr uint32_t kDegenerateIndices[3] = { 0, 0, 0 };

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto program = makeVulkanProgram(fs, {});

    PipelineState ps = getColorWritePipelineState();
    ps.program = program;
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = tri.vbi;

    auto rt1 = createOffscreenTarget(api, *mCleanup);
    auto rt2 = createOffscreenTarget(api, *mCleanup);
    auto rt3 = createOffscreenTarget(api, *mCleanup);

    // Pass 1 draws with the fullscreen triangle -> WHITE.
    api.beginFrame(0, 0, 0);
    drawToTarget(rt1.rt, ps, tri.rp);

    // While Pass 1's command buffer still holds references to VB and IB, update both. Age tracking
    // must prevent a direct memcpy over Pass 1's data, and replace the buffers instead (or fall
    // back to a synchronized staging copy).
    uploadRawBuffer(api, tri.vbo, kOffscreenVerts, 3);
    uploadIndices(api, tri.ib, kDegenerateIndices, 3);
    drawToTarget(rt2.rt, ps, tri.rp);

    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();

    // After finish() releases all command buffer ages, update VB and IB again (bypass path when
    // mappable) and verify Pass 3 draws WHITE again.
    uploadRawBuffer(api, tri.vbo, kFullScreenVerts, 3);
    uploadIndices(api, tri.ib, kValidIndices, 3);

    api.beginFrame(0, 0, 1);
    drawToTarget(rt3.rt, ps, tri.rp);
    api.commit(swapChain);
    api.endFrame(1);

    ReadbackResult r1, r2, r3;
    queueReadback(api, rt1.rt, r1);
    queueReadback(api, rt2.rt, r2);
    queueReadback(api, rt3.rt, r3);
    flushAndWait();

    expectSolidColor(r1, { 255, 255, 255, 255 }, "Pass 1 (WHITE)");
    expectSolidColor(r2, { 0, 0, 0, 255 }, "Pass 2 (BLACK after in-flight VB/IB update)");
    expectSolidColor(r3, { 255, 255, 255, 255 }, "Pass 3 (WHITE after idle VB/IB restore)");
}

TEST_F(VulkanStagingBufferBypassTest, ManyFlushesCyclePastAgeWindow) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan staging buffer bypass");

    static const char* const fs = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Params {
    vec4 color;
} params;
void main() {
    fragColor = params.color;
})";

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto dsl = createLayout(api, *mCleanup, {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 },
    });
    auto ds = addCleanup(api.createDescriptorSet(dsl));
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    api.updateDescriptorSetBuffer(ds, 0, ubo, 0, sizeof(float4));

    auto program = makeVulkanProgram(fs, {
        { 0, { { "Params", DescriptorType::UNIFORM_BUFFER, 0 } } },
    });

    PipelineState ps = getColorWritePipelineState();
    ps.program = program;
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = tri.vbi;
    ps.pipelineLayout.setLayout[0] = { dsl };

    auto rtPrev = createOffscreenTarget(api, *mCleanup);
    auto rtFinal = createOffscreenTarget(api, *mCleanup);

    // Submit more command buffers than AgeSet::CAPACITY (128) and CommandBufferAgeCounter::
    // MAX_ACTIVE (90) without finish(), exercising pool reclamation, age window shifting,
    // descriptor set pool recycling, and VulkanBufferCache recycling.
    constexpr int kFlushes = 140;
    for (int i = 0; i < kFlushes; ++i) {
        bool const isLast = (i == kFlushes - 1);
        bool const isPrev = (i == kFlushes - 2);
        float4 const color = isLast ? float4(0.0f, 1.0f, 0.0f, 1.0f)
                                    : float4(1.0f, 0.0f, 0.0f, 1.0f);
        RenderTargetHandle const target = isPrev ? rtPrev.rt : rtFinal.rt;

        // Also create and destroy a transient UBO + descriptor set so VulkanBufferCache and
        // DescriptorInfinitePool recycle resources while command buffers complete in flight.
        auto tmpUbo = api.createBufferObject(
                sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::STATIC);
        auto tmpDs = api.createDescriptorSet(dsl);
        api.updateDescriptorSetBuffer(tmpDs, 0, tmpUbo, 0, sizeof(float4));
        uploadBuffer(api, tmpUbo, float4(0.0f, 0.0f, 1.0f, 1.0f));

        uploadBuffer(api, ubo, color);
        api.beginFrame(0, 0, uint32_t(i));
        api.bindDescriptorSet(tmpDs, 0, {});
        drawToTarget(target, ps, tri.rp);
        api.bindDescriptorSet(ds, 0, {});
        drawToTarget(target, ps, tri.rp);
        api.flush();
        api.endFrame(uint32_t(i));
        api.destroyDescriptorSet(tmpDs);
        api.destroyBufferObject(tmpUbo);
        executeCommands();
    }

    ReadbackResult prevResult, finalResult;
    queueReadback(api, rtPrev.rt, prevResult);
    queueReadback(api, rtFinal.rt, finalResult);
    flushAndWait();

    expectSolidColor(prevResult, { 255, 0, 0, 255 },
            "Penultimate draw (i == 138, RED) preserved from final UBO write");
    expectSolidColor(finalResult, { 0, 255, 0, 255 }, "Final draw after 140 flushes (GREEN)");
}

TEST_F(VulkanStagingBufferBypassTest, DescriptorSetPipelineLayoutChangeDisturbsHigherSet) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan descriptor set caching");

    // Layout A puts set 0's UBO at binding 0; Layout B puts it at binding 1. That makes
    // pipeline layouts using A vs B incompatible for set 0, so Vulkan disturbs set 1 whenever
    // set 0 is bound with the other layout.
    static const char* const fsA = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Set0A { vec4 color; } s0;
layout(set = 1, binding = 0, std140) uniform Set1 { vec4 color; } s1;
void main() {
    fragColor = vec4(s0.color.r, s1.color.g, s0.color.b, 1.0);
})";

    static const char* const fsB = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 1, std140) uniform Set0B { vec4 color; } s0;
layout(set = 1, binding = 0, std140) uniform Set1 { vec4 color; } s1;
void main() {
    fragColor = vec4(s0.color.r, s1.color.g, s0.color.b, 1.0);
})";

    static const char* const fsAOnly0 = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Set0A { vec4 color; } s0;
void main() {
    fragColor = vec4(s0.color.r, 0.0, s0.color.b, 1.0);
})";

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto dsl0A = createLayout(api, *mCleanup, {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 },
    });
    auto dsl0B = createLayout(api, *mCleanup, {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 1 },
    });
    auto dsl1 = createLayout(api, *mCleanup, {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 },
    });

    auto ds0A = addCleanup(api.createDescriptorSet(dsl0A));
    auto ds0B = addCleanup(api.createDescriptorSet(dsl0B));
    auto ds1 = addCleanup(api.createDescriptorSet(dsl1));

    auto ubo0A = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    auto ubo0B = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    auto ubo1 = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::STATIC));

    uploadBuffer(api, ubo0A, float4(1.0f, 0.0f, 0.0f, 1.0f)); // R
    uploadBuffer(api, ubo0B, float4(0.0f, 0.0f, 1.0f, 1.0f)); // B
    uploadBuffer(api, ubo1, float4(0.0f, 1.0f, 0.0f, 1.0f));  // G

    api.updateDescriptorSetBuffer(ds0A, 0, ubo0A, 0, sizeof(float4));
    api.updateDescriptorSetBuffer(ds0B, 1, ubo0B, 0, sizeof(float4));
    api.updateDescriptorSetBuffer(ds1, 0, ubo1, 0, sizeof(float4));

    auto progA = makeVulkanProgram(fsA, {
        { 0, { { "Set0A", DescriptorType::UNIFORM_BUFFER, 0 } } },
        { 1, { { "Set1", DescriptorType::UNIFORM_BUFFER, 0 } } },
    });
    auto progB = makeVulkanProgram(fsB, {
        { 0, { { "Set0B", DescriptorType::UNIFORM_BUFFER, 1 } } },
        { 1, { { "Set1", DescriptorType::UNIFORM_BUFFER, 0 } } },
    });
    auto progAOnly0 = makeVulkanProgram(fsAOnly0, {
        { 0, { { "Set0A", DescriptorType::UNIFORM_BUFFER, 0 } } },
    });

    PipelineState psA = getColorWritePipelineState();
    psA.program = progA;
    psA.primitiveType = PrimitiveType::TRIANGLES;
    psA.vertexBufferInfo = tri.vbi;
    psA.pipelineLayout.setLayout[0] = { dsl0A };
    psA.pipelineLayout.setLayout[1] = { dsl1 };

    PipelineState psB = getColorWritePipelineState();
    psB.program = progB;
    psB.primitiveType = PrimitiveType::TRIANGLES;
    psB.vertexBufferInfo = tri.vbi;
    psB.pipelineLayout.setLayout[0] = { dsl0B };
    psB.pipelineLayout.setLayout[1] = { dsl1 };

    PipelineState psAOnly0 = getColorWritePipelineState();
    psAOnly0.program = progAOnly0;
    psAOnly0.primitiveType = PrimitiveType::TRIANGLES;
    psAOnly0.vertexBufferInfo = tri.vbi;
    psAOnly0.pipelineLayout.setLayout[0] = { dsl0A };

    auto rt1 = createOffscreenTarget(api, *mCleanup);
    auto rt2 = createOffscreenTarget(api, *mCleanup);
    auto rt3 = createOffscreenTarget(api, *mCleanup);
    auto rt4 = createOffscreenTarget(api, *mCleanup);

    api.beginFrame(0, 0, 0);

    // Draw 1: bind {0: ds0A (R), 1: ds1 (G)} with L1 -> YELLOW.
    api.bindDescriptorSet(ds0A, 0, {});
    api.bindDescriptorSet(ds1, 1, {});
    drawToTarget(rt1.rt, psA, tri.rp);

    // Draw 2: switch to incompatible L2 and re-bind only set 0 (ds0B, B), leaving set 1 unstashed.
    // Binding set 0 with L2 disturbs set 1 in Vulkan, so commit() must re-bind set 1 -> CYAN.
    api.bindDescriptorSet(ds0B, 0, {});
    drawToTarget(rt2.rt, psB, tri.rp);

    // Draw 3: switch to L3 = {dsl0A} (setMask excludes bit 1) and bind ds0A (R). This disturbs
    // set 1 in Vulkan even though set 1 is not used by this draw -> RED.
    api.bindDescriptorSet(ds0A, 0, {});
    drawToTarget(rt3.rt, psAOnly0, tri.rp);

    // Draw 4: switch to L1 = {dsl0A, dsl1} (compatible with L3 for set 0) with neither set
    // stashed. Set 1 was disturbed by Draw 3, so commit() must re-bind it -> YELLOW.
    drawToTarget(rt4.rt, psA, tri.rp);

    api.commit(swapChain);
    api.endFrame(0);

    ReadbackResult r1, r2, r3, r4;
    queueReadback(api, rt1.rt, r1);
    queueReadback(api, rt2.rt, r2);
    queueReadback(api, rt3.rt, r3);
    queueReadback(api, rt4.rt, r4);
    flushAndWait();

    expectSolidColor(r1, { 255, 255, 0, 255 }, "Draw 1 (YELLOW)");
    expectSolidColor(r2, { 0, 255, 255, 255 }, "Draw 2 (CYAN after layout change re-binds set 1)");
    expectSolidColor(r3, { 255, 0, 0, 255 }, "Draw 3 (RED, 1-set layout disturbs set 1)");
    expectSolidColor(r4, { 255, 255, 0, 255 }, "Draw 4 (YELLOW after disturbed set 1 re-bound)");
}

TEST_F(VulkanStagingBufferBypassTest, StashedDescriptorSetSurvivesLowerSetCountDraw) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan descriptor set caching");

    static const char* const fs2Sets = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Set0 { vec4 color; } s0;
layout(set = 1, binding = 0, std140) uniform Set1 { vec4 color; } s1;
void main() {
    fragColor = vec4(s0.color.r, s1.color.g, s1.color.b, 1.0);
})";

    static const char* const fs1Set = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Set0 { vec4 color; } s0;
void main() {
    fragColor = vec4(s0.color.r, 0.0, 0.0, 1.0);
})";

    static const char* const fs0Sets = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(1.0, 1.0, 1.0, 1.0);
})";

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto dsl0 = createLayout(api, *mCleanup, {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 },
    });
    auto dsl1 = createLayout(api, *mCleanup, {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 },
    });

    auto ds0 = addCleanup(api.createDescriptorSet(dsl0));
    auto ds1Old = addCleanup(api.createDescriptorSet(dsl1));
    auto ds1New = addCleanup(api.createDescriptorSet(dsl1));

    auto ubo0 = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    auto ubo1Old = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    auto ubo1New = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::STATIC));

    uploadBuffer(api, ubo0, float4(1.0f, 0.0f, 0.0f, 1.0f));    // R
    uploadBuffer(api, ubo1Old, float4(0.0f, 0.0f, 1.0f, 1.0f)); // B
    uploadBuffer(api, ubo1New, float4(0.0f, 1.0f, 0.0f, 1.0f)); // G

    api.updateDescriptorSetBuffer(ds0, 0, ubo0, 0, sizeof(float4));
    api.updateDescriptorSetBuffer(ds1Old, 0, ubo1Old, 0, sizeof(float4));
    api.updateDescriptorSetBuffer(ds1New, 0, ubo1New, 0, sizeof(float4));

    auto prog2 = makeVulkanProgram(fs2Sets, {
        { 0, { { "Set0", DescriptorType::UNIFORM_BUFFER, 0 } } },
        { 1, { { "Set1", DescriptorType::UNIFORM_BUFFER, 0 } } },
    });
    auto prog1 = makeVulkanProgram(fs1Set, {
        { 0, { { "Set0", DescriptorType::UNIFORM_BUFFER, 0 } } },
    });
    auto prog0 = makeVulkanProgram(fs0Sets, {});

    PipelineState ps2 = getColorWritePipelineState();
    ps2.program = prog2;
    ps2.primitiveType = PrimitiveType::TRIANGLES;
    ps2.vertexBufferInfo = tri.vbi;
    ps2.pipelineLayout.setLayout[0] = { dsl0 };
    ps2.pipelineLayout.setLayout[1] = { dsl1 };

    PipelineState ps1 = getColorWritePipelineState();
    ps1.program = prog1;
    ps1.primitiveType = PrimitiveType::TRIANGLES;
    ps1.vertexBufferInfo = tri.vbi;
    ps1.pipelineLayout.setLayout[0] = { dsl0 };

    PipelineState ps0 = getColorWritePipelineState();
    ps0.program = prog0;
    ps0.primitiveType = PrimitiveType::TRIANGLES;
    ps0.vertexBufferInfo = tri.vbi;

    auto rt1 = createOffscreenTarget(api, *mCleanup);
    auto rt2 = createOffscreenTarget(api, *mCleanup);
    auto rt3 = createOffscreenTarget(api, *mCleanup);
    auto rt4 = createOffscreenTarget(api, *mCleanup);

    api.beginFrame(0, 0, 0);

    // Draw 1: bind {0: ds0 (R), 1: ds1Old (B)} -> MAGENTA.
    api.bindDescriptorSet(ds0, 0, {});
    api.bindDescriptorSet(ds1Old, 1, {});
    drawToTarget(rt1.rt, ps2, tri.rp);

    // Stash ds1New (G) at index 1, then execute draws with layoutCount == 1 and layoutCount == 0.
    // Neither consumes index 1, so ds1New must stay stashed for Draw 4.
    api.bindDescriptorSet(ds1New, 1, {});
    drawToTarget(rt2.rt, ps1, tri.rp);
    drawToTarget(rt3.rt, ps0, tri.rp);

    // Draw 4: 2-set pipeline without re-binding set 1 must use ds1New (G) -> YELLOW, not MAGENTA.
    drawToTarget(rt4.rt, ps2, tri.rp);

    api.commit(swapChain);
    api.endFrame(0);

    ReadbackResult r1, r2, r3, r4;
    queueReadback(api, rt1.rt, r1);
    queueReadback(api, rt2.rt, r2);
    queueReadback(api, rt3.rt, r3);
    queueReadback(api, rt4.rt, r4);
    flushAndWait();

    expectSolidColor(r1, { 255, 0, 255, 255 }, "Draw 1 (MAGENTA with ds1Old)");
    expectSolidColor(r2, { 255, 0, 0, 255 }, "Draw 2 (RED, 1-set pipeline)");
    expectSolidColor(r3, { 255, 255, 255, 255 }, "Draw 3 (WHITE, 0-set pipeline)");
    expectSolidColor(r4, { 255, 255, 0, 255 }, "Draw 4 (YELLOW with preserved stashed ds1New)");
}

TEST_F(VulkanStagingBufferBypassTest, UnbindAndRebindDescriptorSet) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan descriptor set caching");

    static const char* const fs = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Params { vec4 color; } params;
void main() {
    fragColor = params.color;
})";

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto dsl = createLayout(api, *mCleanup, {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 },
    });
    auto dsRed = addCleanup(api.createDescriptorSet(dsl));
    auto dsGreen = addCleanup(api.createDescriptorSet(dsl));
    auto uboRed = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    auto uboGreen = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::STATIC));

    uploadBuffer(api, uboRed, float4(1.0f, 0.0f, 0.0f, 1.0f));
    uploadBuffer(api, uboGreen, float4(0.0f, 1.0f, 0.0f, 1.0f));
    api.updateDescriptorSetBuffer(dsRed, 0, uboRed, 0, sizeof(float4));
    api.updateDescriptorSetBuffer(dsGreen, 0, uboGreen, 0, sizeof(float4));

    auto program = makeVulkanProgram(fs, {
        { 0, { { "Params", DescriptorType::UNIFORM_BUFFER, 0 } } },
    });

    PipelineState ps = getColorWritePipelineState();
    ps.program = program;
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = tri.vbi;
    ps.pipelineLayout.setLayout[0] = { dsl };

    auto rt1 = createOffscreenTarget(api, *mCleanup);
    auto rt2 = createOffscreenTarget(api, *mCleanup);
    auto rt3 = createOffscreenTarget(api, *mCleanup);

    api.beginFrame(0, 0, 0);

    api.bindDescriptorSet(dsRed, 0, {});
    drawToTarget(rt1.rt, ps, tri.rp);

    // Unbind and immediately re-bind the same set under the same pipeline layout.
    api.bindDescriptorSet({}, 0, {});
    api.bindDescriptorSet(dsRed, 0, {});
    drawToTarget(rt2.rt, ps, tri.rp);

    // Unbind and bind a different set.
    api.bindDescriptorSet({}, 0, {});
    api.bindDescriptorSet(dsGreen, 0, {});
    drawToTarget(rt3.rt, ps, tri.rp);

    api.commit(swapChain);
    api.endFrame(0);

    ReadbackResult r1, r2, r3;
    queueReadback(api, rt1.rt, r1);
    queueReadback(api, rt2.rt, r2);
    queueReadback(api, rt3.rt, r3);
    flushAndWait();

    expectSolidColor(r1, { 255, 0, 0, 255 }, "Draw 1 (RED)");
    expectSolidColor(r2, { 255, 0, 0, 255 }, "Draw 2 (RED after unbind + rebind same set)");
    expectSolidColor(r3, { 0, 255, 0, 255 }, "Draw 3 (GREEN after unbind + bind new set)");
}

TEST_F(VulkanStagingBufferTest, ShaderStorageDoubleUploadInSameCommandBuffer) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan SHADER_STORAGE staging barrier");

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto ssbo = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::SHADER_STORAGE, BufferUsage::STATIC));

    // Both uploads take the staging path in the same command buffer, so the second one has to wait
    // for the first one.
    VulkanCallRecorder recorder;
    uploadBuffer(api, ssbo, float4(1.0f, 0.0f, 0.0f, 1.0f));
    uploadBuffer(api, ssbo, float4(0.0f, 1.0f, 0.0f, 1.0f));
    flushAndWait();

    auto const calls = recorder.take();
    ASSERT_EQ(getTypes(calls), (std::vector<Call>{ Call::COPY, Call::BARRIER, Call::COPY,
                                       Call::BARRIER, Call::END_COMMANDS }));
    EXPECT_EQ(calls[1].srcStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(calls[1].dstStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(calls[3].srcAccess, VK_ACCESS_TRANSFER_WRITE_BIT);
    EXPECT_EQ(calls[3].dstStages, SHADER_STAGES);
    EXPECT_TRUE(calls[3].dstAccess & VK_ACCESS_SHADER_READ_BIT);
}

TEST_F(VulkanStagingBufferTest, DisjointCopiesShareOneBarrier) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan staging barriers");

    auto& api = getDriverApi();
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(ThreeColors), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    auto scene = createUniformColorScene(ubo);
    auto rt1 = createOffscreenTarget(api, *mCleanup);
    auto rt2 = createOffscreenTarget(api, *mCleanup);
    flushAndWait();

    static constexpr float2 kVertices[3] = { { -1.0f, -1.0f }, { 3.0f, -1.0f }, { -1.0f, 3.0f } };

    VulkanCallRecorder recorder;
    api.beginFrame(0, 0, 0);
    uploadBuffer(api, ubo, float4(1.0f), offsetof(ThreeColors, colorA));
    uploadBuffer(api, ubo, float4(0.0f), offsetof(ThreeColors, colorB));
    uploadBuffer(api, ubo, float4(1.0f), offsetof(ThreeColors, colorC));
    uploadRawBuffer(api, scene.triangle.vbo, kVertices, 3);
    api.bindDescriptorSet(scene.descriptorSet, 0, {});
    drawToTarget(rt1.rt, scene.pipeline, scene.triangle.rp);
    executeCommands();

    // None of the copies wait for another one.
    auto calls = recorder.take();
    ASSERT_EQ(getTypes(calls), (std::vector<Call>{ Call::COPY, Call::COPY, Call::COPY, Call::COPY,
                                       Call::BARRIER, Call::BEGIN_PASS }));
    EXPECT_EQ(calls[4].srcStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(calls[4].srcAccess, VK_ACCESS_TRANSFER_WRITE_BIT);
    EXPECT_EQ(calls[4].dstStages, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | SHADER_STAGES);
    EXPECT_EQ(calls[4].dstAccess,
            VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT);

    // This overwrites what the first pass reads, and the earlier copy.
    uploadBuffer(api, ubo, float4(1.0f), offsetof(ThreeColors, colorB));
    drawToTarget(rt2.rt, scene.pipeline, scene.triangle.rp);
    executeCommands();

    calls = recorder.take();
    ASSERT_EQ(getTypes(calls), (std::vector<Call>{ Call::BARRIER, Call::COPY, Call::BARRIER,
                                       Call::BEGIN_PASS }));
    EXPECT_EQ(calls[0].srcStages, VK_PIPELINE_STAGE_TRANSFER_BIT | SHADER_STAGES);
    EXPECT_EQ(calls[0].srcAccess, VK_ACCESS_TRANSFER_WRITE_BIT);
    EXPECT_EQ(calls[0].dstStages, VK_PIPELINE_STAGE_TRANSFER_BIT);

    api.endFrame(0);
    ReadbackResult r1, r2;
    queueReadback(api, rt1.rt, r1);
    queueReadback(api, rt2.rt, r2);
    flushAndWait();
    expectSolidColor(r1, { 255, 0, 255, 255 }, "Pass 1 (MAGENTA)");
    expectSolidColor(r2, { 255, 255, 255, 255 }, "Pass 2 (WHITE)");
}

TEST_F(VulkanStagingBufferTest, OverlappingCopiesAreOrdered) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan staging barriers");

    auto& api = getDriverApi();
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(ThreeColors), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    auto scene = createUniformColorScene(ubo);
    auto rt = createOffscreenTarget(api, *mCleanup);
    flushAndWait();

    VulkanCallRecorder recorder;
    api.beginFrame(0, 0, 0);
    uploadBuffer(api, ubo, ThreeColors{ float4(1.0f), float4(0.0f), float4(0.0f) });
    // Overlaps the first copy.
    uploadBuffer(api, ubo, float4(1.0f), offsetof(ThreeColors, colorB));
    // Overlaps the first copy as well, but the previous barrier already covers it.
    uploadBuffer(api, ubo, float4(1.0f), offsetof(ThreeColors, colorC));
    api.bindDescriptorSet(scene.descriptorSet, 0, {});
    drawToTarget(rt.rt, scene.pipeline, scene.triangle.rp);
    executeCommands();

    auto const calls = recorder.take();
    ASSERT_EQ(getTypes(calls), (std::vector<Call>{ Call::COPY, Call::BARRIER, Call::COPY,
                                       Call::COPY, Call::BARRIER, Call::BEGIN_PASS }));
    EXPECT_EQ(calls[1].srcStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(calls[1].srcAccess, VK_ACCESS_TRANSFER_WRITE_BIT);
    EXPECT_EQ(calls[1].dstStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(calls[1].dstAccess, VK_ACCESS_TRANSFER_WRITE_BIT);

    api.endFrame(0);
    ReadbackResult result;
    queueReadback(api, rt.rt, result);
    flushAndWait();
    expectSolidColor(result, { 255, 255, 255, 255 }, "WHITE");
}

TEST_F(VulkanStagingBufferTest, CopyIsVisibleToNextCommandBuffer) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan staging barriers");

    auto& api = getDriverApi();
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(ThreeColors), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    auto scene = createUniformColorScene(ubo);
    auto rt = createOffscreenTarget(api, *mCleanup);
    flushAndWait();

    VulkanCallRecorder recorder;
    api.beginFrame(0, 0, 0);
    uploadBuffer(api, ubo, ThreeColors{ float4(0.0f), float4(1.0f), float4(0.0f) });
    api.flush();
    api.bindDescriptorSet(scene.descriptorSet, 0, {});
    drawToTarget(rt.rt, scene.pipeline, scene.triangle.rp);
    executeCommands();

    auto const calls = recorder.take();
    ASSERT_EQ(getTypes(calls), (std::vector<Call>{ Call::COPY, Call::BARRIER, Call::END_COMMANDS,
                                       Call::BEGIN_PASS }));
    EXPECT_EQ(calls[1].srcStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(calls[1].dstStages, SHADER_STAGES);

    api.endFrame(0);
    ReadbackResult result;
    queueReadback(api, rt.rt, result);
    flushAndWait();
    expectSolidColor(result, { 0, 255, 0, 255 }, "GREEN");
}

TEST_F(VulkanStagingBufferTest, CopyWaitsForDrawsOfPreviousCommandBuffer) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan staging barriers");

    auto& api = getDriverApi();
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(ThreeColors), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    auto scene = createUniformColorScene(ubo);
    uploadBuffer(api, ubo, ThreeColors{ float4(1.0f), float4(0.0f), float4(0.0f) });
    auto rt1 = createOffscreenTarget(api, *mCleanup);
    auto rt2 = createOffscreenTarget(api, *mCleanup);
    flushAndWait();

    api.beginFrame(0, 0, 0);
    api.bindDescriptorSet(scene.descriptorSet, 0, {});
    drawToTarget(rt1.rt, scene.pipeline, scene.triangle.rp);
    api.flush();
    executeCommands();

    // Nothing has checked yet whether the previous command buffer completed. Only the first copy
    // needs to wait for it.
    VulkanCallRecorder recorder;
    uploadBuffer(api, ubo, float4(0.0f), offsetof(ThreeColors, colorA));
    uploadBuffer(api, ubo, float4(1.0f), offsetof(ThreeColors, colorB));
    api.bindDescriptorSet(scene.descriptorSet, 0, {});
    drawToTarget(rt2.rt, scene.pipeline, scene.triangle.rp);
    executeCommands();

    auto const calls = recorder.take();
    ASSERT_EQ(getTypes(calls), (std::vector<Call>{ Call::BARRIER, Call::COPY, Call::COPY,
                                       Call::BARRIER, Call::BEGIN_PASS }));
    EXPECT_EQ(calls[0].srcStages, SHADER_STAGES);
    EXPECT_EQ(calls[0].dstStages, VK_PIPELINE_STAGE_TRANSFER_BIT);

    api.endFrame(0);
    ReadbackResult r1, r2;
    queueReadback(api, rt1.rt, r1);
    queueReadback(api, rt2.rt, r2);
    flushAndWait();
    expectSolidColor(r1, { 255, 0, 0, 255 }, "Pass 1 (RED)");
    expectSolidColor(r2, { 0, 255, 0, 255 }, "Pass 2 (GREEN)");
}

TEST_F(VulkanStagingBufferTest, CopyWaitsForCopyOfPreviousCommandBuffer) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan staging barriers");

    auto& api = getDriverApi();
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(ThreeColors), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    auto rt = createOffscreenTarget(api, *mCleanup);
    flushAndWait();

    // No draw reads the first copy, but the render pass still issues the barrier for the draws.
    VulkanCallRecorder recorder;
    api.beginFrame(0, 0, 0);
    uploadBuffer(api, ubo, float4(1.0f), offsetof(ThreeColors, colorA));
    RenderPassParams params = getClearColorDepthRenderPass();
    params.viewport = { 0, 0, kTargetSize, kTargetSize };
    api.beginRenderPass(rt.rt, params);
    api.endRenderPass();
    api.flush();
    executeCommands();
    recorder.take();

    // Only the first copy needs to wait for the previous command buffer.
    uploadBuffer(api, ubo, float4(0.0f), offsetof(ThreeColors, colorA));
    uploadBuffer(api, ubo, float4(0.0f), offsetof(ThreeColors, colorB));
    executeCommands();

    auto const calls = recorder.take();
    ASSERT_EQ(getTypes(calls), (std::vector<Call>{ Call::BARRIER, Call::COPY, Call::COPY }));
    EXPECT_EQ(calls[0].srcStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(calls[0].srcAccess, VK_ACCESS_TRANSFER_WRITE_BIT);
    EXPECT_EQ(calls[0].dstStages, VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(calls[0].dstAccess, VK_ACCESS_TRANSFER_WRITE_BIT);
    api.endFrame(0);
    flushAndWait();
}

TEST_F(VulkanStagingBufferTest, OnlySharedBuffersAreWrittenDirectly) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan buffer memory");

    size_t const sharedCopies = hasMappableDeviceMemory() ? 0 : 2;
    for (int i = 0; i < 2; i++) {
        EXPECT_EQ(countCopiesOfIdleBuffers(BufferUsage::STATIC), 2);
        EXPECT_EQ(countCopiesOfIdleBuffers(BufferUsage::DYNAMIC), 2);
        EXPECT_EQ(countCopiesOfIdleBuffers(BufferUsage::DYNAMIC | BufferUsage::SHARED_WRITE_BIT),
                sharedCopies);
    }
}

TEST_F(VulkanStagingBufferBypassTest, BufferUsageSelectsMemory) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan buffer memory");

    size_t const dynamicCopies = hasMappableDeviceMemory() ? 0 : 2;
    size_t const staticCopies = isUnifiedMemoryArchitecture() ? 0 : 2;
    for (int i = 0; i < 2; i++) {
        EXPECT_EQ(countCopiesOfIdleBuffers(BufferUsage::DYNAMIC), dynamicCopies);
        EXPECT_EQ(countCopiesOfIdleBuffers(BufferUsage::STATIC), staticCopies);
        EXPECT_EQ(countCopiesOfIdleBuffers(BufferUsage::SHARED_WRITE_BIT), dynamicCopies);
    }
}

TEST_F(VulkanStagingBufferBypassTest, OrphanedUniformBuffersWithoutRebinding) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan buffer orphaning");

    static const char* const fs = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Orphaned { vec4 color; } orphaned;
layout(set = 0, binding = 1, std140) uniform OrphanedDynamic { vec4 color; } orphanedDynamic;
layout(set = 0, binding = 2, std140) uniform Unchanged { vec4 color; } unchanged;
layout(set = 0, binding = 3) uniform sampler2D unchangedTexture;
void main() {
    fragColor = vec4(orphaned.color.r, orphanedDynamic.color.g,
            unchanged.color.b * texture(unchangedTexture, vec2(0.5)).b, 1.0);
})";
    // The dynamic offset selects `value`.
    struct DynamicParams {
        float4 unused;
        float4 padding[15];
        float4 value;
    };

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto dsl = createLayout(api, *mCleanup, {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 },
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 1,
            DescriptorFlags::DYNAMIC_OFFSET },
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 2 },
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 3 },
    });
    auto ds = addCleanup(api.createDescriptorSet(dsl));
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    auto dynamicUbo = addCleanup(api.createBufferObject(
            sizeof(DynamicParams), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    auto unchangedUbo = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    auto texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, 1, 1, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));
    uint32_t const white = 0xffffffffu;
    void* const texels = std::malloc(sizeof(white));
    std::memcpy(texels, &white, sizeof(white));
    api.update3DImage(texture, 0, 0, 0, 0, 1, 1, 1,
            PixelBufferDescriptor(texels, sizeof(white), PixelDataFormat::RGBA,
                    PixelDataType::UBYTE, [](void* buffer, size_t, void*) { std::free(buffer); }));
    api.updateDescriptorSetBuffer(ds, 0, ubo, 0, sizeof(float4));
    api.updateDescriptorSetBuffer(ds, 1, dynamicUbo, 0, sizeof(float4));
    api.updateDescriptorSetBuffer(ds, 2, unchangedUbo, 0, sizeof(float4));
    api.updateDescriptorSetTexture(ds, 3, texture, {});

    PipelineState ps = getColorWritePipelineState();
    ps.program = makeVulkanProgram(fs, {
        { 0, {
            { "Orphaned", DescriptorType::UNIFORM_BUFFER, 0 },
            { "OrphanedDynamic", DescriptorType::UNIFORM_BUFFER, 1 },
            { "Unchanged", DescriptorType::UNIFORM_BUFFER, 2 },
            { "unchangedTexture", DescriptorType::SAMPLER_2D_FLOAT, 3 },
        } },
    });
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = tri.vbi;
    ps.pipelineLayout.setLayout[0] = { dsl };

    std::array<OffscreenTarget, 4> targets;
    for (auto& target: targets) {
        target = createOffscreenTarget(api, *mCleanup);
    }

    uploadBuffer(api, ubo, float4(1.0f));
    uploadBuffer(api, dynamicUbo, DynamicParams{ .unused = float4(1.0f), .value = float4(0.0f) });
    uploadBuffer(api, unchangedUbo, float4(1.0f));
    flushAndWait();

    VulkanCallRecorder recorder;
    float4 const zero(0.0f);
    float4 const one(1.0f);

    // Pass 1 -> MAGENTA.
    api.beginFrame(0, 0, 0);
    DescriptorSetOffsetArray offsets{ { offsetof(DynamicParams, value) }, api };
    uint32_t* const dynamicOffset = offsets.data();
    api.bindDescriptorSet(ds, 0, std::move(offsets));
    drawToTarget(targets[0].rt, ps, tri.rp);
    executeCommands();

    // The offsets were in memory that other commands can reuse from now on.
    *dynamicOffset = 0;

    // Replace one buffer explicitly, and the other one by overwriting all of it. Pass 2 uses the
    // descriptor set that is still bound -> CYAN.
    api.resetBufferObject(ubo);
    api.updateBufferObjectUnsynchronized(ubo, makeBufferDescriptor(&zero, sizeof(zero)), 0);
    uploadBuffer(api, dynamicUbo, DynamicParams{ .unused = float4(0.0f), .value = float4(1.0f) });
    drawToTarget(targets[1].rt, ps, tri.rp);

    // Pass 3 is in another command buffer, while the previous one may still be executing -> WHITE.
    api.flush();
    api.resetBufferObject(ubo);
    api.updateBufferObjectUnsynchronized(ubo, makeBufferDescriptor(&one, sizeof(one)), 0);
    api.bindDescriptorSet(ds, 0, DescriptorSetOffsetArray{ { offsetof(DynamicParams, value) },
        api });
    drawToTarget(targets[2].rt, ps, tri.rp);

    // Only the other buffer is replaced before Pass 4 -> MAGENTA.
    uploadBuffer(api, dynamicUbo, DynamicParams{ .unused = float4(1.0f), .value = float4(0.0f) });
    drawToTarget(targets[3].rt, ps, tri.rp);
    api.commit(swapChain);
    api.endFrame(0);
    executeCommands();

    if (hasMappableDeviceMemory()) {
        EXPECT_EQ(recorder.copyCount(), 0);
        // Once for each of the passes that follow an update.
        EXPECT_EQ(recorder.dynamicWriteCount(), 3);
    }

    std::array<ReadbackResult, 4> results;
    for (size_t i = 0; i < results.size(); i++) {
        queueReadback(api, targets[i].rt, results[i]);
    }
    flushAndWait();
    expectSolidColor(results[0], { 255, 0, 255, 255 }, "Pass 1 (MAGENTA)");
    expectSolidColor(results[1], { 0, 255, 255, 255 }, "Pass 2 (CYAN)");
    expectSolidColor(results[2], { 255, 255, 255, 255 }, "Pass 3 (WHITE)");
    expectSolidColor(results[3], { 255, 0, 255, 255 }, "Pass 4 (MAGENTA)");
}

TEST_F(VulkanStagingBufferBypassTest, OrphanedUniformBufferKeepsImmutableSamplers) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan buffer orphaning");
    if (!hasMappableDeviceMemory()) {
        GTEST_SKIP() << "Buffers are not orphaned without mappable device memory";
    }
    using Peer = VulkanStagingBufferTestPeer;

    auto& api = getDriverApi();
    auto dsl = createLayout(api, *mCleanup, {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 },
        { DescriptorType::SAMPLER_EXTERNAL, ShaderStageFlags::FRAGMENT, 1 },
    });
    auto ds = addCleanup(api.createDescriptorSet(dsl));
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    auto texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, 1, 1, 1, TextureUsage::SAMPLEABLE));
    api.updateDescriptorSetBuffer(ds, 0, ubo, 0, sizeof(float4));
    flushAndWait();

    // Bind the texture with an immutable sampler, like VulkanExternalImageManager does.
    auto& driver = static_cast<VulkanDriver&>(getDriver());
    auto& cache = Peer::descriptorSetCache(driver);
    auto set = Peer::cast<VulkanDescriptorSet>(driver, ds);
    auto const layout = set->getLayout();
    VkSampler const sampler = Peer::getSampler(driver, {});
    set->boundLayout = Peer::layoutCache(driver).getVkLayout(layout->bitmask, { { 1, sampler } });
    ASSERT_NE(set->boundLayout, layout->getVkLayout());
    cache.cloneSet(set, layout->bitmask.externalSampler);
    cache.updateSampler(set, 1, Peer::cast<VulkanTexture>(driver, texture), sampler);

    // Replace the uniform buffer while it is in use, and then draw with the set.
    auto& commands = Peer::commands(driver);
    auto buffer = Peer::cast<VulkanBufferObject>(driver, ubo);
    VkBuffer const oldBuffer = buffer->getVkBuffer();
    VkDescriptorSet const oldSet = set->getVkSet();
    buffer->referencedBy(commands.get(), commands.getAgeCounter());
    buffer->reset(commands);
    EXPECT_NE(buffer->getVkBuffer(), oldBuffer);

    VulkanCallRecorder recorder;
    cache.bind(0, set, {});
    // There is no pipeline, so don't actually bind the set.
    auto const bindDescriptorSets = std::exchange(bluevk::vkCmdBindDescriptorSets,
            ignoreBindDescriptorSets);
    cache.commit(&commands.get(), VK_NULL_HANDLE, fvkutils::DescriptorSetMask(0x1));
    bluevk::vkCmdBindDescriptorSets = bindDescriptorSets;

    EXPECT_NE(set->getVkSet(), oldSet);
    EXPECT_EQ(recorder.descriptorSetCount(), 1);
    EXPECT_EQ(recorder.lastLayout(), set->boundLayout);
    EXPECT_EQ(recorder.uniformBuffers(), std::set<VkBuffer>{ buffer->getVkBuffer() });
}

TEST_F(VulkanStagingBufferBypassTest, OrphanedVertexBufferWithoutReattaching) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan buffer orphaning");

    auto& api = getDriverApi();
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(ThreeColors), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    auto scene = createUniformColorScene(ubo);
    uploadBuffer(api, ubo, ThreeColors{ float4(1.0f), float4(1.0f), float4(1.0f) });

    static constexpr float2 kOnScreen[3] = { { -1.0f, -1.0f }, { 3.0f, -1.0f }, { -1.0f, 3.0f } };
    static constexpr float2 kOffScreen[3] = { { 2.0f, 2.0f }, { 3.0f, 2.0f }, { 2.0f, 3.0f } };

    // Unlike the one of the scene, this one can also be written directly on a discrete GPU.
    auto vbo = addCleanup(api.createBufferObject(
            sizeof(kOnScreen), BufferObjectBinding::VERTEX, BufferUsage::DYNAMIC));
    api.setVertexBufferObject(scene.triangle.vb, 0, vbo);
    uploadRawBuffer(api, vbo, kOnScreen, 3);

    auto rt1 = createOffscreenTarget(api, *mCleanup);
    auto rt2 = createOffscreenTarget(api, *mCleanup);
    auto rt3 = createOffscreenTarget(api, *mCleanup);
    auto rt4 = createOffscreenTarget(api, *mCleanup);
    flushAndWait();

    VulkanCallRecorder recorder;
    api.beginFrame(0, 0, 0);
    api.bindDescriptorSet(scene.descriptorSet, 0, {});
    drawToTarget(rt1.rt, scene.pipeline, scene.triangle.rp);
    api.resetBufferObject(vbo);
    api.updateBufferObjectUnsynchronized(vbo, makeBufferDescriptor(kOffScreen, sizeof(kOffScreen)),
            0);
    drawToTarget(rt2.rt, scene.pipeline, scene.triangle.rp);
    uploadRawBuffer(api, vbo, kOnScreen, 3);
    drawToTarget(rt3.rt, scene.pipeline, scene.triangle.rp);
    // Pass 4 doesn't bind the primitive again, but still uses the new buffer.
    uploadRawBuffer(api, vbo, kOffScreen, 3);
    RenderPassParams params = getClearColorDepthRenderPass(double4(0, 0, 0, 1));
    params.viewport = { 0, 0, kTargetSize, kTargetSize };
    api.beginRenderPass(rt4.rt, params);
    api.bindPipeline(scene.pipeline);
    api.draw2(0, 3, 1);
    api.endRenderPass();
    api.endFrame(0);
    executeCommands();

    if (hasMappableDeviceMemory()) {
        EXPECT_EQ(recorder.copyCount(), 0);
    }

    ReadbackResult r1, r2, r3, r4;
    queueReadback(api, rt1.rt, r1);
    queueReadback(api, rt2.rt, r2);
    queueReadback(api, rt3.rt, r3);
    queueReadback(api, rt4.rt, r4);
    flushAndWait();
    expectSolidColor(r1, { 255, 255, 255, 255 }, "Pass 1 (WHITE)");
    expectSolidColor(r2, { 0, 0, 0, 255 }, "Pass 2 (BLACK)");
    expectSolidColor(r3, { 255, 255, 255, 255 }, "Pass 3 (WHITE)");
    expectSolidColor(r4, { 0, 0, 0, 255 }, "Pass 4 (BLACK)");
}

TEST_F(VulkanStagingBufferBypassTest, UnsynchronizedUpdateIsNotOverwrittenByPendingCopy) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan staging buffer bypass");

    auto& api = getDriverApi();
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(ThreeColors), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    auto scene = createUniformColorScene(ubo);
    uploadBuffer(api, ubo, ThreeColors{ float4(1.0f), float4(0.0f), float4(0.0f) });
    auto rt1 = createOffscreenTarget(api, *mCleanup);
    auto rt2 = createOffscreenTarget(api, *mCleanup);
    flushAndWait();

    VulkanCallRecorder recorder;
    api.beginFrame(0, 0, 0);
    api.bindDescriptorSet(scene.descriptorSet, 0, {});
    drawToTarget(rt1.rt, scene.pipeline, scene.triangle.rp);

    // This records a copy, because Pass 1 uses the buffer and the update is partial.
    uploadBuffer(api, ubo, float4(0.0f), offsetof(ThreeColors, colorB));
    // The copy hasn't executed yet, so this must be ordered after it.
    float4 const one(1.0f);
    api.updateBufferObjectUnsynchronized(ubo, makeBufferDescriptor(&one, sizeof(one)),
            offsetof(ThreeColors, colorB));
    drawToTarget(rt2.rt, scene.pipeline, scene.triangle.rp);
    executeCommands();
    EXPECT_EQ(recorder.copyCount(), 2);

    api.endFrame(0);
    ReadbackResult r1, r2;
    queueReadback(api, rt1.rt, r1);
    queueReadback(api, rt2.rt, r2);
    flushAndWait();
    expectSolidColor(r1, { 255, 0, 0, 255 }, "Pass 1 (RED)");
    expectSolidColor(r2, { 255, 255, 0, 255 }, "Pass 2 (YELLOW)");

    // Without a pending copy, an unsynchronized update is written directly even if a draw uses the
    // buffer, provided that it doesn't read the same range.
    if (hasMappableDeviceMemory()) {
        api.beginFrame(0, 0, 1);
        api.bindDescriptorSet(scene.descriptorSet, 0, {});
        drawToTarget(rt1.rt, scene.pipeline, scene.triangle.rp);
        recorder.take();
        api.updateBufferObjectUnsynchronized(ubo, makeBufferDescriptor(&one, sizeof(one)),
                offsetof(ThreeColors, colorA));
        api.endFrame(1);
        flushAndWait();
        EXPECT_EQ(recorder.copyCount(), 0);
    }
}

TEST_F(VulkanStagingBufferBypassTest, OrphaningEveryFrameReusesResources) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan buffer orphaning");

    auto& api = getDriverApi();
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(ThreeColors), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    auto scene = createUniformColorScene(ubo);
    auto rt = createOffscreenTarget(api, *mCleanup);

    constexpr int kFrames = 200;
    constexpr int kWarmUpFrames = 5;
    constexpr int kUpdatesPerFrame = 3;
    VulkanCallRecorder recorder;
    size_t poolCount = 0;
    size_t setCount = 0;
    for (int i = 0; i < kFrames; i++) {
        if (i == kWarmUpFrames) {
            poolCount = recorder.descriptorPoolCount();
            setCount = recorder.descriptorSetCount();
            recorder.uniformBuffers().clear();
        }
        bool const isLast = i == kFrames - 1;
        api.beginFrame(0, 0, uint32_t(i));
        api.bindDescriptorSet(scene.descriptorSet, 0, {});
        for (int j = 0; j < kUpdatesPerFrame; j++) {
            ThreeColors const colors{ float4(isLast ? 0.0f : 1.0f), float4(isLast ? 1.0f : 0.0f),
                float4(0.0f) };
            api.resetBufferObject(ubo);
            api.updateBufferObjectUnsynchronized(ubo,
                    makeBufferDescriptor(&colors, sizeof(colors)), 0);
            drawToTarget(rt.rt, scene.pipeline, scene.triangle.rp);
        }
        api.endFrame(uint32_t(i));
        // Wait for the GPU, so that the number of resources in flight doesn't depend on its speed.
        flushAndWait();
    }

    EXPECT_EQ(recorder.descriptorPoolCount(), poolCount);
    EXPECT_EQ(recorder.descriptorSetCount(), setCount);
    EXPECT_LE(setCount, 10);
    if (hasMappableDeviceMemory()) {
        // Each update uses a different buffer, and they are reused a few frames later.
        EXPECT_GE(recorder.uniformBuffers().size(), kUpdatesPerFrame);
        EXPECT_LE(recorder.uniformBuffers().size(), kUpdatesPerFrame * 3);
        EXPECT_EQ(recorder.copyCount(), 0);
    }

    ReadbackResult result;
    queueReadback(api, rt.rt, result);
    flushAndWait();
    expectSolidColor(result, { 0, 255, 0, 255 }, "Last frame (GREEN)");
}

TEST_F(VulkanStagingBufferBypassTest, DescriptorPoolIsFilledAfterRecycling) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan descriptor set caching");

    auto& api = getDriverApi();
    auto dsl = createLayout(api, *mCleanup, {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 },
    });

    VulkanCallRecorder recorder;
    api.destroyDescriptorSet(api.createDescriptorSet(dsl));
    api.beginFrame(0, 0, 0);
    api.endFrame(0);
    flushAndWait();
    EXPECT_EQ(recorder.descriptorPoolCount(), 1);

    // The first one reuses the recycled VkDescriptorSet, and the pool has room for the others.
    for (int i = 0; i < 4; i++) {
        addCleanup(api.createDescriptorSet(dsl));
    }
    flushAndWait();
    EXPECT_EQ(recorder.descriptorPoolCount(), 1);
    EXPECT_EQ(recorder.descriptorSetCount(), 4);
}

} // namespace test
