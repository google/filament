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

#include "vulkan/utils/Image.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace filament::backend::fvkutils {

TEST(VulkanYuvStagingTest, ComputeLayoutEvenDimensions) {
    auto const layout = computeYuv420StagingLayout(1920, 1080);
    ASSERT_TRUE(layout.valid());
    EXPECT_EQ(layout.imageWidth, 1920u);
    EXPECT_EQ(layout.imageHeight, 1080u);
    EXPECT_EQ(layout.chromaWidth, 960u);
    EXPECT_EQ(layout.chromaHeight, 540u);
    EXPECT_EQ(layout.yRowStride, 1920u);
    EXPECT_EQ(layout.uvRowStride, 1920u);
    EXPECT_EQ(layout.yPlaneSize, 1920ull * 1080ull);
    EXPECT_EQ(layout.uvPlaneOffset, layout.yPlaneSize);
    EXPECT_EQ(layout.uvPlaneSize, 1920ull * 540ull);
    EXPECT_EQ(layout.totalBufferSize, layout.yPlaneSize + layout.uvPlaneSize);
}

TEST(VulkanYuvStagingTest, ComputeLayoutOddAndUnitDimensions) {
    auto const odd = computeYuv420StagingLayout(101, 16383);
    ASSERT_TRUE(odd.valid());
    EXPECT_EQ(odd.imageWidth, 102u);
    EXPECT_EQ(odd.imageHeight, 16384u);
    EXPECT_EQ(odd.chromaWidth, 51u);
    EXPECT_EQ(odd.chromaHeight, 8192u);
    EXPECT_EQ(odd.uvRowStride, 102u);
    EXPECT_EQ(odd.uvPlaneOffset % 4u, 0u);
    EXPECT_EQ(odd.totalBufferSize, 102ull * 16384ull + 102ull * 8192ull);

    auto const unit = computeYuv420StagingLayout(1, 1);
    ASSERT_TRUE(unit.valid());
    EXPECT_EQ(unit.imageWidth, 2u);
    EXPECT_EQ(unit.imageHeight, 2u);
    EXPECT_EQ(unit.chromaWidth, 1u);
    EXPECT_EQ(unit.chromaHeight, 1u);
    EXPECT_EQ(unit.totalBufferSize, 6u);
}

TEST(VulkanYuvStagingTest, ComputeLayoutRejectsZeroAndOversized) {
    EXPECT_FALSE(computeYuv420StagingLayout(0, 16).valid());
    EXPECT_FALSE(computeYuv420StagingLayout(16, 0).valid());
    EXPECT_FALSE(computeYuv420StagingLayout(16385, 16, 16384).valid());
    EXPECT_FALSE(computeYuv420StagingLayout(16, 16385, 16384).valid());
    EXPECT_FALSE(computeYuv420StagingLayout(16383, 16, 16383).valid());
}

