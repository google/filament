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

#include "vulkan/utils/Image.h"

#include <backend/BufferDescriptor.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PipelineState.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Program.h>

#include <bluevk/BlueVK.h>

#include <math/vec2.h>
#include <math/vec4.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

namespace {

struct RecordedBarrierCall {
    uint32_t eventIndex = 0;
    VkPipelineStageFlags srcStageMask = 0;
    VkPipelineStageFlags dstStageMask = 0;
    std::vector<VkImageMemoryBarrier> imageBarriers;
};

struct RecordedBlitCall {
    uint32_t eventIndex = 0;
    VkImage srcImage = VK_NULL_HANDLE;
    VkImage dstImage = VK_NULL_HANDLE;
    VkImageLayout srcImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout dstImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkFilter filter = VK_FILTER_NEAREST;
    std::vector<VkImageBlit> regions;
};

struct RecordedResolveCall {
    uint32_t eventIndex = 0;
    VkImage srcImage = VK_NULL_HANDLE;
    VkImage dstImage = VK_NULL_HANDLE;
};

struct RecordedBeginRenderPassCall {
    uint32_t eventIndex = 0;
};

struct RecordedCopyCall {
    uint32_t eventIndex = 0;
    VkImage dstImage = VK_NULL_HANDLE;
    VkImageLayout dstImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    std::vector<VkBufferImageCopy> regions;
};

struct VulkanCommandRecorder {
    uint32_t nextEventIndex = 0;
    std::vector<RecordedBarrierCall> barriers;
    std::vector<RecordedBlitCall> blits;
    std::vector<RecordedResolveCall> resolves;
    std::vector<RecordedBeginRenderPassCall> beginRenderPasses;
    std::vector<RecordedCopyCall> copies;
    bool forwardToDriver = true;

    PFN_vkCmdPipelineBarrier origBarrier = nullptr;
    PFN_vkCmdBlitImage origBlit = nullptr;
    PFN_vkCmdResolveImage origResolve = nullptr;
    PFN_vkCmdBeginRenderPass origBeginRenderPass = nullptr;
    PFN_vkCmdCopyBufferToImage origCopy = nullptr;

    static VulkanCommandRecorder* sActive;

    static VKAPI_ATTR void VKAPI_CALL hookedBarrier(VkCommandBuffer commandBuffer,
            VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
            VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount,
            VkMemoryBarrier const* pMemoryBarriers, uint32_t bufferMemoryBarrierCount,
            VkBufferMemoryBarrier const* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount,
            VkImageMemoryBarrier const* pImageMemoryBarriers) {
        auto* self = sActive;
        RecordedBarrierCall rec;
        rec.eventIndex = self->nextEventIndex++;
        rec.srcStageMask = srcStageMask;
        rec.dstStageMask = dstStageMask;
        if (imageMemoryBarrierCount > 0 && pImageMemoryBarriers != nullptr) {
            rec.imageBarriers.assign(pImageMemoryBarriers,
                    pImageMemoryBarriers + imageMemoryBarrierCount);
        }
        self->barriers.push_back(std::move(rec));
        if (self->forwardToDriver && self->origBarrier) {
            self->origBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
                    memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount,
                    pBufferMemoryBarriers, imageMemoryBarrierCount, pImageMemoryBarriers);
        }
    }

    static VKAPI_ATTR void VKAPI_CALL hookedBlit(VkCommandBuffer commandBuffer,
            VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage,
            VkImageLayout dstImageLayout, uint32_t regionCount, VkImageBlit const* pRegions,
            VkFilter filter) {
        auto* self = sActive;
        RecordedBlitCall rec;
        rec.eventIndex = self->nextEventIndex++;
        rec.srcImage = srcImage;
        rec.dstImage = dstImage;
        rec.srcImageLayout = srcImageLayout;
        rec.dstImageLayout = dstImageLayout;
        rec.filter = filter;
        if (regionCount > 0 && pRegions != nullptr) {
            rec.regions.assign(pRegions, pRegions + regionCount);
        }
        self->blits.push_back(std::move(rec));
        if (self->forwardToDriver && self->origBlit) {
            self->origBlit(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout,
                    regionCount, pRegions, filter);
        }
    }

    static VKAPI_ATTR void VKAPI_CALL hookedResolve(VkCommandBuffer commandBuffer,
            VkImage srcImage, VkImageLayout srcImageLayout, VkImage dstImage,
            VkImageLayout dstImageLayout, uint32_t regionCount, VkImageResolve const* pRegions) {
        auto* self = sActive;
        self->resolves.push_back({
            .eventIndex = self->nextEventIndex++,
            .srcImage = srcImage,
            .dstImage = dstImage,
        });
        if (self->forwardToDriver && self->origResolve) {
            self->origResolve(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout,
                    regionCount, pRegions);
        }
    }

    static VKAPI_ATTR void VKAPI_CALL hookedBeginRenderPass(VkCommandBuffer commandBuffer,
            VkRenderPassBeginInfo const* pRenderPassBegin, VkSubpassContents contents) {
        auto* self = sActive;
        self->beginRenderPasses.push_back({ .eventIndex = self->nextEventIndex++ });
        if (self->forwardToDriver && self->origBeginRenderPass) {
            self->origBeginRenderPass(commandBuffer, pRenderPassBegin, contents);
        }
    }

    static VKAPI_ATTR void VKAPI_CALL hookedCopy(VkCommandBuffer commandBuffer,
            VkBuffer srcBuffer, VkImage dstImage, VkImageLayout dstImageLayout,
            uint32_t regionCount, VkBufferImageCopy const* pRegions) {
        auto* self = sActive;
        RecordedCopyCall rec;
        rec.eventIndex = self->nextEventIndex++;
        rec.dstImage = dstImage;
        rec.dstImageLayout = dstImageLayout;
        if (regionCount > 0 && pRegions != nullptr) {
            rec.regions.assign(pRegions, pRegions + regionCount);
        }
        self->copies.push_back(std::move(rec));
        if (self->forwardToDriver && self->origCopy) {
            self->origCopy(commandBuffer, srcBuffer, dstImage, dstImageLayout, regionCount,
                    pRegions);
        }
    }

    explicit VulkanCommandRecorder(bool forward = true) : forwardToDriver(forward) {
        origBarrier = bluevk::vkCmdPipelineBarrier;
        origBlit = bluevk::vkCmdBlitImage;
        origResolve = bluevk::vkCmdResolveImage;
        origBeginRenderPass = bluevk::vkCmdBeginRenderPass;
        origCopy = bluevk::vkCmdCopyBufferToImage;
        sActive = this;
        bluevk::vkCmdPipelineBarrier = &hookedBarrier;
        bluevk::vkCmdBlitImage = &hookedBlit;
        bluevk::vkCmdResolveImage = &hookedResolve;
        bluevk::vkCmdBeginRenderPass = &hookedBeginRenderPass;
        bluevk::vkCmdCopyBufferToImage = &hookedCopy;
    }

    ~VulkanCommandRecorder() {
        bluevk::vkCmdPipelineBarrier = origBarrier;
        bluevk::vkCmdBlitImage = origBlit;
        bluevk::vkCmdResolveImage = origResolve;
        bluevk::vkCmdBeginRenderPass = origBeginRenderPass;
        bluevk::vkCmdCopyBufferToImage = origCopy;
        sActive = nullptr;
    }

    VulkanCommandRecorder(VulkanCommandRecorder const&) = delete;
    VulkanCommandRecorder& operator=(VulkanCommandRecorder const&) = delete;
};

VulkanCommandRecorder* VulkanCommandRecorder::sActive = nullptr;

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
    return BufferDescriptor(copy, numBytes, [](void* buf, size_t, void*) { std::free(buf); });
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
    api.updateBufferObject(vbo, makeBufferDescriptor(kVertices, sizeof(kVertices)), 0);

    auto ib = cleanup.add(api.createIndexBuffer(ElementType::UINT, 3, BufferUsage::STATIC));
    api.updateIndexBuffer(ib, makeBufferDescriptor(kIndices, sizeof(kIndices)), 0);

    auto rp = cleanup.add(api.createRenderPrimitive(vb, ib, PrimitiveType::TRIANGLES));
    return { vbo, vbi, vb, ib, rp };
}

struct ReadbackResult {
    std::vector<uint8_t> pixels;
    bool completed = false;
};

PixelBufferDescriptor makeSolidRgba8Buffer(uint32_t w, uint32_t h, uint32_t d,
        std::array<uint8_t, 4> color) {
    size_t const texelCount = size_t(w) * h * d;
    size_t const byteSize = texelCount * 4;
    auto* data = static_cast<uint8_t*>(std::malloc(byteSize));
    for (size_t i = 0; i < texelCount; ++i) {
        data[i * 4 + 0] = color[0];
        data[i * 4 + 1] = color[1];
        data[i * 4 + 2] = color[2];
        data[i * 4 + 3] = color[3];
    }
    return PixelBufferDescriptor(data, byteSize, PixelDataFormat::RGBA, PixelDataType::UBYTE,
            [](void* buf, size_t, void*) { std::free(buf); });
}

PixelBufferDescriptor makeSolidRgbaFloatBuffer(uint32_t w, uint32_t h,
        std::array<float, 4> color) {
    size_t const texelCount = size_t(w) * h;
    size_t const byteSize = texelCount * sizeof(float) * 4;
    auto* data = static_cast<float*>(std::malloc(byteSize));
    for (size_t i = 0; i < texelCount; ++i) {
        data[i * 4 + 0] = color[0];
        data[i * 4 + 1] = color[1];
        data[i * 4 + 2] = color[2];
        data[i * 4 + 3] = color[3];
    }
    return PixelBufferDescriptor(data, byteSize, PixelDataFormat::RGBA, PixelDataType::FLOAT,
            [](void* buf, size_t, void*) { std::free(buf); });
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
layout(location = 0) out vec2 vUv;
void main() {
    gl_Position = vec4(mesh_position.xy, 0.0, 1.0);
    vUv = mesh_position.xy * 0.5 + 0.5;
#if defined(TARGET_VULKAN_ENVIRONMENT)
    gl_Position.y = -gl_Position.y;
#endif
})";

} // namespace

