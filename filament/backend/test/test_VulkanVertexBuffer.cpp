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

#include "vulkan/VulkanHandles.h"

#include <private/backend/Driver.h>

#include <backend/BufferDescriptor.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PipelineState.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>
#include <backend/Program.h>

#include <bluevk/BlueVK.h>

#include <private/utils/FeatureFlagManager.h>

#include <utils/Panic.h>

#include <math/vec2.h>
#include <math/vec4.h>

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

namespace {

constexpr Attribute makeAttribute(uint8_t buffer, uint32_t offset, uint8_t stride,
        ElementType type, uint8_t flags = 0) {
    return { .offset = offset, .stride = stride, .buffer = buffer, .type = type, .flags = flags };
}

// Checks that every attribute reads the same bytes as the declaration asks for, however the
// attributes were assigned to bindings. `dummyIndex` is the attribute that disabled ones read from.
void expectSameLayout(VulkanVertexBufferInfo const& vbi, AttributeArray const& attributes,
        size_t dummyIndex = 0) {
    ASSERT_EQ(vbi.getAttributeCount(), attributes.size());
    for (size_t i = 0; i < attributes.size(); i++) {
        SCOPED_TRACE(i);
        VkVertexInputAttributeDescription const& desc = vbi.getAttribDescriptions()[i];
        bool const isEnabled = attributes[i].buffer != Attribute::BUFFER_UNUSED;
        Attribute const& source = attributes[isEnabled ? i : dummyIndex];
        EXPECT_EQ(desc.location, i);
        ASSERT_LT(desc.binding, vbi.getBindingCount());
        EXPECT_EQ(vbi.getBufferDescriptions()[desc.binding].binding, desc.binding);
        EXPECT_EQ(vbi.getBufferDescriptions()[desc.binding].stride, source.stride);
        EXPECT_EQ(vbi.getBindingToBuffer()[desc.binding], source.buffer);
        EXPECT_EQ(vbi.getOffsets()[desc.binding] + desc.offset, source.offset);
        size_t const sourceSize = Driver::getElementTypeSize(source.type);
        size_t size = sourceSize;
        if (!isEnabled) {
            bool const isInteger = attributes[i].flags & Attribute::FLAG_INTEGER_TARGET;
            if (sourceSize >= 4) {
                size = 4;
                EXPECT_EQ(desc.format,
                        isInteger ? VK_FORMAT_R8G8B8A8_UINT : VK_FORMAT_R8G8B8A8_SNORM);
            } else {
                size = 1;
                EXPECT_EQ(desc.format, isInteger ? VK_FORMAT_R8_UINT : VK_FORMAT_R8_SNORM);
            }
        }
        // No attribute reads past the stride unless the declaration does, because some portability
        // subset devices don't support it.
        if (sourceSize <= source.stride) {
            EXPECT_LE(desc.offset + size, source.stride);
        }
    }
}

} // anonymous namespace

TEST(VulkanVertexBufferInfoTest, InterleavedAttributesShareABinding) {
    AttributeArray attributes = {};
    attributes[0] = makeAttribute(0, 0, 32, ElementType::FLOAT3);
    attributes[1] = makeAttribute(0, 12, 32, ElementType::SHORT4, Attribute::FLAG_NORMALIZED);
    attributes[3] = makeAttribute(0, 24, 32, ElementType::FLOAT2);
    attributes[5].flags = Attribute::FLAG_INTEGER_TARGET;

    VulkanVertexBufferInfo const vbi(1, 3, attributes);
    EXPECT_EQ(vbi.getBindingCount(), 1u);
    expectSameLayout(vbi, attributes);
}

// The binding has to start at the lowest attribute, which is not the first one here.
TEST(VulkanVertexBufferInfoTest, InterleavedAttributesInAnyOrder) {
    AttributeArray attributes = {};
    attributes[0] = makeAttribute(0, 4096 + 20, 32, ElementType::FLOAT3);
    attributes[1] = makeAttribute(0, 4096, 32, ElementType::SHORT4);
    attributes[2] = makeAttribute(0, 4096 + 8, 32, ElementType::UBYTE4);

    VulkanVertexBufferInfo const vbi(1, 3, attributes);
    ASSERT_EQ(vbi.getBindingCount(), 1u);
    EXPECT_EQ(vbi.getOffsets()[0], 4096u);
    expectSameLayout(vbi, attributes);
}

// The first two attributes fill a stride. The third one is right before them, so it can't join.
TEST(VulkanVertexBufferInfoTest, SharedBindingFitsInTheStride) {
    AttributeArray attributes = {};
    attributes[0] = makeAttribute(0, 108, 16, ElementType::FLOAT2);
    attributes[1] = makeAttribute(0, 100, 16, ElementType::FLOAT2);
    attributes[2] = makeAttribute(0, 96, 16, ElementType::FLOAT);

    VulkanVertexBufferInfo const vbi(1, 3, attributes);
    EXPECT_EQ(vbi.getBindingCount(), 2u);
    expectSameLayout(vbi, attributes);
}

TEST(VulkanVertexBufferInfoTest, SeparateBuffersHaveABindingEach) {
    AttributeArray attributes = {};
    attributes[0] = makeAttribute(1, 0, 12, ElementType::FLOAT3);
    attributes[1] = makeAttribute(0, 0, 12, ElementType::SHORT4);
    attributes[2] = makeAttribute(0, 8, 12, ElementType::UBYTE4);

    VulkanVertexBufferInfo const vbi(2, 3, attributes);
    EXPECT_EQ(vbi.getBindingCount(), 2u);
    expectSameLayout(vbi, attributes);
}

TEST(VulkanVertexBufferInfoTest, DifferentStridesHaveABindingEach) {
    AttributeArray attributes = {};
    attributes[0] = makeAttribute(0, 0, 16, ElementType::FLOAT2);
    attributes[1] = makeAttribute(0, 8, 32, ElementType::FLOAT2);

    VulkanVertexBufferInfo const vbi(1, 2, attributes);
    EXPECT_EQ(vbi.getBindingCount(), 2u);
    expectSameLayout(vbi, attributes);
}

// Consecutive streams in one buffer are at a distance that depends on the vertex count. It must not
// be visible to the pipeline, neither when it is small nor when it is over 2047 bytes, which is all
// that maxVertexInputAttributeOffset is guaranteed to allow.
TEST(VulkanVertexBufferInfoTest, ConsecutiveStreamsHaveABindingEach) {
    for (uint32_t const vertexCount: { 3u, 4096u }) {
        SCOPED_TRACE(vertexCount);
        AttributeArray attributes = {};
        attributes[0] = makeAttribute(0, 0, 12, ElementType::FLOAT3);
        attributes[1] = makeAttribute(0, 12 * vertexCount, 12, ElementType::FLOAT3);
        attributes[2] = makeAttribute(0, 24 * vertexCount, 12, ElementType::FLOAT3);

        VulkanVertexBufferInfo const vbi(1, 3, attributes);
        EXPECT_EQ(vbi.getBindingCount(), 3u);
        expectSameLayout(vbi, attributes);
        for (size_t i = 0; i < 3; i++) {
            EXPECT_EQ(vbi.getAttribDescriptions()[i].offset, 0u);
        }
    }
}