TEST(VulkanYuvStagingTest, PackOddDimensionsStaysWithinExactBufferAndEdgeClamps) {
    constexpr uint32_t WIDTH = 5;
    constexpr uint32_t HEIGHT = 3;
    auto const layout = computeYuv420StagingLayout(WIDTH, HEIGHT);
    ASSERT_TRUE(layout.valid());
    EXPECT_EQ(layout.imageWidth, 6u);
    EXPECT_EQ(layout.imageHeight, 4u);
    EXPECT_EQ(layout.chromaWidth, 3u);
    EXPECT_EQ(layout.chromaHeight, 2u);

    std::vector<uint8_t> ySrc(WIDTH * HEIGHT);
    for (uint32_t r = 0; r < HEIGHT; ++r) {
        for (uint32_t c = 0; c < WIDTH; ++c) {
            ySrc[r * WIDTH + c] = static_cast<uint8_t>(10 * r + c + 1);
        }
    }
    // The source only provides floor(5/2)=2 x floor(3/2)=1 chroma samples.
    std::vector<uint8_t> uSrc = { 100, 101 };
    std::vector<uint8_t> vSrc = { 200, 201 };

    Yuv420SourcePlanes const src = {
        .yData = ySrc.data(),
        .yRowStride = WIDTH,
        .yPixelStride = 1,
        .uData = uSrc.data(),
        .uRowStride = 2,
        .uPixelStride = 1,
        .vData = vSrc.data(),
        .vRowStride = 2,
        .vPixelStride = 1,
        .chromaWidth = 2,
        .chromaHeight = 1,
    };

    // Guard bytes after the exact layout size verify packing never writes past totalBufferSize.
    constexpr uint8_t SENTINEL = 0xA5;
    std::vector<uint8_t> dst(static_cast<size_t>(layout.totalBufferSize) + 16, SENTINEL);

    ASSERT_TRUE(packYuv420ToNv12(src, WIDTH, HEIGHT, dst.data(),
            static_cast<size_t>(layout.totalBufferSize), layout));

    // Verify Y edge clamp on column 5 and row 3.
    EXPECT_EQ(dst[0 * 6 + 4], 5u);
    EXPECT_EQ(dst[0 * 6 + 5], 5u);
    EXPECT_EQ(dst[3 * 6 + 0], 21u);
    EXPECT_EQ(dst[3 * 6 + 5], 25u);

    // Verify UV interleaving and edge clamp on column 2 and row 1.
    size_t const uvBase = static_cast<size_t>(layout.uvPlaneOffset);
    EXPECT_EQ(dst[uvBase + 0], 100u);
    EXPECT_EQ(dst[uvBase + 1], 200u);
    EXPECT_EQ(dst[uvBase + 2], 101u);
    EXPECT_EQ(dst[uvBase + 3], 201u);
    EXPECT_EQ(dst[uvBase + 4], 101u);
    EXPECT_EQ(dst[uvBase + 5], 201u);
    EXPECT_EQ(dst[uvBase + 6 + 0], 100u);
    EXPECT_EQ(dst[uvBase + 6 + 1], 200u);
    EXPECT_EQ(dst[uvBase + 6 + 4], 101u);
    EXPECT_EQ(dst[uvBase + 6 + 5], 201u);

    // Sentinel bytes must remain untouched.
    for (size_t i = static_cast<size_t>(layout.totalBufferSize); i < dst.size(); ++i) {
        EXPECT_EQ(dst[i], SENTINEL);
    }
}

TEST(VulkanYuvStagingTest, PackOddDimensionsKeepsLastChromaSample) {
    constexpr uint32_t WIDTH = 5;
    constexpr uint32_t HEIGHT = 3;
    auto const layout = computeYuv420StagingLayout(WIDTH, HEIGHT);
    ASSERT_TRUE(layout.valid());

    std::vector<uint8_t> ySrc(WIDTH * HEIGHT, 1);
    // The source provides all ceil(5/2)=3 x ceil(3/2)=2 chroma samples.
    std::vector<uint8_t> uSrc = { 100, 101, 102, 110, 111, 112 };
    std::vector<uint8_t> vSrc = { 200, 201, 202, 210, 211, 212 };

    Yuv420SourcePlanes const src = {
        .yData = ySrc.data(),
        .yRowStride = WIDTH,
        .yPixelStride = 1,
        .uData = uSrc.data(),
        .uRowStride = 3,
        .uPixelStride = 1,
        .vData = vSrc.data(),
        .vRowStride = 3,
        .vPixelStride = 1,
        .chromaWidth = 3,
        .chromaHeight = 2,
    };

    std::vector<uint8_t> dst(static_cast<size_t>(layout.totalBufferSize), 0);
    ASSERT_TRUE(packYuv420ToNv12(src, WIDTH, HEIGHT, dst.data(), dst.size(), layout));

    size_t const uvBase = static_cast<size_t>(layout.uvPlaneOffset);
    EXPECT_EQ(dst[uvBase + 4], 102u);
    EXPECT_EQ(dst[uvBase + 5], 202u);
    EXPECT_EQ(dst[uvBase + 6 + 0], 110u);
    EXPECT_EQ(dst[uvBase + 6 + 1], 210u);
    EXPECT_EQ(dst[uvBase + 6 + 4], 112u);
    EXPECT_EQ(dst[uvBase + 6 + 5], 212u);
}

