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
#include "TrianglePrimitive.h"
#include "Workarounds.h"

#include <private/filament/SamplerInterfaceBlock.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>

#include <bluevk/BlueVK.h>

#include <utils/Panic.h>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

namespace {

// Scoped interceptor for bluevk command buffer functions used by VulkanBlitter.
// BackendTest executes commands synchronously on the test thread inside executeCommands(),
// so swapping the global bluevk function pointers for the duration of a single operation is safe.
class BlitterCommandInterceptor {
public:
    struct CopyRecord {
        VkImage srcImage;
        VkImageLayout srcLayout;
        VkImage dstImage;
        VkImageLayout dstLayout;
        VkImageCopy region;
    };

    struct BlitRecord {
        VkImage srcImage;
        VkImageLayout srcLayout;
        VkImage dstImage;
        VkImageLayout dstLayout;
        VkImageBlit region;
        VkFilter filter;
    };

    struct ResolveRecord {
        VkImage srcImage;
        VkImageLayout srcLayout;
        VkImage dstImage;
        VkImageLayout dstLayout;
        VkImageResolve region;
    };

    struct BarrierRecord {
        VkPipelineStageFlags srcStageMask;
        VkPipelineStageFlags dstStageMask;
        std::vector<VkImageMemoryBarrier> imageBarriers;
    };

    BlitterCommandInterceptor() noexcept
            : mOrigCopy(bluevk::vkCmdCopyImage),
              mOrigBlit(bluevk::vkCmdBlitImage),
              mOrigResolve(bluevk::vkCmdResolveImage),
              mOrigBarrier(bluevk::vkCmdPipelineBarrier) {
        sActive = this;
        bluevk::vkCmdCopyImage = &hookCopyImage;
        bluevk::vkCmdBlitImage = &hookBlitImage;
        bluevk::vkCmdResolveImage = &hookResolveImage;
        bluevk::vkCmdPipelineBarrier = &hookPipelineBarrier;
    }

    ~BlitterCommandInterceptor() noexcept {
        bluevk::vkCmdCopyImage = mOrigCopy;
        bluevk::vkCmdBlitImage = mOrigBlit;
        bluevk::vkCmdResolveImage = mOrigResolve;
        bluevk::vkCmdPipelineBarrier = mOrigBarrier;
        sActive = nullptr;
    }

    BlitterCommandInterceptor(BlitterCommandInterceptor const&) = delete;
    BlitterCommandInterceptor& operator=(BlitterCommandInterceptor const&) = delete;

    std::vector<CopyRecord> copies;
    std::vector<BlitRecord> blits;
    std::vector<ResolveRecord> resolves;
    std::vector<BarrierRecord> barriers;

private:
    static VKAPI_ATTR void VKAPI_CALL hookCopyImage(VkCommandBuffer commandBuffer,
            VkImage srcImage, VkImageLayout srcImageLayout,
            VkImage dstImage, VkImageLayout dstImageLayout,
            uint32_t regionCount, const VkImageCopy* pRegions) {
        auto* self = sActive;
        for (uint32_t i = 0; i < regionCount; ++i) {
            self->copies.push_back({
                srcImage, srcImageLayout, dstImage, dstImageLayout, pRegions[i],
            });
        }
        self->mOrigCopy(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout,
                regionCount, pRegions);
    }

    static VKAPI_ATTR void VKAPI_CALL hookBlitImage(VkCommandBuffer commandBuffer,
            VkImage srcImage, VkImageLayout srcImageLayout,
            VkImage dstImage, VkImageLayout dstImageLayout,
            uint32_t regionCount, const VkImageBlit* pRegions, VkFilter filter) {
        auto* self = sActive;
        for (uint32_t i = 0; i < regionCount; ++i) {
            self->blits.push_back({
                srcImage, srcImageLayout, dstImage, dstImageLayout, pRegions[i], filter,
            });
        }
        self->mOrigBlit(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout,
                regionCount, pRegions, filter);
    }

    static VKAPI_ATTR void VKAPI_CALL hookResolveImage(VkCommandBuffer commandBuffer,
            VkImage srcImage, VkImageLayout srcImageLayout,
            VkImage dstImage, VkImageLayout dstImageLayout,
            uint32_t regionCount, const VkImageResolve* pRegions) {
        auto* self = sActive;
        for (uint32_t i = 0; i < regionCount; ++i) {
            self->resolves.push_back({
                srcImage, srcImageLayout, dstImage, dstImageLayout, pRegions[i],
            });
        }
        self->mOrigResolve(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout,
                regionCount, pRegions);
    }

    static VKAPI_ATTR void VKAPI_CALL hookPipelineBarrier(VkCommandBuffer commandBuffer,
            VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
            VkDependencyFlags dependencyFlags,
            uint32_t memoryBarrierCount, const VkMemoryBarrier* pMemoryBarriers,
            uint32_t bufferMemoryBarrierCount, const VkBufferMemoryBarrier* pBufferMemoryBarriers,
            uint32_t imageMemoryBarrierCount, const VkImageMemoryBarrier* pImageMemoryBarriers) {
        auto* self = sActive;
        BarrierRecord rec;
        rec.srcStageMask = srcStageMask;
        rec.dstStageMask = dstStageMask;
        rec.imageBarriers.assign(pImageMemoryBarriers,
                pImageMemoryBarriers + imageMemoryBarrierCount);
        self->barriers.push_back(std::move(rec));
        self->mOrigBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
                memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount,
                pBufferMemoryBarriers, imageMemoryBarrierCount, pImageMemoryBarriers);
    }

    static inline BlitterCommandInterceptor* sActive = nullptr;
    PFN_vkCmdCopyImage mOrigCopy;
    PFN_vkCmdBlitImage mOrigBlit;
    PFN_vkCmdResolveImage mOrigResolve;
    PFN_vkCmdPipelineBarrier mOrigBarrier;
};

using RGBA = std::array<uint8_t, 4>;

void uploadSolidRgba(DriverApi& api, Handle<HwTexture> tex, uint32_t level, uint32_t zoffset,
        uint32_t width, uint32_t height, RGBA color) {
    size_t const size = size_t(width) * height * 4;
    auto* data = static_cast<uint8_t*>(std::malloc(size));
    for (size_t i = 0; i < size; i += 4) {
        data[i + 0] = color[0];
        data[i + 1] = color[1];
        data[i + 2] = color[2];
        data[i + 3] = color[3];
    }
    PixelBufferDescriptor pbd(data, size, PixelDataFormat::RGBA, PixelDataType::UBYTE,
            [](void* buf, size_t, void*) { std::free(buf); });
    api.update3DImage(tex, level, 0, 0, zoffset, width, height, 1, std::move(pbd));
}

// Uploads a 4-quadrant asymmetric RGBA pattern into [xoff, xoff+w) x [yoff, yoff+h) using
// Vulkan texture memory order (row 0 = top of image, row h-1 = bottom of image).
// In bottom-left Filament coordinates (y = 0 at bottom, y = h-1 at top):
//   bottom-left  (x < w/2,  y < h/2)  -> kBottomLeft
//   bottom-right (x >= w/2, y < h/2)  -> kBottomRight
//   top-left     (x < w/2,  y >= h/2) -> kTopLeft
//   top-right    (x >= w/2, y >= h/2) -> kTopRight
constexpr RGBA kBottomLeft  = { 255,   0,   0, 255 }; // Red
constexpr RGBA kBottomRight = {   0, 255,   0, 255 }; // Green
constexpr RGBA kTopLeft     = {   0,   0, 255, 255 }; // Blue
constexpr RGBA kTopRight    = { 255, 255,   0, 255 }; // Yellow