TEST(VulkanVertexBufferInfoTest, AllBuffersInUse) {
    AttributeArray attributes = {};
    for (size_t i = 0; i < attributes.size(); i++) {
        attributes[i] = makeAttribute(uint8_t(attributes.size() - 1 - i), 0, 16,
                ElementType::FLOAT4);
    }
    VulkanVertexBufferInfo const vbi(uint8_t(attributes.size()), uint8_t(attributes.size()),
            attributes);
    EXPECT_EQ(vbi.getBindingCount(), attributes.size());
    expectSameLayout(vbi, attributes);
}

// Disabled attributes prefer to read from an attribute of at least 4 bytes.
TEST(VulkanVertexBufferInfoTest, DisabledAttributesWithoutPositions) {
    AttributeArray attributes = {};
    attributes[2] = makeAttribute(1, 0, 4, ElementType::BYTE2);
    attributes[3] = makeAttribute(0, 16, 24, ElementType::FLOAT2);
    attributes[4] = makeAttribute(0, 0, 24, ElementType::FLOAT4);
    attributes[5].flags = Attribute::FLAG_INTEGER_TARGET;

    VulkanVertexBufferInfo const vbi(2, 3, attributes);
    EXPECT_EQ(vbi.getBindingCount(), 2u);
    expectSameLayout(vbi, attributes, 3);
}

// No attribute is large enough for a dummy format of 4 bytes. The first one is also at the end of
// the stride, so that a read past it would be past the end of the buffer for the last vertex.
TEST(VulkanVertexBufferInfoTest, DisabledAttributesWithOnlySmallAttributes) {
    AttributeArray attributes = {};
    attributes[1] = makeAttribute(0, 6, 8, ElementType::BYTE2);
    attributes[2] = makeAttribute(0, 0, 8, ElementType::BYTE3);
    attributes[3] = makeAttribute(1, 0, 1, ElementType::UBYTE);
    attributes[5].flags = Attribute::FLAG_INTEGER_TARGET;

    VulkanVertexBufferInfo const vbi(2, 3, attributes);
    EXPECT_EQ(vbi.getBindingCount(), 2u);
    expectSameLayout(vbi, attributes, 1);
}

TEST(VulkanVertexBufferInfoTest, ZeroStrideIsNotShared) {
    AttributeArray attributes = {};
    attributes[0] = makeAttribute(0, 0, 0, ElementType::FLOAT4);
    attributes[1] = makeAttribute(0, 16, 0, ElementType::FLOAT4);

    VulkanVertexBufferInfo const vbi(1, 2, attributes);
    EXPECT_EQ(vbi.getBindingCount(), 2u);
    expectSameLayout(vbi, attributes);
}

// Overlapping elements, e.g. a sliding window over a stream.
TEST(VulkanVertexBufferInfoTest, AttributesLargerThanTheStrideAreNotShared) {
    AttributeArray attributes = {};
    attributes[0] = makeAttribute(0, 0, 4, ElementType::FLOAT2);
    attributes[1] = makeAttribute(0, 4, 4, ElementType::FLOAT2);
    attributes[2] = makeAttribute(0, 4, 4, ElementType::FLOAT);

    VulkanVertexBufferInfo const vbi(1, 3, attributes);
    EXPECT_EQ(vbi.getBindingCount(), 3u);
    expectSameLayout(vbi, attributes);
}

#ifdef __EXCEPTIONS
TEST(VulkanVertexBufferInfoTest, AttributesWithoutBuffersAreRejected) {
    EXPECT_THROW(VulkanVertexBufferInfo(0, 1, AttributeArray{}), utils::PreconditionPanic);
}
#endif

TEST(VulkanVertexBufferInfoTest, AttributeLess) {
    VulkanVertexBufferInfo const vbi(0, 0, AttributeArray{});
    EXPECT_EQ(vbi.getAttributeCount(), 0u);
    EXPECT_EQ(vbi.getBindingCount(), 0u);
}

namespace {

constexpr uint32_t SIZE = 16;

constexpr std::array<uint8_t, 4> RED = { 255, 0, 0, 255 };
constexpr std::array<uint8_t, 4> GREEN = { 0, 255, 0, 255 };
constexpr std::array<uint8_t, 4> BLUE = { 0, 0, 255, 255 };
constexpr std::array<uint8_t, 4> BLACK = { 0, 0, 0, 255 };

char const* const VERTEX_SHADER = R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
layout(location = 1) in vec4 mesh_color;
layout(location = 0) out vec4 color;
void main() {
    gl_Position = vec4(mesh_position.xy, 0.0, 1.0);
    color = mesh_color;
}
)";

// Only reads locations 1 and 2, but location 0 is provided to it.
char const* const NO_POSITION_VERTEX_SHADER = R"(#version 450 core
layout(location = 1) in vec4 mesh_color;
layout(location = 2) in vec4 mesh_custom;
layout(location = 0) out vec4 color;
void main() {
    gl_Position = vec4(mesh_custom.xy, 0.0, 1.0);
    color = mesh_color;
}
)";

// Location 0 is disabled, and reads the first byte of location 1. The other components are filled in.
char const* const DUMMY_VERTEX_SHADER = R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
layout(location = 1) in vec4 mesh_color;
layout(location = 2) in vec4 mesh_custom;
layout(location = 0) out vec4 color;
void main() {
    gl_Position = vec4(mesh_custom.xy, 0.0, 1.0);
    color = vec4(mesh_position.x * mesh_color.y, mesh_position.y, mesh_position.z, mesh_position.w);
}
)";

// Covers the right half in blue.
char const* const ATTRIBUTE_LESS_VERTEX_SHADER = R"(#version 450 core
layout(location = 0) out vec4 color;
void main() {
    vec2 uv = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    gl_Position = vec4(uv.x * 2.0, uv.y * 4.0 - 1.0, 0.0, 1.0);
    color = vec4(0.0, 0.0, 1.0, 1.0);
}
)";

char const* const FRAGMENT_SHADER = R"(#version 450 core
layout(location = 0) in vec4 color;
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = color;
}
)";

using Color = std::array<uint8_t, 4>;