TEST(VulkanYuvStagingTest, PackStridedLumaSemiPlanarChromaAndClampedSource) {
    auto const layout = computeYuv420StagingLayout(6, 4);
    ASSERT_TRUE(layout.valid());

    // Source is smaller than layout (4x2 into 6x4) with yPixelStride = 2 and padded row stride.
    constexpr uint32_t SRC_WIDTH = 4;
    constexpr uint32_t SRC_HEIGHT = 2;
    constexpr uint32_t Y_ROW_STRIDE = 10;
    std::vector<uint8_t> ySrc(SRC_HEIGHT * Y_ROW_STRIDE, 0xEE);
    for (uint32_t r = 0; r < SRC_HEIGHT; ++r) {
        for (uint32_t c = 0; c < SRC_WIDTH; ++c) {
            ySrc[r * Y_ROW_STRIDE + c * 2] = static_cast<uint8_t>(10 * (r + 1) + c);
        }
    }

    // Semi-planar interleaved UV buffer (pixelStride = 2) with row padding (2 chroma samples/row).
    std::vector<uint8_t> uvSrc = {
        /*u0*/ 50, /*v0*/ 60, /*u1*/ 51, /*v1*/ 61, /*pad*/ 0xDD, 0xDD,
    };

    Yuv420SourcePlanes const src = {
        .yData = ySrc.data(),
        .yRowStride = Y_ROW_STRIDE,
        .yPixelStride = 2,
        .uData = uvSrc.data(),
        .uRowStride = 6,
        .uPixelStride = 2,
        .vData = uvSrc.data() + 1,
        .vRowStride = 6,
        .vPixelStride = 2,
        .chromaWidth = 2,
        .chromaHeight = 1,
    };

    constexpr uint8_t SENTINEL = 0x5A;
    std::vector<uint8_t> dst(static_cast<size_t>(layout.totalBufferSize) + 16, SENTINEL);

    ASSERT_TRUE(packYuv420ToNv12(src, SRC_WIDTH, SRC_HEIGHT, dst.data(),
            static_cast<size_t>(layout.totalBufferSize), layout));

    // Row 0: [10, 11, 12, 13] clamped to [10, 11, 12, 13, 13, 13].
    EXPECT_EQ(dst[0 * 6 + 0], 10u);
    EXPECT_EQ(dst[0 * 6 + 3], 13u);
    EXPECT_EQ(dst[0 * 6 + 4], 13u);
    EXPECT_EQ(dst[0 * 6 + 5], 13u);
    // Rows 2 and 3 clamp to row 1: [20, 21, 22, 23, 23, 23].
    EXPECT_EQ(dst[2 * 6 + 0], 20u);
    EXPECT_EQ(dst[3 * 6 + 5], 23u);

    // UV plane: chroma rows 0 and 1 both clamp to src chroma row 0, col 2 clamps to col 1.
    size_t const uvBase = static_cast<size_t>(layout.uvPlaneOffset);
    EXPECT_EQ(dst[uvBase + 0], 50u);
    EXPECT_EQ(dst[uvBase + 1], 60u);
    EXPECT_EQ(dst[uvBase + 2], 51u);
    EXPECT_EQ(dst[uvBase + 3], 61u);
    EXPECT_EQ(dst[uvBase + 4], 51u);
    EXPECT_EQ(dst[uvBase + 5], 61u);
    EXPECT_EQ(dst[uvBase + 6 + 0], 50u);
    EXPECT_EQ(dst[uvBase + 6 + 1], 60u);
    EXPECT_EQ(dst[uvBase + 6 + 4], 51u);
    EXPECT_EQ(dst[uvBase + 6 + 5], 61u);

    for (size_t i = static_cast<size_t>(layout.totalBufferSize); i < dst.size(); ++i) {
        EXPECT_EQ(dst[i], SENTINEL);
    }
}