void uploadQuadrantPattern(DriverApi& api, Handle<HwTexture> tex, uint32_t level, uint32_t zoffset,
        uint32_t mipWidth, uint32_t mipHeight,
        uint32_t bottomLeftX, uint32_t bottomLeftY, uint32_t regionW, uint32_t regionH,
        RGBA bgColor) {
    size_t const size = size_t(mipWidth) * mipHeight * 4;
    auto* data = static_cast<uint8_t*>(std::malloc(size));
    for (uint32_t vkRow = 0; vkRow < mipHeight; ++vkRow) {
        // Row 0 in Vulkan texture memory is the top row (bottom-left Y = mipHeight - 1).
        uint32_t const blY = (mipHeight - 1) - vkRow;
        for (uint32_t x = 0; x < mipWidth; ++x) {
            RGBA c = bgColor;
            if (x >= bottomLeftX && x < bottomLeftX + regionW &&
                    blY >= bottomLeftY && blY < bottomLeftY + regionH) {
                uint32_t const rx = x - bottomLeftX;
                uint32_t const ry = blY - bottomLeftY;
                bool const right = rx >= regionW / 2;
                bool const top = ry >= regionH / 2;
                if (!top && !right) c = kBottomLeft;
                else if (!top && right) c = kBottomRight;
                else if (top && !right) c = kTopLeft;
                else c = kTopRight;
            }
            size_t const idx = (size_t(vkRow) * mipWidth + x) * 4;
            data[idx + 0] = c[0];
            data[idx + 1] = c[1];
            data[idx + 2] = c[2];
            data[idx + 3] = c[3];
        }
    }
    PixelBufferDescriptor pbd(data, size, PixelDataFormat::RGBA, PixelDataType::UBYTE,
            [](void* buf, size_t, void*) { std::free(buf); });
    api.update3DImage(tex, level, 0, 0, zoffset, mipWidth, mipHeight, 1, std::move(pbd));
}

// Covers the center pixel (32, 32) at depth 0.25 while leaving corner (0, 0) untouched.
std::string const kCenterVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 0.5 + vec2(0.25, 0.25), 0.25, 1.0);
}
)");

std::string const kFullscreenVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.0, 1.0);
}
)");

std::string const kFullscreenMidDepthVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.5, 1.0);
}
)");

std::string const kSolidGreenFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)");

std::string const kSolidBlueFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 0.0, 1.0, 1.0);
}
)");

std::string const kSampleDepthFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D test_tex;
void main() {
    float d = texelFetch(test_tex, ivec2(gl_FragCoord.xy), 0).r;
    fragColor = vec4(d, d, d, 1.0);
}
)");

} // anonymous namespace

class VulkanBlitterTest : public BackendTest {
protected:
    struct Readback {
        std::vector<uint8_t> pixels;
        bool done = false;
    };

    void queueReadPixels(Handle<HwRenderTarget> rt, uint32_t w, uint32_t h, Readback& out) {
        out.pixels.assign(size_t(w) * h * 4, 0);
        out.done = false;
        PixelBufferDescriptor pbd(out.pixels.data(), out.pixels.size(),
                PixelDataFormat::RGBA, PixelDataType::UBYTE,
                [](void*, size_t, void* user) {
                    static_cast<Readback*>(user)->done = true;
                },
                &out);
        getDriverApi().readPixels(rt, 0, 0, w, h, std::move(pbd));
    }

    // Copies a single (level, layer) slice into a 1-mip 2D scratch texture before readPixels so
    // readback does not depend on VulkanReadPixels' multi-mip/multi-layer layout lookup.
    void readSliceViaScratch2D(Handle<HwTexture> tex, uint8_t level, uint8_t layer,
            uint32_t w, uint32_t h, Readback& out) {
        DriverApi& api = getDriverApi();
        auto scratch = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, w, h, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_DST | TextureUsage::BLIT_SRC));
        auto scratchRt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
                w, h, 1, 1, {{ scratch }}, {}, {}));
        api.blit(scratch, 0, 0, { 0, 0 }, tex, level, layer, { 0, 0 }, { w, h });
        queueReadPixels(scratchRt, w, h, out);
    }

    // Vulkan readPixels returns top-down rows (row 0 = top of image, row h-1 = bottom).
    static RGBA pixelAtBottomLeft(std::vector<uint8_t> const& pixels, uint32_t width,
            uint32_t height, uint32_t x, uint32_t blY) {
        uint32_t const vkRow = (height - 1) - blY;
        size_t const idx = (size_t(vkRow) * width + x) * 4;
        return { pixels[idx + 0], pixels[idx + 1], pixels[idx + 2], pixels[idx + 3] };
    }

    static void expectRgba(RGBA actual, RGBA expected, char const* label, int tolerance = 0) {
        EXPECT_NEAR(actual[0], expected[0], tolerance) << label << " R";
        EXPECT_NEAR(actual[1], expected[1], tolerance) << label << " G";
        EXPECT_NEAR(actual[2], expected[2], tolerance) << label << " B";
        EXPECT_NEAR(actual[3], expected[3], tolerance) << label << " A";
    }
};