// A quad over the left half of the target followed by a quad over the right half.
constexpr size_t VERTEX_COUNT = 8;
constexpr float2 POSITIONS[VERTEX_COUNT] = {
    { -1.0f, -1.0f }, { 0.0f, -1.0f }, { -1.0f, 1.0f }, { 0.0f, 1.0f },
    { 0.0f, -1.0f }, { 1.0f, -1.0f }, { 0.0f, 1.0f }, { 1.0f, 1.0f },
};
constexpr uint32_t INDICES[] = { 0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7 };
constexpr uint32_t LEFT = 0;
constexpr uint32_t RIGHT = 6;

struct VertexBufferBind {
    VkCommandBuffer commands;
    uint32_t firstBinding;
    std::vector<VkBuffer> buffers;
    std::vector<VkDeviceSize> offsets;
};

struct IndexBufferBind {
    VkCommandBuffer commands;
    VkBuffer buffer;
};

// The number of bindings and attributes given to a pipeline or to vkCmdSetVertexInputEXT().
struct VertexInput {
    uint32_t bindingCount;
    uint32_t attributeCount;
};

// Records the calls of interest, then forwards them. Tests execute the driver's commands on their
// own thread and disable the threads that could create pipelines, so this isn't synchronized.
struct Recorder {
    std::vector<VertexBufferBind> vertexBufferBinds;
    std::vector<IndexBufferBind> indexBufferBinds;
    std::vector<VertexInput> staticVertexInputs;
    std::vector<VertexInput> dynamicVertexInputs;

    PFN_vkCmdBindVertexBuffers bindVertexBuffers = nullptr;
    PFN_vkCmdBindIndexBuffer bindIndexBuffer = nullptr;
    PFN_vkCreateGraphicsPipelines createGraphicsPipelines = nullptr;
    PFN_vkCmdSetVertexInputEXT setVertexInput = nullptr;
};
Recorder* sRecorder = nullptr;

VKAPI_ATTR void VKAPI_CALL recordBindVertexBuffers(VkCommandBuffer commands, uint32_t firstBinding,
        uint32_t bindingCount, VkBuffer const* buffers, VkDeviceSize const* offsets) {
    sRecorder->vertexBufferBinds.push_back({ commands, firstBinding,
        { buffers, buffers + bindingCount }, { offsets, offsets + bindingCount } });
    sRecorder->bindVertexBuffers(commands, firstBinding, bindingCount, buffers, offsets);
}

VKAPI_ATTR void VKAPI_CALL recordBindIndexBuffer(VkCommandBuffer commands, VkBuffer buffer,
        VkDeviceSize offset, VkIndexType indexType) {
    sRecorder->indexBufferBinds.push_back({ commands, buffer });
    sRecorder->bindIndexBuffer(commands, buffer, offset, indexType);
}

VKAPI_ATTR VkResult VKAPI_CALL recordCreateGraphicsPipelines(VkDevice device,
        VkPipelineCache cache, uint32_t count, VkGraphicsPipelineCreateInfo const* infos,
        VkAllocationCallbacks const* allocator, VkPipeline* pipelines) {
    for (uint32_t i = 0; i < count; i++) {
        if (VkPipelineVertexInputStateCreateInfo const* const state = infos[i].pVertexInputState) {
            sRecorder->staticVertexInputs.push_back({ state->vertexBindingDescriptionCount,
                state->vertexAttributeDescriptionCount });
        }
    }
    return sRecorder->createGraphicsPipelines(device, cache, count, infos, allocator, pipelines);
}

VKAPI_ATTR void VKAPI_CALL recordSetVertexInput(VkCommandBuffer commands, uint32_t bindingCount,
        VkVertexInputBindingDescription2EXT const* bindings, uint32_t attributeCount,
        VkVertexInputAttributeDescription2EXT const* attributes) {
    sRecorder->dynamicVertexInputs.push_back({ bindingCount, attributeCount });
    sRecorder->setVertexInput(commands, bindingCount, bindings, attributeCount, attributes);
}

struct Readback {
    std::vector<uint8_t> pixels = std::vector<uint8_t>(SIZE * SIZE * 4);
    bool done = false;
};

void expectColors(Readback const& readback, Color const& left, Color const& right) {
    ASSERT_TRUE(readback.done);
    for (uint32_t y = 0; y < SIZE; y++) {
        for (uint32_t x = 0; x < SIZE; x++) {
            Color actual;
            std::memcpy(actual.data(), readback.pixels.data() + (y * SIZE + x) * 4, 4);
            ASSERT_EQ(actual, x < SIZE / 2 ? left : right) << "at " << x << ", " << y;
        }
    }
}

} // anonymous namespace

// The parameter is whether the vertex input is a dynamic state (VK_EXT_vertex_input_dynamic_state)
// or a part of the pipelines.
class VulkanVertexBufferTest : public BackendTest, public testing::WithParamInterface<bool> {
protected:
    VulkanVertexBufferTest() : BackendTest(makeDriverConfig(GetParam())) {}