// Packs pictures of various sizes with every chroma layout, and compares the result with a
// straightforward implementation of the conversion.
TEST(VulkanYuvStagingTest, PackChromaLayouts) {
    enum class Chroma { NV12, NV12_UNEQUAL_ROW_STRIDES, NV21, I420, YV12, STRIDED };
    constexpr uint8_t SENTINEL = 0xA5;
    constexpr size_t GUARD_SIZE = 32;

    auto const u = [](uint32_t row, uint32_t col) { return uint8_t(3 + row * 7 + col * 5); };
    auto const v = [](uint32_t row, uint32_t col) { return uint8_t(101 + row * 11 + col * 3); };

    // 1023 and above need more than one of the chunks used to interleave planar chroma.
    for (uint32_t const width: { 1u, 2u, 3u, 16u, 17u, 511u, 512u, 513u, 1023u, 1026u, 1920u }) {
        for (uint32_t const height: { 1u, 2u, 5u }) {
            for (uint32_t const padding: { 0u, 13u }) {
                for (Chroma const chroma: { Chroma::NV12, Chroma::NV12_UNEQUAL_ROW_STRIDES,
                             Chroma::NV21, Chroma::I420, Chroma::YV12, Chroma::STRIDED }) {
                    SCOPED_TRACE(testing::Message() << width << "x" << height << " padding="
                                                    << padding << " chroma=" << int(chroma));
                    uint32_t const chromaWidth = (width + 1) / 2;
                    uint32_t const chromaHeight = (height + 1) / 2;
                    bool const isPlanar = chroma == Chroma::I420 || chroma == Chroma::YV12;
                    uint32_t const pixelStride = isPlanar ? 1 : (chroma == Chroma::STRIDED ? 3 : 2);
                    uint32_t const rowStride = chromaWidth * pixelStride + padding;
                    // The rows of both planes are only side by side if they have the same stride.
                    uint32_t const vRowStride = chroma == Chroma::NV12_UNEQUAL_ROW_STRIDES
                            ? rowStride * 2
                            : rowStride;

                    // Both planes are in the same allocation, which has the exact size, such that
                    // ASan catches any read past the end.
                    size_t const planeSize = size_t(rowStride) * chromaHeight;
                    size_t uOffset = 0;
                    size_t vOffset = 1;
                    size_t uvSize = size_t(vRowStride) * (chromaHeight - 1) + 1 +
                            size_t(chromaWidth - 1) * pixelStride + 1;
                    if (chroma == Chroma::NV21) {
                        std::swap(uOffset, vOffset);
                    } else if (chroma == Chroma::I420) {
                        vOffset = planeSize;
                        uvSize = 2 * planeSize;
                    } else if (chroma == Chroma::YV12) {
                        uOffset = planeSize;
                        vOffset = 0;
                        uvSize = 2 * planeSize;
                    }
                    std::vector<uint8_t> uvSrc(uvSize, 0xEE);
                    for (uint32_t r = 0; r < chromaHeight; ++r) {
                        for (uint32_t c = 0; c < chromaWidth; ++c) {
                            uvSrc[vOffset + size_t(r) * vRowStride + c * pixelStride] = v(r, c);
                        }
                    }
                    // This may overwrite some V samples if the row strides are not the same, so
                    // what we expect is what the source ends up with, not what was written to it.
                    for (uint32_t r = 0; r < chromaHeight; ++r) {
                        for (uint32_t c = 0; c < chromaWidth; ++c) {
                            uvSrc[uOffset + size_t(r) * rowStride + c * pixelStride] = u(r, c);
                        }
                    }
                    std::vector<uint8_t> const ySrc(size_t(width) * height, 42);

                    Yuv420SourcePlanes const src = {
                        .yData = ySrc.data(),
                        .yRowStride = width,
                        .yPixelStride = 1,
                        .uData = uvSrc.data() + uOffset,
                        .uRowStride = rowStride,
                        .uPixelStride = pixelStride,
                        .vData = uvSrc.data() + vOffset,
                        .vRowStride = vRowStride,
                        .vPixelStride = pixelStride,
                        .chromaWidth = chromaWidth,
                        .chromaHeight = chromaHeight,
                    };

                    auto const layout = computeYuv420StagingLayout(width, height);
                    ASSERT_TRUE(layout.valid());
                    size_t const dstSize = size_t(layout.totalBufferSize);
                    std::vector<uint8_t> dst(GUARD_SIZE + dstSize + GUARD_SIZE, SENTINEL);
                    ASSERT_TRUE(packYuv420ToNv12(src, width, height, dst.data() + GUARD_SIZE,
                            dstSize, layout));

                    std::vector<uint8_t> expected(dst.size(), SENTINEL);
                    uint8_t* const expectedY = expected.data() + GUARD_SIZE;
                    std::fill_n(expectedY, size_t(layout.yPlaneSize), uint8_t(42));
                    uint8_t* const expectedUv = expectedY + size_t(layout.uvPlaneOffset);
                    for (uint32_t r = 0; r < layout.chromaHeight; ++r) {
                        for (uint32_t c = 0; c < layout.chromaWidth; ++c) {
                            uint8_t* const sample =
                                    expectedUv + size_t(r) * layout.uvRowStride + c * 2;
                            sample[0] = src.uData[size_t(r) * rowStride + c * pixelStride];
                            sample[1] = src.vData[size_t(r) * vRowStride + c * pixelStride];
                        }
                    }
                    EXPECT_EQ(dst, expected);
                }
            }
        }
    }
}

