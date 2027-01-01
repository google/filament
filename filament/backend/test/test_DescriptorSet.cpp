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
#include "TrianglePrimitive.h"

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanTexture.h"
#include "vulkan/memory/ResourcePointer.h"
#endif

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Program.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

TEST_F(BackendTest, DescriptorSetHighBindingIndices) {
    auto& api = getDriverApi();

    // Create descriptor set layout with binding 0, high binding index 32, and 63.
    DescriptorSetLayout layout;
    layout.descriptors.reserve(3);
    layout.descriptors.push_back({
        .type = DescriptorType::UNIFORM_BUFFER,
        .stageFlags = ShaderStageFlags::VERTEX | ShaderStageFlags::FRAGMENT,
        .binding = 0,
        .flags = DescriptorFlags::DYNAMIC_OFFSET,
    });
    layout.descriptors.push_back({
        .type = DescriptorType::UNIFORM_BUFFER,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 32,
        .flags = DescriptorFlags::NONE,
    });
    layout.descriptors.push_back({
        .type = DescriptorType::UNIFORM_BUFFER,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 63,
        .flags = DescriptorFlags::NONE,
    });

    auto dsl = addCleanup(api.createDescriptorSetLayout(std::move(layout)));
    EXPECT_TRUE(dsl);

    auto ds = addCleanup(api.createDescriptorSet(dsl));
    EXPECT_TRUE(ds);

    auto ubuffer = addCleanup(
            api.createBufferObject(256, BufferObjectBinding::UNIFORM, BufferUsage::STATIC));

    api.updateDescriptorSetBuffer(ds, 0, ubuffer, 0, 256);
    api.updateDescriptorSetBuffer(ds, 32, ubuffer, 0, 256);
    api.updateDescriptorSetBuffer(ds, 63, ubuffer, 0, 256);

    flushAndWait();
}

TEST_F(BackendTest, DescriptorSetLargeBindingCount) {
    auto& api = getDriverApi();

    // Create descriptor set layout with 32 distinct bindings (exceeding former Vulkan MAX_BINDINGS
    // = 25).
    DescriptorSetLayout layout;
    layout.descriptors.reserve(32);
    for (descriptor_binding_t i = 0; i < 32; ++i) {
        layout.descriptors.push_back({
            .type = DescriptorType::UNIFORM_BUFFER,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = i,
            .flags = DescriptorFlags::NONE,
        });
    }

    auto dsl = addCleanup(api.createDescriptorSetLayout(std::move(layout)));
    EXPECT_TRUE(dsl);

    auto ds = addCleanup(api.createDescriptorSet(dsl));
    EXPECT_TRUE(ds);

    auto ubuffer = addCleanup(
            api.createBufferObject(256, BufferObjectBinding::UNIFORM, BufferUsage::STATIC));

    for (descriptor_binding_t i = 0; i < 32; ++i) {
        api.updateDescriptorSetBuffer(ds, i, ubuffer, 0, 256);
    }

    flushAndWait();
}

TEST_F(BackendTest, DescriptorSetSamplerHighBindingIndex) {
    auto& api = getDriverApi();

    DescriptorSetLayout layout;
    layout.descriptors.reserve(2);
    layout.descriptors.push_back({
        .type = DescriptorType::SAMPLER_2D_FLOAT,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 31,
    });
    layout.descriptors.push_back({
        .type = DescriptorType::SAMPLER_2D_FLOAT,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 63,
    });

    auto dsl = addCleanup(api.createDescriptorSetLayout(std::move(layout)));
    EXPECT_TRUE(dsl);

    auto ds = addCleanup(api.createDescriptorSet(dsl));
    EXPECT_TRUE(ds);

    auto texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            16, 16, 1, TextureUsage::SAMPLEABLE));

    api.updateDescriptorSetTexture(ds, 31, texture, {});
    api.updateDescriptorSetTexture(ds, 63, texture, {});

    flushAndWait();
}

// Intentionally exercises invalid DriverApi usage (an empty DescriptorSetLayout with 0 bindings)
// that can be reached when loading a malformed or malicious .filamat whose
// ChunkDescriptorSetLayoutInfo declares 0 descriptors (or fails to unflatten in release builds).
TEST_F(BackendTest, DescriptorSetEmptyLayout) {
    auto& api = getDriverApi();

    DescriptorSetLayout emptyLayout;
    auto dsl = addCleanup(api.createDescriptorSetLayout(std::move(emptyLayout)));
    EXPECT_TRUE(dsl);

    auto ds = addCleanup(api.createDescriptorSet(dsl));
    EXPECT_TRUE(ds);

    flushAndWait();
}