    void SetUp() override {
        SKIP_IF_NOT(Backend::VULKAN, "Tests the Vulkan backend's vertex buffers");

        VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT dynamicState = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT,
        };
        VkPhysicalDeviceMultiviewFeatures multiview = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES,
            .pNext = &dynamicState,
        };
        VkPhysicalDeviceFeatures2 features = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            .pNext = &multiview,
        };
        bluevk::vkGetPhysicalDeviceFeatures2(
                static_cast<VulkanPlatform*>(getPlatform())->getPhysicalDevice(), &features);
        if (GetParam() && !dynamicState.vertexInputDynamicState) {
            GTEST_SKIP() << "VK_EXT_vertex_input_dynamic_state is not supported";
        }
        mIsMultiviewSupported = multiview.multiview;

        mRecorder.bindVertexBuffers = bluevk::vkCmdBindVertexBuffers;
        mRecorder.bindIndexBuffer = bluevk::vkCmdBindIndexBuffer;
        mRecorder.createGraphicsPipelines = bluevk::vkCreateGraphicsPipelines;
        mRecorder.setVertexInput = bluevk::vkCmdSetVertexInputEXT;
        sRecorder = &mRecorder;
        bluevk::vkCmdBindVertexBuffers = recordBindVertexBuffers;
        bluevk::vkCmdBindIndexBuffer = recordBindIndexBuffer;
        bluevk::vkCreateGraphicsPipelines = recordCreateGraphicsPipelines;
        bluevk::vkCmdSetVertexInputEXT = recordSetVertexInput;

        DriverApi& api = getDriverApi();
        mSwapChain = addCleanup(api.createSwapChainHeadless(SIZE, SIZE, 0));
        api.makeCurrent(mSwapChain, mSwapChain);
        mProgram = createProgram(VERTEX_SHADER);
        mOtherProgram = createProgram(VERTEX_SHADER);
        mIndexBuffer = createIndexBuffer();
    }

    void TearDown() override {
        if (sRecorder) {
            flushAndWait();
            bluevk::vkCmdBindVertexBuffers = mRecorder.bindVertexBuffers;
            bluevk::vkCmdBindIndexBuffer = mRecorder.bindIndexBuffer;
            bluevk::vkCreateGraphicsPipelines = mRecorder.createGraphicsPipelines;
            bluevk::vkCmdSetVertexInputEXT = mRecorder.setVertexInput;
            sRecorder = nullptr;
        }
    }

    ProgramHandle createProgram(char const* vertexShader) {
        ShaderGenerator generator(vertexShader, FRAGMENT_SHADER, sBackend, sIsMobilePlatform);
        return addCleanup(
                getDriverApi().createProgram(generator.getProgram(getDriverApi())));
    }

    IndexBufferHandle createIndexBuffer() {
        DriverApi& api = getDriverApi();
        auto indexBuffer = addCleanup(api.createIndexBuffer(ElementType::UINT,
                std::size(INDICES), BufferUsage::STATIC));
        api.updateIndexBuffer(indexBuffer, copyOf(INDICES, sizeof(INDICES)), 0);
        return indexBuffer;
    }

    BufferObjectHandle createBuffer(std::vector<uint8_t> const& data) {
        DriverApi& api = getDriverApi();
        auto buffer = addCleanup(api.createBufferObject(uint32_t(data.size()),
                BufferObjectBinding::VERTEX, BufferUsage::STATIC));
        api.updateBufferObject(buffer, copyOf(data.data(), data.size()), 0);
        return buffer;
    }

    BufferObjectHandle createPositions() {
        std::vector<uint8_t> data(sizeof(POSITIONS));
        write(data, 0, sizeof(float2), POSITIONS);
        return createBuffer(data);
    }

    BufferObjectHandle createColors(Color const& color) {
        std::vector<uint8_t> data(VERTEX_COUNT * sizeof(Color));
        write(data, 0, sizeof(Color), makeColors(color).data());
        return createBuffer(data);
    }

    static std::array<Color, VERTEX_COUNT> makeColors(Color const& color) {
        std::array<Color, VERTEX_COUNT> colors;
        colors.fill(color);
        return colors;
    }

    template<typename T>
    static void write(std::vector<uint8_t>& data, size_t offset, size_t stride, T const* values) {
        for (size_t i = 0; i < VERTEX_COUNT; i++) {
            std::memcpy(data.data() + offset + i * stride, values + i, sizeof(T));
        }
    }

    struct Mesh {
        VertexBufferInfoHandle vbi;
        VertexBufferHandle vb;
        RenderPrimitiveHandle rp;
    };

    Mesh createMesh(AttributeArray const& attributes, uint8_t attributeCount,
            std::vector<BufferObjectHandle> const& buffers) {
        DriverApi& api = getDriverApi();
        auto vbi = addCleanup(api.createVertexBufferInfo(uint8_t(buffers.size()), attributeCount,
                attributes));
        auto vb = addCleanup(api.createVertexBuffer(VERTEX_COUNT, vbi));
        for (size_t i = 0; i < buffers.size(); i++) {
            if (buffers[i]) {
                api.setVertexBufferObject(vb, uint32_t(i), buffers[i]);
            }
        }
        auto rp = addCleanup(api.createRenderPrimitive(vb, mIndexBuffer,
                PrimitiveType::TRIANGLES));
        return { vbi, vb, rp };
    }

    // Positions in buffer 0 and colors in buffer 1.
    Mesh createTwoBufferMesh(BufferObjectHandle positions, BufferObjectHandle colors) {
        AttributeArray attributes = {};
        attributes[0] = makeAttribute(0, 0, sizeof(float2), ElementType::FLOAT2);
        attributes[1] = makeAttribute(1, 0, sizeof(Color), ElementType::UBYTE4,
                Attribute::FLAG_NORMALIZED);
        return createMesh(attributes, 2, { positions, colors });
    }

    Mesh createInterleavedMesh(Color const& color) {
        constexpr size_t STRIDE = sizeof(float2) + sizeof(Color);
        std::vector<uint8_t> data(VERTEX_COUNT * STRIDE);
        write(data, 0, STRIDE, POSITIONS);
        write(data, sizeof(float2), STRIDE, makeColors(color).data());

        AttributeArray attributes = {};
        attributes[0] = makeAttribute(0, 0, STRIDE, ElementType::FLOAT2);
        attributes[1] = makeAttribute(0, sizeof(float2), STRIDE, ElementType::UBYTE4,
                Attribute::FLAG_NORMALIZED);
        return createMesh(attributes, 2, { createBuffer(data) });
    }

    TextureHandle createTexture(uint8_t layerCount = 1, TextureUsage usage = TextureUsage::NONE) {
        return addCleanup(getDriverApi().createTexture(
                layerCount > 1 ? SamplerType::SAMPLER_2D_ARRAY : SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, SIZE, SIZE, layerCount,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE |
                        TextureUsage::BLIT_SRC | usage));
    }

    RenderTargetHandle createRenderTarget(TextureHandle texture, uint16_t layer = 0,
            uint8_t layerCount = 1) {
        return addCleanup(getDriverApi().createRenderTarget(TargetBufferFlags::COLOR0, SIZE, SIZE,
                1, layerCount, {{ texture, 0, layer }}, {}, {}));
    }

    static RenderPassParams makeClearPass() {
        RenderPassParams params = {};
        params.flags.clear = TargetBufferFlags::COLOR_ALL;
        params.flags.discardStart = TargetBufferFlags::COLOR_ALL;
        params.clearColor = { 0.0, 0.0, 0.0, 1.0 };
        params.viewport = { 0, 0, SIZE, SIZE };
        return params;
    }

    static RenderPassParams makeLoadPass() {
        RenderPassParams params = {};
        params.viewport = { 0, 0, SIZE, SIZE };
        return params;
    }

    void bindPipeline(Mesh const& mesh, ProgramHandle program) {
        PipelineState state = getColorWritePipelineState();
        state.rasterState.culling = CullingMode::NONE;
        state.primitiveType = PrimitiveType::TRIANGLES;
        state.program = program;
        state.vertexBufferInfo = mesh.vbi;
        getDriverApi().bindPipeline(state);
    }

    // `half` is LEFT or RIGHT.
    void draw(Mesh const& mesh, uint32_t half) { draw(mesh, half, mProgram); }

    void draw(Mesh const& mesh, uint32_t half, ProgramHandle program) {
        DriverApi& api = getDriverApi();
        bindPipeline(mesh, program);
        api.bindRenderPrimitive(mesh.rp);
        api.draw2(half, 6, 1);
    }

    void read(RenderTargetHandle rt, Readback& readback) {
        PixelBufferDescriptor descriptor(readback.pixels.data(), readback.pixels.size(),
                PixelDataFormat::RGBA, PixelDataType::UBYTE,
                [](void*, size_t, void* user) { static_cast<Readback*>(user)->done = true; },
                &readback);
        getDriverApi().readPixels(rt, 0, 0, SIZE, SIZE, std::move(descriptor));
    }

    // The vertex inputs in the order they were first used, for tests whose pipelines only differ by
    // vertex input.
    std::vector<VertexInput> const& getVertexInputs() const {
        return GetParam() ? mRecorder.dynamicVertexInputs : mRecorder.staticVertexInputs;
    }

    void testMultiview(uint8_t layerCount, size_t expectedBindCount);
    void testMultiviewSubpass(uint8_t layerCount, size_t expectedBindCount);

    Recorder mRecorder;
    bool mIsMultiviewSupported = false;
    SwapChainHandle mSwapChain;
    ProgramHandle mProgram;
    ProgramHandle mOtherProgram; // same shaders, but never shares pipelines with mProgram
    IndexBufferHandle mIndexBuffer;

