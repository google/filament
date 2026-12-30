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
#include "DataReshaper.h"
#include "Lifetimes.h"
#include "Shader.h"
#include "Skip.h"
#include "TrianglePrimitive.h"

#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanReadPixels.h"

#include <private/filament/SamplerInterfaceBlock.h>

#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PixelBufferDescriptor.h>

#include <bluevk/BlueVK.h>

#include <math/half.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

namespace test {

using namespace filament;
using namespace filament::backend;

namespace {

constexpr uint8_t kSentinel = 0xA5;

struct ReadbackBuffer {
    std::vector<uint8_t> bytes;
    bool done = false;
};

void queueReadTexture(DriverApi& api, TextureHandle texture, uint8_t level, uint16_t layer,
        uint32_t width, uint32_t height, PixelDataFormat format, PixelDataType type,
        ReadbackBuffer& out) {
    size_t const bpp = PixelBufferDescriptor::computePixelSize(format, type);
    out.bytes.assign(size_t(width) * height * bpp, 0);
    out.done = false;
    PixelBufferDescriptor pbd(out.bytes.data(), out.bytes.size(), format, type, 1, 0, 0, width,
            [](void*, size_t, void* user) { static_cast<ReadbackBuffer*>(user)->done = true; },
            &out);
    api.readTexture(texture, level, layer, 0, 0, width, height, std::move(pbd));
}

// Tracks vkCmdCopyBufferToImage / vkCmdBlitImage calls on the current BlueVK dispatch table.
struct VkCmdTracker {
    PFN_vkCmdCopyBufferToImage origCopy = nullptr;
    PFN_vkCmdBlitImage origBlit = nullptr;
    static inline int copyCalls = 0;
    static inline int blitCalls = 0;

    static VKAPI_ATTR void VKAPI_CALL hookCopy(VkCommandBuffer commandBuffer, VkBuffer srcBuffer,
            VkImage dstImage, VkImageLayout dstImageLayout, uint32_t regionCount,
            VkBufferImageCopy const* pRegions) {
        ++copyCalls;
        sInstance->origCopy(commandBuffer, srcBuffer, dstImage, dstImageLayout, regionCount,
                pRegions);
    }

    static VKAPI_ATTR void VKAPI_CALL hookBlit(VkCommandBuffer commandBuffer, VkImage srcImage,
            VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout,
            uint32_t regionCount, VkImageBlit const* pRegions, VkFilter filter) {
        ++blitCalls;
        sInstance->origBlit(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout,
                regionCount, pRegions, filter);
    }

    static inline VkCmdTracker* sInstance = nullptr;

    VkCmdTracker() {
        copyCalls = 0;
        blitCalls = 0;
        origCopy = bluevk::vkCmdCopyBufferToImage;
        origBlit = bluevk::vkCmdBlitImage;
        sInstance = this;
        bluevk::vkCmdCopyBufferToImage = hookCopy;
        bluevk::vkCmdBlitImage = hookBlit;
    }