// Intentionally exercises invalid DriverApi usage where the Program's active descriptor bindings
// (ChunkDescriptorBindingsInfo) do not match the bound DescriptorSetLayout
// (ChunkDescriptorSetLayoutInfo), as can happen when loading a malformed or malicious .filamat.
TEST_F(BackendTest, DescriptorSetMismatchedProgramBindings) {
    SKIP_IF(Backend::METAL, "Tests OpenGL program/descriptor-set layout binding mismatch handling");
    SKIP_IF(Backend::VULKAN, "Tests OpenGL program/descriptor-set layout binding mismatch handling");
    SKIP_IF(Backend::WEBGPU, "Tests OpenGL program/descriptor-set layout binding mismatch handling");

    auto& api = getDriverApi();

    static const char* const vs = R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy, 0.0, 1.0);
})";

    static const char* const fs = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(binding = 0, std140) uniform Params {
    vec4 color;
} params;
layout(binding = 1) uniform sampler2D u_gapSampler;
layout(binding = 2) uniform sampler2D u_oobSampler;
void main() {
    fragColor = params.color + texture(u_gapSampler, vec2(0.5)) + texture(u_oobSampler, vec2(0.5));
})";

    {
        auto swapChain = addCleanup(createSwapChain());
        api.makeCurrent(swapChain, swapChain);

        filamat::DescriptorSets descriptors;
        descriptors[0] = filamat::DescriptorSetInfo(3);
        descriptors[0][0] = {
            "Params",
            { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 },
            {},
        };
        descriptors[0][1] = {
            "u_gapSampler",
            { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 1 },
            {},
        };
        descriptors[0][2] = {
            "u_oobSampler",
            { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 2 },
            {},
        };

        ShaderGenerator shaderGen(vs, fs, sBackend, sIsMobilePlatform, std::move(descriptors));
        Program prog = shaderGen.getProgram(api);

        // Simulate a malicious .filamat where ChunkDescriptorBindingsInfo declares active
        // bindings at a sparse gap (5) and far out of bounds (63) relative to
        // ChunkDescriptorSetLayoutInfo.
        Program::DescriptorBindingsInfo mismatchedBindings(3);
        mismatchedBindings[0] = { "Params", DescriptorType::UNIFORM_BUFFER, 0 };
        mismatchedBindings[1] = { "u_gapSampler", DescriptorType::SAMPLER_2D_FLOAT, 5 };
        mismatchedBindings[2] = { "u_oobSampler", DescriptorType::SAMPLER_2D_FLOAT, 63 };
        prog.descriptorBindings(0, mismatchedBindings);

        ProgramHandle program = addCleanup(api.createProgram(std::move(prog)));

        // Case 1: Small layout of size 1 (only binding 0), so binding 5 and 63 are out-of-bounds.
        DescriptorSetLayout smallLayout;
        smallLayout.descriptors.reserve(1);
        smallLayout.descriptors.push_back({
            .type = DescriptorType::UNIFORM_BUFFER,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 0,
            .flags = DescriptorFlags::NONE,
        });
        auto smallDsl = addCleanup(api.createDescriptorSetLayout(std::move(smallLayout)));
        auto smallDs = addCleanup(api.createDescriptorSet(smallDsl));

        // Case 2: Sparse layout with bindings {0, 10} and a buffer-vs-sampler mismatch at
        // binding 5 in a separate layout.
        DescriptorSetLayout sparseLayout;
        sparseLayout.descriptors.reserve(2);
        sparseLayout.descriptors.push_back({
            .type = DescriptorType::UNIFORM_BUFFER,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 0,
            .flags = DescriptorFlags::NONE,
        });
        sparseLayout.descriptors.push_back({
            .type = DescriptorType::SAMPLER_2D_FLOAT,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 10,
            .flags = DescriptorFlags::NONE,
        });
        auto sparseDsl = addCleanup(api.createDescriptorSetLayout(std::move(sparseLayout)));
        auto sparseDs = addCleanup(api.createDescriptorSet(sparseDsl));

        // Case 3: Layout where binding 5 is a UNIFORM_BUFFER, while the program's BindingMap
        // recorded binding 5 as a SAMPLER_2D_FLOAT.
        DescriptorSetLayout typeMismatchLayout;
        typeMismatchLayout.descriptors.reserve(2);
        typeMismatchLayout.descriptors.push_back({
            .type = DescriptorType::UNIFORM_BUFFER,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 0,
            .flags = DescriptorFlags::NONE,
        });
        typeMismatchLayout.descriptors.push_back({
            .type = DescriptorType::UNIFORM_BUFFER,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 5,
            .flags = DescriptorFlags::NONE,
        });
        auto typeMismatchDsl = addCleanup(
                api.createDescriptorSetLayout(std::move(typeMismatchLayout)));
        auto typeMismatchDs = addCleanup(api.createDescriptorSet(typeMismatchDsl));

        auto ubuffer = addCleanup(
                api.createBufferObject(16, BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
        auto texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, 4, 4, 1, TextureUsage::SAMPLEABLE));

        api.updateDescriptorSetBuffer(smallDs, 0, ubuffer, 0, 16);
        api.updateDescriptorSetBuffer(sparseDs, 0, ubuffer, 0, 16);
        api.updateDescriptorSetTexture(sparseDs, 10, texture, {});
        api.updateDescriptorSetBuffer(typeMismatchDs, 0, ubuffer, 0, 16);
        api.updateDescriptorSetBuffer(typeMismatchDs, 5, ubuffer, 0, 16);

        Handle<HwRenderTarget> renderTarget = addCleanup(api.createDefaultRenderTarget());
        TrianglePrimitive triangle(api);

        RenderPassParams params = getClearColorDepthRenderPass();
        params.viewport = getFullViewport();

        PipelineState ps = {};
        ps.program = program;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();
        ps.rasterState.colorWrite = true;
        ps.rasterState.depthWrite = false;

        api.beginFrame(0, 0, 0);
        api.beginRenderPass(renderTarget, params);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());

        ps.pipelineLayout.setLayout[0] = { smallDsl };
        api.bindPipeline(ps);
        api.bindDescriptorSet(smallDs, 0, {});
        api.draw2(0, 3, 1);

        ps.pipelineLayout.setLayout[0] = { sparseDsl };
        api.bindPipeline(ps);
        api.bindDescriptorSet(sparseDs, 0, {});
        api.draw2(0, 3, 1);

        ps.pipelineLayout.setLayout[0] = { typeMismatchDsl };
        api.bindPipeline(ps);
        api.bindDescriptorSet(typeMismatchDs, 0, {});
        api.draw2(0, 3, 1);

        api.endRenderPass();
        api.commit(swapChain);
        api.endFrame(0);
    }

    flushAndWait();
}

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)