// Verifies api.blit() with non-zero srcLevel/dstLevel, non-zero srcLayer/dstLayer, and non-zero
// origins uses vkCmdCopyImage with mip-aware Y inversion, emits at most 2 barriers, and copies the
// exact sub-rectangle with correct orientation without disturbing surrounding pixels.
TEST_F(VulkanBlitterTest, BlitNonZeroLevelLayerAndYOrientation) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanBlitter is Vulkan-specific");

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(64, 64, 0));
    api.makeCurrent(swapChain, swapChain);

    constexpr uint32_t kSrcBase = 64;
    constexpr uint32_t kDstBase = 64;
    constexpr uint8_t kSrcLevel = 1; // 32x32
    constexpr uint8_t kDstLevel = 2; // 16x16 (distinct from kSrcLevel so mip swaps fail!)
    constexpr uint8_t kSrcLayer = 2;
    constexpr uint8_t kDstLayer = 1;
    constexpr RGBA kSrcBg = { 10, 20, 30, 255 };
    constexpr RGBA kDstBg = { 40, 50, 60, 255 };
    constexpr RGBA kWrongSlice = { 200, 100, 50, 255 };

    auto srcTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 3,
            TextureFormat::RGBA8, 1, kSrcBase, kSrcBase, 4,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::BLIT_SRC));
    auto dstTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 3,
            TextureFormat::RGBA8, 1, kDstBase, kDstBase, 4,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::COLOR_ATTACHMENT |
                    TextureUsage::BLIT_DST | TextureUsage::BLIT_SRC));

    // Fill distractor layers/mips so swapping srcLevel/dstLevel or srcLayer/dstLayer fails.
    uploadSolidRgba(api, srcTex, 0, kSrcLayer, kSrcBase, kSrcBase, kWrongSlice);
    uploadSolidRgba(api, srcTex, kDstLevel, kSrcLayer, kSrcBase >> kDstLevel,
            kSrcBase >> kDstLevel, kWrongSlice);
    uploadSolidRgba(api, srcTex, kSrcLevel, kDstLayer, kSrcBase >> kSrcLevel,
            kSrcBase >> kSrcLevel, kWrongSlice);
    // Upload 4-quadrant 8x8 pattern at bottom-left (6, 4) of src mip 1 (32x32), layer 2.
    uploadQuadrantPattern(api, srcTex, kSrcLevel, kSrcLayer,
            kSrcBase >> kSrcLevel, kSrcBase >> kSrcLevel,
            /*bottomLeftX=*/6, /*bottomLeftY=*/4, /*regionW=*/8, /*regionH=*/8, kSrcBg);

    uploadSolidRgba(api, dstTex, kDstLevel, kDstLayer,
            kDstBase >> kDstLevel, kDstBase >> kDstLevel, kDstBg);
    uploadSolidRgba(api, dstTex, kSrcLevel, kDstLayer,
            kDstBase >> kSrcLevel, kDstBase >> kSrcLevel, kWrongSlice);
    uploadSolidRgba(api, dstTex, kDstLevel, kSrcLayer,
            kDstBase >> kDstLevel, kDstBase >> kDstLevel, kWrongSlice);

    // Execute all setup uploads before starting interception.
    executeCommands();

    {
        BlitterCommandInterceptor interceptor;
        api.blit(dstTex, kDstLevel, kDstLayer, { 4, 2 },
                 srcTex, kSrcLevel, kSrcLayer, { 6, 4 },
                 { 8, 8 });
        executeCommands();

        ASSERT_EQ(interceptor.copies.size(), 1u);
        EXPECT_TRUE(interceptor.blits.empty());
        ASSERT_EQ(interceptor.barriers.size(), 2u);
        EXPECT_EQ(interceptor.barriers[0].imageBarriers.size(), 2u);
        EXPECT_EQ(interceptor.barriers[1].imageBarriers.size(), 2u);

        // Partial overwrite must NOT discard old destination contents via UNDEFINED.
        for (auto const& b : interceptor.barriers[0].imageBarriers) {
            EXPECT_NE(b.oldLayout, VK_IMAGE_LAYOUT_UNDEFINED);
        }

        // Verify exact VkImageCopy subresources and Y-inverted mip offsets.
        VkImageCopy const& r = interceptor.copies[0].region;
        EXPECT_EQ(r.srcSubresource.mipLevel, kSrcLevel);
        EXPECT_EQ(r.srcSubresource.baseArrayLayer, kSrcLayer);
        EXPECT_EQ(r.dstSubresource.mipLevel, kDstLevel);
        EXPECT_EQ(r.dstSubresource.baseArrayLayer, kDstLayer);
        // srcMipHeight = 32 -> srcTop = 32 - (4 + 8) = 20
        EXPECT_EQ(r.srcOffset.x, 6);
        EXPECT_EQ(r.srcOffset.y, 20);
        // dstMipHeight = 16 -> dstTop = 16 - (2 + 8) = 6
        EXPECT_EQ(r.dstOffset.x, 4);
        EXPECT_EQ(r.dstOffset.y, 6);
        EXPECT_EQ(r.extent.width, 8u);
        EXPECT_EQ(r.extent.height, 8u);
    }

    Readback rb;
    constexpr uint32_t kDstMipW = kDstBase >> kDstLevel;
    constexpr uint32_t kDstMipH = kDstBase >> kDstLevel;
    readSliceViaScratch2D(dstTex, kDstLevel, kDstLayer, kDstMipW, kDstMipH, rb);
    flushAndWait();

    ASSERT_TRUE(rb.done);
    // Pixels outside [4, 12) x [2, 10) must remain kDstBg.
    expectRgba(pixelAtBottomLeft(rb.pixels, kDstMipW, kDstMipH, 0, 0), kDstBg, "outside (0,0)");
    expectRgba(pixelAtBottomLeft(rb.pixels, kDstMipW, kDstMipH, 15, 15), kDstBg, "outside (15,15)");
    // Four quadrants inside [4, 12) x [2, 10) must match bottom-left orientation exactly.
    expectRgba(pixelAtBottomLeft(rb.pixels, kDstMipW, kDstMipH, 5, 3), kBottomLeft, "bottom-left");
    expectRgba(pixelAtBottomLeft(rb.pixels, kDstMipW, kDstMipH, 10, 3), kBottomRight, "bottom-right");
    expectRgba(pixelAtBottomLeft(rb.pixels, kDstMipW, kDstMipH, 5, 8), kTopLeft, "top-left");
    expectRgba(pixelAtBottomLeft(rb.pixels, kDstMipW, kDstMipH, 10, 8), kTopRight, "top-right");
}

// Verifies api.resolve() with non-zero dstLevel and distinct srcLayer/dstLayer resolves the
// intended layer into the intended mip/layer target and emits at most 2 batched barriers.
TEST_F(VulkanBlitterTest, ResolveNonZeroLevelAndLayer) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanBlitter is Vulkan-specific");

    DriverApi& api = getDriverApi();
    if (api.getFeatureLevel() < FeatureLevel::FEATURE_LEVEL_2) {
        GTEST_SKIP() << "MSAA textures require feature level >= 2";
    }

    auto swapChain = addCleanup(api.createSwapChainHeadless(64, 64, 0));
    api.makeCurrent(swapChain, swapChain);

    constexpr uint32_t kSrcSize = 32;
    constexpr uint32_t kDstBase = 64;
    constexpr uint8_t kDstLevel = 1; // 32x32
    constexpr uint8_t kSrcLayer = 2;
    constexpr uint8_t kDstLayer = 3;

    auto srcMsaa = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::RGBA8, 4, kSrcSize, kSrcSize, 3,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC | TextureUsage::BLIT_DST));
    auto dstTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 2,
            TextureFormat::RGBA8, 1, kDstBase, kDstBase, 4,
            TextureUsage::SAMPLEABLE | TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_DST |
                    TextureUsage::BLIT_SRC));

    auto srcRtLayer0 = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSrcSize, kSrcSize, 4, 1, {{ srcMsaa, 0, 0 }}, {}, {}));
    auto dstRtLayer2 = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSrcSize, kSrcSize, 1, 1, {{ dstTex, kDstLevel, kSrcLayer }}, {}, {}));
    auto dstRtLayer3 = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSrcSize, kSrcSize, 1, 1, {{ dstTex, kDstLevel, kDstLayer }}, {}, {}));

    // Populate srcMsaa layer 2 with green by clearing layer 0 to green and MSAA-copying it to
    // layer 2 via api.blit() (which uses vkCmdCopyImage), then overwrite layer 0 with red.
    // Clear dst mip 1 layer 2 to magenta and layer 3 to blue.
    auto clearTarget = [&](Handle<HwRenderTarget> rt, math::double4 color) {
        RenderPassParams params = getClearColorDepthRenderPass(color);
        params.viewport = { 0, 0, kSrcSize, kSrcSize };
        api.beginRenderPass(rt, params);
        api.endRenderPass();
    };
    clearTarget(srcRtLayer0, { 0.0, 1.0, 0.0, 1.0 });
    api.blit(srcMsaa, 0, kSrcLayer, { 0, 0 }, srcMsaa, 0, 0, { 0, 0 }, { kSrcSize, kSrcSize });
    clearTarget(srcRtLayer0, { 1.0, 0.0, 0.0, 1.0 });
    clearTarget(dstRtLayer2, { 1.0, 0.0, 1.0, 1.0 });
    clearTarget(dstRtLayer3, { 0.0, 0.0, 1.0, 1.0 });
    executeCommands();

    {
        BlitterCommandInterceptor interceptor;
        api.resolve(dstTex, kDstLevel, kDstLayer, srcMsaa, 0, kSrcLayer);
        executeCommands();

        ASSERT_EQ(interceptor.resolves.size(), 1u);
        ASSERT_EQ(interceptor.barriers.size(), 2u);
        EXPECT_EQ(interceptor.barriers[0].imageBarriers.size(), 2u);
        EXPECT_EQ(interceptor.barriers[1].imageBarriers.size(), 2u);

        // Full overwrite of dst subresource should use UNDEFINED oldLayout.
        EXPECT_EQ(interceptor.barriers[0].imageBarriers[1].oldLayout, VK_IMAGE_LAYOUT_UNDEFINED);

        VkImageResolve const& r = interceptor.resolves[0].region;
        EXPECT_EQ(r.srcSubresource.mipLevel, 0u);
        EXPECT_EQ(r.srcSubresource.baseArrayLayer, kSrcLayer);
        EXPECT_EQ(r.dstSubresource.mipLevel, kDstLevel);
        EXPECT_EQ(r.dstSubresource.baseArrayLayer, kDstLayer);
    }

    Readback rbDst3, rbDst2;
    readSliceViaScratch2D(dstTex, kDstLevel, kDstLayer, kSrcSize, kSrcSize, rbDst3);
    readSliceViaScratch2D(dstTex, kDstLevel, kSrcLayer, kSrcSize, kSrcSize, rbDst2);
    flushAndWait();

    ASSERT_TRUE(rbDst3.done);
    ASSERT_TRUE(rbDst2.done);
    expectRgba(pixelAtBottomLeft(rbDst3.pixels, kSrcSize, kSrcSize, 16, 16), { 0, 255, 0, 255 },
            "resolved dst layer 3");
    expectRgba(pixelAtBottomLeft(rbDst2.pixels, kSrcSize, kSrcSize, 16, 16), { 255, 0, 255, 255 },
            "untouched dst layer 2");
}