    ~VkCmdTracker() {
        bluevk::vkCmdCopyBufferToImage = origCopy;
        bluevk::vkCmdBlitImage = origBlit;
        sInstance = nullptr;
    }
};

VkPhysicalDeviceMemoryProperties makeMemProps(
        std::initializer_list<VkMemoryPropertyFlags> flagsList) {
    VkPhysicalDeviceMemoryProperties props = {};
    props.memoryTypeCount = static_cast<uint32_t>(flagsList.size());
    uint32_t i = 0;
    for (VkMemoryPropertyFlags const flags : flagsList) {
        props.memoryTypes[i++].propertyFlags = flags;
    }
    return props;
}

template<typename T, size_t C>
void verifySubrectCopy(PixelDataFormat format, PixelDataType type,
        std::array<T, 16 * C> const& srcValues) {
    constexpr uint32_t kWidth = 3;
    constexpr uint32_t kHeight = 2;
    constexpr uint32_t kDstStride = 5;
    constexpr uint32_t kDstHeight = 4;
    constexpr uint32_t kLeft = 1;
    constexpr uint32_t kTop = 1;
    constexpr uint8_t kAlignment = 4;
    constexpr size_t kPixelSize = sizeof(T) * C;

    std::vector<uint8_t> src(kWidth * kHeight * kPixelSize);
    std::memcpy(src.data(), srcValues.data(), src.size());

    size_t const dstRowBytes =
            PixelBufferDescriptor::computeDataSize(format, type, kDstStride, 1, kAlignment);
    std::vector<uint8_t> dst(dstRowBytes * kDstHeight, kSentinel);

    PixelBufferDescriptor pbd(dst.data(), dst.size(), format, type, kAlignment, kLeft, kTop,
            kDstStride);
    ASSERT_TRUE(DataReshaper::reshapeImage(&pbd, type, C, src.data(),
            static_cast<int>(kWidth * kPixelSize), kWidth, kHeight, /*swizzle=*/false));

    for (uint32_t row = 0; row < kDstHeight; ++row) {
        for (size_t byte = 0; byte < dstRowBytes; ++byte) {
            bool const inRow = row >= kTop && row < kTop + kHeight;
            bool const inCol = byte >= kLeft * kPixelSize && byte < (kLeft + kWidth) * kPixelSize;
            if (inRow && inCol) {
                size_t const srcRow = row - kTop;
                size_t const srcByte = byte - kLeft * kPixelSize;
                EXPECT_EQ(dst[row * dstRowBytes + byte], src[srcRow * kWidth * kPixelSize + srcByte])
                        << "row=" << row << " byte=" << byte;
            } else {
                EXPECT_EQ(dst[row * dstRowBytes + byte], kSentinel)
                        << "sentinel modified at row=" << row << " byte=" << byte;
            }
        }
    }
}

uint16_t halfBits(math::half h) noexcept {
    using namespace filament::math;
    return getBits(h);
}

uint16_t packRgb565(uint8_t r5, uint8_t g6, uint8_t b5) {
    return static_cast<uint16_t>((r5 << 11) | (g6 << 5) | b5);
}

uint32_t packR11G11B10One() {
    // 1.0 in fp11 is exponent 15 (0x3C0); 1.0 in fp10 is exponent 15 (0x1E0).
    // VK_FORMAT_B10G11R11_UFLOAT_PACK32 packs B in [31:22], G in [21:11], R in [10:0].
    return (0x1E0u << 22) | (0x3C0u << 11) | 0x3C0u;
}

} // namespace

TEST(DataReshaperUnitTest, CanCopyDirectlyEligibility) {
    EXPECT_TRUE(DataReshaper::canCopyDirectly(
            PixelDataFormat::RGBA, PixelDataType::UBYTE, PixelDataType::UBYTE, 4, false));
    EXPECT_TRUE(DataReshaper::canCopyDirectly(
            PixelDataFormat::R, PixelDataType::UBYTE, PixelDataType::UBYTE, 1, false));
    EXPECT_TRUE(DataReshaper::canCopyDirectly(
            PixelDataFormat::RG, PixelDataType::UBYTE, PixelDataType::UBYTE, 2, false));
    EXPECT_TRUE(DataReshaper::canCopyDirectly(
            PixelDataFormat::R, PixelDataType::FLOAT, PixelDataType::FLOAT, 1, false));
    EXPECT_TRUE(DataReshaper::canCopyDirectly(
            PixelDataFormat::RGBA, PixelDataType::FLOAT, PixelDataType::FLOAT, 4, false));
    EXPECT_TRUE(DataReshaper::canCopyDirectly(
            PixelDataFormat::R_INTEGER, PixelDataType::UINT, PixelDataType::UINT, 1, false));
    EXPECT_TRUE(DataReshaper::canCopyDirectly(
            PixelDataFormat::RG, PixelDataType::HALF, PixelDataType::HALF, 2, false));
    EXPECT_TRUE(DataReshaper::canCopyDirectly(
            PixelDataFormat::DEPTH_COMPONENT, PixelDataType::FLOAT, PixelDataType::FLOAT, 1, false));

    // Swizzle, channel mismatch, type mismatch, and unsupported formats/types must return false.
    EXPECT_FALSE(DataReshaper::canCopyDirectly(
            PixelDataFormat::RGBA, PixelDataType::UBYTE, PixelDataType::UBYTE, 4, true));
    EXPECT_FALSE(DataReshaper::canCopyDirectly(
            PixelDataFormat::RGBA, PixelDataType::HALF, PixelDataType::HALF, 2, false));
    EXPECT_FALSE(DataReshaper::canCopyDirectly(
            PixelDataFormat::RGBA, PixelDataType::HALF, PixelDataType::HALF, 4, true));
    EXPECT_FALSE(DataReshaper::canCopyDirectly(
            PixelDataFormat::RGBA, PixelDataType::FLOAT, PixelDataType::HALF, 4, false));
    EXPECT_FALSE(DataReshaper::canCopyDirectly(
            PixelDataFormat::ALPHA, PixelDataType::UBYTE, PixelDataType::UBYTE, 1, false));
}

TEST(DataReshaperUnitTest, HalfMismatchAndSwizzleRejected) {
    uint16_t const src[8] = { 0x3C00, 0x4000, 0x4200, 0x4400, 0x4500, 0x4600, 0x4700, 0x4800 };
    uint16_t dst[8] = {};

    PixelBufferDescriptor mismatch(dst, sizeof(dst), PixelDataFormat::RGBA, PixelDataType::HALF);
    EXPECT_FALSE(DataReshaper::reshapeImage(&mismatch, PixelDataType::HALF, 2,
            reinterpret_cast<uint8_t const*>(src), 4, 2, 1, /*swizzle=*/false));

    PixelBufferDescriptor swizzled(dst, sizeof(dst), PixelDataFormat::RGBA, PixelDataType::HALF);
    EXPECT_FALSE(DataReshaper::reshapeImage(&swizzled, PixelDataType::HALF, 4,
            reinterpret_cast<uint8_t const*>(src), 16, 2, 1, /*swizzle=*/true));
}

TEST(DataReshaperUnitTest, HalfSubbufferCopy) {
    std::array<uint16_t, 16 * 2> src = {};
    for (size_t i = 0; i < src.size(); ++i) {
        src[i] = static_cast<uint16_t>(0x3C00 + i);
    }
    verifySubrectCopy<uint16_t, 2>(PixelDataFormat::RG, PixelDataType::HALF, src);
}

TEST(DataReshaperUnitTest, NonRgbaDirectCopySubbufferAndAlignment) {
    std::array<uint8_t, 16 * 1> r8 = {};
    for (size_t i = 0; i < r8.size(); ++i) r8[i] = static_cast<uint8_t>(10 + i);
    verifySubrectCopy<uint8_t, 1>(PixelDataFormat::R, PixelDataType::UBYTE, r8);

    std::array<uint8_t, 16 * 2> rg8 = {};
    for (size_t i = 0; i < rg8.size(); ++i) rg8[i] = static_cast<uint8_t>(40 + i);
    verifySubrectCopy<uint8_t, 2>(PixelDataFormat::RG, PixelDataType::UBYTE, rg8);

    std::array<float, 16 * 1> r32f = {};
    for (size_t i = 0; i < r32f.size(); ++i) r32f[i] = static_cast<float>(i) * 0.25f;
    verifySubrectCopy<float, 1>(PixelDataFormat::R, PixelDataType::FLOAT, r32f);

    std::array<float, 16 * 4> rgba32f = {};
    for (size_t i = 0; i < rgba32f.size(); ++i) rgba32f[i] = static_cast<float>(i) * 0.125f;
    verifySubrectCopy<float, 4>(PixelDataFormat::RGBA, PixelDataType::FLOAT, rgba32f);

    std::array<uint32_t, 16 * 1> r32ui = {};
    for (size_t i = 0; i < r32ui.size(); ++i) r32ui[i] = 0x10000000u + static_cast<uint32_t>(i);
    verifySubrectCopy<uint32_t, 1>(PixelDataFormat::R_INTEGER, PixelDataType::UINT, r32ui);
}

TEST(DataReshaperUnitTest, SwizzleBgraToRgbaOddAlignmentAndSubbuffer) {
    constexpr uint32_t kWidth = 3;
    constexpr uint32_t kHeight = 2;
    constexpr uint32_t kDstStride = 5;
    constexpr uint32_t kDstHeight = 4;
    constexpr uint32_t kLeft = 1;
    constexpr uint32_t kTop = 1;
    constexpr size_t kSrcRowBytes = kWidth * 4 + 1; // Odd row pitch to exercise unaligned reads.

    std::vector<uint8_t> srcStorage(1 + kSrcRowBytes * kHeight, 0xEE);
    uint8_t* const src = srcStorage.data() + 1; // Unaligned base pointer.
    for (uint32_t r = 0; r < kHeight; ++r) {
        for (uint32_t c = 0; c < kWidth; ++c) {
            uint8_t* p = src + r * kSrcRowBytes + c * 4;
            p[0] = static_cast<uint8_t>(10 * r + c);       // B
            p[1] = static_cast<uint8_t>(50 + 10 * r + c);  // G
            p[2] = static_cast<uint8_t>(100 + 10 * r + c); // R
            p[3] = static_cast<uint8_t>(200 + 10 * r + c); // A
        }
    }

    size_t const dstRowBytes = PixelBufferDescriptor::computeDataSize(
            PixelDataFormat::RGBA, PixelDataType::UBYTE, kDstStride, 1, /*alignment=*/1);
    std::vector<uint8_t> dstStorage(1 + dstRowBytes * kDstHeight, kSentinel);
    uint8_t* const dst = dstStorage.data() + 1; // Unaligned destination base pointer.

    PixelBufferDescriptor pbd(dst, dstRowBytes * kDstHeight, PixelDataFormat::RGBA,
            PixelDataType::UBYTE, /*alignment=*/1, kLeft, kTop, kDstStride);
    ASSERT_TRUE(DataReshaper::reshapeImage(&pbd, PixelDataType::UBYTE, 4, src,
            static_cast<int>(kSrcRowBytes), kWidth, kHeight, /*swizzle=*/true));

    for (uint32_t r = 0; r < kDstHeight; ++r) {
        for (uint32_t c = 0; c < kDstStride; ++c) {
            uint8_t const* p = dst + r * dstRowBytes + c * 4;
            if (r >= kTop && r < kTop + kHeight && c >= kLeft && c < kLeft + kWidth) {
                uint32_t const sr = r - kTop;
                uint32_t const sc = c - kLeft;
                EXPECT_EQ(p[0], static_cast<uint8_t>(100 + 10 * sr + sc)); // R
                EXPECT_EQ(p[1], static_cast<uint8_t>(50 + 10 * sr + sc));  // G
                EXPECT_EQ(p[2], static_cast<uint8_t>(10 * sr + sc));       // B
                EXPECT_EQ(p[3], static_cast<uint8_t>(200 + 10 * sr + sc)); // A
            } else {
                EXPECT_EQ(p[0], kSentinel);
                EXPECT_EQ(p[1], kSentinel);
                EXPECT_EQ(p[2], kSentinel);
                EXPECT_EQ(p[3], kSentinel);
            }
        }
    }
}

TEST(DataReshaperUnitTest, DestinationBoundsRejectedWithSentinels) {
    uint8_t const src[16] = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
    };