TEST(VulkanImageBarrierBatchUnitTest, CombinesStagesAndSpillsPastInlineCapacity) {
    VulkanCommandRecorder recorder(/*forward=*/false);

    fvkutils::ImageBarrierBatch batch;
    EXPECT_TRUE(batch.empty());
    EXPECT_FALSE(batch.flush(VK_NULL_HANDLE));
    EXPECT_TRUE(recorder.barriers.empty());

    // Combining TOP_OF_PIPE_BIT with a concrete stage should drop TOP_OF_PIPE_BIT.
    VkImageMemoryBarrier dummy = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = VK_NULL_HANDLE,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    batch.addBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, dummy);
    dummy.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dummy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    dummy.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    dummy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    batch.addBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, dummy);

    EXPECT_EQ(batch.size(), 2u);
    EXPECT_TRUE(batch.flush(VK_NULL_HANDLE));
    EXPECT_TRUE(batch.empty());
    ASSERT_EQ(recorder.barriers.size(), 1u);
    EXPECT_EQ(recorder.barriers[0].srcStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(recorder.barriers[0].dstStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(recorder.barriers[0].imageBarriers.size(), 2u);

    // Spill past INLINE_CAPACITY and verify a single vkCmdPipelineBarrier flushes all entries.
    constexpr size_t kOverflowCount = fvkutils::ImageBarrierBatch::INLINE_CAPACITY + 5;
    for (size_t i = 0; i < kOverflowCount; ++i) {
        dummy.subresourceRange.baseMipLevel = uint32_t(i);
        batch.addBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, dummy);
    }
    EXPECT_EQ(batch.size(), kOverflowCount);
    EXPECT_TRUE(batch.flush(VK_NULL_HANDLE));
    EXPECT_TRUE(batch.empty());
    ASSERT_EQ(recorder.barriers.size(), 2u);
    EXPECT_EQ(recorder.barriers[1].imageBarriers.size(), kOverflowCount);
    EXPECT_EQ(recorder.barriers[1].imageBarriers.back().subresourceRange.baseMipLevel,
            uint32_t(kOverflowCount - 1));
}

class VulkanDeferredUploadsAndMipmapsTest : public BackendTest {
protected:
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

    void queueReadPixels(RenderTargetHandle rt, uint32_t w, uint32_t h, ReadbackResult& out) {
        out.pixels.assign(size_t(w) * h * 4, 0);
        out.completed = false;
        PixelBufferDescriptor pbd(out.pixels.data(), out.pixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) {
                    static_cast<ReadbackResult*>(user)->completed = true;
                },
                &out);
        getDriverApi().readPixels(rt, 0, 0, w, h, std::move(pbd));
    }

    void queueReadTexture(TextureHandle tex, uint8_t level, uint16_t layer, uint32_t w, uint32_t h,
            ReadbackResult& out) {
        out.pixels.assign(size_t(w) * h * 4, 0);
        out.completed = false;
        PixelBufferDescriptor pbd(out.pixels.data(), out.pixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) {
                    static_cast<ReadbackResult*>(user)->completed = true;
                },
                &out);
        getDriverApi().readTexture(tex, level, layer, 0, 0, w, h, std::move(pbd));
    }

    void drawFullscreen(RenderTargetHandle rt, uint32_t w, uint32_t h, PipelineState const& ps,
            RenderPrimitiveHandle rp) {
        auto& api = getDriverApi();
        RenderPassParams params = getClearColorDepthRenderPass(double4(0, 0, 0, 1));
        params.viewport = { 0, 0, w, h };
        api.beginRenderPass(rt, params);
        api.bindPipeline(ps);
        api.bindRenderPrimitive(rp);
        api.draw2(0, 3, 1);
        api.endRenderPass();
    }
};

TEST_F(VulkanDeferredUploadsAndMipmapsTest, GenerateMipmapsCubemapCorrectnessAndBarriers) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan deferred uploads and generateMipmaps()");

    constexpr uint32_t kSize = 64;
    constexpr uint8_t kLevels = 7;
    constexpr uint32_t kRtSize = 8;

    static constexpr std::array<std::array<uint8_t, 4>, 6> kFaceColors = {{
        { 255,   0,   0, 255 }, // +X: red
        {   0, 255,   0, 255 }, // -X: green
        {   0,   0, 255, 255 }, // +Y: blue
        { 255, 255,   0, 255 }, // -Y: yellow
        {   0, 255, 255, 255 }, // +Z: cyan
        { 255,   0, 255, 255 }, // -Z: magenta
    }};

    static const char* const kCubeFs = R"(#version 450 core
precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform samplerCube cubeTex;
layout(set = 0, binding = 1, std140) uniform Params {
    vec4 dirAndLod;
} params;
void main() {
    fragColor = textureLod(cubeTex, params.dirAndLod.xyz, params.dirAndLod.w);
})";

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto cube = addCleanup(api.createTexture(SamplerType::SAMPLER_CUBEMAP, kLevels,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::GEN_MIPMAPPABLE));

    // Flush texture creation before hooking BlueVK so setup barriers are excluded.
    flushAndWait();

    // Build a 6-face buffer for mip 0 with distinct solid colors per face.
    size_t const faceBytes = size_t(kSize) * kSize * 4;
    auto* cubeData = static_cast<uint8_t*>(std::malloc(faceBytes * 6));
    for (uint32_t face = 0; face < 6; ++face) {
        uint8_t* dst = cubeData + face * faceBytes;
        for (size_t i = 0; i < size_t(kSize) * kSize; ++i) {
            dst[i * 4 + 0] = kFaceColors[face][0];
            dst[i * 4 + 1] = kFaceColors[face][1];
            dst[i * 4 + 2] = kFaceColors[face][2];
            dst[i * 4 + 3] = kFaceColors[face][3];
        }
    }
    PixelBufferDescriptor pbd(cubeData, faceBytes * 6, PixelDataFormat::RGBA, PixelDataType::UBYTE,
            [](void* buf, size_t, void*) { std::free(buf); });

    {
        VulkanCommandRecorder recorder;
        api.update3DImage(cube, 0, 0, 0, 0, kSize, kSize, 6, std::move(pbd));
        api.generateMipmaps(cube);
        flushAndWait();

        ASSERT_EQ(recorder.copies.size(), 1u);
        VkImage const cubeVkImage = recorder.copies[0].dstImage;
        uint32_t const copyEvent = recorder.copies[0].eventIndex;

        // Multi-layer blits: exactly (levels - 1) = 6 blits, each covering all 6 cubemap faces.
        ASSERT_EQ(recorder.blits.size(), size_t(kLevels - 1));
        for (size_t i = 0; i < recorder.blits.size(); ++i) {
            ASSERT_EQ(recorder.blits[i].regions.size(), 1u);
            auto const& r = recorder.blits[i].regions[0];
            EXPECT_EQ(r.srcSubresource.mipLevel, uint32_t(i));
            EXPECT_EQ(r.dstSubresource.mipLevel, uint32_t(i + 1));
            EXPECT_EQ(r.srcSubresource.layerCount, 6u);
            EXPECT_EQ(r.dstSubresource.layerCount, 6u);
        }

        // Between the mip-0 upload copy and the first blit, there must be ZERO FRAG_READ bounce
        // barriers and mip 0 must transition directly TRANSFER_DST -> TRANSFER_SRC.
        uint32_t const firstBlitEvent = recorder.blits.front().eventIndex;
        uint32_t const lastBlitEvent = recorder.blits.back().eventIndex;
        bool sawDirectTransferDstToSrc = false;
        bool sawFinalVertexAndFragmentStages = false;
        size_t barriersAfterCopy = 0;
        size_t intermediateBarriers = 0;

        for (auto const& b : recorder.barriers) {
            if (b.eventIndex <= copyEvent) {
                continue;
            }
            barriersAfterCopy++;
            if (b.eventIndex < firstBlitEvent) {
                for (auto const& ib : b.imageBarriers) {
                    if (ib.image == cubeVkImage) {
                        EXPECT_NE(ib.newLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                                << "Unexpected FRAG_READ bounce between upload and generateMipmaps";
                        if (ib.subresourceRange.baseMipLevel == 0 &&
                                ib.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL &&
                                ib.newLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
                            sawDirectTransferDstToSrc = true;
                        }
                    }
                }
            } else if (b.eventIndex < lastBlitEvent) {
                intermediateBarriers++;
                EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT);
                EXPECT_EQ(b.dstStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT);
            } else {
                constexpr VkPipelineStageFlags kSampledStages =
                        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                if ((b.dstStageMask & kSampledStages) == kSampledStages) {
                    sawFinalVertexAndFragmentStages = true;
                }
            }
        }

        EXPECT_TRUE(sawDirectTransferDstToSrc);
        EXPECT_TRUE(sawFinalVertexAndFragmentStages);
        // 1 setup + (kLevels - 2) intermediate + 1 final = kLevels barriers total.
        EXPECT_EQ(barriersAfterCopy, size_t(kLevels));
        EXPECT_EQ(intermediateBarriers, size_t(kLevels - 2));
    }

    // Verify rendered pixel correctness across all 6 faces and multiple mip levels.
    auto dsl = createLayout(api, *mCleanup, {
        { DescriptorType::SAMPLER_CUBE_FLOAT, ShaderStageFlags::FRAGMENT, 0 },
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 1 },
    });
    auto ds = addCleanup(api.createDescriptorSet(dsl));
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    api.updateDescriptorSetTexture(ds, 0, cube, SamplerParams{
        .filterMag = SamplerMagFilter::NEAREST,
        .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST,
    });
    api.updateDescriptorSetBuffer(ds, 1, ubo, 0, sizeof(float4));

    auto program = makeVulkanProgram(kCubeFs, {
        { 0, {
            { "cubeTex", DescriptorType::SAMPLER_CUBE_FLOAT, 0 },
            { "Params", DescriptorType::UNIFORM_BUFFER, 1 },
        } },
    });

    PipelineState ps = getColorWritePipelineState();
    ps.program = program;
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = tri.vbi;
    ps.pipelineLayout.setLayout[0] = { dsl };

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kRtSize, kRtSize, 1, TextureUsage::COLOR_ATTACHMENT TEXTURE_USAGE_READ_PIXELS));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kRtSize, kRtSize, 1, 1,
            { { rtTex } }, {}, {}));

    static constexpr std::array<float3, 6> kFaceDirs = {{
        {  1.0f,  0.0f,  0.0f },
        { -1.0f,  0.0f,  0.0f },
        {  0.0f,  1.0f,  0.0f },
        {  0.0f, -1.0f,  0.0f },
        {  0.0f,  0.0f,  1.0f },
        {  0.0f,  0.0f, -1.0f },
    }};

    for (float lod : { 0.0f, 3.0f, 6.0f }) {
        for (uint32_t face = 0; face < 6; ++face) {
            float4 const param(kFaceDirs[face], lod);
            api.updateBufferObject(ubo, makeBufferDescriptor(&param, sizeof(param)), 0);

            ReadbackResult res;
            api.beginFrame(0, 0, 0);
            api.bindDescriptorSet(ds, 0, {});
            drawFullscreen(rt, kRtSize, kRtSize, ps, tri.rp);
            queueReadPixels(rt, kRtSize, kRtSize, res);
            api.endFrame(0);
            flushAndWait();

            ASSERT_TRUE(res.completed);
            size_t const center = (size_t(kRtSize / 2) * kRtSize + kRtSize / 2) * 4;
            EXPECT_NEAR(res.pixels[center + 0], kFaceColors[face][0], 2)
                    << "face=" << face << " lod=" << lod;
            EXPECT_NEAR(res.pixels[center + 1], kFaceColors[face][1], 2)
                    << "face=" << face << " lod=" << lod;
            EXPECT_NEAR(res.pixels[center + 2], kFaceColors[face][2], 2)
                    << "face=" << face << " lod=" << lod;
            EXPECT_NEAR(res.pixels[center + 3], kFaceColors[face][3], 2)
                    << "face=" << face << " lod=" << lod;
        }
    }
}