private:
    static BufferDescriptor copyOf(void const* data, size_t size) {
        void* const copy = std::malloc(size);
        std::memcpy(copy, data, size);
        return { copy, size, [](void* buffer, size_t, void*) { std::free(buffer); } };
    }

    static Platform::DriverConfig makeDriverConfig(bool isDynamicStateEnabled) {
        static utils::FeatureFlagManager featureFlags;
        featureFlags.features.backend.vulkan.enable_pipeline_dynamic_state = isDynamicStateEnabled;
        featureFlags.features.backend.vulkan.enable_pipeline_cache_prewarming = false;
        Platform::DriverConfig config = getDriverConfig();
        config.featureFlagManager = &featureFlags;
        return config;
    }
};

INSTANTIATE_TEST_SUITE_P(VertexInput, VulkanVertexBufferTest, testing::Values(false, true),
        [](testing::TestParamInfo<bool> const& info) { return info.param ? "Dynamic" : "Static"; });

TEST_P(VulkanVertexBufferTest, BindsOnlyTheBuffersInUse) {
    DriverApi& api = getDriverApi();
    Mesh const interleaved = createInterleavedMesh(RED);
    Mesh const separate = createTwoBufferMesh(createPositions(), createColors(GREEN));
    auto const rt = createRenderTarget(createTexture());

    Readback readback;
    api.beginRenderPass(rt, makeClearPass());
    draw(interleaved, LEFT);
    draw(separate, RIGHT);
    api.endRenderPass();
    read(rt, readback);
    flushAndWait();

    expectColors(readback, RED, GREEN);
    ASSERT_EQ(mRecorder.vertexBufferBinds.size(), 2u);
    EXPECT_EQ(mRecorder.vertexBufferBinds[0].firstBinding, 0u);
    EXPECT_EQ(mRecorder.vertexBufferBinds[0].buffers.size(), 1u);
    EXPECT_EQ(mRecorder.vertexBufferBinds[1].firstBinding, 0u);
    EXPECT_EQ(mRecorder.vertexBufferBinds[1].buffers.size(), 2u);
    ASSERT_EQ(getVertexInputs().size(), 2u);
    EXPECT_EQ(getVertexInputs()[0].bindingCount, 1u);
    EXPECT_EQ(getVertexInputs()[0].attributeCount, MAX_VERTEX_ATTRIBUTE_COUNT);
    EXPECT_EQ(getVertexInputs()[1].bindingCount, 2u);
    EXPECT_EQ(getVertexInputs()[1].attributeCount, MAX_VERTEX_ATTRIBUTE_COUNT);
}

// The two streams have the same stride in one mesh, and different strides in the other.
TEST_P(VulkanVertexBufferTest, DistantStreamsInOneBuffer) {
    constexpr uint32_t COLOR_OFFSET = 4096;
    DriverApi& api = getDriverApi();

    auto createStreams = [&](Color const& color, uint8_t colorStride) {
        std::vector<uint8_t> data(COLOR_OFFSET + VERTEX_COUNT * colorStride);
        write(data, 0, sizeof(float2), POSITIONS);
        write(data, COLOR_OFFSET, colorStride, makeColors(color).data());
        AttributeArray attributes = {};
        attributes[0] = makeAttribute(0, 0, sizeof(float2), ElementType::FLOAT2);
        attributes[1] = makeAttribute(0, COLOR_OFFSET, colorStride, ElementType::UBYTE4,
                Attribute::FLAG_NORMALIZED);
        return createMesh(attributes, 2, { createBuffer(data) });
    };
    Mesh const sameStride = createStreams(RED, sizeof(float2));
    Mesh const differentStrides = createStreams(GREEN, sizeof(Color));
    auto const rt = createRenderTarget(createTexture());

    Readback readback;
    api.beginRenderPass(rt, makeClearPass());
    draw(sameStride, LEFT);
    draw(differentStrides, RIGHT);
    api.endRenderPass();
    read(rt, readback);
    flushAndWait();

    expectColors(readback, RED, GREEN);
    ASSERT_EQ(mRecorder.vertexBufferBinds.size(), 2u);
    for (VertexBufferBind const& bind: mRecorder.vertexBufferBinds) {
        ASSERT_EQ(bind.buffers.size(), 2u);
        EXPECT_EQ(bind.buffers[0], bind.buffers[1]);
        EXPECT_EQ(bind.offsets[0], 0u);
        EXPECT_EQ(bind.offsets[1], COLOR_OFFSET);
    }
}

// Two meshes in one buffer: only the offset of the binding differs.
TEST_P(VulkanVertexBufferTest, RebindsWhenOnlyTheOffsetChanges) {
    DriverApi& api = getDriverApi();
    auto const positions = createPositions();
    std::vector<uint8_t> data(2 * VERTEX_COUNT * sizeof(Color));
    write(data, 0, sizeof(Color), makeColors(RED).data());
    write(data, VERTEX_COUNT * sizeof(Color), sizeof(Color), makeColors(GREEN).data());
    auto const colors = createBuffer(data);

    auto createWithColorsAt = [&](uint32_t offset) {
        AttributeArray attributes = {};
        attributes[0] = makeAttribute(0, 0, sizeof(float2), ElementType::FLOAT2);
        attributes[1] = makeAttribute(1, offset, sizeof(Color), ElementType::UBYTE4,
                Attribute::FLAG_NORMALIZED);
        return createMesh(attributes, 2, { positions, colors });
    };
    Mesh const red = createWithColorsAt(0);
    Mesh const green = createWithColorsAt(VERTEX_COUNT * sizeof(Color));
    auto const rt = createRenderTarget(createTexture());

    Readback readback;
    api.beginRenderPass(rt, makeClearPass());
    draw(red, LEFT);
    draw(green, RIGHT);
    api.endRenderPass();
    read(rt, readback);
    flushAndWait();

    expectColors(readback, RED, GREEN);
    // Both meshes have the same vertex input, so this also checks that it is only set once.
    EXPECT_EQ(getVertexInputs().size(), 1u);
    ASSERT_EQ(mRecorder.vertexBufferBinds.size(), 2u);
    EXPECT_EQ(mRecorder.vertexBufferBinds[1].firstBinding, 1u);
    EXPECT_EQ(mRecorder.vertexBufferBinds[1].buffers.size(), 1u);
}