// Verifies api.blit() on DEPTH32F and DEPTH24_STENCIL8 uses vkCmdCopyImage with all required
// format aspects, emits at most 2 barriers, and preserves exact depth (and stencil) values.
TEST_F(VulkanBlitterTest, BlitDepthFormatsUseCopyImageAndTwoBarriers) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanBlitter is Vulkan-specific");

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(64, 64, 0));
    api.makeCurrent(swapChain, swapChain);

    constexpr uint32_t kSize = 64;
    TrianglePrimitive triangle(api);

    Shader depthWriteShader(api, *mCleanup, ShaderConfig{
        .vertexShader = kCenterVertexShader,
        .fragmentShader = kSolidGreenFragmentShader,
        .uniforms = {},
    });
    Shader fullscreenBlueAtMidDepthShader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenMidDepthVertexShader,
        .fragmentShader = kSolidBlueFragmentShader,
        .uniforms = {},
    });
    Shader fullscreenGreenShader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenVertexShader,
        .fragmentShader = kSolidGreenFragmentShader,
        .uniforms = {},
    });
    SamplerInterfaceBlock::SamplerInfo const depthSamplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader sampleDepthShader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenVertexShader,
        .fragmentShader = kSampleDepthFragmentShader,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, depthSamplerInfo }},
    });

    // 1. DEPTH32F: verify vkCmdCopyImage + 2 barriers + sampled depth readback.
    {
        ASSERT_TRUE(api.isDepthStencilBlitSupported(TextureFormat::DEPTH32F));

        auto srcDepth = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::DEPTH32F, 1, kSize, kSize, 1,
                TextureUsage::DEPTH_ATTACHMENT | TextureUsage::BLIT_SRC));
        auto dstDepth = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::DEPTH32F, 1, kSize, kSize, 1,
                TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE |
                        TextureUsage::BLIT_DST));
        auto colorOut = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, kSize, kSize, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));

        auto srcRt = addCleanup(api.createRenderTarget(TargetBufferFlags::DEPTH,
                kSize, kSize, 1, 1, {}, { srcDepth }, {}));
        auto outRt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
                kSize, kSize, 1, 1, {{ colorOut }}, {}, {}));

        PipelineState depthPs = getColorWritePipelineState();
        depthPs.rasterState.colorWrite = false;
        depthPs.rasterState.depthWrite = true;
        depthPs.rasterState.depthFunc = RasterState::DepthFunc::A;
        depthPs.rasterState.culling = CullingMode::NONE;
        depthWriteShader.addProgramToPipelineState(depthPs);
        depthPs.primitiveType = PrimitiveType::TRIANGLES;
        depthPs.vertexBufferInfo = triangle.getVertexBufferInfo();

        RenderPassParams depthPass = {};
        depthPass.flags.clear = TargetBufferFlags::DEPTH;
        depthPass.flags.discardStart = TargetBufferFlags::DEPTH;
        depthPass.flags.discardEnd = TargetBufferFlags::NONE;
        depthPass.clearDepth = 1.0;
        depthPass.viewport = { 0, 0, kSize, kSize };

        api.beginRenderPass(srcRt, depthPass);
        api.bindPipeline(depthPs);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        executeCommands();

        {
            BlitterCommandInterceptor interceptor;
            api.blit(dstDepth, 0, 0, { 0, 0 }, srcDepth, 0, 0, { 0, 0 }, { kSize, kSize });
            executeCommands();

            ASSERT_EQ(interceptor.copies.size(), 1u) << "DEPTH32F";
            EXPECT_TRUE(interceptor.blits.empty()) << "DEPTH32F";
            EXPECT_EQ(interceptor.barriers.size(), 2u) << "DEPTH32F";
            EXPECT_EQ(interceptor.copies[0].region.srcSubresource.aspectMask,
                    VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT)) << "DEPTH32F";
            EXPECT_EQ(interceptor.copies[0].region.dstSubresource.aspectMask,
                    VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT)) << "DEPTH32F";
            EXPECT_EQ(interceptor.barriers[0].imageBarriers[1].oldLayout,
                    VK_IMAGE_LAYOUT_UNDEFINED) << "DEPTH32F";
        }

        // Sample dstDepth into colorOut and verify center (0.25 -> ~64) vs corner (1.0 -> 255).
        PipelineState samplePs = getColorWritePipelineState();
        samplePs.rasterState.culling = CullingMode::NONE;
        sampleDepthShader.addProgramToPipelineState(samplePs);
        samplePs.primitiveType = PrimitiveType::TRIANGLES;
        samplePs.vertexBufferInfo = triangle.getVertexBufferInfo();

        auto ds = sampleDepthShader.createDescriptorSet(api);
        api.updateDescriptorSetTexture(ds, 0, dstDepth, SamplerParams{
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST,
        });

        RenderPassParams outPass = getClearColorDepthRenderPass({ 0.0, 0.0, 0.0, 1.0 });
        outPass.viewport = { 0, 0, kSize, kSize };
        api.beginRenderPass(outRt, outPass);
        api.bindDescriptorSet(ds, 0, {});
        api.bindPipeline(samplePs);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();

        Readback rb;
        queueReadPixels(outRt, kSize, kSize, rb);
        flushAndWait();

        ASSERT_TRUE(rb.done) << "DEPTH32F";
        expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, kSize / 2, kSize / 2),
                { 64, 64, 64, 255 }, "DEPTH32F center", /*tolerance=*/2);
        expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, 0, 0),
                { 255, 255, 255, 255 }, "DEPTH32F corner", /*tolerance=*/2);
    }

    // 2. DEPTH24_STENCIL8: verify vkCmdCopyImage copies both depth and stencil aspects by testing
    // them in a subsequent depth+stencil render pass (without sampling a combined DS image view).
    if (api.isDepthStencilBlitSupported(TextureFormat::DEPTH24_STENCIL8)) {
        constexpr uint8_t kStencilRef = 0x5A;
        constexpr VkImageAspectFlags kDepthStencilAspect =
                VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;

        auto srcDs = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::DEPTH24_STENCIL8, 1, kSize, kSize, 1,
                TextureUsage::DEPTH_ATTACHMENT | TextureUsage::STENCIL_ATTACHMENT |
                        TextureUsage::BLIT_SRC));
        auto dstDs = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::DEPTH24_STENCIL8, 1, kSize, kSize, 1,
                TextureUsage::DEPTH_ATTACHMENT | TextureUsage::STENCIL_ATTACHMENT |
                        TextureUsage::BLIT_DST));
        auto colorOut = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, kSize, kSize, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));

        auto srcRt = addCleanup(api.createRenderTarget(
                TargetBufferFlags::DEPTH | TargetBufferFlags::STENCIL,
                kSize, kSize, 1, 1, {}, { srcDs }, { srcDs }));
        auto verifyRt = addCleanup(api.createRenderTarget(
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH | TargetBufferFlags::STENCIL,
                kSize, kSize, 1, 1, {{ colorOut }}, { dstDs }, { dstDs }));

        // Write z = 0.25 and stencil = kStencilRef to the center region; corners keep z = 1, s = 0.
        PipelineState writePs = getColorWritePipelineState();
        writePs.rasterState.colorWrite = false;
        writePs.rasterState.depthWrite = true;
        writePs.rasterState.depthFunc = RasterState::DepthFunc::A;
        writePs.rasterState.culling = CullingMode::NONE;
        writePs.stencilState.stencilWrite = true;
        writePs.stencilState.front.stencilFunc = StencilState::StencilFunction::A;
        writePs.stencilState.front.stencilOpDepthStencilPass = StencilOperation::REPLACE;
        writePs.stencilState.front.ref = kStencilRef;
        writePs.stencilState.front.writeMask = 0xFF;
        writePs.stencilState.back = writePs.stencilState.front;
        depthWriteShader.addProgramToPipelineState(writePs);
        writePs.primitiveType = PrimitiveType::TRIANGLES;
        writePs.vertexBufferInfo = triangle.getVertexBufferInfo();

        RenderPassParams srcPass = {};
        srcPass.flags.clear = TargetBufferFlags::DEPTH | TargetBufferFlags::STENCIL;
        srcPass.flags.discardStart = TargetBufferFlags::DEPTH | TargetBufferFlags::STENCIL;
        srcPass.flags.discardEnd = TargetBufferFlags::NONE;
        srcPass.clearDepth = 1.0;
        srcPass.clearStencil = 0;
        srcPass.viewport = { 0, 0, kSize, kSize };

        api.beginRenderPass(srcRt, srcPass);
        api.bindPipeline(writePs);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        executeCommands();

        {
            BlitterCommandInterceptor interceptor;
            api.blit(dstDs, 0, 0, { 0, 0 }, srcDs, 0, 0, { 0, 0 }, { kSize, kSize });
            executeCommands();

            ASSERT_EQ(interceptor.copies.size(), 1u) << "DEPTH24_STENCIL8";
            EXPECT_TRUE(interceptor.blits.empty()) << "DEPTH24_STENCIL8";
            EXPECT_EQ(interceptor.barriers.size(), 2u) << "DEPTH24_STENCIL8";
            EXPECT_EQ(interceptor.copies[0].region.srcSubresource.aspectMask, kDepthStencilAspect)
                    << "DEPTH24_STENCIL8";
            EXPECT_EQ(interceptor.copies[0].region.dstSubresource.aspectMask, kDepthStencilAspect)
                    << "DEPTH24_STENCIL8";
            EXPECT_EQ(interceptor.barriers[0].imageBarriers[1].oldLayout,
                    VK_IMAGE_LAYOUT_UNDEFINED) << "DEPTH24_STENCIL8";
        }

        // Load dstDs into verifyRt:
        // Draw 1: fullscreen blue at z = 0.5 with depthFunc = L (passes corner z=1.0, fails center z=0.25).
        // Draw 2: fullscreen green with stencilFunc = E (ref = kStencilRef) (passes center, fails corner).
        PipelineState depthTestPs = getColorWritePipelineState();
        depthTestPs.rasterState.culling = CullingMode::NONE;
        depthTestPs.rasterState.depthWrite = false;
        depthTestPs.rasterState.depthFunc = RasterState::DepthFunc::L;
        fullscreenBlueAtMidDepthShader.addProgramToPipelineState(depthTestPs);
        depthTestPs.primitiveType = PrimitiveType::TRIANGLES;
        depthTestPs.vertexBufferInfo = triangle.getVertexBufferInfo();

        PipelineState stencilTestPs = getColorWritePipelineState();
        stencilTestPs.rasterState.culling = CullingMode::NONE;
        stencilTestPs.rasterState.depthWrite = false;
        stencilTestPs.rasterState.depthFunc = RasterState::DepthFunc::A;
        stencilTestPs.stencilState.stencilWrite = false;
        stencilTestPs.stencilState.front.stencilFunc = StencilState::StencilFunction::E;
        stencilTestPs.stencilState.front.ref = kStencilRef;
        stencilTestPs.stencilState.front.readMask = 0xFF;
        stencilTestPs.stencilState.back = stencilTestPs.stencilState.front;
        fullscreenGreenShader.addProgramToPipelineState(stencilTestPs);
        stencilTestPs.primitiveType = PrimitiveType::TRIANGLES;
        stencilTestPs.vertexBufferInfo = triangle.getVertexBufferInfo();

        RenderPassParams verifyPass = {};
        verifyPass.flags.clear = TargetBufferFlags::COLOR0;
        verifyPass.flags.discardStart = TargetBufferFlags::COLOR0;
        verifyPass.flags.discardEnd = TargetBufferFlags::DEPTH | TargetBufferFlags::STENCIL;
        verifyPass.clearColor = { 0.0, 0.0, 0.0, 1.0 };
        verifyPass.viewport = { 0, 0, kSize, kSize };

        api.beginRenderPass(verifyRt, verifyPass);
        api.bindPipeline(depthTestPs);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.bindPipeline(stencilTestPs);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();

        Readback rb;
        queueReadPixels(verifyRt, kSize, kSize, rb);
        flushAndWait();

        ASSERT_TRUE(rb.done) << "DEPTH24_STENCIL8";
        expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, kSize / 2, kSize / 2),
                { 0, 255, 0, 255 }, "DEPTH24_STENCIL8 center (depth+stencil copied)");
        expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, 0, 0),
                { 0, 0, 255, 255 }, "DEPTH24_STENCIL8 corner (depth=1, stencil=0)");
    }
}