struct DescriptorSetTestPeer {
    static VulkanTexture* getTexture(VulkanDriver& driver, Handle<HwTexture> th) noexcept {
        return fvkmemory::resource_ptr<VulkanTexture>::cast(&driver.mResourceManager, th).get();
    }

    static VkImageView getPrimaryImageView(VulkanTexture* tex) {
        return tex->getPrimaryImageView();
    }

    static VkImageView getAttachmentView(VulkanTexture* tex,
            VkImageSubresourceRange const& range, VkImageViewType type) {
        return tex->getAttachmentView(range, type);
    }

    static VkImageSubresourceRange const& getPrimaryViewRange(VulkanTexture* tex) noexcept {
        return tex->mPrimaryViewRange;
    }

    static VulkanTextureState* getState(VulkanTexture* tex) noexcept {
        return tex->mState.get();
    }

    static uint32_t getGeneration(VulkanTextureState* state) noexcept {
        return state->mImageViewGeneration;
    }

    static bool hasLastImageView(VulkanTextureState* state) noexcept {
        return state->mLastImageView != nullptr;
    }

    static VkImageView getLastImageViewHandle(VulkanTextureState* state) noexcept {
        return state->mLastImageView ? state->mLastImageView->second : VK_NULL_HANDLE;
    }

    static void clearCachedImageViews(VulkanTextureState* state) noexcept {
        state->clearCachedImageViews();
    }

    static void cloneSet(VulkanDriver& driver, Handle<HwDescriptorSet> dsh) {
        auto set = fvkmemory::resource_ptr<VulkanDescriptorSet>::cast(
                &driver.mResourceManager, dsh);
        driver.mDescriptorSetCache.cloneSet(set, {});
    }
};

namespace {

struct RecordedDescriptorWrite {
    uint32_t binding = 0;
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_MAX_ENUM;
    bool hasBufferInfo = false;
    bool hasImageInfo = false;
};

struct RecordedBatch {
    uint32_t writeCount = 0;
    uint32_t copyCount = 0;
    std::vector<RecordedDescriptorWrite> writes;
};

struct UpdateHookState {
    PFN_vkUpdateDescriptorSets original = nullptr;
    std::vector<RecordedBatch> batches;
};

UpdateHookState gUpdateHookState;

VKAPI_ATTR void VKAPI_CALL hookedUpdateDescriptorSets(VkDevice device,
        uint32_t descriptorWriteCount, const VkWriteDescriptorSet* pDescriptorWrites,
        uint32_t descriptorCopyCount, const VkCopyDescriptorSet* pDescriptorCopies) {
    RecordedBatch batch;
    batch.writeCount = descriptorWriteCount;
    batch.copyCount = descriptorCopyCount;
    batch.writes.reserve(descriptorWriteCount);
    for (uint32_t i = 0; i < descriptorWriteCount; ++i) {
        auto const& w = pDescriptorWrites[i];
        batch.writes.push_back({
            .binding = w.dstBinding,
            .type = w.descriptorType,
            .hasBufferInfo = (w.pBufferInfo != nullptr),
            .hasImageInfo = (w.pImageInfo != nullptr),
        });
    }
    gUpdateHookState.batches.push_back(std::move(batch));
    gUpdateHookState.original(device, descriptorWriteCount, pDescriptorWrites,
            descriptorCopyCount, pDescriptorCopies);
}

struct ScopedUpdateDescriptorSetsHook {
    ScopedUpdateDescriptorSetsHook() {
        gUpdateHookState.batches.clear();
        gUpdateHookState.original = bluevk::vkUpdateDescriptorSets;
        bluevk::vkUpdateDescriptorSets = hookedUpdateDescriptorSets;
    }
    ~ScopedUpdateDescriptorSetsHook() {
        bluevk::vkUpdateDescriptorSets = gUpdateHookState.original;
        gUpdateHookState.original = nullptr;
        gUpdateHookState.batches.clear();
    }
    void reset() { gUpdateHookState.batches.clear(); }
    std::vector<RecordedBatch> const& batches() const { return gUpdateHookState.batches; }
};

struct CreateImageViewHookState {
    PFN_vkCreateImageView original = nullptr;
    uint32_t callCount = 0;
};

CreateImageViewHookState gCreateImageViewHookState;

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateImageView(VkDevice device,
        const VkImageViewCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
        VkImageView* pView) {
    gCreateImageViewHookState.callCount++;
    return gCreateImageViewHookState.original(device, pCreateInfo, pAllocator, pView);
}

struct ScopedCreateImageViewHook {
    ScopedCreateImageViewHook() {
        gCreateImageViewHookState.callCount = 0;
        gCreateImageViewHookState.original = bluevk::vkCreateImageView;
        bluevk::vkCreateImageView = hookedCreateImageView;
    }
    ~ScopedCreateImageViewHook() {
        bluevk::vkCreateImageView = gCreateImageViewHookState.original;
        gCreateImageViewHookState.original = nullptr;
        gCreateImageViewHookState.callCount = 0;
    }
    uint32_t count() const { return gCreateImageViewHookState.callCount; }
    void reset() { gCreateImageViewHookState.callCount = 0; }
};

constexpr uint32_t DS_TEST_RT_SIZE = 16;

void uploadSolidRgba(DriverApi& api, Handle<HwTexture> tex, uint32_t size, uint32_t mip,
        std::array<uint8_t, 4> rgba) {
    auto* data = new uint8_t[size * size * 4];
    for (uint32_t i = 0; i < size * size; ++i) {
        data[i * 4 + 0] = rgba[0];
        data[i * 4 + 1] = rgba[1];
        data[i * 4 + 2] = rgba[2];
        data[i * 4 + 3] = rgba[3];
    }
    PixelBufferDescriptor pbd(data, size * size * 4, PixelDataFormat::RGBA, PixelDataType::UBYTE,
            [](void* buf, size_t, void*) { delete[] static_cast<uint8_t*>(buf); });
    api.update3DImage(tex, mip, 0, 0, 0, size, size, 1, std::move(pbd));
}

void uploadVec4(DriverApi& api, Handle<HwBufferObject> ubo, std::array<float, 4> val) {
    auto* data = new float[4];
    std::memcpy(data, val.data(), sizeof(float) * 4);
    api.updateBufferObject(ubo, BufferDescriptor(data, sizeof(float) * 4,
            [](void* buf, size_t, void*) { delete[] static_cast<float*>(buf); }), 0);
}

std::array<uint8_t, 4> readCenterPixel(DriverApi& api, Handle<HwRenderTarget> rt,
        std::function<void()> const& flushFn, uint32_t size = DS_TEST_RT_SIZE) {
    std::vector<uint8_t> pixels(size * size * 4, 0);
    bool done = false;
    PixelBufferDescriptor pbd(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
            PixelDataType::UBYTE,
            [](void*, size_t, void* user) {
                *static_cast<bool*>(user) = true;
            },
            &done);
    api.readPixels(rt, 0, 0, size, size, std::move(pbd));
    api.finish();
    flushFn();
    EXPECT_TRUE(done);
    size_t const idx = ((size / 2) * size + (size / 2)) * 4;
    return { pixels[idx + 0], pixels[idx + 1], pixels[idx + 2], pixels[idx + 3] };
}

std::string const kFullscreenVs = R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.0, 1.0);
})";

} // namespace