TEST_P(VulkanVertexBufferTest, SharedBuffersAreBoundOnce) {
    DriverApi& api = getDriverApi();
    auto const positions = createPositions();
    Mesh const first = createTwoBufferMesh(positions, createColors(RED));
    Mesh const second = { first.vbi, first.vb,
        addCleanup(api.createRenderPrimitive(first.vb, mIndexBuffer, PrimitiveType::TRIANGLES)) };
    auto const rt = createRenderTarget(createTexture());

    // Bindings carry over from one render pass to the next in a command buffer.
    Readback readback;
    api.beginRenderPass(rt, makeClearPass());
    draw(first, LEFT);
    api.endRenderPass();
    api.beginRenderPass(rt, makeLoadPass());
    draw(second, RIGHT);
    api.endRenderPass();
    read(rt, readback);
    flushAndWait();

    expectColors(readback, RED, RED);
    EXPECT_EQ(mRecorder.vertexBufferBinds.size(), 1u);
    EXPECT_EQ(mRecorder.indexBufferBinds.size(), 1u);
}

TEST_P(VulkanVertexBufferTest, BindsOnlyWhatChanges) {
    DriverApi& api = getDriverApi();
    auto const positions = createPositions();
    Mesh const red = createTwoBufferMesh(positions, createColors(RED));
    auto const firstIndexBuffer = mIndexBuffer;
    mIndexBuffer = createIndexBuffer();
    Mesh const green = createTwoBufferMesh(positions, createColors(GREEN));
    ASSERT_NE(firstIndexBuffer, mIndexBuffer);
    auto const rt = createRenderTarget(createTexture());

    Readback readback;
    api.beginRenderPass(rt, makeClearPass());
    draw(red, LEFT);
    draw(green, RIGHT);
    api.endRenderPass();
    read(rt, readback);
    flushAndWait();

    expectColors(readback, RED, GREEN);
    ASSERT_EQ(mRecorder.vertexBufferBinds.size(), 2u);
    EXPECT_EQ(mRecorder.vertexBufferBinds[0].buffers.size(), 2u);
    EXPECT_EQ(mRecorder.vertexBufferBinds[1].firstBinding, 1u);
    EXPECT_EQ(mRecorder.vertexBufferBinds[1].buffers.size(), 1u);
    ASSERT_EQ(mRecorder.indexBufferBinds.size(), 2u);
    EXPECT_NE(mRecorder.indexBufferBinds[0].buffer, mRecorder.indexBufferBinds[1].buffer);
}

// Bindings are bound as a range, which includes the ones that don't change between two that do.
TEST_P(VulkanVertexBufferTest, UnchangedBindingBetweenChangedOnes) {
    DriverApi& api = getDriverApi();
    auto const colors = createColors(RED);
    AttributeArray attributes = {};
    attributes[0] = makeAttribute(0, 0, sizeof(float2), ElementType::FLOAT2);
    attributes[1] = makeAttribute(1, 0, sizeof(Color), ElementType::UBYTE4,
            Attribute::FLAG_NORMALIZED);
    attributes[2] = makeAttribute(2, 0, sizeof(Color), ElementType::UBYTE4,
            Attribute::FLAG_NORMALIZED);
    Mesh const first = createMesh(attributes, 3,
            { createPositions(), colors, createColors(GREEN) });
    Mesh const second = createMesh(attributes, 3,
            { createPositions(), colors, createColors(BLUE) });
    auto const rt = createRenderTarget(createTexture());

    Readback readback;
    api.beginRenderPass(rt, makeClearPass());
    draw(first, LEFT);
    draw(second, RIGHT);
    api.endRenderPass();
    read(rt, readback);
    flushAndWait();

    expectColors(readback, RED, RED);
    ASSERT_EQ(mRecorder.vertexBufferBinds.size(), 2u);
    VertexBufferBind const& before = mRecorder.vertexBufferBinds[0];
    VertexBufferBind const& after = mRecorder.vertexBufferBinds[1];
    EXPECT_EQ(after.firstBinding, 0u);
    ASSERT_EQ(before.buffers.size(), 3u);
    ASSERT_EQ(after.buffers.size(), 3u);
    EXPECT_NE(before.buffers[0], after.buffers[0]);
    EXPECT_EQ(before.buffers[1], after.buffers[1]);
    EXPECT_NE(before.buffers[2], after.buffers[2]);
}

TEST_P(VulkanVertexBufferTest, ReplacedBufferObjectIsReboundToAllItsBindings) {
    constexpr uint32_t COLOR_OFFSET = VERTEX_COUNT * sizeof(float2);
    DriverApi& api = getDriverApi();
    auto createStreams = [&](Color const& color) {
        std::vector<uint8_t> data(COLOR_OFFSET + VERTEX_COUNT * sizeof(Color));
        write(data, 0, sizeof(float2), POSITIONS);
        write(data, COLOR_OFFSET, sizeof(Color), makeColors(color).data());
        return createBuffer(data);
    };
    AttributeArray attributes = {};
    attributes[0] = makeAttribute(0, 0, sizeof(float2), ElementType::FLOAT2);
    attributes[1] = makeAttribute(0, COLOR_OFFSET, sizeof(Color), ElementType::UBYTE4,
            Attribute::FLAG_NORMALIZED);
    Mesh const mesh = createMesh(attributes, 2, { createStreams(RED) });
    auto const green = createStreams(GREEN);
    auto const rt = createRenderTarget(createTexture());

    Readback readback;
    api.beginRenderPass(rt, makeClearPass());
    draw(mesh, LEFT);
    api.endRenderPass();
    api.setVertexBufferObject(mesh.vb, 0, green);
    api.beginRenderPass(rt, makeLoadPass());
    draw(mesh, RIGHT);
    api.endRenderPass();
    read(rt, readback);
    flushAndWait();

    expectColors(readback, RED, GREEN);
    ASSERT_EQ(mRecorder.vertexBufferBinds.size(), 2u);
    VertexBufferBind const& before = mRecorder.vertexBufferBinds[0];
    VertexBufferBind const& after = mRecorder.vertexBufferBinds[1];
    ASSERT_EQ(after.buffers.size(), 2u);
    EXPECT_EQ(after.buffers[0], after.buffers[1]);
    EXPECT_NE(after.buffers[0], before.buffers[0]);
}

