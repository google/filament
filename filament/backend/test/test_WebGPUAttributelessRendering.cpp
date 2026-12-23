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
#include "Shader.h"
#include "Skip.h"
#include "Workarounds.h"

#include "webgpu/WebGPUVertexBufferInfo.h"

#include <backend/DriverEnums.h>
#include <backend/TargetBufferInfo.h>

#include <math/vec4.h>

#include <gtest/gtest.h>
#include <webgpu/webgpu_cpp.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

namespace {

// Generates a full-screen quad from the vertex index. Like the shaders of unoptimized materials, it
// also declares attributes that the vertex buffer doesn't provide. They must be used, otherwise
// they would be optimized away, and are expected to read as zero in x, y and z.
std::string const ATTRIBUTELESS_VERTEX_SHADER(R"(#version 450 core

layout(location = 0) in vec4 mesh_position;
layout(location = 5) in uvec4 mesh_bone_indices;

void main() {
    const vec2 positions[6] = vec2[6](
        vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(-1.0, 1.0),
        vec2( 1.0, -1.0), vec2(1.0,  1.0), vec2(-1.0, 1.0)
    );
    vec2 offset = mesh_position.xy + vec2(mesh_bone_indices.xy);
    gl_Position = vec4(positions[gl_VertexIndex] + offset, 0.0, 1.0);
}
)");

std::string const RED_FRAGMENT_SHADER(R"(#version 450 core

layout(location = 0) out vec4 fragColor;

void main() {
    fragColor = vec4(1.0, 0.0, 0.0, 1.0);
}
)");

constexpr size_t BONE_INDICES_LOCATION = 5;

AttributeArray makeUnusedAttributes() {
    AttributeArray attributes{};
    // Filament always flags BONE_INDICES as an integer, even if the vertex buffer doesn't have it.
    attributes[BONE_INDICES_LOCATION].flags = Attribute::FLAG_INTEGER_TARGET;
    return attributes;
}

} // namespace

TEST(WebGPUVertexBufferInfo, AttributelessDeclaresEveryLocation) {
    wgpu::Limits limits{};
    limits.maxVertexBuffers = MAX_VERTEX_BUFFER_COUNT;
    limits.maxVertexAttributes = MAX_VERTEX_ATTRIBUTE_COUNT;

    WebGPUVertexBufferInfo const info(0, 0, makeUnusedAttributes(), limits);

    // There is no source buffer, only a placeholder slot.
    EXPECT_TRUE(info.getWebGPUSlotBindingInfos().empty());
    ASSERT_EQ(info.getVertexBufferLayoutCount(), 1u);

    wgpu::VertexBufferLayout const& layout = info.getVertexBufferLayouts()[0];
    // All vertices read the same element, so the buffer size doesn't depend on the vertex count.
    EXPECT_EQ(layout.arrayStride, 0u);
    EXPECT_EQ(layout.stepMode, wgpu::VertexStepMode::Vertex);
    ASSERT_EQ(layout.attributeCount, MAX_VERTEX_ATTRIBUTE_COUNT);
    for (size_t i = 0; i < layout.attributeCount; ++i) {
        wgpu::VertexAttribute const& attribute = layout.attributes[i];
        EXPECT_EQ(attribute.shaderLocation, i);
        EXPECT_EQ(attribute.offset, 0u);
        EXPECT_EQ(attribute.format, i == BONE_INDICES_LOCATION ? wgpu::VertexFormat::Uint8x4
                                                               : wgpu::VertexFormat::Unorm8x4);
    }
}

TEST_F(BackendTest, WebGPUAttributelessRendering) {
    SKIP_IF_NOT(Backend::WEBGPU, "Tests the placeholder vertex buffer of the WebGPU backend");

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    constexpr uint32_t kSize = 64;
    auto colorTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE TEXTURE_USAGE_READ_PIXELS));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR, kSize, kSize, 1, 1,
            {{ colorTex }}, {}, {}));

    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = ATTRIBUTELESS_VERTEX_SHADER,
            .fragmentShader = RED_FRAGMENT_SHADER,
    });

    auto vbi = addCleanup(api.createVertexBufferInfo(0, 0, makeUnusedAttributes()));
    auto vb = addCleanup(api.createVertexBuffer(6, vbi));
    auto primitive = addCleanup(
            api.createRenderPrimitive(vb, IndexBufferHandle{}, PrimitiveType::TRIANGLES));

    RenderPassParams params = getClearColorDepthRenderPass(double4(0, 0, 0, 1));
    params.flags.clear = TargetBufferFlags::COLOR;
    params.viewport = { 0, 0, kSize, kSize };
    PipelineState state = getColorWritePipelineState();
    shader.addProgramToPipelineState(state);
    state.primitiveType = PrimitiveType::TRIANGLES;
    state.vertexBufferInfo = vbi;

    std::vector<ubyte4> pixels(kSize * kSize);
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, params);
        api.bindPipeline(state);
        api.bindRenderPrimitive(primitive);
        api.drawArrays(0, 6, 1);
        api.endRenderPass();

        PixelBufferDescriptor pbd(pixels.data(), pixels.size() * sizeof(ubyte4),
                PixelDataFormat::RGBA, PixelDataType::UBYTE, [](void*, size_t, void*) {});
        api.readPixels(rt, 0, 0, kSize, kSize, std::move(pbd));
        api.commit(swapChain);
    }
    flushAndWait();

    // The quad covers the whole render target, unless an attribute read a non-zero offset.
    auto const redPixels = std::count(pixels.begin(), pixels.end(), ubyte4{ 255, 0, 0, 255 });
    EXPECT_EQ(redPixels, kSize * kSize);
}

} // namespace test