TEST_F(BackendTest, DescriptorSetBatchesMultipleWrites) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan vkUpdateDescriptorSets batching");

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    static const char* const fs = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Ubo0 { vec4 color; } u0;
layout(set = 0, binding = 1, std140) uniform Ubo1 { vec4 color; } u1;
layout(set = 0, binding = 2) uniform sampler2D tex0;
layout(set = 0, binding = 3) uniform sampler2D tex1;
void main() {
    fragColor = u0.color + u1.color + texelFetch(tex0, ivec2(0, 0), 0)
            + texelFetch(tex1, ivec2(0, 0), 0);
})";

    filamat::DescriptorSets descriptors;
    descriptors[0] = filamat::DescriptorSetInfo(4);
    descriptors[0][0] = { "Ubo0",
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0,
            DescriptorFlags::NONE }, {} };
    descriptors[0][1] = { "Ubo1",
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 1,
            DescriptorFlags::DYNAMIC_OFFSET }, {} };
    descriptors[0][2] = { "tex0",
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 2 }, {} };
    descriptors[0][3] = { "tex1",
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 3 }, {} };

    ShaderGenerator shaderGen(kFullscreenVs.c_str(), fs, sBackend, sIsMobilePlatform,
            std::move(descriptors));
    ProgramHandle program = addCleanup(api.createProgram(shaderGen.getProgram(api)));

    DescriptorSetLayout layout;
    layout.descriptors = {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0, DescriptorFlags::NONE },
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 1,
            DescriptorFlags::DYNAMIC_OFFSET },
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 2, DescriptorFlags::NONE },
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 3, DescriptorFlags::NONE },
    };
    auto dsl = addCleanup(api.createDescriptorSetLayout(std::move(layout)));
    auto ds = addCleanup(api.createDescriptorSet(dsl));

    auto ubo0 = addCleanup(
            api.createBufferObject(256, BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    auto ubo1 = addCleanup(
            api.createBufferObject(256, BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    auto tex0 = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            4, 4, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));
    auto tex1 = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            4, 4, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));

    uploadVec4(api, ubo0, { 0.25f, 0.0f, 0.0f, 0.25f });
    uploadVec4(api, ubo1, { 0.0f, 0.25f, 0.0f, 0.25f });
    uploadSolidRgba(api, tex0, 4, 0, { 0, 0, 128, 64 });
    uploadSolidRgba(api, tex1, 4, 0, { 128, 64, 0, 64 });

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            DS_TEST_RT_SIZE, DS_TEST_RT_SIZE, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR, DS_TEST_RT_SIZE,
            DS_TEST_RT_SIZE, 1, 1, {{ rtTex }}, {}, {}));
    TrianglePrimitive triangle(api);
    executeCommands();

    ScopedUpdateDescriptorSetsHook hook;
    api.updateDescriptorSetBuffer(ds, 0, ubo0, 0, 16);
    api.updateDescriptorSetBuffer(ds, 1, ubo1, 0, 16);
    api.updateDescriptorSetTexture(ds, 2, tex0, {});
    api.updateDescriptorSetTexture(ds, 3, tex1, {});
    executeCommands();

    // All 4 updates must remain queued until commit/flush.
    EXPECT_EQ(hook.batches().size(), 0u);

    RenderPassParams params = getClearColorDepthRenderPass();
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::COLOR0;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.viewport = { 0, 0, DS_TEST_RT_SIZE, DS_TEST_RT_SIZE };

    PipelineState ps = {};
    ps.program = program;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();
    ps.pipelineLayout.setLayout[0] = { dsl };
    ps.rasterState.colorWrite = true;
    ps.rasterState.depthWrite = false;
    ps.rasterState.culling = CullingMode::NONE;

    DescriptorSetOffsetArray offsets({ 0 }, api);

    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, params);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, std::move(offsets));
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.commit(swapChain);
    }
    executeCommands();

    ASSERT_EQ(hook.batches().size(), 1u);
    auto const& batch = hook.batches()[0];
    ASSERT_EQ(batch.writeCount, 4u);
    EXPECT_EQ(batch.copyCount, 0u);
    EXPECT_EQ(batch.writes[0].binding, 0u);
    EXPECT_EQ(batch.writes[0].type, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
    EXPECT_TRUE(batch.writes[0].hasBufferInfo);
    EXPECT_FALSE(batch.writes[0].hasImageInfo);
    EXPECT_EQ(batch.writes[1].binding, 1u);
    EXPECT_EQ(batch.writes[1].type, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC);
    EXPECT_TRUE(batch.writes[1].hasBufferInfo);
    EXPECT_FALSE(batch.writes[1].hasImageInfo);
    EXPECT_EQ(batch.writes[2].binding, 2u);
    EXPECT_EQ(batch.writes[2].type, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    EXPECT_FALSE(batch.writes[2].hasBufferInfo);
    EXPECT_TRUE(batch.writes[2].hasImageInfo);
    EXPECT_EQ(batch.writes[3].binding, 3u);
    EXPECT_EQ(batch.writes[3].type, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    EXPECT_FALSE(batch.writes[3].hasBufferInfo);
    EXPECT_TRUE(batch.writes[3].hasImageInfo);

    auto const px = readCenterPixel(api, rt, [this] { flushAndWait(); });
    EXPECT_NEAR(px[0], 192, 3);
    EXPECT_NEAR(px[1], 128, 3);
    EXPECT_NEAR(px[2], 128, 3);
    EXPECT_NEAR(px[3], 255, 3);
    flushAndWait();
}

TEST_F(BackendTest, DescriptorSetDuplicateBindingLastWriteWins) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan batched duplicate-binding ordering");

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    static const char* const fs = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Ubo { vec4 color; } u0;
layout(set = 0, binding = 1) uniform sampler2D tex0;
void main() {
    fragColor = vec4(u0.color.rgb + texelFetch(tex0, ivec2(0, 0), 0).rgb, 1.0);
})";

    filamat::DescriptorSets descriptors;
    descriptors[0] = filamat::DescriptorSetInfo(2);
    descriptors[0][0] = { "Ubo",
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 }, {} };
    descriptors[0][1] = { "tex0",
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 1 }, {} };

    ShaderGenerator shaderGen(kFullscreenVs.c_str(), fs, sBackend, sIsMobilePlatform,
            std::move(descriptors));
    ProgramHandle program = addCleanup(api.createProgram(shaderGen.getProgram(api)));

    DescriptorSetLayout layout;
    layout.descriptors = {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0, DescriptorFlags::NONE },
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 1, DescriptorFlags::NONE },
    };
    auto dsl = addCleanup(api.createDescriptorSetLayout(std::move(layout)));
    auto ds = addCleanup(api.createDescriptorSet(dsl));

    auto uboFirst = addCleanup(
            api.createBufferObject(256, BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    auto uboSecond = addCleanup(
            api.createBufferObject(256, BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    auto texFirst = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, 4, 4, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));
    auto texSecond = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, 4, 4, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));

    uploadVec4(api, uboFirst, { 1.0f, 0.0f, 0.0f, 1.0f });
    uploadVec4(api, uboSecond, { 0.0f, 1.0f, 0.0f, 1.0f });
    uploadSolidRgba(api, texFirst, 4, 0, { 255, 0, 0, 255 });
    uploadSolidRgba(api, texSecond, 4, 0, { 0, 0, 255, 255 });

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            DS_TEST_RT_SIZE, DS_TEST_RT_SIZE, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR, DS_TEST_RT_SIZE,
            DS_TEST_RT_SIZE, 1, 1, {{ rtTex }}, {}, {}));
    TrianglePrimitive triangle(api);
    executeCommands();

    ScopedUpdateDescriptorSetsHook hook;
    api.updateDescriptorSetBuffer(ds, 0, uboFirst, 0, 16);
    api.updateDescriptorSetBuffer(ds, 0, uboSecond, 0, 16);
    api.updateDescriptorSetTexture(ds, 1, texFirst, {});
    api.updateDescriptorSetTexture(ds, 1, texSecond, {});
    executeCommands();
    EXPECT_EQ(hook.batches().size(), 0u);

    RenderPassParams params = getClearColorDepthRenderPass();
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::COLOR0;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.viewport = { 0, 0, DS_TEST_RT_SIZE, DS_TEST_RT_SIZE };

    PipelineState ps = {};
    ps.program = program;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();
    ps.pipelineLayout.setLayout[0] = { dsl };
    ps.rasterState.colorWrite = true;
    ps.rasterState.depthWrite = false;
    ps.rasterState.culling = CullingMode::NONE;

    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, params);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, {});
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.commit(swapChain);
    }
    executeCommands();

    ASSERT_EQ(hook.batches().size(), 1u);
    EXPECT_EQ(hook.batches()[0].writeCount, 4u);

    auto const px = readCenterPixel(api, rt, [this] { flushAndWait(); });
    EXPECT_NEAR(px[0], 0, 2);
    EXPECT_NEAR(px[1], 255, 2);
    EXPECT_NEAR(px[2], 255, 2);
    EXPECT_NEAR(px[3], 255, 2);
    flushAndWait();
}