TEST_F(VulkanDeferredUploadsAndMipmapsTest, GenerateMipmaps1024CubemapExactBarrierAndBlitCounts) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan generateMipmaps() barrier and blit counts");

    constexpr uint32_t kSize = 1024;
    constexpr uint8_t kLevels = 11;

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto cube = addCleanup(api.createTexture(SamplerType::SAMPLER_CUBEMAP, kLevels,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::GEN_MIPMAPPABLE));
    flushAndWait();

    PixelBufferDescriptor pbd = makeSolidRgba8Buffer(kSize, kSize, 6, { 128, 64, 32, 255 });

    VulkanCommandRecorder recorder;
    api.update3DImage(cube, 0, 0, 0, 0, kSize, kSize, 6, std::move(pbd));
    api.generateMipmaps(cube);
    flushAndWait();

    ASSERT_EQ(recorder.copies.size(), 1u);
    uint32_t const copyEvent = recorder.copies[0].eventIndex;

    // 1024x1024 cubemap (11 mips, 6 faces): 10 multi-layer blits, 11 barriers (1+9+1).
    EXPECT_EQ(recorder.blits.size(), 10u);
    for (auto const& blit : recorder.blits) {
        ASSERT_EQ(blit.regions.size(), 1u);
        EXPECT_EQ(blit.regions[0].srcSubresource.layerCount, 6u);
        EXPECT_EQ(blit.regions[0].dstSubresource.layerCount, 6u);
    }

    size_t barriersAfterCopy = 0;
    for (auto const& b : recorder.barriers) {
        if (b.eventIndex > copyEvent) {
            barriersAfterCopy++;
        }
    }
    EXPECT_EQ(barriersAfterCopy, 11u);
}

TEST_F(VulkanDeferredUploadsAndMipmapsTest, GenerateMipmaps2DArrayCorrectnessAndBarriers) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan 2D-array generateMipmaps()");

    constexpr uint32_t kSize = 64;
    constexpr uint32_t kLayers = 4;
    constexpr uint8_t kLevels = 7;
    constexpr uint32_t kRtSize = 8;

    static constexpr std::array<std::array<uint8_t, 4>, kLayers> kLayerColors = {{
        { 255,   0,   0, 255 },
        {   0, 255,   0, 255 },
        {   0,   0, 255, 255 },
        { 255, 255,   0, 255 },
    }};

    static const char* const kArrayFs = R"(#version 450 core
precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2DArray arrayTex;
layout(set = 0, binding = 1, std140) uniform Params {
    vec4 layerAndLod;
} params;
void main() {
    fragColor = textureLod(arrayTex, vec3(0.5, 0.5, params.layerAndLod.x), params.layerAndLod.y);
})";

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, kLevels,
            TextureFormat::RGBA8, 1, kSize, kSize, kLayers,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::GEN_MIPMAPPABLE));
    flushAndWait();

    {
        VulkanCommandRecorder recorder;
        for (uint32_t layer = 0; layer < kLayers; ++layer) {
            api.update3DImage(tex, 0, 0, 0, layer, kSize, kSize, 1,
                    makeSolidRgba8Buffer(kSize, kSize, 1, kLayerColors[layer]));
        }
        api.generateMipmaps(tex);
        flushAndWait();

        EXPECT_EQ(recorder.copies.size(), size_t(kLayers));
        ASSERT_EQ(recorder.blits.size(), size_t(kLevels - 1));
        for (auto const& blit : recorder.blits) {
            ASSERT_EQ(blit.regions.size(), 1u);
            EXPECT_EQ(blit.regions[0].srcSubresource.layerCount, kLayers);
            EXPECT_EQ(blit.regions[0].dstSubresource.layerCount, kLayers);
        }

        uint32_t const firstBlitEvent = recorder.blits.front().eventIndex;
        for (auto const& b : recorder.barriers) {
            if (b.eventIndex < firstBlitEvent) {
                for (auto const& ib : b.imageBarriers) {
                    EXPECT_NE(ib.newLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                }
            }
        }
    }

    auto dsl = createLayout(api, *mCleanup, {
        { DescriptorType::SAMPLER_2D_ARRAY_FLOAT, ShaderStageFlags::FRAGMENT, 0 },
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 1 },
    });
    auto ds = addCleanup(api.createDescriptorSet(dsl));
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    api.updateDescriptorSetTexture(ds, 0, tex, SamplerParams{
        .filterMag = SamplerMagFilter::NEAREST,
        .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST,
    });
    api.updateDescriptorSetBuffer(ds, 1, ubo, 0, sizeof(float4));

    auto program = makeVulkanProgram(kArrayFs, {
        { 0, {
            { "arrayTex", DescriptorType::SAMPLER_2D_ARRAY_FLOAT, 0 },
            { "Params", DescriptorType::UNIFORM_BUFFER, 1 },
        } },
    });

    PipelineState ps = getColorWritePipelineState();
    ps.program = program;
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = tri.vbi;
    ps.pipelineLayout.setLayout[0] = { dsl };

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kRtSize, kRtSize, 1, TextureUsage::COLOR_ATTACHMENT TEXTURE_USAGE_READ_PIXELS));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kRtSize, kRtSize, 1, 1,
            { { rtTex } }, {}, {}));

    for (float lod : { 0.0f, 5.0f }) {
        for (uint32_t layer = 0; layer < kLayers; ++layer) {
            float4 const param(float(layer), lod, 0.0f, 0.0f);
            api.updateBufferObject(ubo, makeBufferDescriptor(&param, sizeof(param)), 0);

            ReadbackResult res;
            api.beginFrame(0, 0, 0);
            api.bindDescriptorSet(ds, 0, {});
            drawFullscreen(rt, kRtSize, kRtSize, ps, tri.rp);
            queueReadPixels(rt, kRtSize, kRtSize, res);
            api.endFrame(0);
            flushAndWait();

            ASSERT_TRUE(res.completed);
            size_t const center = (size_t(kRtSize / 2) * kRtSize + kRtSize / 2) * 4;
            EXPECT_NEAR(res.pixels[center + 0], kLayerColors[layer][0], 2)
                    << "layer=" << layer << " lod=" << lod;
            EXPECT_NEAR(res.pixels[center + 1], kLayerColors[layer][1], 2)
                    << "layer=" << layer << " lod=" << lod;
            EXPECT_NEAR(res.pixels[center + 2], kLayerColors[layer][2], 2)
                    << "layer=" << layer << " lod=" << lod;
            EXPECT_NEAR(res.pixels[center + 3], kLayerColors[layer][3], 2)
                    << "layer=" << layer << " lod=" << lod;
        }
    }
}