// Verifies api.blitDEPRECATED() routes 1:1 same-format copies to vkCmdCopyImage while keeping
// scaled copies and format-mismatched copies (e.g. RGBA8 -> SRGB8_A8) on vkCmdBlitImage.
TEST_F(VulkanBlitterTest, BlitDeprecatedRoutesCopyVsBlit) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanBlitter is Vulkan-specific");

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(64, 64, 0));
    api.makeCurrent(swapChain, swapChain);

    constexpr uint32_t kSize = 32;
    constexpr uint32_t kScaledSize = 64;

    auto srcTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::COLOR_ATTACHMENT |
                    TextureUsage::BLIT_SRC));
    auto dstSameFmt = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_DST |
                    TextureUsage::BLIT_SRC));
    auto dstScaled = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kScaledSize, kScaledSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_DST |
                    TextureUsage::BLIT_SRC));
    auto dstSrgb = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::SRGB8_A8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_DST |
                    TextureUsage::BLIT_SRC));

    auto srcRt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSize, kSize, 1, 1, {{ srcTex }}, {}, {}));
    auto dstSameRt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSize, kSize, 1, 1, {{ dstSameFmt }}, {}, {}));
    auto dstScaledRt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kScaledSize, kScaledSize, 1, 1, {{ dstScaled }}, {}, {}));
    auto dstSrgbRt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSize, kSize, 1, 1, {{ dstSrgb }}, {}, {}));

    uploadQuadrantPattern(api, srcTex, 0, 0, kSize, kSize, 0, 0, kSize, kSize, { 0, 0, 0, 255 });
    executeCommands();

    // 1. 1:1 same-format -> vkCmdCopyImage + 2 batched barriers.
    {
        BlitterCommandInterceptor interceptor;
        api.blitDEPRECATED(TargetBufferFlags::COLOR0,
                dstSameRt, { 0, 0, kSize, kSize },
                srcRt, { 0, 0, kSize, kSize },
                SamplerMagFilter::LINEAR);
        executeCommands();

        ASSERT_EQ(interceptor.copies.size(), 1u);
        EXPECT_TRUE(interceptor.blits.empty());
        ASSERT_EQ(interceptor.barriers.size(), 2u);
        EXPECT_EQ(interceptor.barriers[0].imageBarriers[1].oldLayout, VK_IMAGE_LAYOUT_UNDEFINED);
    }

    // 2. Scaled copy -> stays on vkCmdBlitImage + 2 batched barriers.
    {
        BlitterCommandInterceptor interceptor;
        api.blitDEPRECATED(TargetBufferFlags::COLOR0,
                dstScaledRt, { 0, 0, kScaledSize, kScaledSize },
                srcRt, { 0, 0, kSize, kSize },
                SamplerMagFilter::LINEAR);
        executeCommands();

        EXPECT_TRUE(interceptor.copies.empty());
        ASSERT_EQ(interceptor.blits.size(), 1u);
        ASSERT_EQ(interceptor.barriers.size(), 2u);
    }

    // 3. 1:1 format mismatch (RGBA8 -> SRGB8_A8) -> stays on vkCmdBlitImage so sRGB encoding runs.
    uploadSolidRgba(api, srcTex, 0, 0, kSize, kSize, { 128, 128, 128, 255 });
    executeCommands();
    {
        BlitterCommandInterceptor interceptor;
        api.blitDEPRECATED(TargetBufferFlags::COLOR0,
                dstSrgbRt, { 0, 0, kSize, kSize },
                srcRt, { 0, 0, kSize, kSize },
                SamplerMagFilter::NEAREST);
        executeCommands();

        EXPECT_TRUE(interceptor.copies.empty());
        ASSERT_EQ(interceptor.blits.size(), 1u);
        ASSERT_EQ(interceptor.barriers.size(), 2u);
    }

    Readback rbSame, rbSrgb;
    queueReadPixels(dstSameRt, kSize, kSize, rbSame);
    queueReadPixels(dstSrgbRt, kSize, kSize, rbSrgb);
    flushAndWait();

    ASSERT_TRUE(rbSame.done);
    ASSERT_TRUE(rbSrgb.done);
    expectRgba(pixelAtBottomLeft(rbSame.pixels, kSize, kSize, 4, 4), kBottomLeft,
            "1:1 bottom-left");
    expectRgba(pixelAtBottomLeft(rbSame.pixels, kSize, kSize, 24, 4), kBottomRight,
            "1:1 bottom-right");
    expectRgba(pixelAtBottomLeft(rbSame.pixels, kSize, kSize, 4, 24), kTopLeft,
            "1:1 top-left");
    expectRgba(pixelAtBottomLeft(rbSame.pixels, kSize, kSize, 24, 24), kTopRight,
            "1:1 top-right");

    // Linear 128/255 (~0.502) encoded to sRGB is ~188 (certainly not raw 128).
    RGBA const srgbPx = pixelAtBottomLeft(rbSrgb.pixels, kSize, kSize, 16, 16);
    EXPECT_NEAR(srgbPx[0], 188, 3);
    EXPECT_NEAR(srgbPx[1], 188, 3);
    EXPECT_NEAR(srgbPx[2], 188, 3);
}