TEST_F(BackendTest, DescriptorSetCloneFlushesPendingWrites) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan cloneSet() flushes pending descriptor writes");

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    static const char* const fs = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Ubo { vec4 color; } u0;
layout(set = 0, binding = 1) uniform sampler2D tex0;
void main() {
    fragColor = vec4(u0.color.rgb + texelFetch(tex0, ivec2(0, 0), 0).rgb, 1.0);
})";

    filamat::DescriptorSets descriptors;
    descriptors[0] = filamat::DescriptorSetInfo(2);
    descriptors[0][0] = { "Ubo",
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0 }, {} };
    descriptors[0][1] = { "tex0",
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 1 }, {} };

    ShaderGenerator shaderGen(kFullscreenVs.c_str(), fs, sBackend, sIsMobilePlatform,
            std::move(descriptors));
    ProgramHandle program = addCleanup(api.createProgram(shaderGen.getProgram(api)));

    DescriptorSetLayout layout;
    layout.descriptors = {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0, DescriptorFlags::NONE },
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 1, DescriptorFlags::NONE },
    };
    auto dsl = addCleanup(api.createDescriptorSetLayout(std::move(layout)));
    auto ds = addCleanup(api.createDescriptorSet(dsl));

    auto ubo = addCleanup(
            api.createBufferObject(256, BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    auto tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, 4, 4, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));
    uploadVec4(api, ubo, { 0.0f, 1.0f, 0.0f, 1.0f });
    uploadSolidRgba(api, tex, 4, 0, { 0, 0, 255, 255 });

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            DS_TEST_RT_SIZE, DS_TEST_RT_SIZE, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR, DS_TEST_RT_SIZE,
            DS_TEST_RT_SIZE, 1, 1, {{ rtTex }}, {}, {}));
    TrianglePrimitive triangle(api);
    executeCommands();

    ScopedUpdateDescriptorSetsHook hook;
    api.updateDescriptorSetBuffer(ds, 0, ubo, 0, 16);
    api.updateDescriptorSetTexture(ds, 1, tex, {});
    executeCommands();
    EXPECT_EQ(hook.batches().size(), 0u);

    // cloneSet() must flush the queued writes BEFORE issuing vkUpdateDescriptorSets copies and
    // retiring/recycling the original VkDescriptorSet.
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    DescriptorSetTestPeer::cloneSet(vkDriver, ds);

    ASSERT_EQ(hook.batches().size(), 2u);
    EXPECT_EQ(hook.batches()[0].writeCount, 2u);
    EXPECT_EQ(hook.batches()[0].copyCount, 0u);
    EXPECT_EQ(hook.batches()[1].writeCount, 0u);
    EXPECT_EQ(hook.batches()[1].copyCount, 2u);

    RenderPassParams params = getClearColorDepthRenderPass();
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::COLOR0;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.viewport = { 0, 0, DS_TEST_RT_SIZE, DS_TEST_RT_SIZE };

    PipelineState ps = {};
    ps.program = program;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();
    ps.pipelineLayout.setLayout[0] = { dsl };
    ps.rasterState.colorWrite = true;
    ps.rasterState.depthWrite = false;
    ps.rasterState.culling = CullingMode::NONE;

    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, params);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, {});
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.commit(swapChain);
    }
    executeCommands();

    auto const px = readCenterPixel(api, rt, [this] { flushAndWait(); });
    EXPECT_NEAR(px[0], 0, 2);
    EXPECT_NEAR(px[1], 255, 2);
    EXPECT_NEAR(px[2], 255, 2);
    EXPECT_NEAR(px[3], 255, 2);
    flushAndWait();
}