    auto expectRejected = [&](PixelDataFormat format, PixelDataType type, size_t dstSize,
                                  uint32_t left, uint32_t top, uint32_t stride,
                                  uint32_t width, uint32_t height, bool swizzle,
                                  char const* label) {
        std::vector<uint8_t> dst(dstSize + 32, kSentinel);
        PixelBufferDescriptor pbd(dst.data(), dstSize, format, type, /*alignment=*/1, left, top,
                stride);
        size_t const srcBpp = PixelBufferDescriptor::computePixelSize(format, type);
        EXPECT_FALSE(DataReshaper::reshapeImage(&pbd, type, 4, src,
                static_cast<int>(width * srcBpp), static_cast<int>(width), static_cast<int>(height),
                swizzle))
                << label;
        for (size_t i = 0; i < dst.size(); ++i) {
            EXPECT_EQ(dst[i], kSentinel) << label << " byte " << i;
        }
    };

    // Direct RGBA8: stride < width and left > 0 with stride == 0.
    expectRejected(PixelDataFormat::RGBA, PixelDataType::UBYTE, 4, 0, 0, 1, 2, 1, false,
            "RGBA8 stride < width");
    expectRejected(PixelDataFormat::RGBA, PixelDataType::UBYTE, 8, 1, 0, 0, 2, 1, false,
            "RGBA8 left > 0, stride == 0");

