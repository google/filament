/*
 * Copyright (C) 2027 The Android Open Source Project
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

#include "vulkan/memory/BackendPool.h"
#include "vulkan/memory/ResourceManager.h"
#include "vulkan/VulkanSemaphore.h"
#include "vulkan/VulkanSemaphoreManager.h"

#include <backend/BufferDescriptor.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PipelineState.h>
#include <backend/PixelBufferDescriptor.h>

#include <bluevk/BlueVK.h>

#include <math/vec2.h>
#include <math/vec4.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

namespace {

size_t gSemaphoreCount = 0;

VKAPI_ATTR VkResult VKAPI_CALL createSemaphore(VkDevice, VkSemaphoreCreateInfo const*,
        VkAllocationCallbacks const*, VkSemaphore* outSemaphore) {
    *outSemaphore = (VkSemaphore) uintptr_t(++gSemaphoreCount);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL destroySemaphore(VkDevice, VkSemaphore, VkAllocationCallbacks const*) {
    gSemaphoreCount--;
}

BufferDescriptor makeBufferDescriptor(void const* src, size_t numBytes) {
    void* copy = std::malloc(numBytes);
    std::memcpy(copy, src, numBytes);
    return BufferDescriptor(copy, numBytes, [](void* buffer, size_t, void*) { std::free(buffer); });
}

} // anonymous namespace

TEST(VulkanBackendPoolTest, SlotsAreDistinctAlignedAndStable) {
    constexpr size_t SIZES[] = { 1, 40, 64, 65, 152, fvkmemory::BackendPool::MAX_SIZE };
    struct Slot {
        HandleBase::HandleId id;
        void* address;
        size_t size;
        uint8_t value;
    };

    fvkmemory::BackendPool pool;
    std::vector<Slot> slots;
    for (size_t i = 0; i < 1000; ++i) {
        size_t const size = SIZES[i % std::size(SIZES)];
        HandleBase::HandleId const id = pool.allocate(size);
        Slot const slot = { id, pool.get(id), size, uint8_t(i) };
        EXPECT_EQ(uintptr_t(slot.address) % alignof(std::max_align_t), 0u);
        std::memset(slot.address, slot.value, size);
        slots.push_back(slot);
    }
    EXPECT_EQ(pool.getLiveCount(), slots.size());

    // Growing the pool neither moved nor overwrote the earlier slots.
    std::set<HandleBase::HandleId> ids;
    for (Slot const& slot: slots) {
        ids.insert(slot.id);
        EXPECT_EQ(pool.get(slot.id), slot.address);
        auto const* const bytes = static_cast<uint8_t const*>(slot.address);
        EXPECT_TRUE(std::all_of(bytes, bytes + slot.size,
                [value = slot.value](uint8_t byte) { return byte == value; }));
    }
    EXPECT_EQ(ids.size(), slots.size());

    for (Slot const& slot: slots) {
        pool.free(slot.id);
    }
    EXPECT_EQ(pool.getLiveCount(), 0u);

    // The freed slots are used again before the pool grows.
    for (Slot const& slot: slots) {
        HandleBase::HandleId const id = pool.allocate(slot.size);
        EXPECT_EQ(ids.count(id), 1u);
        pool.free(id);
    }
}

TEST(VulkanBackendPoolTest, ResourcesAreRecycledOutOfOrder) {
    PFN_vkCreateSemaphore const savedCreate = bluevk::vkCreateSemaphore;
    PFN_vkDestroySemaphore const savedDestroy = bluevk::vkDestroySemaphore;
    bluevk::vkCreateSemaphore = createSemaphore;
    bluevk::vkDestroySemaphore = destroySemaphore;
    gSemaphoreCount = 0;
    {
        fvkmemory::ResourceManager resourceManager{ 1024 * 1024, false, false };
        VulkanSemaphoreManager semaphoreManager{ VkDevice{}, &resourceManager };
        std::deque<VulkanSemaphoreManager::Semaphore> semaphores;
        std::set<VulkanSemaphore*> addresses;
        for (size_t i = 0; i < 10000; ++i) {
            semaphores.push_back(semaphoreManager.acquire());
            addresses.insert(semaphores.back().get());
            if (semaphores.size() > 100) {
                semaphores.pop_front();
                semaphores.erase(semaphores.begin() + ptrdiff_t(i % semaphores.size()));
            }
            if (i % 10 == 0) {
                resourceManager.gc();
            }
        }
        // At most ~100 were alive at once, so the storage must have been reused.
        EXPECT_LE(addresses.size(), 256u);

        std::set<VkSemaphore> handles;
        for (auto const& semaphore: semaphores) {
            handles.insert(semaphore->getVkSemaphore());
        }
        EXPECT_EQ(handles.size(), semaphores.size());

        semaphores.clear();
        resourceManager.terminate();
        semaphoreManager.terminate();
    }
    // Every VkSemaphore went back to its owner.
    EXPECT_EQ(gSemaphoreCount, 0u);
    bluevk::vkCreateSemaphore = savedCreate;
    bluevk::vkDestroySemaphore = savedDestroy;
}

class VulkanBackendResourcesTest : public BackendTest {
protected:
    static constexpr uint32_t SIZE = 16;
};

// Reads its two attributes from two buffer objects, while many other buffers and textures, most of
// which outlive the handle that they were created with, come and go.
TEST_F(VulkanBackendResourcesTest, TransientResourcesWithMultipleVertexBuffers) {
    SKIP_IF_NOT(Backend::VULKAN, "Exercises the resources of the Vulkan backend");

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(SIZE, SIZE, 0));
    api.makeCurrent(swapChain, swapChain);

    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = R"(#version 450 core
layout(location = 0) in vec2 mesh_position;
layout(location = 1) in vec4 mesh_color;
layout(location = 0) out vec4 vertex_color;
void main() {
    gl_Position = vec4(mesh_position, 0.0, 1.0);
    vertex_color = mesh_color;
}
)",
            .fragmentShader = R"(#version 450 core
layout(location = 0) in vec4 vertex_color;
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vertex_color;
}
)",
            .uniforms = {},
    });

    static constexpr float2 POSITIONS[3] = { { -1, -1 }, { 3, -1 }, { -1, 3 } };
    static constexpr uint32_t INDICES[3] = { 0, 1, 2 };
    AttributeArray attributes = {};
    attributes[0] = { .offset = 0, .stride = sizeof(float2), .buffer = 0,
        .type = ElementType::FLOAT2 };
    attributes[1] = { .offset = 0, .stride = sizeof(float4), .buffer = 1,
        .type = ElementType::FLOAT4 };
    auto vbi = addCleanup(api.createVertexBufferInfo(2, 2, attributes));
    auto vb = addCleanup(api.createVertexBuffer(3, vbi));
    auto positions = addCleanup(api.createBufferObject(sizeof(POSITIONS),
            BufferObjectBinding::VERTEX, BufferUsage::STATIC));
    api.updateBufferObject(positions, makeBufferDescriptor(POSITIONS, sizeof(POSITIONS)), 0);
    api.setVertexBufferObject(vb, 0, positions);
    auto ib = addCleanup(api.createIndexBuffer(ElementType::UINT, 3, BufferUsage::STATIC));
    api.updateIndexBuffer(ib, makeBufferDescriptor(INDICES, sizeof(INDICES)), 0);
    auto rp = addCleanup(api.createRenderPrimitive(vb, ib, PrimitiveType::TRIANGLES));

    auto target = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            SIZE, SIZE, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, SIZE, SIZE, 1, 1,
            {{ target }}, {}, {}));

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = vbi;

    RenderPassParams params = {};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::COLOR0;
    params.viewport = { 0, 0, SIZE, SIZE };

    std::vector<uint8_t> const texels(size_t(8) * 8 * 6 * 4, 0x7f);
    for (uint32_t frame = 0; frame < 20; ++frame) {
        float4 const color = { float(frame & 1), float((frame >> 1) & 1), 1, 1 };
        float4 const colors[3] = { color, color, color };
        uint32_t pixel = 0;

        api.beginFrame(0, 0, frame);

        for (uint32_t i = 0; i < 20; ++i) {
            auto ubo = api.createBufferObject(256, BufferObjectBinding::UNIFORM,
                    BufferUsage::STATIC);
            api.updateBufferObject(ubo, makeBufferDescriptor(texels.data(), 256), 0);
            api.destroyBufferObject(ubo);

            // Upload the levels one by one, either with or without a format conversion, i.e. with a
            // staging image or with a staging buffer.
            auto texture = api.createTexture(SamplerType::SAMPLER_CUBEMAP, 2,
                    i % 2 ? TextureFormat::RGBA8 : TextureFormat::RGBA16F, 1, 8, 8, 1,
                    TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE);
            for (uint32_t level = 0; level < 2; ++level) {
                uint32_t const size = 8 >> level;
                size_t const byteCount = size_t(size) * size * 6 * 4;
                void* const copy = std::malloc(byteCount);
                std::memcpy(copy, texels.data(), byteCount);
                api.update3DImage(texture, level, 0, 0, 0, size, size, 6,
                        PixelBufferDescriptor(copy, byteCount, PixelDataFormat::RGBA,
                                PixelDataType::UBYTE,
                                [](void* buffer, size_t, void*) { std::free(buffer); }));
            }
            api.destroyTexture(texture);
        }

        auto colorBuffer = api.createBufferObject(sizeof(colors), BufferObjectBinding::VERTEX,
                BufferUsage::STATIC);
        api.updateBufferObject(colorBuffer, makeBufferDescriptor(colors, sizeof(colors)), 0);
        api.setVertexBufferObject(vb, 1, colorBuffer);

        api.beginRenderPass(rt, params);
        api.bindPipeline(ps);
        api.bindRenderPrimitive(rp);
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.destroyBufferObject(colorBuffer);

        api.readPixels(rt, SIZE / 2, SIZE / 2, 1, 1,
                PixelBufferDescriptor(&pixel, sizeof(pixel), PixelDataFormat::RGBA,
                        PixelDataType::UBYTE));
        api.commit(swapChain);
        api.endFrame(frame);
        flushAndWait();

        uint32_t const expected = 0xffff0000u | (frame & 1 ? 0xffu : 0u) |
                (frame & 2 ? 0xff00u : 0u);
        EXPECT_EQ(pixel, expected) << "frame " << frame;
    }
}

} // namespace test