TEST_F(VulkanDeferredUploadsAndMipmapsTest, GenerateMipmaps3DCorrectnessAndBarriers) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan 3D texture generateMipmaps()");

    constexpr uint32_t kWidth = 16;
    constexpr uint32_t kHeight = 16;
    constexpr uint32_t kDepth = 8;
    constexpr uint8_t kLevels = 5; // 16x16x8 -> 8x8x4 -> 4x4x2 -> 2x2x1 -> 1x1x1
    constexpr uint32_t kRtSize = 8;

    static const char* const k3DFs = R"(#version 450 core
precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler3D tex3D;
layout(set = 0, binding = 1, std140) uniform Params {
    vec4 coordAndLod;
} params;
void main() {
    fragColor = textureLod(tex3D, params.coordAndLod.xyz, params.coordAndLod.w);
})";

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto tex3D = addCleanup(api.createTexture(SamplerType::SAMPLER_3D, kLevels,
            TextureFormat::RGBA8, 1, kWidth, kHeight, kDepth,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::GEN_MIPMAPPABLE));
    flushAndWait();

    // Fill slices z=0..3 with red and slices z=4..7 with blue.
    size_t const sliceBytes = size_t(kWidth) * kHeight * 4;
    auto* data = static_cast<uint8_t*>(std::malloc(sliceBytes * kDepth));
    for (uint32_t z = 0; z < kDepth; ++z) {
        uint8_t* dst = data + z * sliceBytes;
        bool const firstHalf = z < (kDepth / 2);
        for (size_t i = 0; i < size_t(kWidth) * kHeight; ++i) {
            dst[i * 4 + 0] = firstHalf ? 255 : 0;
            dst[i * 4 + 1] = 0;
            dst[i * 4 + 2] = firstHalf ? 0 : 255;
            dst[i * 4 + 3] = 255;
        }
    }
    PixelBufferDescriptor pbd(data, sliceBytes * kDepth, PixelDataFormat::RGBA,
            PixelDataType::UBYTE, [](void* buf, size_t, void*) { std::free(buf); });

    {
        VulkanCommandRecorder recorder;
        api.update3DImage(tex3D, 0, 0, 0, 0, kWidth, kHeight, kDepth, std::move(pbd));
        api.generateMipmaps(tex3D);
        flushAndWait();

        ASSERT_EQ(recorder.blits.size(), size_t(kLevels - 1));
        int32_t expectedSrcD = int32_t(kDepth);
        for (size_t i = 0; i < recorder.blits.size(); ++i) {
            ASSERT_EQ(recorder.blits[i].regions.size(), 1u);
            auto const& r = recorder.blits[i].regions[0];
            int32_t const expectedDstD = std::max(expectedSrcD >> 1, 1);
            EXPECT_EQ(r.srcSubresource.baseArrayLayer, 0u);
            EXPECT_EQ(r.srcSubresource.layerCount, 1u);
            EXPECT_EQ(r.dstSubresource.baseArrayLayer, 0u);
            EXPECT_EQ(r.dstSubresource.layerCount, 1u);
            EXPECT_EQ(r.srcOffsets[1].z, expectedSrcD);
            EXPECT_EQ(r.dstOffsets[1].z, expectedDstD);
            expectedSrcD = expectedDstD;
        }
    }

    auto dsl = createLayout(api, *mCleanup, {
        { DescriptorType::SAMPLER_3D_FLOAT, ShaderStageFlags::FRAGMENT, 0 },
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 1 },
    });
    auto ds = addCleanup(api.createDescriptorSet(dsl));
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    api.updateDescriptorSetTexture(ds, 0, tex3D, SamplerParams{
        .filterMag = SamplerMagFilter::NEAREST,
        .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST,
    });
    api.updateDescriptorSetBuffer(ds, 1, ubo, 0, sizeof(float4));

    auto program = makeVulkanProgram(k3DFs, {
        { 0, {
            { "tex3D", DescriptorType::SAMPLER_3D_FLOAT, 0 },
            { "Params", DescriptorType::UNIFORM_BUFFER, 1 },
        } },
    });

    PipelineState ps = getColorWritePipelineState();
    ps.program = program;
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = tri.vbi;
    ps.pipelineLayout.setLayout[0] = { dsl };

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kRtSize, kRtSize, 1, TextureUsage::COLOR_ATTACHMENT TEXTURE_USAGE_READ_PIXELS));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kRtSize, kRtSize, 1, 1,
            { { rtTex } }, {}, {}));

    struct SampleCase {
        float z;
        float lod;
        std::array<uint8_t, 4> expected;
        char const* label;
    };
    SampleCase const cases[] = {
        { 0.125f, 0.0f, { 255, 0,   0, 255 }, "mip0 front slice (red)" },
        { 0.875f, 0.0f, {   0, 0, 255, 255 }, "mip0 back slice (blue)" },
        { 0.5f,   3.0f, { 128, 0, 128, 255 }, "mip3 2x2x1 (averaged purple)" },
        { 0.5f,   4.0f, { 128, 0, 128, 255 }, "mip4 1x1x1 (averaged purple)" },
    };

    for (auto const& c : cases) {
        float4 const param(0.5f, 0.5f, c.z, c.lod);
        api.updateBufferObject(ubo, makeBufferDescriptor(&param, sizeof(param)), 0);

        ReadbackResult res;
        api.beginFrame(0, 0, 0);
        api.bindDescriptorSet(ds, 0, {});
        drawFullscreen(rt, kRtSize, kRtSize, ps, tri.rp);
        queueReadPixels(rt, kRtSize, kRtSize, res);
        api.endFrame(0);
        flushAndWait();

        ASSERT_TRUE(res.completed) << c.label;
        size_t const center = (size_t(kRtSize / 2) * kRtSize + kRtSize / 2) * 4;
        EXPECT_NEAR(res.pixels[center + 0], c.expected[0], 4) << c.label;
        EXPECT_NEAR(res.pixels[center + 1], c.expected[1], 4) << c.label;
        EXPECT_NEAR(res.pixels[center + 2], c.expected[2], 4) << c.label;
        EXPECT_NEAR(res.pixels[center + 3], c.expected[3], 4) << c.label;
    }
}

TEST_F(VulkanDeferredUploadsAndMipmapsTest, GenerateMipmapsSingleLevelEarlyOut) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan single-level generateMipmaps() guard");

    constexpr uint32_t kSize = 16;

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, /*levels=*/1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::GEN_MIPMAPPABLE |
                    TextureUsage::BLIT_SRC));
    flushAndWait();

    ReadbackResult res;
    {
        VulkanCommandRecorder recorder;
        api.update3DImage(tex, 0, 0, 0, 0, kSize, kSize, 1,
                makeSolidRgba8Buffer(kSize, kSize, 1, { 0, 255, 0, 255 }));
        api.generateMipmaps(tex);
        queueReadTexture(tex, 0, 0, kSize, kSize, res);
        flushAndWait();

        EXPECT_TRUE(recorder.blits.empty());
    }

    ASSERT_TRUE(res.completed);
    EXPECT_EQ(res.pixels[0], 0);
    EXPECT_EQ(res.pixels[1], 255);
    EXPECT_EQ(res.pixels[2], 0);
    EXPECT_EQ(res.pixels[3], 255);
}

TEST_F(VulkanDeferredUploadsAndMipmapsTest, DeferredAtlasSubRectDisjointAndOverlappingUploads) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan deferred sub-rect upload batching");

    constexpr uint32_t kAtlasSize = 64;
    constexpr uint32_t kTileSize = 16;
    constexpr uint32_t kGrid = kAtlasSize / kTileSize; // 4x4 = 16 tiles

    auto tileColor = [](uint32_t tx, uint32_t ty) -> std::array<uint8_t, 4> {
        return {
            uint8_t(30 + tx * 60),
            uint8_t(30 + ty * 60),
            uint8_t(200 - (tx + ty) * 25),
            255,
        };
    };

    static const char* const kSample2DFs = R"(#version 450 core