    // Direct HALF: stride < width and left > 0 with stride == 0.
    expectRejected(PixelDataFormat::RGBA, PixelDataType::HALF, 8, 0, 0, 1, 2, 1, false,
            "HALF stride < width");
    expectRejected(PixelDataFormat::RGBA, PixelDataType::HALF, 16, 1, 0, 0, 2, 1, false,
            "HALF left > 0, stride == 0");

    // Swizzled BGRA8 -> RGBA8: stride < width and left > 0 with stride == 0.
    expectRejected(PixelDataFormat::RGBA, PixelDataType::UBYTE, 4, 0, 0, 1, 2, 1, true,
            "BGRA8 swizzle stride < width");
    expectRejected(PixelDataFormat::RGBA, PixelDataType::UBYTE, 8, 1, 0, 0, 2, 1, true,
            "BGRA8 swizzle left > 0, stride == 0");

    // Row offset wraparound guard.
    expectRejected(PixelDataFormat::RGBA, PixelDataType::UBYTE, 8, 0, UINT32_MAX, 2, 2, 2, false,
            "RGBA8 top + height overflow");
}

TEST(VulkanReadbackMemoryTest, ThreeTierSelection) {
    constexpr VkMemoryPropertyFlags kCoherent =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    constexpr VkMemoryPropertyFlags kCached =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    constexpr VkMemoryPropertyFlags kCoherentCached = kCoherent | kCached;

    VkPhysicalDeviceMemoryProperties const allTiers =
            makeMemProps({ VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, kCoherent, kCached,
                    kCoherentCached });
    auto selectFrom = [&](VkPhysicalDeviceMemoryProperties const& props) {
        return [&props](uint32_t types, VkFlags reqs) {
            return VulkanContext::selectMemoryType(props, types, reqs);
        };
    };

    // Tier 1: HOST_VISIBLE | HOST_COHERENT | HOST_CACHED.
    auto const t1 = selectReadbackStagingMemory(selectFrom(allTiers), 0b1111u);
    EXPECT_EQ(t1.memoryTypeIndex, 3u);
    EXPECT_TRUE(t1.isCached);
    EXPECT_TRUE(t1.isCoherent);

    // Tier 2: mask out coherent+cached -> select non-coherent HOST_CACHED.
    auto const t2 = selectReadbackStagingMemory(selectFrom(allTiers), 0b0111u);
    EXPECT_EQ(t2.memoryTypeIndex, 2u);
    EXPECT_TRUE(t2.isCached);
    EXPECT_FALSE(t2.isCoherent);

    // Tier 3: mask out both cached types -> fall back to uncached HOST_COHERENT.
    auto const t3 = selectReadbackStagingMemory(selectFrom(allTiers), 0b0011u);
    EXPECT_EQ(t3.memoryTypeIndex, 1u);
    EXPECT_FALSE(t3.isCached);
    EXPECT_TRUE(t3.isCoherent);

    // None available.
    auto const none = selectReadbackStagingMemory(selectFrom(allTiers), 0b0001u);
    EXPECT_EQ(none.memoryTypeIndex, VK_MAX_MEMORY_TYPES);
    EXPECT_FALSE(none.isCached);
    EXPECT_FALSE(none.isCoherent);
}

class VulkanPixelReshapingTest : public BackendTest {
};

TEST_F(VulkanPixelReshapingTest, SubrectRgb8UploadWithOddPitchAndArrayLayers) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan single-pass RGB upload");

    constexpr uint32_t kWidth = 3;
    constexpr uint32_t kHeight = 2;
    constexpr uint32_t kDepth = 2;
    constexpr uint32_t kStride = 5;  // 5 * 3 = 15 bytes per row (odd).
    constexpr uint32_t kSrcHeight = 4;
    constexpr uint32_t kLeft = 1;
    constexpr uint32_t kTop = 1;
    constexpr size_t kSrcRowBytes = kStride * 3;
    constexpr size_t kSrcLayerBytes = kSrcRowBytes * kSrcHeight;

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(8, 8, 0));
    api.makeCurrent(swapChain, swapChain);

    TextureHandle const tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::RGB8, 1, kWidth, kHeight, kDepth,
            TextureUsage::UPLOADABLE | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));

    std::vector<uint8_t> storage(1 + kSrcLayerBytes * kDepth, 0xCC);
    uint8_t* const src = storage.data() + 1; // Unaligned base pointer.
    for (uint32_t z = 0; z < kDepth; ++z) {
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                uint8_t* p = src + z * kSrcLayerBytes + (y + kTop) * kSrcRowBytes +
                        (x + kLeft) * 3;
                p[0] = static_cast<uint8_t>(10 + z * 40 + y * 10 + x);
                p[1] = static_cast<uint8_t>(80 + z * 40 + y * 10 + x);
                p[2] = static_cast<uint8_t>(150 + z * 40 + y * 10 + x);
            }
        }
    }

    VkCmdTracker tracker;
    api.beginFrame(0, 0, 0);
    api.update3DImage(tex, 0, 0, 0, 0, kWidth, kHeight, kDepth,
            PixelBufferDescriptor(src, kSrcLayerBytes * kDepth, PixelDataFormat::RGB,
                    PixelDataType::UBYTE, /*alignment=*/1, kLeft, kTop, kStride));

    std::array<ReadbackBuffer, kDepth> readbacks;
    for (uint16_t z = 0; z < kDepth; ++z) {
        queueReadTexture(api, tex, 0, z, kWidth, kHeight, PixelDataFormat::RGBA,
                PixelDataType::UBYTE, readbacks[z]);
    }
    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();

    EXPECT_EQ(tracker.copyCalls, 1);
    EXPECT_EQ(tracker.blitCalls, 0);

    for (uint32_t z = 0; z < kDepth; ++z) {
        ASSERT_TRUE(readbacks[z].done);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                uint8_t const* p = readbacks[z].bytes.data() + (y * kWidth + x) * 4;
                EXPECT_EQ(p[0], static_cast<uint8_t>(10 + z * 40 + y * 10 + x));
                EXPECT_EQ(p[1], static_cast<uint8_t>(80 + z * 40 + y * 10 + x));
                EXPECT_EQ(p[2], static_cast<uint8_t>(150 + z * 40 + y * 10 + x));
                EXPECT_EQ(p[3], 0xFFu);
            }
        }
    }
}