TEST_P(VulkanVertexBufferTest, ReplacedBufferObjectIsRebound) {
    DriverApi& api = getDriverApi();
    Mesh const mesh = createTwoBufferMesh(createPositions(), createColors(RED));
    auto const green = createColors(GREEN);
    auto const rt = createRenderTarget(createTexture());

    Readback readback;
    api.beginRenderPass(rt, makeClearPass());
    draw(mesh, LEFT);
    api.endRenderPass();
    api.setVertexBufferObject(mesh.vb, 1, green);
    api.beginRenderPass(rt, makeLoadPass());
    draw(mesh, RIGHT);
    api.endRenderPass();
    read(rt, readback);
    flushAndWait();

    expectColors(readback, RED, GREEN);
    ASSERT_EQ(mRecorder.vertexBufferBinds.size(), 2u);
    EXPECT_EQ(mRecorder.vertexBufferBinds[1].firstBinding, 1u);
    EXPECT_EQ(mRecorder.vertexBufferBinds[1].buffers.size(), 1u);
}

// flush() resets the bound state explicitly, but commit() ends the command buffer without doing so.
TEST_P(VulkanVertexBufferTest, NewCommandBufferRebinds) {
    DriverApi& api = getDriverApi();
    Mesh const mesh = createTwoBufferMesh(createPositions(), createColors(RED));
    auto const rt = createRenderTarget(createTexture());

    Readback readback;
    api.beginRenderPass(rt, makeClearPass());
    draw(mesh, LEFT);
    api.endRenderPass();
    api.flush();
    api.beginRenderPass(rt, makeLoadPass());
    draw(mesh, RIGHT);
    api.endRenderPass();
    // Rendering to the swap chain acquires an image, without which commit() does nothing.
    api.beginRenderPass(addCleanup(api.createDefaultRenderTarget()), makeClearPass());
    api.endRenderPass();
    api.commit(mSwapChain);
    api.beginRenderPass(rt, makeLoadPass());
    draw(mesh, RIGHT);
    api.endRenderPass();
    read(rt, readback);
    flushAndWait();

    expectColors(readback, RED, RED);
    ASSERT_EQ(mRecorder.vertexBufferBinds.size(), 3u);
    ASSERT_EQ(mRecorder.indexBufferBinds.size(), 3u);
    for (size_t i = 0; i < 3; i++) {
        EXPECT_EQ(mRecorder.vertexBufferBinds[i].buffers.size(), 2u);
        EXPECT_EQ(mRecorder.vertexBufferBinds[i].commands, mRecorder.indexBufferBinds[i].commands);
    }
}

TEST_P(VulkanVertexBufferTest, AttributeLessDrawKeepsBuffersBound) {
    DriverApi& api = getDriverApi();
    Mesh const mesh = createTwoBufferMesh(createPositions(), createColors(RED));
    Mesh const other = { mesh.vbi, mesh.vb,
        addCleanup(api.createRenderPrimitive(mesh.vb, mIndexBuffer, PrimitiveType::TRIANGLES)) };

    Mesh attributeLess;
    attributeLess.vbi = addCleanup(api.createVertexBufferInfo(0, 0, AttributeArray{}));
    attributeLess.vb = addCleanup(api.createVertexBuffer(3, attributeLess.vbi));
    attributeLess.rp = addCleanup(api.createRenderPrimitive(attributeLess.vb, IndexBufferHandle{},
            PrimitiveType::TRIANGLES));
    auto const program = createProgram(ATTRIBUTE_LESS_VERTEX_SHADER);
    auto const texture = createTexture();
    auto const rt = createRenderTarget(texture);
    auto const secondRt = createRenderTarget(createTexture());

    Readback readback;
    Readback secondReadback;
    api.beginRenderPass(rt, makeClearPass());
    draw(mesh, LEFT);
    bindPipeline(attributeLess, program);
    api.bindRenderPrimitive(attributeLess.rp);
    api.drawArrays(0, 3, 1);
    api.endRenderPass();
    api.beginRenderPass(secondRt, makeClearPass());
    draw(other, RIGHT);
    api.endRenderPass();
    read(rt, readback);
    read(secondRt, secondReadback);
    flushAndWait();

    // The attribute-less triangle doesn't cover all of the right half, but does cover its corner.
    ASSERT_TRUE(readback.done);
    Color left;
    std::memcpy(left.data(), readback.pixels.data(), 4);
    EXPECT_EQ(left, RED);
    size_t bluePixels = 0;
    for (size_t i = 0; i < readback.pixels.size(); i += 4) {
        bluePixels += std::memcmp(readback.pixels.data() + i, BLUE.data(), 4) == 0;
    }
    EXPECT_GT(bluePixels, 0u);
    expectColors(secondReadback, BLACK, RED);

    EXPECT_EQ(mRecorder.vertexBufferBinds.size(), 1u);
    EXPECT_EQ(mRecorder.indexBufferBinds.size(), 1u);
    ASSERT_GE(getVertexInputs().size(), 2u);
    EXPECT_EQ(getVertexInputs()[1].bindingCount, 0u);
    EXPECT_EQ(getVertexInputs()[1].attributeCount, 0u);
}

TEST_P(VulkanVertexBufferTest, IncompleteVertexBufferIsNotDrawn) {
    DriverApi& api = getDriverApi();
    Mesh const mesh = createTwoBufferMesh(createPositions(), {});
    auto const colors = createColors(RED);
    auto const rt = createRenderTarget(createTexture());

    Readback incomplete;
    api.beginRenderPass(rt, makeClearPass());
    draw(mesh, LEFT);
    api.endRenderPass();
    read(rt, incomplete);
    flushAndWait();
    expectColors(incomplete, BLACK, BLACK);
    EXPECT_TRUE(mRecorder.vertexBufferBinds.empty());

    Readback complete;
    api.setVertexBufferObject(mesh.vb, 1, colors);
    api.beginRenderPass(rt, makeClearPass());
    draw(mesh, LEFT);
    api.endRenderPass();
    read(rt, complete);
    flushAndWait();
    expectColors(complete, RED, BLACK);
    EXPECT_EQ(mRecorder.vertexBufferBinds.size(), 1u);
}