TEST_F(BackendTest, DescriptorSetUpdateAndDestroyWithoutDraw) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan descriptor batch flush on gc/skipFrame");

    auto& api = getDriverApi();
    DescriptorSetLayout layout;
    layout.descriptors = {
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 0, DescriptorFlags::NONE },
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 1, DescriptorFlags::NONE },
    };
    auto dsl = addCleanup(api.createDescriptorSetLayout(std::move(layout)));
    auto ubo = addCleanup(
            api.createBufferObject(256, BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    auto tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            4, 4, 1, TextureUsage::SAMPLEABLE));
    executeCommands();

    ScopedUpdateDescriptorSetsHook hook;

    // Case 1: update + destroy without draw, then endFrame() -> collectGarbage() -> gc().
    {
        auto ds = api.createDescriptorSet(dsl);
        api.updateDescriptorSetBuffer(ds, 0, ubo, 0, 16);
        api.updateDescriptorSetTexture(ds, 1, tex, {});
        api.destroyDescriptorSet(ds);
        executeCommands();
        EXPECT_EQ(hook.batches().size(), 0u);

        api.endFrame(0);
        executeCommands();
        ASSERT_EQ(hook.batches().size(), 1u);
        EXPECT_EQ(hook.batches()[0].writeCount, 2u);
    }

    // Case 2: update + destroy without draw, then skipFrame() -> gc().
    hook.reset();
    {
        auto ds = api.createDescriptorSet(dsl);
        api.updateDescriptorSetBuffer(ds, 0, ubo, 0, 16);
        api.updateDescriptorSetTexture(ds, 1, tex, {});
        api.destroyDescriptorSet(ds);
        executeCommands();
        EXPECT_EQ(hook.batches().size(), 0u);

        api.skipFrame(SkipFrameFlags::KEEP_CACHES);
        executeCommands();
        ASSERT_EQ(hook.batches().size(), 1u);
        EXPECT_EQ(hook.batches()[0].writeCount, 2u);
    }

    flushAndWait();
}