TEST_F(VulkanPixelReshapingTest, SubrectRgb16fRgb32fRgb8uiUnaligned) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan single-pass RGB upload");

    constexpr uint32_t kWidth = 3;
    constexpr uint32_t kHeight = 2;
    constexpr uint32_t kDepth = 2;
    constexpr uint32_t kStride = 5;
    constexpr uint32_t kSrcHeight = 4;
    constexpr uint32_t kLeft = 1;
    constexpr uint32_t kTop = 1;

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(8, 8, 0));
    api.makeCurrent(swapChain, swapChain);

    TextureHandle const tex16f = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::RGB16F, 1, kWidth, kHeight, kDepth,
            TextureUsage::UPLOADABLE | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    TextureHandle const tex32f = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::RGB32F, 1, kWidth, kHeight, kDepth,
            TextureUsage::UPLOADABLE | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    TextureHandle const tex8ui = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::RGB8UI, 1, kWidth, kHeight, kDepth,
            TextureUsage::UPLOADABLE | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));

    // RGB16F with unaligned base pointer (+1 byte).
    size_t const row16f = kStride * 3 * sizeof(uint16_t);
    size_t const layer16f = row16f * kSrcHeight;
    std::vector<uint8_t> buf16f(1 + layer16f * kDepth, 0xCC);
    uint8_t* const src16f = buf16f.data() + 1;
    for (uint32_t z = 0; z < kDepth; ++z) {
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                math::half const rgb[3] = {
                    math::half(float(1 + z * 10 + y * 3 + x)),
                    math::half(float(2 + z * 10 + y * 3 + x) * 0.5f),
                    math::half(float(3 + z * 10 + y * 3 + x) * 0.25f),
                };
                std::memcpy(src16f + z * layer16f + (y + kTop) * row16f + (x + kLeft) * 6,
                        rgb, sizeof(rgb));
            }
        }
    }

    // RGB32F with unaligned base pointer (+1 byte).
    size_t const row32f = kStride * 3 * sizeof(float);
    size_t const layer32f = row32f * kSrcHeight;
    std::vector<uint8_t> buf32f(1 + layer32f * kDepth, 0xCC);
    uint8_t* const src32f = buf32f.data() + 1;
    for (uint32_t z = 0; z < kDepth; ++z) {
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                float const rgb[3] = {
                    float(1 + z * 10 + y * 3 + x),
                    float(2 + z * 10 + y * 3 + x) * 0.5f,
                    float(3 + z * 10 + y * 3 + x) * 0.25f,
                };
                std::memcpy(src32f + z * layer32f + (y + kTop) * row32f + (x + kLeft) * 12,
                        rgb, sizeof(rgb));
            }
        }
    }

    // RGB8UI with odd row pitch (15 bytes) and unaligned base pointer (+1 byte).
    size_t const row8ui = kStride * 3;
    size_t const layer8ui = row8ui * kSrcHeight;
    std::vector<uint8_t> buf8ui(1 + layer8ui * kDepth, 0xCC);
    uint8_t* const src8ui = buf8ui.data() + 1;
    for (uint32_t z = 0; z < kDepth; ++z) {
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                uint8_t const rgb[3] = {
                    static_cast<uint8_t>(5 + z * 50 + y * 10 + x),
                    static_cast<uint8_t>(65 + z * 50 + y * 10 + x),
                    static_cast<uint8_t>(125 + z * 50 + y * 10 + x),
                };
                std::memcpy(src8ui + z * layer8ui + (y + kTop) * row8ui + (x + kLeft) * 3,
                        rgb, sizeof(rgb));
            }
        }
    }

    VkCmdTracker tracker;
    api.beginFrame(0, 0, 0);
    api.update3DImage(tex16f, 0, 0, 0, 0, kWidth, kHeight, kDepth,
            PixelBufferDescriptor(src16f, layer16f * kDepth, PixelDataFormat::RGB,
                    PixelDataType::HALF, /*alignment=*/1, kLeft, kTop, kStride));
    api.update3DImage(tex32f, 0, 0, 0, 0, kWidth, kHeight, kDepth,
            PixelBufferDescriptor(src32f, layer32f * kDepth, PixelDataFormat::RGB,
                    PixelDataType::FLOAT, /*alignment=*/1, kLeft, kTop, kStride));
    api.update3DImage(tex8ui, 0, 0, 0, 0, kWidth, kHeight, kDepth,
            PixelBufferDescriptor(src8ui, layer8ui * kDepth, PixelDataFormat::RGB_INTEGER,
                    PixelDataType::UBYTE, /*alignment=*/1, kLeft, kTop, kStride));

    std::array<ReadbackBuffer, kDepth> rb16f, rb32f, rb8ui;
    for (uint16_t z = 0; z < kDepth; ++z) {
        queueReadTexture(api, tex16f, 0, z, kWidth, kHeight, PixelDataFormat::RGBA,
                PixelDataType::HALF, rb16f[z]);
        queueReadTexture(api, tex32f, 0, z, kWidth, kHeight, PixelDataFormat::RGBA,
                PixelDataType::FLOAT, rb32f[z]);
        queueReadTexture(api, tex8ui, 0, z, kWidth, kHeight, PixelDataFormat::RGBA_INTEGER,
                PixelDataType::UBYTE, rb8ui[z]);
    }
    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();

    EXPECT_EQ(tracker.copyCalls, 3);
    EXPECT_EQ(tracker.blitCalls, 0);

    for (uint32_t z = 0; z < kDepth; ++z) {
        ASSERT_TRUE(rb16f[z].done);
        ASSERT_TRUE(rb32f[z].done);
        ASSERT_TRUE(rb8ui[z].done);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                size_t const idx = y * kWidth + x;

                uint16_t h[4];
                std::memcpy(h, rb16f[z].bytes.data() + idx * 8, sizeof(h));
                EXPECT_EQ(h[0], halfBits(math::half(float(1 + z * 10 + y * 3 + x))));
                EXPECT_EQ(h[1], halfBits(math::half(float(2 + z * 10 + y * 3 + x) * 0.5f)));
                EXPECT_EQ(h[2], halfBits(math::half(float(3 + z * 10 + y * 3 + x) * 0.25f)));
                EXPECT_EQ(h[3], 0x3C00u);

                float f[4];
                std::memcpy(f, rb32f[z].bytes.data() + idx * 16, sizeof(f));
                EXPECT_FLOAT_EQ(f[0], float(1 + z * 10 + y * 3 + x));
                EXPECT_FLOAT_EQ(f[1], float(2 + z * 10 + y * 3 + x) * 0.5f);
                EXPECT_FLOAT_EQ(f[2], float(3 + z * 10 + y * 3 + x) * 0.25f);
                EXPECT_FLOAT_EQ(f[3], 1.0f);

                uint8_t const* u = rb8ui[z].bytes.data() + idx * 4;
                EXPECT_EQ(u[0], static_cast<uint8_t>(5 + z * 50 + y * 10 + x));
                EXPECT_EQ(u[1], static_cast<uint8_t>(65 + z * 50 + y * 10 + x));
                EXPECT_EQ(u[2], static_cast<uint8_t>(125 + z * 50 + y * 10 + x));
                EXPECT_EQ(u[3], 0xFFu);
            }
        }
    }
}