precision highp float;
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D atlasTex;
void main() {
    fragColor = texture(atlasTex, vUv);
})";

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto atlas = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kAtlasSize, kAtlasSize, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));

    auto dsl = createLayout(api, *mCleanup, {
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 0 },
    });
    auto ds = addCleanup(api.createDescriptorSet(dsl));
    api.updateDescriptorSetTexture(ds, 0, atlas, SamplerParams{
        .filterMag = SamplerMagFilter::NEAREST,
        .filterMin = SamplerMinFilter::NEAREST,
    });

    auto program = makeVulkanProgram(kSample2DFs, {
        { 0, { { "atlasTex", DescriptorType::SAMPLER_2D_FLOAT, 0 } } },
    });

    PipelineState ps = getColorWritePipelineState();
    ps.program = program;
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = tri.vbi;
    ps.pipelineLayout.setLayout[0] = { dsl };

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kAtlasSize, kAtlasSize, 1, TextureUsage::COLOR_ATTACHMENT TEXTURE_USAGE_READ_PIXELS));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kAtlasSize, kAtlasSize,
            1, 1, { { rtTex } }, {}, {}));

    flushAndWait();

    // Phase 1: 16 disjoint atlas sub-rect uploads before drawing.
    ReadbackResult disjointRes;
    {
        VulkanCommandRecorder recorder;
        api.beginFrame(0, 0, 0);
        for (uint32_t ty = 0; ty < kGrid; ++ty) {
            for (uint32_t tx = 0; tx < kGrid; ++tx) {
                api.update3DImage(atlas, 0, tx * kTileSize, ty * kTileSize, 0,
                        kTileSize, kTileSize, 1,
                        makeSolidRgba8Buffer(kTileSize, kTileSize, 1, tileColor(tx, ty)));
            }
        }
        api.bindDescriptorSet(ds, 0, {});
        drawFullscreen(rt, kAtlasSize, kAtlasSize, ps, tri.rp);
        queueReadPixels(rt, kAtlasSize, kAtlasSize, disjointRes);
        api.endFrame(0);
        flushAndWait();

        ASSERT_EQ(recorder.copies.size(), 16u);
        VkImage const atlasImage = recorder.copies[0].dstImage;
        uint32_t const firstCopyEvent = recorder.copies.front().eventIndex;
        uint32_t const lastCopyEvent = recorder.copies.back().eventIndex;

        size_t barriersBetweenCopies = 0;
        size_t atlasPreBarriers = 0;
        size_t atlasPostBarriers = 0;
        for (auto const& b : recorder.barriers) {
            for (auto const& ib : b.imageBarriers) {
                if (ib.image != atlasImage) {
                    continue;
                }
                if (b.eventIndex < firstCopyEvent) {
                    atlasPreBarriers++;
                    EXPECT_EQ(ib.newLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                } else if (b.eventIndex < lastCopyEvent) {
                    barriersBetweenCopies++;
                } else {
                    atlasPostBarriers++;
                    EXPECT_EQ(ib.oldLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    EXPECT_EQ(ib.newLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                }
            }
        }
        EXPECT_EQ(atlasPreBarriers, 1u);
        EXPECT_EQ(barriersBetweenCopies, 0u);
        EXPECT_EQ(atlasPostBarriers, 1u);
    }

    ASSERT_TRUE(disjointRes.completed);
    for (uint32_t ty = 0; ty < kGrid; ++ty) {
        for (uint32_t tx = 0; tx < kGrid; ++tx) {
            uint32_t const px = tx * kTileSize + kTileSize / 2;
            uint32_t const py = ty * kTileSize + kTileSize / 2;
            size_t const idx = (size_t(kAtlasSize - 1 - py) * kAtlasSize + px) * 4;
            auto const expected = tileColor(tx, ty);
            EXPECT_EQ(disjointRes.pixels[idx + 0], expected[0]) << "tx=" << tx << " ty=" << ty;
            EXPECT_EQ(disjointRes.pixels[idx + 1], expected[1]) << "tx=" << tx << " ty=" << ty;
            EXPECT_EQ(disjointRes.pixels[idx + 2], expected[2]) << "tx=" << tx << " ty=" << ty;
            EXPECT_EQ(disjointRes.pixels[idx + 3], expected[3]) << "tx=" << tx << " ty=" << ty;
        }
    }

    // Phase 2: 16 disjoint uploads + 1 overlapping sub-rect overwrite over the center 32x32 area.
    static constexpr std::array<uint8_t, 4> kOverwriteColor = { 255, 255, 255, 255 };
    ReadbackResult overlapRes;
    {
        VulkanCommandRecorder recorder;
        api.beginFrame(0, 0, 1);
        for (uint32_t ty = 0; ty < kGrid; ++ty) {
            for (uint32_t tx = 0; tx < kGrid; ++tx) {
                api.update3DImage(atlas, 0, tx * kTileSize, ty * kTileSize, 0,
                        kTileSize, kTileSize, 1,
                        makeSolidRgba8Buffer(kTileSize, kTileSize, 1, tileColor(tx, ty)));
            }
        }
        // Overwrite center 2x2 tiles [16..48, 16..48) in the same batch before drawing.
        api.update3DImage(atlas, 0, kTileSize, kTileSize, 0, kTileSize * 2, kTileSize * 2, 1,
                makeSolidRgba8Buffer(kTileSize * 2, kTileSize * 2, 1, kOverwriteColor));

        api.bindDescriptorSet(ds, 0, {});
        drawFullscreen(rt, kAtlasSize, kAtlasSize, ps, tri.rp);
        queueReadPixels(rt, kAtlasSize, kAtlasSize, overlapRes);
        api.endFrame(1);
        flushAndWait();

        ASSERT_EQ(recorder.copies.size(), 17u);
        VkImage const atlasImage = recorder.copies[0].dstImage;
        uint32_t const firstCopyEvent = recorder.copies[0].eventIndex;
        uint32_t const sixteenthCopyEvent = recorder.copies[15].eventIndex;
        uint32_t const overlapCopyEvent = recorder.copies[16].eventIndex;

        size_t barriersAmongDisjoint = 0;
        size_t wawBarriersBeforeOverlap = 0;
        for (auto const& b : recorder.barriers) {
            for (auto const& ib : b.imageBarriers) {
                if (ib.image != atlasImage) {
                    continue;
                }
                if (b.eventIndex > firstCopyEvent && b.eventIndex < sixteenthCopyEvent) {
                    barriersAmongDisjoint++;
                } else if (b.eventIndex > sixteenthCopyEvent && b.eventIndex < overlapCopyEvent) {
                    wawBarriersBeforeOverlap++;
                    EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT);
                    EXPECT_EQ(b.dstStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT);
                    EXPECT_EQ(ib.oldLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    EXPECT_EQ(ib.newLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    EXPECT_EQ(ib.srcAccessMask, VK_ACCESS_TRANSFER_WRITE_BIT);
                    EXPECT_EQ(ib.dstAccessMask, VK_ACCESS_TRANSFER_WRITE_BIT);
                }
            }
        }
        EXPECT_EQ(barriersAmongDisjoint, 0u);
        EXPECT_EQ(wawBarriersBeforeOverlap, 1u);
    }

    ASSERT_TRUE(overlapRes.completed);
    for (uint32_t ty = 0; ty < kGrid; ++ty) {
        for (uint32_t tx = 0; tx < kGrid; ++tx) {
            uint32_t const px = tx * kTileSize + kTileSize / 2;
            uint32_t const py = ty * kTileSize + kTileSize / 2;
            size_t const idx = (size_t(kAtlasSize - 1 - py) * kAtlasSize + px) * 4;
            bool const inCenter = (tx == 1 || tx == 2) && (ty == 1 || ty == 2);
            auto const expected = inCenter ? kOverwriteColor : tileColor(tx, ty);
            EXPECT_EQ(overlapRes.pixels[idx + 0], expected[0]) << "tx=" << tx << " ty=" << ty;
            EXPECT_EQ(overlapRes.pixels[idx + 1], expected[1]) << "tx=" << tx << " ty=" << ty;
            EXPECT_EQ(overlapRes.pixels[idx + 2], expected[2]) << "tx=" << tx << " ty=" << ty;
            EXPECT_EQ(overlapRes.pixels[idx + 3], expected[3]) << "tx=" << tx << " ty=" << ty;
        }
    }
}

TEST_F(VulkanDeferredUploadsAndMipmapsTest, CoalescedMultiMipAndFormatConversionUploads) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan coalesced multi-mip and blit-conversion uploads");

    constexpr uint32_t kSize = 16;
    constexpr uint8_t kLevels = 4;
    constexpr uint32_t kRtSize = 8;

    static const char* const kAllMipsFs = R"(#version 450 core
precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D mipTex;
void main() {
    float m0 = textureLod(mipTex, vec2(0.5), 0.0).r;
    float m1 = textureLod(mipTex, vec2(0.5), 1.0).g;
    float m2 = textureLod(mipTex, vec2(0.5), 2.0).b;
    float m3 = textureLod(mipTex, vec2(0.5), 3.0).r;
    fragColor = vec4(m0, m1, m2, m3);
})";

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto mipTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, kLevels,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));

    auto dsl = createLayout(api, *mCleanup, {
        { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 0 },
    });
    auto ds = addCleanup(api.createDescriptorSet(dsl));
    api.updateDescriptorSetTexture(ds, 0, mipTex, SamplerParams{
        .filterMag = SamplerMagFilter::NEAREST,
        .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST,
    });

    auto progMips = makeVulkanProgram(kAllMipsFs, {
        { 0, { { "mipTex", DescriptorType::SAMPLER_2D_FLOAT, 0 } } },
    });
    PipelineState ps = getColorWritePipelineState();
    ps.program = progMips;
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = tri.vbi;
    ps.pipelineLayout.setLayout[0] = { dsl };

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kRtSize, kRtSize, 1, TextureUsage::COLOR_ATTACHMENT TEXTURE_USAGE_READ_PIXELS));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kRtSize, kRtSize, 1, 1,
            { { rtTex } }, {}, {}));
    flushAndWait();

    // Part A: Upload 4 mip levels separately; verify finalization coalesces into 1 barrier entry.
    static constexpr std::array<std::array<uint8_t, 4>, kLevels> kMipColors = {{
        { 255,   0,   0, 255 },
        {   0, 255,   0, 255 },
        {   0,   0, 255, 255 },
        { 255, 255,   0, 255 },
    }};

    ReadbackResult mipRes;
    {
        VulkanCommandRecorder recorder;
        api.beginFrame(0, 0, 0);
        for (uint8_t level = 0; level < kLevels; ++level) {
            uint32_t const dim = kSize >> level;
            api.update3DImage(mipTex, level, 0, 0, 0, dim, dim, 1,
                    makeSolidRgba8Buffer(dim, dim, 1, kMipColors[level]));
        }
        api.bindDescriptorSet(ds, 0, {});
        drawFullscreen(rt, kRtSize, kRtSize, ps, tri.rp);
        queueReadPixels(rt, kRtSize, kRtSize, mipRes);
        api.endFrame(0);
        flushAndWait();

        ASSERT_EQ(recorder.copies.size(), size_t(kLevels));
        VkImage const mipVkImage = recorder.copies[0].dstImage;
        uint32_t const lastCopyEvent = recorder.copies.back().eventIndex;

        size_t postUploadBarriers = 0;
        bool sawCoalescedAllMips = false;
        for (auto const& b : recorder.barriers) {
            if (b.eventIndex <= lastCopyEvent) {
                continue;
            }
            for (auto const& ib : b.imageBarriers) {
                if (ib.image == mipVkImage &&
                        ib.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL &&
                        ib.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    postUploadBarriers++;
                    if (ib.subresourceRange.baseMipLevel == 0 &&
                            ib.subresourceRange.levelCount == kLevels) {
                        sawCoalescedAllMips = true;
                    }
                }
            }
        }
        EXPECT_EQ(postUploadBarriers, 1u);
        EXPECT_TRUE(sawCoalescedAllMips);
    }

    ASSERT_TRUE(mipRes.completed);
    size_t const center = (size_t(kRtSize / 2) * kRtSize + kRtSize / 2) * 4;
    EXPECT_EQ(mipRes.pixels[center + 0], 255);
    EXPECT_EQ(mipRes.pixels[center + 1], 255);
    EXPECT_EQ(mipRes.pixels[center + 2], 255);
    EXPECT_EQ(mipRes.pixels[center + 3], 255);

    // Part B: Format-conversion uploads (RGBA FLOAT -> RGBA16F via updateImageWithBlit) defer
    // their finalization across 4 disjoint quadrants.
    static const char* const kSample2DFs = R"(#version 450 core