// Verifies 1:1 blitDEPRECATED() targeting the default swapchain render target routes to
// vkCmdCopyImage when formats match (RGBA8 -> linear headless swapchain) and copies exact pixels.
TEST_F(VulkanBlitterTest, BlitDeprecatedToSwapChainUsesCopyImage) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanBlitter is Vulkan-specific");

    DriverApi& api = getDriverApi();
    constexpr uint32_t kSize = 32;
    auto swapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, 0));
    api.makeCurrent(swapChain, swapChain);
    auto defaultRt = addCleanup(api.createDefaultRenderTarget());

    auto srcTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::COLOR_ATTACHMENT |
                    TextureUsage::BLIT_SRC));
    auto srcRt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSize, kSize, 1, 1, {{ srcTex }}, {}, {}));

    uploadQuadrantPattern(api, srcTex, 0, 0, kSize, kSize, 0, 0, kSize, kSize, { 0, 0, 0, 255 });
    executeCommands();

    {
        BlitterCommandInterceptor interceptor;
        api.blitDEPRECATED(TargetBufferFlags::COLOR0,
                defaultRt, { 0, 0, kSize, kSize },
                srcRt, { 0, 0, kSize, kSize },
                SamplerMagFilter::LINEAR);
        executeCommands();

        ASSERT_EQ(interceptor.copies.size(), 1u);
        EXPECT_TRUE(interceptor.blits.empty());
        ASSERT_EQ(interceptor.barriers.size(), 2u);
        EXPECT_EQ(interceptor.barriers[0].imageBarriers[1].oldLayout, VK_IMAGE_LAYOUT_UNDEFINED);
    }

    Readback rb;
    queueReadPixels(defaultRt, kSize, kSize, rb);
    api.commit(swapChain);
    flushAndWait();

    ASSERT_TRUE(rb.done);
    expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, 4, 4), kBottomLeft, "swapchain BL");
    expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, 24, 4), kBottomRight, "swapchain BR");
    expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, 4, 24), kTopLeft, "swapchain TL");
    expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, 24, 24), kTopRight, "swapchain TR");
}