TEST_F(VulkanPixelReshapingTest, SkippedTopRowsAreNeverReadOnCopyPath) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan sub-region RGB upload avoids full-buffer reshape");

    // Place skipped top rows on PROT_NONE pages: calling reshape() upfront would read from
    // offset 0 and fault immediately, while single-pass sub-region expansion only touches page 3.
    long const pageSize = sysconf(_SC_PAGESIZE);
    ASSERT_GT(pageSize, 0);
    // 5 pages total: pages 0..2 are PROT_NONE (2 skipped rows of 1.5 * pageSize bytes each),
    // pages 3..4 are readable so pbdHeight = floor(5 / 1.5) = 3 >= top + height.
    size_t const totalSize = static_cast<size_t>(pageSize) * 5;
    uint8_t* const mapping = static_cast<uint8_t*>(mmap(nullptr, totalSize,
            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    ASSERT_NE(mapping, MAP_FAILED);

    constexpr uint32_t kWidth = 2;
    constexpr uint32_t kHeight = 1;
    uint32_t const stride = static_cast<uint32_t>(pageSize / 2); // 3 * stride = 1.5 * pageSize.
    uint32_t const top = 2; // 2 rows = 3 * pageSize.
    size_t const rowBytes = size_t(stride) * 3;
    ASSERT_EQ(top * rowBytes, static_cast<size_t>(pageSize) * 3);
    ASSERT_GE(totalSize / rowBytes, top + kHeight);

    uint8_t* const dstRow = mapping + top * rowBytes;
    dstRow[0] = 11; dstRow[1] = 22; dstRow[2] = 33;
    dstRow[3] = 44; dstRow[4] = 55; dstRow[5] = 66;
    ASSERT_EQ(mprotect(mapping, static_cast<size_t>(pageSize) * 3, PROT_NONE), 0);

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(8, 8, 0));
    api.makeCurrent(swapChain, swapChain);

    TextureHandle const tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGB8, 1, kWidth, kHeight, 1,
            TextureUsage::UPLOADABLE | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));

    VkCmdTracker tracker;
    ReadbackBuffer readback;
    api.beginFrame(0, 0, 0);
    api.update3DImage(tex, 0, 0, 0, 0, kWidth, kHeight, 1,
            PixelBufferDescriptor(mapping, totalSize, PixelDataFormat::RGB, PixelDataType::UBYTE,
                    /*alignment=*/1, /*left=*/0, top, stride));
    queueReadTexture(api, tex, 0, 0, kWidth, kHeight, PixelDataFormat::RGBA,
            PixelDataType::UBYTE, readback);
    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();

    munmap(mapping, totalSize);

    EXPECT_EQ(tracker.copyCalls, 1);
    EXPECT_EQ(tracker.blitCalls, 0);
    ASSERT_TRUE(readback.done);
    EXPECT_EQ(readback.bytes[0], 11u);
    EXPECT_EQ(readback.bytes[1], 22u);
    EXPECT_EQ(readback.bytes[2], 33u);
    EXPECT_EQ(readback.bytes[3], 0xFFu);
    EXPECT_EQ(readback.bytes[4], 44u);
    EXPECT_EQ(readback.bytes[5], 55u);
    EXPECT_EQ(readback.bytes[6], 66u);
    EXPECT_EQ(readback.bytes[7], 0xFFu);
}