// A non-indexed draw must not use the buffers that are still bound from the previous mesh either.
TEST_P(VulkanVertexBufferTest, IncompleteVertexBufferIsNotDrawnWithoutIndices) {
    DriverApi& api = getDriverApi();
    auto const positions = createPositions();
    Mesh const complete = createTwoBufferMesh(positions, createColors(RED));
    Mesh incomplete = createTwoBufferMesh(positions, {});
    incomplete.rp = addCleanup(api.createRenderPrimitive(incomplete.vb, IndexBufferHandle{},
            PrimitiveType::TRIANGLES));
    auto const rt = createRenderTarget(createTexture());

    Readback readback;
    api.beginRenderPass(rt, makeClearPass());
    draw(complete, LEFT);
    bindPipeline(incomplete, mProgram);
    api.bindRenderPrimitive(incomplete.rp);
    api.drawArrays(4, 3, 1);
    api.endRenderPass();
    read(rt, readback);
    flushAndWait();

    expectColors(readback, RED, BLACK);
    EXPECT_EQ(mRecorder.vertexBufferBinds.size(), 1u);
}

// The color is at the end of the last vertex, so a dummy format of 4 bytes would read past the
// buffer. It would also read a second component instead of having it filled in.
TEST_P(VulkanVertexBufferTest, DisabledAttributeReadsFromSmallAttribute) {
    using byte2 = std::array<int8_t, 2>;
    constexpr size_t STRIDE = 8;
    constexpr size_t COLOR_OFFSET = STRIDE - sizeof(byte2);
    DriverApi& api = getDriverApi();
    std::array<byte2, VERTEX_COUNT> positions;
    std::array<byte2, VERTEX_COUNT> colors;
    for (size_t i = 0; i < VERTEX_COUNT; i++) {
        positions[i] = { int8_t(POSITIONS[i].x * 127), int8_t(POSITIONS[i].y * 127) };
        colors[i] = { 127, 127 };
    }
    std::vector<uint8_t> data(VERTEX_COUNT * STRIDE);
    write(data, 0, STRIDE, positions.data());
    write(data, COLOR_OFFSET, STRIDE, colors.data());

    AttributeArray attributes = {};
    attributes[1] = makeAttribute(0, COLOR_OFFSET, STRIDE, ElementType::BYTE2,
            Attribute::FLAG_NORMALIZED);
    attributes[2] = makeAttribute(0, 0, STRIDE, ElementType::BYTE2, Attribute::FLAG_NORMALIZED);
    Mesh const mesh = createMesh(attributes, 2, { createBuffer(data) });
    auto const program = createProgram(DUMMY_VERTEX_SHADER);
    auto const rt = createRenderTarget(createTexture());

    Readback readback;
    api.beginRenderPass(rt, makeClearPass());
    draw(mesh, RIGHT, program);
    api.endRenderPass();
    read(rt, readback);
    flushAndWait();

    expectColors(readback, BLACK, RED);
}

TEST_P(VulkanVertexBufferTest, MeshWithoutPositionsIsDrawn) {
    DriverApi& api = getDriverApi();
    AttributeArray attributes = {};
    attributes[1] = makeAttribute(1, 0, sizeof(Color), ElementType::UBYTE4,
            Attribute::FLAG_NORMALIZED);
    attributes[2] = makeAttribute(0, 0, sizeof(float2), ElementType::FLOAT2);
    Mesh const mesh = createMesh(attributes, 2, { createPositions(), createColors(GREEN) });
    auto const program = createProgram(NO_POSITION_VERTEX_SHADER);
    auto const rt = createRenderTarget(createTexture());

    Readback readback;
    api.beginRenderPass(rt, makeClearPass());
    draw(mesh, LEFT, program);
    api.endRenderPass();
    read(rt, readback);
    flushAndWait();

    expectColors(readback, GREEN, BLACK);
}

// Two render passes that draw the same primitive in one command buffer. Multiview also leaves the
// pipeline and the scissor undefined, so both passes set them.
void VulkanVertexBufferTest::testMultiview(uint8_t layerCount, size_t expectedBindCount) {
    DriverApi& api = getDriverApi();
    Mesh const mesh = createTwoBufferMesh(createPositions(), createColors(RED));
    auto const texture = createTexture(2);
    auto const rt = createRenderTarget(texture, 0, layerCount);

    std::array<Readback, 2> readbacks;
    api.beginRenderPass(rt, makeClearPass());
    api.scissor({ 0, 0, SIZE, SIZE });
    draw(mesh, LEFT);
    api.endRenderPass();
    api.beginRenderPass(rt, makeLoadPass());
    api.scissor({ 0, 0, SIZE, SIZE });
    draw(mesh, RIGHT, mOtherProgram);
    api.endRenderPass();
    for (uint16_t layer = 0; layer < layerCount; layer++) {
        read(createRenderTarget(texture, layer), readbacks[layer]);
    }
    flushAndWait();

    for (uint16_t layer = 0; layer < layerCount; layer++) {
        expectColors(readbacks[layer], RED, RED);
    }
    ASSERT_EQ(mRecorder.vertexBufferBinds.size(), expectedBindCount);
    EXPECT_EQ(mRecorder.indexBufferBinds.size(), expectedBindCount);
    for (VertexBufferBind const& bind: mRecorder.vertexBufferBinds) {
        EXPECT_EQ(bind.commands, mRecorder.vertexBufferBinds[0].commands);
        EXPECT_EQ(bind.buffers.size(), 2u);
    }
}

// Two subpasses that draw the same primitive. This only checks what is recorded: with multiview,
// the viewport is undefined in the second subpass.
void VulkanVertexBufferTest::testMultiviewSubpass(uint8_t layerCount, size_t expectedBindCount) {
    DriverApi& api = getDriverApi();
    Mesh const mesh = createTwoBufferMesh(createPositions(), createColors(RED));
    auto const input = createTexture(2, TextureUsage::SUBPASS_INPUT);
    auto const rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1, SIZE, SIZE, 1, layerCount,
            {{ input }, { createTexture(2) }}, {}, {}));

    RenderPassParams params = makeClearPass();
    params.subpassMask = 1;
    api.beginRenderPass(rt, params);
    draw(mesh, LEFT);
    api.nextSubpass();
    draw(mesh, RIGHT);
    api.endRenderPass();
    flushAndWait();

    EXPECT_EQ(mRecorder.vertexBufferBinds.size(), expectedBindCount);
    EXPECT_EQ(mRecorder.indexBufferBinds.size(), expectedBindCount);
}

TEST_P(VulkanVertexBufferTest, MultiviewRenderPassRebinds) {
    if (!mIsMultiviewSupported) {
        GTEST_SKIP() << "Multiview is not supported";
    }
    testMultiview(2, 2);
}

TEST_P(VulkanVertexBufferTest, SingleViewRenderPassDoesNotRebind) {
    testMultiview(1, 1);
}

TEST_P(VulkanVertexBufferTest, MultiviewSubpassRebinds) {
    if (!mIsMultiviewSupported) {
        GTEST_SKIP() << "Multiview is not supported";
    }
    testMultiviewSubpass(2, 2);
}

TEST_P(VulkanVertexBufferTest, SingleViewSubpassDoesNotRebind) {
    testMultiviewSubpass(1, 1);
}

} // namespace test