// Verifies non-overlapping same-subresource self-copy via api.blit() and self-blit via
// api.blitDEPRECATED() transition the single subresource to VK_IMAGE_LAYOUT_GENERAL with transfer
// access masks, emit 2 barriers, and produce exact pixels.
TEST_F(VulkanBlitterTest, SameSubresourceSelfCopyAndSelfBlitUseGeneralLayout) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanBlitter is Vulkan-specific");

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(64, 64, 0));
    api.makeCurrent(swapChain, swapChain);

    constexpr uint32_t kSize = 32;
    constexpr RGBA kBg = { 15, 25, 35, 255 };

    auto tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::COLOR_ATTACHMENT |
                    TextureUsage::BLIT_SRC | TextureUsage::BLIT_DST));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSize, kSize, 1, 1, {{ tex }}, {}, {}));

    // Place a 16x16 quadrant pattern at bottom-left (0, 0).
    uploadQuadrantPattern(api, tex, 0, 0, kSize, kSize, 0, 0, 16, 16, kBg);
    executeCommands();

    // 1. Self-copy via api.blit() from (0, 0) to non-overlapping (16, 8).
    {
        BlitterCommandInterceptor interceptor;
        api.blit(tex, 0, 0, { 16, 8 }, tex, 0, 0, { 0, 0 }, { 16, 16 });
        executeCommands();

        ASSERT_EQ(interceptor.copies.size(), 1u);
        EXPECT_TRUE(interceptor.blits.empty());
        EXPECT_EQ(interceptor.copies[0].srcLayout, VK_IMAGE_LAYOUT_GENERAL);
        EXPECT_EQ(interceptor.copies[0].dstLayout, VK_IMAGE_LAYOUT_GENERAL);
        ASSERT_EQ(interceptor.barriers.size(), 2u);
        ASSERT_EQ(interceptor.barriers[0].imageBarriers.size(), 1u);
        ASSERT_EQ(interceptor.barriers[1].imageBarriers.size(), 1u);
        EXPECT_EQ(interceptor.barriers[0].imageBarriers[0].newLayout, VK_IMAGE_LAYOUT_GENERAL);
        EXPECT_EQ(interceptor.barriers[0].dstStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT);
        EXPECT_EQ(interceptor.barriers[0].imageBarriers[0].dstAccessMask,
                VkAccessFlags(VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT));
        EXPECT_EQ(interceptor.barriers[1].imageBarriers[0].oldLayout, VK_IMAGE_LAYOUT_GENERAL);
        EXPECT_EQ(interceptor.barriers[1].srcStageMask, VK_PIPELINE_STAGE_TRANSFER_BIT);
        EXPECT_EQ(interceptor.barriers[1].imageBarriers[0].srcAccessMask,
                VkAccessFlags(VK_ACCESS_TRANSFER_WRITE_BIT));
    }

    // 2. Scaled non-overlapping self-blit via api.blitDEPRECATED(): copy 8x8 at (0, 0) -> 16x16 at
    // (0, 16) so it exercises blitFast's same-subresource GENERAL path.
    {
        BlitterCommandInterceptor interceptor;
        api.blitDEPRECATED(TargetBufferFlags::COLOR0,
                rt, { 0, 16, 16, 16 },
                rt, { 0, 0, 8, 8 },
                SamplerMagFilter::NEAREST);
        executeCommands();

        EXPECT_TRUE(interceptor.copies.empty());
        ASSERT_EQ(interceptor.blits.size(), 1u);
        EXPECT_EQ(interceptor.blits[0].srcLayout, VK_IMAGE_LAYOUT_GENERAL);
        EXPECT_EQ(interceptor.blits[0].dstLayout, VK_IMAGE_LAYOUT_GENERAL);
        ASSERT_EQ(interceptor.barriers.size(), 2u);
        ASSERT_EQ(interceptor.barriers[0].imageBarriers.size(), 1u);
        ASSERT_EQ(interceptor.barriers[1].imageBarriers.size(), 1u);
    }

    Readback rb;
    queueReadPixels(rt, kSize, kSize, rb);
    flushAndWait();

    ASSERT_TRUE(rb.done);
    // Copied 16x16 region at (16, 8) must have all four quadrants in exact bottom-left order.
    expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, 20, 12), kBottomLeft, "self-copy BL");
    expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, 28, 12), kBottomRight, "self-copy BR");
    expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, 20, 20), kTopLeft, "self-copy TL");
    expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, 28, 20), kTopRight, "self-copy TR");
    // Scaled self-blit copied (0, 0) 8x8 (which is entirely kBottomLeft) to (0, 16) 16x16.
    expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, 8, 24), kBottomLeft, "self-blit scaled");
}

// Verifies 3D texture slice copies via api.blit() use baseArrayLayer = 0 and offset.z = slice,
// and do NOT discard sibling slices via VK_IMAGE_LAYOUT_UNDEFINED.
TEST_F(VulkanBlitterTest, Blit3DTextureSlicePreservesOtherSlices) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanBlitter is Vulkan-specific");

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(64, 64, 0));
    api.makeCurrent(swapChain, swapChain);

    constexpr uint32_t kSize = 16;
    constexpr uint32_t kDepth = 4;
    constexpr RGBA kSliceColors[kDepth] = {
        { 255,   0,   0, 255 },
        {   0, 255,   0, 255 },
        {   0,   0, 255, 255 },
        { 255, 255,   0, 255 },
    };
    constexpr RGBA kNewSlice1 = { 0, 255, 255, 255 };

    auto tex3d = addCleanup(api.createTexture(SamplerType::SAMPLER_3D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, kDepth,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::BLIT_SRC |
                    TextureUsage::BLIT_DST));
    auto scratch2d = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::COLOR_ATTACHMENT |
                    TextureUsage::BLIT_SRC | TextureUsage::BLIT_DST));
    auto scratchRt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSize, kSize, 1, 1, {{ scratch2d }}, {}, {}));

    for (uint32_t z = 0; z < kDepth; ++z) {
        uploadSolidRgba(api, tex3d, 0, z, kSize, kSize, kSliceColors[z]);
    }
    uploadSolidRgba(api, scratch2d, 0, 0, kSize, kSize, kNewSlice1);
    executeCommands();

    // Copy 2D -> 3D slice 1: must NOT use UNDEFINED on tex3d because depth == 4 > 1.
    {
        BlitterCommandInterceptor interceptor;
        api.blit(tex3d, 0, /*dstLayer=*/1, { 0, 0 }, scratch2d, 0, 0, { 0, 0 }, { kSize, kSize });
        executeCommands();

        ASSERT_EQ(interceptor.copies.size(), 1u);
        VkImageCopy const& r = interceptor.copies[0].region;
        EXPECT_EQ(r.dstSubresource.baseArrayLayer, 0u);
        EXPECT_EQ(r.dstOffset.z, 1);
        ASSERT_EQ(interceptor.barriers.size(), 2u);
        EXPECT_NE(interceptor.barriers[0].imageBarriers[1].oldLayout, VK_IMAGE_LAYOUT_UNDEFINED);
    }

    // Copy 3D slice 2 -> 2D and verify slice 2 is still blue (untouched by writing slice 1).
    {
        BlitterCommandInterceptor interceptor;
        api.blit(scratch2d, 0, 0, { 0, 0 }, tex3d, 0, /*srcLayer=*/2, { 0, 0 }, { kSize, kSize });
        executeCommands();

        ASSERT_EQ(interceptor.copies.size(), 1u);
        EXPECT_EQ(interceptor.copies[0].region.srcSubresource.baseArrayLayer, 0u);
        EXPECT_EQ(interceptor.copies[0].region.srcOffset.z, 2);
    }

    Readback rbSlice2;
    queueReadPixels(scratchRt, kSize, kSize, rbSlice2);
    flushAndWait();
    ASSERT_TRUE(rbSlice2.done);
    expectRgba(pixelAtBottomLeft(rbSlice2.pixels, kSize, kSize, 8, 8), kSliceColors[2],
            "3D slice 2");

    // Copy 3D slice 1 -> 2D and verify slice 1 received kNewSlice1.
    api.blit(scratch2d, 0, 0, { 0, 0 }, tex3d, 0, /*srcLayer=*/1, { 0, 0 }, { kSize, kSize });
    Readback rbSlice1;
    queueReadPixels(scratchRt, kSize, kSize, rbSlice1);
    flushAndWait();
    ASSERT_TRUE(rbSlice1.done);
    expectRgba(pixelAtBottomLeft(rbSlice1.pixels, kSize, kSize, 8, 8), kNewSlice1, "3D slice 1");
}