TEST(VulkanYuvStagingTest, PackRejectsInvalidInputsAndUndersizedBuffer) {
    auto const layout = computeYuv420StagingLayout(4, 4);
    ASSERT_TRUE(layout.valid());
    std::vector<uint8_t> ySrc(16, 1);
    std::vector<uint8_t> uSrc(4, 2);
    std::vector<uint8_t> vSrc(4, 3);
    std::vector<uint8_t> dst(static_cast<size_t>(layout.totalBufferSize), 0);

    Yuv420SourcePlanes const validSrc = {
        .yData = ySrc.data(),
        .yRowStride = 4,
        .yPixelStride = 1,
        .uData = uSrc.data(),
        .uRowStride = 2,
        .uPixelStride = 1,
        .vData = vSrc.data(),
        .vRowStride = 2,
        .vPixelStride = 1,
        .chromaWidth = 2,
        .chromaHeight = 2,
    };

    // Sanity check: every rejection below is relative to an input that packs.
    ASSERT_TRUE(packYuv420ToNv12(validSrc, 4, 4, dst.data(), dst.size(), layout));

    // Undersized destination buffer.
    EXPECT_FALSE(packYuv420ToNv12(validSrc, 4, 4, dst.data(),
            static_cast<size_t>(layout.totalBufferSize) - 1, layout));

    // Null destination or plane pointer.
    EXPECT_FALSE(packYuv420ToNv12(validSrc, 4, 4, nullptr, dst.size(), layout));
    Yuv420SourcePlanes nullU = validSrc;
    nullU.uData = nullptr;
    EXPECT_FALSE(packYuv420ToNv12(nullU, 4, 4, dst.data(), dst.size(), layout));

    // Zero pixelStride or insufficient rowStride.
    Yuv420SourcePlanes zeroPixelStride = validSrc;
    zeroPixelStride.uPixelStride = 0;
    EXPECT_FALSE(packYuv420ToNv12(zeroPixelStride, 4, 4, dst.data(), dst.size(), layout));

    Yuv420SourcePlanes zeroChromaWidth = validSrc;
    zeroChromaWidth.chromaWidth = 0;
    EXPECT_FALSE(packYuv420ToNv12(zeroChromaWidth, 4, 4, dst.data(), dst.size(), layout));

    Yuv420SourcePlanes zeroChromaHeight = validSrc;
    zeroChromaHeight.chromaHeight = 0;
    EXPECT_FALSE(packYuv420ToNv12(zeroChromaHeight, 4, 4, dst.data(), dst.size(), layout));

    Yuv420SourcePlanes shortRowStride = validSrc;
    shortRowStride.uPixelStride = 2;
    shortRowStride.uRowStride = 2;
    EXPECT_FALSE(packYuv420ToNv12(shortRowStride, 4, 4, dst.data(), dst.size(), layout));

    // High pixelStride values that would wrap around 32-bit size_t multiplication.
    Yuv420SourcePlanes wrapLumaStride = validSrc;
    wrapLumaStride.yPixelStride = 0x80000000u;
    wrapLumaStride.yRowStride = 3;
    EXPECT_FALSE(packYuv420ToNv12(wrapLumaStride, 3, 2, dst.data(), dst.size(), layout));

    auto const wideLayout = computeYuv420StagingLayout(18, 2);
    ASSERT_TRUE(wideLayout.valid());
    std::vector<uint8_t> wideDst(static_cast<size_t>(wideLayout.totalBufferSize), 0);
    Yuv420SourcePlanes wrapLuma17 = validSrc;
    wrapLuma17.yPixelStride = 0x10000001u;
    wrapLuma17.yRowStride = 17;
    EXPECT_FALSE(packYuv420ToNv12(wrapLuma17, 17, 2, wideDst.data(), wideDst.size(), wideLayout));

    // Luma and V strides are valid for 6x2, so only the U pixel stride can reject this.
    std::vector<uint8_t> wideYSrc(6 * 2, 1);
    Yuv420SourcePlanes wrapChromaStride = validSrc;
    wrapChromaStride.yData = wideYSrc.data();
    wrapChromaStride.yRowStride = 6;
    wrapChromaStride.vRowStride = 3;
    wrapChromaStride.chromaWidth = 3;
    wrapChromaStride.uPixelStride = 0x80000000u;
    wrapChromaStride.uRowStride = 3;
    EXPECT_FALSE(packYuv420ToNv12(wrapChromaStride, 6, 2, wideDst.data(), wideDst.size(),
            wideLayout));

    // Malformed Yuv420StagingLayout invariants must be rejected.
    Yuv420StagingLayout oddImageWidth = layout;
    oddImageWidth.imageWidth = 3;
    EXPECT_FALSE(packYuv420ToNv12(validSrc, 2, 2, dst.data(), dst.size(), oddImageWidth));

    Yuv420StagingLayout badChromaWidth = layout;
    badChromaWidth.chromaWidth = 3;
    EXPECT_FALSE(packYuv420ToNv12(validSrc, 4, 4, dst.data(), dst.size(), badChromaWidth));

    Yuv420StagingLayout shortYRowStride = layout;
    shortYRowStride.yRowStride = 2;
    EXPECT_FALSE(packYuv420ToNv12(validSrc, 4, 4, dst.data(), dst.size(), shortYRowStride));

    Yuv420StagingLayout overlappingUv = layout;
    overlappingUv.uvPlaneOffset = layout.yPlaneSize - 1;
    EXPECT_FALSE(packYuv420ToNv12(validSrc, 4, 4, dst.data(), dst.size(), overlappingUv));

    Yuv420StagingLayout outOfBoundsUv = layout;
    outOfBoundsUv.uvPlaneOffset = layout.totalBufferSize;
    EXPECT_FALSE(packYuv420ToNv12(validSrc, 4, 4, dst.data(), dst.size(), outOfBoundsUv));
}

} // namespace filament::backend::fvkutils