TEST_F(VulkanPixelReshapingTest, PackedRgbFormatsBypassExpansion) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests packed RGB formats are not expanded to 4 channels");

    constexpr uint32_t kWidth = 2;
    constexpr uint32_t kHeight = 2;

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(8, 8, 0));
    api.makeCurrent(swapChain, swapChain);

    TextureHandle const tex565 = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGB565, 1, kWidth, kHeight, 1,
            TextureUsage::UPLOADABLE | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    TextureHandle const texR11 = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::R11F_G11F_B10F, 1, kWidth, kHeight, 1,
            TextureUsage::UPLOADABLE | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));

    uint16_t const red565 = packRgb565(31, 0, 0);
    std::array<uint16_t, kWidth * kHeight> pixels565 = { red565, red565, red565, red565 };
    uint32_t const oneR11 = packR11G11B10One();
    std::array<uint32_t, kWidth * kHeight> pixelsR11 = { oneR11, oneR11, oneR11, oneR11 };

    VkCmdTracker tracker;
    api.beginFrame(0, 0, 0);
    api.update3DImage(tex565, 0, 0, 0, 0, kWidth, kHeight, 1,
            PixelBufferDescriptor(pixels565.data(), pixels565.size() * sizeof(uint16_t),
                    PixelDataFormat::RGB, PixelDataType::USHORT_565, /*alignment=*/1));
    api.update3DImage(texR11, 0, 0, 0, 0, kWidth, kHeight, 1,
            PixelBufferDescriptor(pixelsR11.data(), pixelsR11.size() * sizeof(uint32_t),
                    PixelDataFormat::RGB, PixelDataType::UINT_10F_11F_11F_REV, /*alignment=*/1));

    // Sample both packed textures into RGBA8 render targets to verify the GPU reads exact values
    // (avoiding DataReshaper's unrelated R11G11B10 bit-order unpacker and missing RGB565 unpacker).
    auto sampleAndRead = [&](TextureHandle tex, std::array<uint8_t, 4> expected,
                                 char const* label) {
        TextureHandle const rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, kWidth, kHeight, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE |
                        TextureUsage::BLIT_SRC));
        RenderTargetHandle const rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR,
                kWidth, kHeight, 1, 0, { { rtTex } }, {}, {}));
        filament::SamplerInterfaceBlock::SamplerInfo const samplerInfo{ "test", "tex", 0,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false };
        Shader shader(api, *mCleanup, ShaderConfig{
                .vertexShader = R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy, 0.0, 1.0);
}
)",
                .fragmentShader = R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D test_tex;
void main() {
    fragColor = texelFetch(test_tex, ivec2(0, 0), 0);
}
)",
                .uniforms = { { "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo } },
        });
        DescriptorSetHandle const ds = shader.createDescriptorSet(api);
        api.updateDescriptorSetTexture(ds, 0, tex, SamplerParams{
                .filterMag = SamplerMagFilter::NEAREST,
                .filterMin = SamplerMinFilter::NEAREST });
        api.bindDescriptorSet(ds, 0, {});

        TrianglePrimitive tri(api);
        math::float2 const fullscreenVertices[3] = {
                { -1.0f, -1.0f }, { 3.0f, -1.0f }, { -1.0f, 3.0f } };
        tri.updateVertices(fullscreenVertices);
        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        shader.addProgramToPipelineState(ps);
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = tri.getVertexBufferInfo();

        RenderPassParams params = getClearColorDepthRenderPass(math::float4(0, 0, 0, 1));
        params.viewport = { 0, 0, kWidth, kHeight };
        api.beginRenderPass(rt, params);
        api.bindPipeline(ps);
        api.bindRenderPrimitive(tri.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();

        ReadbackBuffer rb;
        rb.bytes.assign(size_t(kWidth) * kHeight * 4, 0);
        PixelBufferDescriptor pbd(rb.bytes.data(), rb.bytes.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE, 1, 0, 0, kWidth,
                [](void*, size_t, void* user) { static_cast<ReadbackBuffer*>(user)->done = true; },
                &rb);
        api.readPixels(rt, 0, 0, kWidth, kHeight, std::move(pbd));
        api.commit(swapChain);
        api.endFrame(0);
        flushAndWait();

        ASSERT_TRUE(rb.done) << label;
        EXPECT_EQ(rb.bytes[0], expected[0]) << label;
        EXPECT_EQ(rb.bytes[1], expected[1]) << label;
        EXPECT_EQ(rb.bytes[2], expected[2]) << label;
        EXPECT_EQ(rb.bytes[3], expected[3]) << label;

        api.beginFrame(0, 0, 0);
    };

    sampleAndRead(tex565, { 255, 0, 0, 255 }, "RGB565");
    sampleAndRead(texR11, { 255, 255, 255, 255 }, "R11F_G11F_B10F");
    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();

    EXPECT_EQ(tracker.copyCalls, 2);
    EXPECT_EQ(tracker.blitCalls, 0);
}