// Verifies full-subresource UNDEFINED overwrite preserves write access masks for WAW safety
// when dst was in COLOR_ATTACHMENT, and uses srcAccessMask == 0 for read-only FRAG_READ.
TEST_F(VulkanBlitterTest, FullOverwriteBarrierAccessMasks) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanBlitter is Vulkan-specific");

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(64, 64, 0));
    api.makeCurrent(swapChain, swapChain);

    constexpr uint32_t kSize = 16;

    auto srcTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::BLIT_SRC));
    // Non-sampleable color attachment stays in COLOR_ATTACHMENT layout after render pass.
    auto dstAttachOnly = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_DST));
    // Sampleable texture is in FRAG_READ layout.
    auto dstSampleable = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::BLIT_DST));

    uploadSolidRgba(api, srcTex, 0, 0, kSize, kSize, { 12, 34, 56, 255 });
    executeCommands();

    {
        BlitterCommandInterceptor interceptor;
        api.blit(dstAttachOnly, 0, 0, { 0, 0 }, srcTex, 0, 0, { 0, 0 }, { kSize, kSize });
        executeCommands();

        ASSERT_EQ(interceptor.barriers.size(), 2u);
        ASSERT_EQ(interceptor.barriers[0].imageBarriers.size(), 2u);
        VkImageMemoryBarrier const& dstBarrier = interceptor.barriers[0].imageBarriers[1];
        EXPECT_EQ(dstBarrier.oldLayout, VK_IMAGE_LAYOUT_UNDEFINED);
        EXPECT_EQ(dstBarrier.srcAccessMask,
                VkAccessFlags(VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT));
    }

    {
        BlitterCommandInterceptor interceptor;
        api.blit(dstSampleable, 0, 0, { 0, 0 }, srcTex, 0, 0, { 0, 0 }, { kSize, kSize });
        executeCommands();

        ASSERT_EQ(interceptor.barriers.size(), 2u);
        ASSERT_EQ(interceptor.barriers[0].imageBarriers.size(), 2u);
        VkImageMemoryBarrier const& dstBarrier = interceptor.barriers[0].imageBarriers[1];
        EXPECT_EQ(dstBarrier.oldLayout, VK_IMAGE_LAYOUT_UNDEFINED);
        EXPECT_EQ(dstBarrier.srcAccessMask, 0u);
    }
}

// Verifies identical same-subresource self-copy/self-blit and empty rects are no-ops emitting
// zero Vulkan copy/blit/barrier commands, while distinct overlapping self-copies are rejected.
TEST_F(VulkanBlitterTest, IdenticalAndOverlappingSelfCopyHandling) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanBlitter is Vulkan-specific");

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(64, 64, 0));
    api.makeCurrent(swapChain, swapChain);

    constexpr uint32_t kSize = 32;
    constexpr RGBA kFill = { 12, 34, 56, 255 };

    auto tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::COLOR_ATTACHMENT |
                    TextureUsage::BLIT_SRC | TextureUsage::BLIT_DST));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0,
            kSize, kSize, 1, 1, {{ tex }}, {}, {}));

    uploadSolidRgba(api, tex, 0, 0, kSize, kSize, kFill);
    executeCommands();

    // 1. Identical self-copy via api.blit() is a no-op (0 copies, 0 barriers).
    {
        BlitterCommandInterceptor interceptor;
        api.blit(tex, 0, 0, { 4, 4 }, tex, 0, 0, { 4, 4 }, { 16, 16 });
        executeCommands();

        EXPECT_TRUE(interceptor.copies.empty());
        EXPECT_TRUE(interceptor.blits.empty());
        EXPECT_TRUE(interceptor.barriers.empty());
    }

    // 2. Identical self-blit via api.blitDEPRECATED() is a no-op (0 copies, 0 blits, 0 barriers).
    {
        BlitterCommandInterceptor interceptor;
        api.blitDEPRECATED(TargetBufferFlags::COLOR0,
                rt, { 0, 0, kSize, kSize },
                rt, { 0, 0, kSize, kSize },
                SamplerMagFilter::NEAREST);
        executeCommands();

        EXPECT_TRUE(interceptor.copies.empty());
        EXPECT_TRUE(interceptor.blits.empty());
        EXPECT_TRUE(interceptor.barriers.empty());
    }

    // 3. Empty rect via api.blitDEPRECATED() is a no-op.
    {
        BlitterCommandInterceptor interceptor;
        api.blitDEPRECATED(TargetBufferFlags::COLOR0,
                rt, { 0, 0, 0, 0 },
                rt, { 0, 0, 0, 0 },
                SamplerMagFilter::NEAREST);
        executeCommands();

        EXPECT_TRUE(interceptor.copies.empty());
        EXPECT_TRUE(interceptor.blits.empty());
        EXPECT_TRUE(interceptor.barriers.empty());
    }

    // 4. Overlapping distinct self-copy on the same subresource must be rejected.
#ifdef __EXCEPTIONS
    {
        BlitterCommandInterceptor interceptor;
        api.blit(tex, 0, 0, { 8, 8 }, tex, 0, 0, { 0, 0 }, { 16, 16 });
        EXPECT_THROW(executeCommands(), utils::PreconditionPanic);
        EXPECT_TRUE(interceptor.copies.empty());
    }
    // Out-of-range level, layer, and origin+size preconditions in api.blit().
    {
        api.blit(tex, /*dstLevel=*/1, 0, { 0, 0 }, tex, 0, 0, { 0, 0 }, { 4, 4 });
        EXPECT_THROW(executeCommands(), utils::PreconditionPanic);
    }
    {
        api.blit(tex, 0, /*dstLayer=*/1, { 0, 0 }, tex, 0, 0, { 0, 0 }, { 4, 4 });
        EXPECT_THROW(executeCommands(), utils::PreconditionPanic);
    }
    {
        api.blit(tex, 0, 0, { 24, 0 }, tex, 0, 0, { 0, 0 }, { 16, 16 });
        EXPECT_THROW(executeCommands(), utils::PreconditionPanic);
    }
#endif

    // Verify original texture contents remain intact after the no-ops and rejected calls.
    Readback rb;
    queueReadPixels(rt, kSize, kSize, rb);
    flushAndWait();
    ASSERT_TRUE(rb.done);
    expectRgba(pixelAtBottomLeft(rb.pixels, kSize, kSize, 8, 8), kFill, "intact after no-op");
}

} // namespace test