precision highp float;
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D tex2D;
void main() {
    fragColor = texture(tex2D, vUv);
})";

    constexpr uint32_t kConvSize = 32;
    constexpr uint32_t kQuadSize = 16;
    auto convTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA16F, 1, kConvSize, kConvSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));
    auto convRtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kConvSize, kConvSize, 1,
            TextureUsage::COLOR_ATTACHMENT TEXTURE_USAGE_READ_PIXELS));
    auto convRt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kConvSize,
            kConvSize, 1, 1, { { convRtTex } }, {}, {}));
    auto convDs = addCleanup(api.createDescriptorSet(dsl));
    api.updateDescriptorSetTexture(convDs, 0, convTex, SamplerParams{
        .filterMag = SamplerMagFilter::NEAREST,
        .filterMin = SamplerMinFilter::NEAREST,
    });
    auto prog2D = makeVulkanProgram(kSample2DFs, {
        { 0, { { "tex2D", DescriptorType::SAMPLER_2D_FLOAT, 0 } } },
    });
    PipelineState ps2D = getColorWritePipelineState();
    ps2D.program = prog2D;
    ps2D.primitiveType = PrimitiveType::TRIANGLES;
    ps2D.vertexBufferInfo = tri.vbi;
    ps2D.pipelineLayout.setLayout[0] = { dsl };
    flushAndWait();

    static constexpr std::array<std::array<float, 4>, 4> kQuadColors = {{
        { 1.0f, 0.0f, 0.0f, 1.0f }, // (0, 0): red
        { 0.0f, 1.0f, 0.0f, 1.0f }, // (1, 0): green
        { 0.0f, 0.0f, 1.0f, 1.0f }, // (0, 1): blue
        { 1.0f, 1.0f, 0.0f, 1.0f }, // (1, 1): yellow
    }};

    ReadbackResult convRes;
    {
        VulkanCommandRecorder recorder;
        api.beginFrame(0, 0, 1);
        for (uint32_t qy = 0; qy < 2; ++qy) {
            for (uint32_t qx = 0; qx < 2; ++qx) {
                api.update3DImage(convTex, 0, qx * kQuadSize, qy * kQuadSize, 0,
                        kQuadSize, kQuadSize, 1,
                        makeSolidRgbaFloatBuffer(kQuadSize, kQuadSize, kQuadColors[qy * 2 + qx]));
            }
        }
        api.bindDescriptorSet(convDs, 0, {});
        drawFullscreen(convRt, kConvSize, kConvSize, ps2D, tri.rp);
        queueReadPixels(convRt, kConvSize, kConvSize, convRes);
        api.endFrame(1);
        flushAndWait();

        ASSERT_EQ(recorder.blits.size(), 4u);
        VkImage const convImage = recorder.blits[0].dstImage;
        uint32_t const firstBlitEvent = recorder.blits.front().eventIndex;
        uint32_t const lastBlitEvent = recorder.blits.back().eventIndex;

        size_t destBarriersBetweenBlits = 0;
        size_t destPostBarriers = 0;
        for (auto const& b : recorder.barriers) {
            for (auto const& ib : b.imageBarriers) {
                if (ib.image != convImage) {
                    continue;
                }
                if (b.eventIndex > firstBlitEvent && b.eventIndex < lastBlitEvent) {
                    destBarriersBetweenBlits++;
                } else if (b.eventIndex > lastBlitEvent &&
                        ib.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL &&
                        ib.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    destPostBarriers++;
                }
            }
        }
        EXPECT_EQ(destBarriersBetweenBlits, 0u);
        EXPECT_EQ(destPostBarriers, 1u);
    }

    ASSERT_TRUE(convRes.completed);
    for (uint32_t qy = 0; qy < 2; ++qy) {
        for (uint32_t qx = 0; qx < 2; ++qx) {
            uint32_t const px = qx * kQuadSize + kQuadSize / 2;
            uint32_t const py = qy * kQuadSize + kQuadSize / 2;
            size_t const idx = (size_t(kConvSize - 1 - py) * kConvSize + px) * 4;
            auto const& c = kQuadColors[qy * 2 + qx];
            EXPECT_NEAR(convRes.pixels[idx + 0], uint8_t(c[0] * 255.0f), 2);
            EXPECT_NEAR(convRes.pixels[idx + 1], uint8_t(c[1] * 255.0f), 2);
            EXPECT_NEAR(convRes.pixels[idx + 2], uint8_t(c[2] * 255.0f), 2);
            EXPECT_NEAR(convRes.pixels[idx + 3], uint8_t(c[3] * 255.0f), 2);
        }
    }
}

TEST_F(VulkanDeferredUploadsAndMipmapsTest, UploadToReadTextureBlitAndMidFrameDestroy) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan deferred upload flush on readTexture, blit, destroy");

    constexpr uint32_t kSize = 16;

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    // 1. Upload immediately followed by readTexture() (no render pass).
    auto readTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::BLIT_SRC));
    ReadbackResult readRes;
    api.update3DImage(readTex, 0, 0, 0, 0, kSize, kSize, 1,
            makeSolidRgba8Buffer(kSize, kSize, 1, { 12, 34, 56, 255 }));
    queueReadTexture(readTex, 0, 0, kSize, kSize, readRes);
    flushAndWait();

    ASSERT_TRUE(readRes.completed);
    EXPECT_EQ(readRes.pixels[0], 12);
    EXPECT_EQ(readRes.pixels[1], 34);
    EXPECT_EQ(readRes.pixels[2], 56);
    EXPECT_EQ(readRes.pixels[3], 255);

    // 2. Upload immediately followed by api.blit() into a destination texture, then readTexture().
    auto srcTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::BLIT_SRC));
    auto dstTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::BLIT_DST | TextureUsage::BLIT_SRC));
    ReadbackResult blitRes;
    api.update3DImage(srcTex, 0, 0, 0, 0, kSize, kSize, 1,
            makeSolidRgba8Buffer(kSize, kSize, 1, { 99, 188, 222, 255 }));
    api.blit(dstTex, 0, 0, { 0, 0 }, srcTex, 0, 0, { 0, 0 }, { kSize, kSize });
    queueReadTexture(dstTex, 0, 0, kSize, kSize, blitRes);
    flushAndWait();

    ASSERT_TRUE(blitRes.completed);
    EXPECT_EQ(blitRes.pixels[0], 99);
    EXPECT_EQ(blitRes.pixels[1], 188);
    EXPECT_EQ(blitRes.pixels[2], 222);
    EXPECT_EQ(blitRes.pixels[3], 255);

    // 3. Upload immediately followed by destroyTexture() before flushing the command buffer.
    auto ephemeral = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE);
    api.update3DImage(ephemeral, 0, 0, 0, 0, kSize, kSize, 1,
            makeSolidRgba8Buffer(kSize, kSize, 1, { 255, 128, 0, 255 }));
    api.destroyTexture(ephemeral);
    api.endFrame(0);
    flushAndWait();
}

TEST_F(VulkanDeferredUploadsAndMipmapsTest, GenerateMipmaps256And257LayerArrays) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan >=256-layer array generateMipmaps()");

    auto& api = getDriverApi();
    if (getDriver().getMaxArrayTextureLayers() < 257u) {
        GTEST_SKIP() << "Device supports fewer than 257 array layers";
    }

    constexpr uint32_t kSize = 4;
    constexpr uint8_t kLevels = 3;
    constexpr uint32_t kRtSize = 4;

    static const char* const kArrayFs = R"(#version 450 core
precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2DArray arrayTex;
layout(set = 0, binding = 1, std140) uniform Params {
    vec4 layerAndLod;
} params;
void main() {
    fragColor = textureLod(arrayTex, vec3(0.5, 0.5, params.layerAndLod.x), params.layerAndLod.y);
})";

    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto dsl = createLayout(api, *mCleanup, {
        { DescriptorType::SAMPLER_2D_ARRAY_FLOAT, ShaderStageFlags::FRAGMENT, 0 },
        { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::FRAGMENT, 1 },
    });
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));
    auto program = makeVulkanProgram(kArrayFs, {
        { 0, {
            { "arrayTex", DescriptorType::SAMPLER_2D_ARRAY_FLOAT, 0 },
            { "Params", DescriptorType::UNIFORM_BUFFER, 1 },
        } },
    });

    PipelineState ps = getColorWritePipelineState();
    ps.program = program;
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = tri.vbi;
    ps.pipelineLayout.setLayout[0] = { dsl };

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kRtSize, kRtSize, 1, TextureUsage::COLOR_ATTACHMENT TEXTURE_USAGE_READ_PIXELS));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kRtSize, kRtSize, 1, 1,
            { { rtTex } }, {}, {}));

    for (uint32_t const layerCount : { 256u, 257u }) {
        auto tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, kLevels,
                TextureFormat::RGBA8, 1, kSize, kSize, layerCount,
                TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE |
                        TextureUsage::GEN_MIPMAPPABLE));
        flushAndWait();

        static constexpr std::array<uint8_t, 4> kColorFirst = { 255, 0, 0, 255 };
        static constexpr std::array<uint8_t, 4> kColor255 = { 0, 255, 0, 255 };
        static constexpr std::array<uint8_t, 4> kColor256 = { 0, 0, 255, 255 };

        {
            VulkanCommandRecorder recorder;
            api.update3DImage(tex, 0, 0, 0, 0, kSize, kSize, 1,
                    makeSolidRgba8Buffer(kSize, kSize, 1, kColorFirst));
            api.update3DImage(tex, 0, 0, 0, 255, kSize, kSize, 1,
                    makeSolidRgba8Buffer(kSize, kSize, 1, kColor255));
            if (layerCount > 256u) {
                api.update3DImage(tex, 0, 0, 0, 256, kSize, kSize, 1,
                        makeSolidRgba8Buffer(kSize, kSize, 1, kColor256));
            }
            api.generateMipmaps(tex);
            flushAndWait();

            ASSERT_EQ(recorder.blits.size(), size_t(kLevels - 1));
            for (auto const& blit : recorder.blits) {
                ASSERT_EQ(blit.regions.size(), 1u);
                EXPECT_EQ(blit.regions[0].srcSubresource.layerCount, layerCount);
                EXPECT_EQ(blit.regions[0].dstSubresource.layerCount, layerCount);
            }
        }

        auto ds = addCleanup(api.createDescriptorSet(dsl));
        api.updateDescriptorSetTexture(ds, 0, tex, SamplerParams{
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST,
        });
        api.updateDescriptorSetBuffer(ds, 1, ubo, 0, sizeof(float4));

        std::vector<std::pair<uint32_t, std::array<uint8_t, 4>>> checks = {
            { 0u, kColorFirst },
            { 255u, kColor255 },
        };
        if (layerCount > 256u) {
            checks.push_back({ 256u, kColor256 });
        }

        for (auto const& [layer, expected] : checks) {
            float4 const param(float(layer), float(kLevels - 1), 0.0f, 0.0f);
            api.updateBufferObject(ubo, makeBufferDescriptor(&param, sizeof(param)), 0);

            ReadbackResult res;
            api.beginFrame(0, 0, 0);
            api.bindDescriptorSet(ds, 0, {});
            drawFullscreen(rt, kRtSize, kRtSize, ps, tri.rp);
            queueReadPixels(rt, kRtSize, kRtSize, res);
            api.endFrame(0);
            flushAndWait();

            ASSERT_TRUE(res.completed);
            size_t const center = (size_t(kRtSize / 2) * kRtSize + kRtSize / 2) * 4;
            EXPECT_NEAR(res.pixels[center + 0], expected[0], 2)
                    << "layerCount=" << layerCount << " layer=" << layer;
            EXPECT_NEAR(res.pixels[center + 1], expected[1], 2)
                    << "layerCount=" << layerCount << " layer=" << layer;
            EXPECT_NEAR(res.pixels[center + 2], expected[2], 2)
                    << "layerCount=" << layerCount << " layer=" << layer;
            EXPECT_NEAR(res.pixels[center + 3], expected[3], 2)
                    << "layerCount=" << layerCount << " layer=" << layer;
        }
    }
}

TEST_F(VulkanDeferredUploadsAndMipmapsTest, MipmappableFormatCheckAndNonFilterableIntegerFallback) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan mipmappable check and integer blit filter fallback");

    auto& driver = getDriver();
    EXPECT_TRUE(driver.isTextureFormatMipmappable(TextureFormat::RGBA8));
    EXPECT_FALSE(driver.isTextureFormatMipmappable(TextureFormat::RGBA8UI));
    EXPECT_FALSE(driver.isTextureFormatMipmappable(TextureFormat::RGBA8I));
    EXPECT_FALSE(driver.isTextureFormatMipmappable(TextureFormat::DEPTH24));
    EXPECT_FALSE(driver.isTextureFormatMipmappable(TextureFormat::DEPTH32F));
    EXPECT_FALSE(driver.isTextureFormatMipmappable(TextureFormat::STENCIL8));

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    // Directly calling generateMipmaps() on a non-linear-filterable integer format must select
    // VK_FILTER_NEAREST rather than violating VUID-vkCmdBlitImage-filter-02001.
    constexpr uint32_t kSize = 4;
    auto uintTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, /*levels=*/2,
            TextureFormat::RGBA8UI, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::GEN_MIPMAPPABLE));
    flushAndWait();

    size_t const byteSize = size_t(kSize) * kSize * 4;
    auto* data = static_cast<uint8_t*>(std::malloc(byteSize));
    std::memset(data, 42, byteSize);
    PixelBufferDescriptor pbd(data, byteSize, PixelDataFormat::RGBA_INTEGER, PixelDataType::UBYTE,
            [](void* buf, size_t, void*) { std::free(buf); });

    VulkanCommandRecorder recorder;
    api.update3DImage(uintTex, 0, 0, 0, 0, kSize, kSize, 1, std::move(pbd));
    api.generateMipmaps(uintTex);
    flushAndWait();

    ASSERT_EQ(recorder.blits.size(), 1u);
    EXPECT_EQ(recorder.blits[0].filter, VK_FILTER_NEAREST);
}

TEST_F(VulkanDeferredUploadsAndMipmapsTest,
        PendingUploadFlushesBeforeBeginRenderPassWithVertexAndFragmentStages) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan beginRenderPass upload flush and vertex stage");

    constexpr uint32_t kSize = 8;

    static const char* const kVertexFetchVs = R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
layout(location = 0) out vec4 vColor;
layout(set = 0, binding = 0) uniform sampler2D vertexTex;
void main() {
    gl_Position = vec4(mesh_position.xy, 0.0, 1.0);
    vColor = texelFetch(vertexTex, ivec2(0, 0), 0);
#if defined(TARGET_VULKAN_ENVIRONMENT)
    gl_Position.y = -gl_Position.y;
#endif
})";

    static const char* const kVertexFetchFs = R"(#version 450 core
precision highp float;
layout(location = 0) in vec4 vColor;
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vColor;
})";

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tri = createFullScreenTriangle(api, *mCleanup);
    auto tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));

    auto dsl = createLayout(api, *mCleanup, {
        { DescriptorType::SAMPLER_2D_FLOAT,
          ShaderStageFlags::VERTEX | ShaderStageFlags::FRAGMENT, 0 },
    });
    auto ds = addCleanup(api.createDescriptorSet(dsl));
    api.updateDescriptorSetTexture(ds, 0, tex, SamplerParams{
        .filterMag = SamplerMagFilter::NEAREST,
        .filterMin = SamplerMinFilter::NEAREST,
    });

    ShaderGenerator shaderGen(kVertexFetchVs, kVertexFetchFs, sBackend, sIsMobilePlatform);
    Program prog = shaderGen.getProgram(api);
    Program::DescriptorBindingsInfo info(1);
    info[0] = { "vertexTex", DescriptorType::SAMPLER_2D_FLOAT, 0 };
    prog.descriptorBindings(0, info);
    auto program = addCleanup(api.createProgram(std::move(prog)));

    PipelineState ps = getColorWritePipelineState();
    ps.program = program;
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = tri.vbi;
    ps.pipelineLayout.setLayout[0] = { dsl };

    auto rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::COLOR_ATTACHMENT TEXTURE_USAGE_READ_PIXELS));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kSize, kSize, 1, 1,
            { { rtTex } }, {}, {}));
    flushAndWait();

    static constexpr std::array<uint8_t, 4> kColor = { 77, 155, 233, 255 };
    ReadbackResult res;
    {
        VulkanCommandRecorder recorder;
        api.beginFrame(0, 0, 0);
        api.update3DImage(tex, 0, 0, 0, 0, kSize, kSize, 1,
                makeSolidRgba8Buffer(kSize, kSize, 1, kColor));
        api.bindDescriptorSet(ds, 0, {});
        drawFullscreen(rt, kSize, kSize, ps, tri.rp);
        queueReadPixels(rt, kSize, kSize, res);
        api.endFrame(0);
        flushAndWait();

        ASSERT_EQ(recorder.copies.size(), 1u);
        ASSERT_GE(recorder.beginRenderPasses.size(), 1u);
        VkImage const texImage = recorder.copies[0].dstImage;
        uint32_t const copyEvent = recorder.copies[0].eventIndex;
        uint32_t const beginRpEvent = recorder.beginRenderPasses[0].eventIndex;

        constexpr VkPipelineStageFlags kExpectedDstStages =
                VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        bool sawFlushBeforeRenderPass = false;
        for (auto const& b : recorder.barriers) {
            if (b.eventIndex <= copyEvent || b.eventIndex >= beginRpEvent) {
                continue;
            }
            for (auto const& ib : b.imageBarriers) {
                if (ib.image == texImage &&
                        ib.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL &&
                        ib.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    sawFlushBeforeRenderPass = true;
                    EXPECT_EQ(b.dstStageMask & kExpectedDstStages, kExpectedDstStages);
                }
            }
        }
        EXPECT_TRUE(sawFlushBeforeRenderPass)
                << "Expected TRANSFER_DST -> SHADER_READ_ONLY barrier before vkCmdBeginRenderPass";
    }

    ASSERT_TRUE(res.completed);
    size_t const center = (size_t(kSize / 2) * kSize + kSize / 2) * 4;
    EXPECT_EQ(res.pixels[center + 0], kColor[0]);
    EXPECT_EQ(res.pixels[center + 1], kColor[1]);
    EXPECT_EQ(res.pixels[center + 2], kColor[2]);
    EXPECT_EQ(res.pixels[center + 3], kColor[3]);
}