TEST_F(VulkanPixelReshapingTest, OversizedTightRgbArrayUploadUsesRequestedHeight) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests tight 2D array RGB upload ignores trailing capacity");

    constexpr uint32_t kWidth = 4;
    constexpr uint32_t kHeight = 2;
    constexpr uint32_t kDepth = 2;
    constexpr size_t kNeededBytes = kWidth * kHeight * kDepth * 3; // 48 bytes.
    constexpr size_t kBufferBytes = kNeededBytes + kWidth * 3 * 2;  // 72 bytes (looks like 3 rows/layer).

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(8, 8, 0));
    api.makeCurrent(swapChain, swapChain);

    TextureHandle const tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
            TextureFormat::RGB8, 1, kWidth, kHeight, kDepth,
            TextureUsage::UPLOADABLE | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));

    std::vector<uint8_t> src(kBufferBytes, 0xEE);
    for (size_t i = 0; i < kNeededBytes; ++i) {
        src[i] = static_cast<uint8_t>(i + 1);
    }

    api.beginFrame(0, 0, 0);
    api.update3DImage(tex, 0, 0, 0, 0, kWidth, kHeight, kDepth,
            PixelBufferDescriptor(src.data(), src.size(), PixelDataFormat::RGB,
                    PixelDataType::UBYTE, /*alignment=*/1, /*left=*/0, /*top=*/0, /*stride=*/0));

    std::array<ReadbackBuffer, kDepth> readbacks;
    for (uint16_t z = 0; z < kDepth; ++z) {
        queueReadTexture(api, tex, 0, z, kWidth, kHeight, PixelDataFormat::RGBA,
                PixelDataType::UBYTE, readbacks[z]);
    }
    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();

    for (uint32_t z = 0; z < kDepth; ++z) {
        ASSERT_TRUE(readbacks[z].done);
        for (uint32_t y = 0; y < kHeight; ++y) {
            for (uint32_t x = 0; x < kWidth; ++x) {
                size_t const srcIdx = (z * kWidth * kHeight + y * kWidth + x) * 3;
                uint8_t const* p = readbacks[z].bytes.data() + (y * kWidth + x) * 4;
                EXPECT_EQ(p[0], src[srcIdx + 0]) << "z=" << z << " y=" << y << " x=" << x;
                EXPECT_EQ(p[1], src[srcIdx + 1]) << "z=" << z << " y=" << y << " x=" << x;
                EXPECT_EQ(p[2], src[srcIdx + 2]) << "z=" << z << " y=" << y << " x=" << x;
                EXPECT_EQ(p[3], 0xFFu);
            }
        }
    }
}

TEST_F(VulkanPixelReshapingTest, AlignedRowPaddingRgb8Upload) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests RGB8 upload honors row alignment padding on copy path");

    constexpr uint32_t kWidth = 3;
    constexpr uint32_t kHeight = 2;
    constexpr uint8_t kAlignment = 4;
    size_t const rowBytes = PixelBufferDescriptor::computeDataSize(
            PixelDataFormat::RGB, PixelDataType::UBYTE, kWidth, 1, kAlignment);
    ASSERT_EQ(rowBytes, 12u); // 9 pixel bytes + 3 padding bytes per row.

    std::vector<uint8_t> src(rowBytes * kHeight, 0xDD);
    for (uint32_t y = 0; y < kHeight; ++y) {
        for (uint32_t x = 0; x < kWidth; ++x) {
            uint8_t* p = src.data() + y * rowBytes + x * 3;
            p[0] = static_cast<uint8_t>(10 + y * 50 + x * 3);
            p[1] = static_cast<uint8_t>(20 + y * 50 + x * 3);
            p[2] = static_cast<uint8_t>(30 + y * 50 + x * 3);
        }
    }

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(8, 8, 0));
    api.makeCurrent(swapChain, swapChain);

    TextureHandle const tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGB8, 1, kWidth, kHeight, 1,
            TextureUsage::UPLOADABLE | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));

    ReadbackBuffer readback;
    api.beginFrame(0, 0, 0);
    api.update3DImage(tex, 0, 0, 0, 0, kWidth, kHeight, 1,
            PixelBufferDescriptor(src.data(), src.size(), PixelDataFormat::RGB,
                    PixelDataType::UBYTE, kAlignment, /*left=*/0, /*top=*/0, /*stride=*/0));
    queueReadTexture(api, tex, 0, 0, kWidth, kHeight, PixelDataFormat::RGBA,
            PixelDataType::UBYTE, readback);
    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();

    ASSERT_TRUE(readback.done);
    for (uint32_t y = 0; y < kHeight; ++y) {
        for (uint32_t x = 0; x < kWidth; ++x) {
            uint8_t const* p = readback.bytes.data() + (y * kWidth + x) * 4;
            EXPECT_EQ(p[0], static_cast<uint8_t>(10 + y * 50 + x * 3));
            EXPECT_EQ(p[1], static_cast<uint8_t>(20 + y * 50 + x * 3));
            EXPECT_EQ(p[2], static_cast<uint8_t>(30 + y * 50 + x * 3));
            EXPECT_EQ(p[3], 0xFFu);
        }
    }
}

TEST_F(VulkanPixelReshapingTest, InvalidRgbSubrectSkipsGpuCopy) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests invalid RGB sub-region upload submits no GPU copy");

    constexpr uint32_t kWidth = 2;
    constexpr uint32_t kHeight = 1;
    std::array<uint8_t, 9> src = { 1, 2, 3, 4, 5, 6, 7, 8, 9 };

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(8, 8, 0));
    api.makeCurrent(swapChain, swapChain);

    TextureHandle const tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGB8, 1, kWidth, kHeight, 1,
            TextureUsage::UPLOADABLE | TextureUsage::SAMPLEABLE));

    VkCmdTracker tracker;
    api.beginFrame(0, 0, 0);
    // left (1) + width (2) > stride (2): must return before acquiring or submitting a copy.
    api.update3DImage(tex, 0, 0, 0, 0, kWidth, kHeight, 1,
            PixelBufferDescriptor(src.data(), src.size(), PixelDataFormat::RGB,
                    PixelDataType::UBYTE, /*alignment=*/1, /*left=*/1, /*top=*/0, /*stride=*/2));
    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();

    EXPECT_EQ(tracker.copyCalls, 0);
    EXPECT_EQ(tracker.blitCalls, 0);
}

} // namespace test