TEST_F(BackendTest, DescriptorSetPrimaryViewCacheAndInvalidation) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan primary VkImageView cache and invalidation");

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto baseTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 2, TextureFormat::RGBA8, 1,
            4, 4, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));
    uploadSolidRgba(api, baseTex, 4, 0, { 255, 0, 0, 255 });
    uploadSolidRgba(api, baseTex, 2, 1, { 0, 255, 0, 255 });

    auto mipView = addCleanup(api.createTextureView(baseTex, 1, 1));
    auto swizzleView = addCleanup(api.createTextureViewSwizzle(baseTex,
            TextureSwizzle::CHANNEL_1, TextureSwizzle::CHANNEL_0,
            TextureSwizzle::CHANNEL_2, TextureSwizzle::CHANNEL_3));

    auto arrayTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::RGBA8, 1, 4, 4, 2, TextureUsage::COLOR_ATTACHMENT));
    executeCommands();

    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    VulkanTexture* base = DescriptorSetTestPeer::getTexture(vkDriver, baseTex);
    VulkanTexture* mip = DescriptorSetTestPeer::getTexture(vkDriver, mipView);
    VulkanTexture* swiz = DescriptorSetTestPeer::getTexture(vkDriver, swizzleView);
    VulkanTexture* arr = DescriptorSetTestPeer::getTexture(vkDriver, arrayTex);
    VulkanTextureState* sharedState = DescriptorSetTestPeer::getState(base);
    ASSERT_EQ(sharedState, DescriptorSetTestPeer::getState(mip));
    ASSERT_EQ(sharedState, DescriptorSetTestPeer::getState(swiz));

    ScopedCreateImageViewHook viewHook;

    // Primary view cache hits on base, mip-range, and swizzle views sharing VulkanTextureState.
    VkImageView const baseV1 = DescriptorSetTestPeer::getPrimaryImageView(base);
    EXPECT_EQ(viewHook.count(), 1u);
    EXPECT_EQ(DescriptorSetTestPeer::getLastImageViewHandle(sharedState), baseV1);

    VkImageView const mipV1 = DescriptorSetTestPeer::getPrimaryImageView(mip);
    EXPECT_EQ(viewHook.count(), 2u);
    EXPECT_NE(mipV1, baseV1);
    EXPECT_EQ(DescriptorSetTestPeer::getLastImageViewHandle(sharedState), mipV1);

    // Calling getPrimaryImageView() on `base` again must hit VulkanTexture's cached primary view
    // and bypass VulkanTextureState::getImageView(), leaving mLastImageView pointing at `mipV1`.
    VkImageView const baseV2 = DescriptorSetTestPeer::getPrimaryImageView(base);
    EXPECT_EQ(baseV1, baseV2);
    EXPECT_EQ(viewHook.count(), 2u);
    EXPECT_EQ(DescriptorSetTestPeer::getLastImageViewHandle(sharedState), mipV1);

    VkImageView const mipV2 = DescriptorSetTestPeer::getPrimaryImageView(mip);
    EXPECT_EQ(mipV1, mipV2);
    EXPECT_EQ(viewHook.count(), 2u);

    VkImageView const swizV1 = DescriptorSetTestPeer::getPrimaryImageView(swiz);
    EXPECT_EQ(viewHook.count(), 3u);
    EXPECT_EQ(DescriptorSetTestPeer::getLastImageViewHandle(sharedState), swizV1);
    VkImageView const swizV2 = DescriptorSetTestPeer::getPrimaryImageView(swiz);
    EXPECT_EQ(swizV1, swizV2);
    EXPECT_EQ(viewHook.count(), 3u);
    EXPECT_NE(swizV1, baseV1);
    EXPECT_NE(swizV1, mipV1);

    // VulkanTextureState single-entry cache distinguishes 2D vs 2D_ARRAY views with identical
    // layerCount = 1 (so viewType is the only differing field in ImageViewKey).
    VkImageSubresourceRange arrRange = DescriptorSetTestPeer::getPrimaryViewRange(arr);
    arrRange.layerCount = 1;
    VulkanTextureState* arrState = DescriptorSetTestPeer::getState(arr);
    VkImageView const arr2d1 = DescriptorSetTestPeer::getAttachmentView(
            arr, arrRange, VK_IMAGE_VIEW_TYPE_2D);
    EXPECT_EQ(viewHook.count(), 4u);
    EXPECT_EQ(DescriptorSetTestPeer::getLastImageViewHandle(arrState), arr2d1);
    VkImageView const arr2d2 = DescriptorSetTestPeer::getAttachmentView(
            arr, arrRange, VK_IMAGE_VIEW_TYPE_2D);
    EXPECT_EQ(arr2d1, arr2d2);
    EXPECT_EQ(viewHook.count(), 4u);
    VkImageView const arrArray = DescriptorSetTestPeer::getAttachmentView(
            arr, arrRange, VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    EXPECT_EQ(viewHook.count(), 5u);
    EXPECT_NE(arrArray, arr2d1);
    EXPECT_EQ(DescriptorSetTestPeer::getLastImageViewHandle(arrState), arrArray);

    // Invalidate shared VulkanTextureState directly (avoids pre-existing mYcbcrConversionCache
    // leak at driver shutdown under LeakSanitizer).
    uint32_t const genBefore = DescriptorSetTestPeer::getGeneration(sharedState);
    EXPECT_TRUE(DescriptorSetTestPeer::hasLastImageView(sharedState));
    DescriptorSetTestPeer::clearCachedImageViews(sharedState);
    EXPECT_EQ(DescriptorSetTestPeer::getGeneration(sharedState), genBefore + 1u);
    EXPECT_FALSE(DescriptorSetTestPeer::hasLastImageView(sharedState));

    // All three sibling views must detect the bumped generation and recreate their views.
    viewHook.reset();
    EXPECT_NE(DescriptorSetTestPeer::getPrimaryImageView(base), VK_NULL_HANDLE);
    EXPECT_EQ(viewHook.count(), 1u);
    EXPECT_NE(DescriptorSetTestPeer::getPrimaryImageView(mip), VK_NULL_HANDLE);
    EXPECT_EQ(viewHook.count(), 2u);
    EXPECT_NE(DescriptorSetTestPeer::getPrimaryImageView(swiz), VK_NULL_HANDLE);
    EXPECT_EQ(viewHook.count(), 3u);

    // Sample mip-range view (mip 1 is green) and swizzled view (R/G swapped red -> green) to
    // verify rendered pixels come from the distinct recreated views.
    static const char* const fs = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D texMip;
layout(set = 0, binding = 1) uniform sampler2D texSwiz;
void main() {
    fragColor = vec4(
            texelFetch(texMip, ivec2(0, 0), 0).rg,
            texelFetch(texSwiz, ivec2(0, 0), 0).g,
            1.0);
})";

    filamat::DescriptorSets descriptors;
    descriptors[0] = filamat::DescriptorSetInfo(2);
    descriptors[0][0] = { "texMip",
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 0 }, {} };
    descriptors[0][1] = { "texSwiz",
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 1 }, {} };
    ShaderGenerator shaderGen(kFullscreenVs.c_str(), fs, sBackend, sIsMobilePlatform,
            std::move(descriptors));
    ProgramHandle program = addCleanup(api.createProgram(shaderGen.getProgram(api)));

    DescriptorSetLayout layout;
    layout.descriptors = {
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 0, DescriptorFlags::NONE },
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 1, DescriptorFlags::NONE },
    };
    auto dsl = addCleanup(api.createDescriptorSetLayout(std::move(layout)));
    auto ds = addCleanup(api.createDescriptorSet(dsl));
    api.updateDescriptorSetTexture(ds, 0, mipView, {});
    api.updateDescriptorSetTexture(ds, 1, swizzleView, {});

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            DS_TEST_RT_SIZE, DS_TEST_RT_SIZE, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR, DS_TEST_RT_SIZE,
            DS_TEST_RT_SIZE, 1, 1, {{ rtTex }}, {}, {}));
    TrianglePrimitive triangle(api);

    RenderPassParams params = getClearColorDepthRenderPass();
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::COLOR0;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.viewport = { 0, 0, DS_TEST_RT_SIZE, DS_TEST_RT_SIZE };

    PipelineState ps = {};
    ps.program = program;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();
    ps.pipelineLayout.setLayout[0] = { dsl };
    ps.rasterState.colorWrite = true;
    ps.rasterState.depthWrite = false;
    ps.rasterState.culling = CullingMode::NONE;

    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, params);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, {});
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.commit(swapChain);
    }

    auto const px = readCenterPixel(api, rt, [this] { flushAndWait(); });
    EXPECT_NEAR(px[0], 0, 2);   // mip 1 red == 0
    EXPECT_NEAR(px[1], 255, 2); // mip 1 green == 255
    EXPECT_NEAR(px[2], 255, 2); // swizzled mip 0 green (from red) == 255
    EXPECT_NEAR(px[3], 255, 2);
    flushAndWait();
}

#endif // FILAMENT_DRIVER_SUPPORTS_VULKAN

} // namespace test