TEST_F(VulkanDeferredUploadsAndMipmapsTest,
        PendingUploadFlushesBeforeBlitDestinationAndResolveDestination) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan blit/resolve destination upload flush");

    constexpr uint32_t kSize = 16;

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    // 1. Upload to both blit src and blit dst, then immediately blit(). The flush before
    // blitFast() must emit a barrier on dst between its upload copy and vkCmdBlitImage.
    auto srcTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::BLIT_SRC));
    auto dstTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::BLIT_DST |
                    TextureUsage::BLIT_SRC));
    flushAndWait();

    ReadbackResult blitRes;
    {
        VulkanCommandRecorder recorder;
        api.update3DImage(srcTex, 0, 0, 0, 0, kSize, kSize, 1,
                makeSolidRgba8Buffer(kSize, kSize, 1, { 220, 40, 20, 255 }));
        api.update3DImage(dstTex, 0, 0, 0, 0, kSize, kSize, 1,
                makeSolidRgba8Buffer(kSize, kSize, 1, { 10, 20, 200, 255 }));
        api.blit(dstTex, 0, 0, { 0, 0 }, srcTex, 0, 0, { 0, 0 }, { kSize, kSize });
        queueReadTexture(dstTex, 0, 0, kSize, kSize, blitRes);
        flushAndWait();

        ASSERT_EQ(recorder.copies.size(), 2u);
        ASSERT_EQ(recorder.blits.size(), 1u);
        VkImage const dstImage = recorder.copies[1].dstImage;
        uint32_t const dstCopyEvent = recorder.copies[1].eventIndex;
        uint32_t const blitEvent = recorder.blits[0].eventIndex;

        bool sawDstBarrierBeforeBlit = false;
        for (auto const& b : recorder.barriers) {
            if (b.eventIndex <= dstCopyEvent || b.eventIndex >= blitEvent) {
                continue;
            }
            for (auto const& ib : b.imageBarriers) {
                if (ib.image == dstImage &&
                        ib.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
                    sawDstBarrierBeforeBlit = true;
                }
            }
        }
        EXPECT_TRUE(sawDstBarrierBeforeBlit)
                << "Expected barrier on blit destination between pending upload and vkCmdBlitImage";
    }

    ASSERT_TRUE(blitRes.completed);
    EXPECT_EQ(blitRes.pixels[0], 220);
    EXPECT_EQ(blitRes.pixels[1], 40);
    EXPECT_EQ(blitRes.pixels[2], 20);
    EXPECT_EQ(blitRes.pixels[3], 255);

    // 2. Upload to resolve dst, then immediately resolve() from a 4x MSAA source. The flush before
    // resolveFast() must emit a barrier on dst between its upload copy and vkCmdResolveImage.
    if (api.getFeatureLevel() >= FeatureLevel::FEATURE_LEVEL_2) {
        auto msaaSrc = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, /*samples=*/4, kSize, kSize, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
        auto msaaRt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kSize, kSize,
                /*samples=*/4, 1, { { msaaSrc } }, {}, {}));
        auto resolveDst = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, /*samples=*/1, kSize, kSize, 1,
                TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::BLIT_DST |
                        TextureUsage::BLIT_SRC));

        RenderPassParams clearGreen = getClearColorDepthRenderPass(double4(0.0, 1.0, 0.0, 1.0));
        clearGreen.viewport = { 0, 0, kSize, kSize };
        api.beginFrame(0, 0, 0);
        api.beginRenderPass(msaaRt, clearGreen);
        api.endRenderPass();
        api.endFrame(0);
        flushAndWait();

        ReadbackResult resolveRes;
        {
            VulkanCommandRecorder recorder;
            api.update3DImage(resolveDst, 0, 0, 0, 0, kSize, kSize, 1,
                    makeSolidRgba8Buffer(kSize, kSize, 1, { 0, 0, 255, 255 }));
            api.resolve(resolveDst, 0, 0, msaaSrc, 0, 0);
            queueReadTexture(resolveDst, 0, 0, kSize, kSize, resolveRes);
            flushAndWait();

            ASSERT_EQ(recorder.copies.size(), 1u);
            ASSERT_EQ(recorder.resolves.size(), 1u);
            VkImage const dstImage = recorder.copies[0].dstImage;
            uint32_t const dstCopyEvent = recorder.copies[0].eventIndex;
            uint32_t const resolveEvent = recorder.resolves[0].eventIndex;

            bool sawDstBarrierBeforeResolve = false;
            for (auto const& b : recorder.barriers) {
                if (b.eventIndex <= dstCopyEvent || b.eventIndex >= resolveEvent) {
                    continue;
                }
                for (auto const& ib : b.imageBarriers) {
                    if (ib.image == dstImage &&
                            ib.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
                        sawDstBarrierBeforeResolve = true;
                    }
                }
            }
            EXPECT_TRUE(sawDstBarrierBeforeResolve)
                    << "Expected barrier on resolve destination between upload and resolve";
        }

        ASSERT_TRUE(resolveRes.completed);
        EXPECT_NEAR(resolveRes.pixels[0], 0, 2);
        EXPECT_NEAR(resolveRes.pixels[1], 255, 2);
        EXPECT_NEAR(resolveRes.pixels[2], 0, 2);
        EXPECT_NEAR(resolveRes.pixels[3], 255, 2);
    }
}

TEST_F(VulkanDeferredUploadsAndMipmapsTest, PendingUploadBoxCapTriggersWawBarrierAfter64IsolatedTiles) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan 64-box upload tracking cap");

    constexpr uint32_t kAtlasSize = 256;
    constexpr uint32_t kTileSize = 2;

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kAtlasSize, kAtlasSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::BLIT_SRC));
    flushAndWait();

    ReadbackResult readRes;
    {
        VulkanCommandRecorder recorder;
        // Upload 64 non-adjacent 2x2 tiles in y=[0..50) so none can exact-merge.
        for (uint32_t i = 0; i < 64u; ++i) {
            uint32_t const tx = (i % 16u) * 16u;
            uint32_t const ty = (i / 16u) * 16u;
            api.update3DImage(tex, 0, tx, ty, 0, kTileSize, kTileSize, 1,
                    makeSolidRgba8Buffer(kTileSize, kTileSize, 1, { 10, 20, 30, 255 }));
        }
        // Upload a 65th isolated tile strictly outside the bounding box of tiles 0..63, triggering
        // conservative union-box collapse at the 64-box cap.
        constexpr uint32_t kTile65X = 0;
        constexpr uint32_t kTile65Y = 128;
        api.update3DImage(tex, 0, kTile65X, kTile65Y, 0, kTileSize, kTileSize, 1,
                makeSolidRgba8Buffer(kTileSize, kTileSize, 1, { 50, 60, 70, 255 }));

        // Upload a 66th tile overlapping tile 65; must trigger a transfer-only WAW barrier.
        api.update3DImage(tex, 0, kTile65X, kTile65Y, 0, kTileSize, kTileSize, 1,
                makeSolidRgba8Buffer(kTileSize, kTileSize, 1, { 255, 255, 255, 255 }));

        // Read back the 2x2 region at (kTile65X, kTile65Y). Note readTexture uses bottom-up Y.
        readRes.pixels.assign(kTileSize * kTileSize * 4, 0);
        readRes.completed = false;
        api.readTexture(tex, 0, 0, kTile65X, kAtlasSize - (kTile65Y + kTileSize),
                kTileSize, kTileSize,
                PixelBufferDescriptor(
                        readRes.pixels.data(), readRes.pixels.size(), PixelDataFormat::RGBA,
                        PixelDataType::UBYTE,
                        [](void*, size_t, void* user) {
                            static_cast<ReadbackResult*>(user)->completed = true;
                        },
                        &readRes));
        flushAndWait();

        ASSERT_EQ(recorder.copies.size(), 66u);
        VkImage const texImage = recorder.copies[0].dstImage;
        uint32_t const tile65Event = recorder.copies[64].eventIndex;
        uint32_t const tile66Event = recorder.copies[65].eventIndex;

        size_t wawBarriersBeforeTile66 = 0;
        for (auto const& b : recorder.barriers) {
            if (b.eventIndex <= tile65Event || b.eventIndex >= tile66Event) {
                continue;
            }
            for (auto const& ib : b.imageBarriers) {
                if (ib.image == texImage &&
                        ib.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL &&
                        ib.newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL &&
                        ib.srcAccessMask == VK_ACCESS_TRANSFER_WRITE_BIT &&
                        ib.dstAccessMask == VK_ACCESS_TRANSFER_WRITE_BIT) {
                    wawBarriersBeforeTile66++;
                    EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT);
                    EXPECT_EQ(b.dstStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT);
                }
            }
        }
        EXPECT_EQ(wawBarriersBeforeTile66, 1u);
    }

    ASSERT_TRUE(readRes.completed);
    EXPECT_EQ(readRes.pixels[0], 255);
    EXPECT_EQ(readRes.pixels[1], 255);
    EXPECT_EQ(readRes.pixels[2], 255);
    EXPECT_EQ(readRes.pixels[3], 255);
}

} // namespace test
