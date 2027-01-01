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

#include "taa_metrics.h"

#include <image/LinearImage.h>

#include <utils/Path.h>

#include <math/scalar.h>
#include <math/vec2.h>
#include <math/vec3.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace filament::math;
using namespace filament::tools::taa;
using image::LinearImage;

// Note: LinearImage's copy constructor shares pixel memory; `cloneImage` performs a deep copy so
// synthetic perturbations never mutate the reference image in place.
LinearImage cloneImage(LinearImage const& src) {
    LinearImage dst(src.getWidth(), src.getHeight(), src.getChannels());
    size_t const bytes =
            size_t(src.getWidth()) * src.getHeight() * src.getChannels() * sizeof(float);
    std::memcpy(dst.getPixelRef(), src.getPixelRef(), bytes);
    return dst;
}

LinearImage makeSolidImage(uint32_t const w, uint32_t const h, float3 const rgb) {
    LinearImage img(w, h, 3);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            float* p = img.getPixelRef(x, y);
            p[0] = rgb.x;
            p[1] = rgb.y;
            p[2] = rgb.z;
        }
    }
    return img;
}

void fillRect(LinearImage& img, uint32_t const x0, uint32_t const y0, uint32_t const x1,
        uint32_t const y1, float3 const rgb) {
    uint32_t const w = img.getWidth();
    uint32_t const h = img.getHeight();
    for (uint32_t y = y0; y < std::min(y1, h); y++) {
        for (uint32_t x = x0; x < std::min(x1, w); x++) {
            float* p = img.getPixelRef(x, y);
            p[0] = rgb.x;
            p[1] = rgb.y;
            p[2] = rgb.z;
        }
    }
}

// ================================================================================================
// 1. Reference Filters, Halton Jitter, sRGB Decode & Luminance
// ================================================================================================

TEST(TaaMetricsTest, ReferenceFiltersAndHaltonJitterProperties) {
    EXPECT_FLOAT_EQ(filterRadius(ReferenceFilter::BOX), 0.5f);
    EXPECT_FLOAT_EQ(filterRadius(ReferenceFilter::LANCZOS), 2.0f);
    EXPECT_FLOAT_EQ(filterRadius(ReferenceFilter::LANCZOS_FILAMENT), 2.0f);

    // Exact cardinal points and symmetry for both Lanczos-2 variants.
    EXPECT_FLOAT_EQ(lanczos2(0.0f), 1.0f);
    EXPECT_FLOAT_EQ(lanczos2Filament(0.0f), 1.0f);
    EXPECT_NEAR(lanczos2(1.0f), 0.0f, 1e-6f);
    EXPECT_NEAR(lanczos2Filament(1.0f), 0.0f, 1e-6f);
    EXPECT_FLOAT_EQ(lanczos2(2.0f), 0.0f);
    EXPECT_FLOAT_EQ(lanczos2Filament(2.0f), 0.0f);
    EXPECT_FLOAT_EQ(lanczos2(2.5f), 0.0f);
    EXPECT_FLOAT_EQ(lanczos2Filament(2.5f), 0.0f);

    // Negative lobes in (1, 2) and even symmetry.
    EXPECT_LT(lanczos2(1.5f), 0.0f);
    EXPECT_LT(lanczos2Filament(1.5f), 0.0f);
    EXPECT_FLOAT_EQ(lanczos2(-1.3f), lanczos2(1.3f));
    EXPECT_FLOAT_EQ(lanczos2Filament(-1.3f), lanczos2Filament(1.3f));

    // Separability of 2D filterWeight.
    float2 const off{ 0.4f, -1.2f };
    EXPECT_NEAR(filterWeight(off, ReferenceFilter::LANCZOS),
            lanczos2(off.x) * lanczos2(off.y), 1e-6f);
    EXPECT_NEAR(filterWeight(off, ReferenceFilter::LANCZOS_FILAMENT),
            lanczos2Filament(off.x) * lanczos2Filament(off.y), 1e-6f);

    // Halton jitter must stay within [-radius, +radius] and be zero-mean centered over 256 samples.
    double2 meanBox = {};
    for (size_t i = 0; i < 256; i++) {
        float2 const j = haltonJitter(i, ReferenceFilter::BOX);
        EXPECT_GE(j.x, -0.5f);
        EXPECT_LE(j.x, 0.5f);
        EXPECT_GE(j.y, -0.5f);
        EXPECT_LE(j.y, 0.5f);
        meanBox.x += j.x;
        meanBox.y += j.y;
    }
    meanBox /= 256.0;
    EXPECT_NEAR(meanBox.x, 0.0, 0.01);
    EXPECT_NEAR(meanBox.y, 0.0, 0.01);
}

TEST(TaaMetricsTest, DecodeFlipsBottomUpAndAppliesExactSrgbTransfer) {
    // 2x2 bottom-up RGBA buffer:
    // Row 0 in memory = bottom of screen -> decoded y = 1.
    // Row 1 in memory = top of screen    -> decoded y = 0.
    uint8_t const rgba[2 * 2 * 4] = {
        // Memory row 0 (bottom-left: black, bottom-right: linear toe 10/255)
        0, 0, 0, 255,       10, 10, 10, 128,
        // Memory row 1 (top-left: mid-grey 128/255, top-right: white 255/255)
        128, 0, 0, 0,       255, 255, 255, 64,
    };

    LinearImage const img = decode(rgba, 2, 2);
    ASSERT_EQ(img.getWidth(), 2u);
    ASSERT_EQ(img.getHeight(), 2u);
    ASSERT_EQ(img.getChannels(), 3u);

    // Top-left (0, 0) comes from memory row 1, col 0 (R = 128/255, G = 0, B = 0).
    float const expectedMid = std::pow(((128.0f / 255.0f) + 0.055f) / 1.055f, 2.4f);
    EXPECT_NEAR(img.getPixelRef(0, 0)[0], expectedMid, 1e-6f);
    EXPECT_FLOAT_EQ(img.getPixelRef(0, 0)[1], 0.0f);
    EXPECT_FLOAT_EQ(img.getPixelRef(0, 0)[2], 0.0f);

    // Top-right (1, 0) comes from memory row 1, col 1 (white).
    EXPECT_NEAR(img.getPixelRef(1, 0)[0], 1.0f, 1e-6f);
    EXPECT_NEAR(img.getPixelRef(1, 0)[1], 1.0f, 1e-6f);
    EXPECT_NEAR(img.getPixelRef(1, 0)[2], 1.0f, 1e-6f);

    // Bottom-left (0, 1) comes from memory row 0, col 0 (black).
    EXPECT_FLOAT_EQ(img.getPixelRef(0, 1)[0], 0.0f);

    // Bottom-right (1, 1) comes from memory row 0, col 1 (10/255 <= 0.04045 linear toe).
    float const expectedToe = (10.0f / 255.0f) / 12.92f;
    EXPECT_NEAR(img.getPixelRef(1, 1)[0], expectedToe, 1e-6f);
}

TEST(TaaMetricsTest, LumaAndBilinearSampling) {
    float const rgb[3] = { 1.0f, 0.5f, 0.25f };
    EXPECT_NEAR(luma(rgb), 0.2126f * 1.0f + 0.7152f * 0.5f + 0.0722f * 0.25f, 1e-6f);

    LinearImage img = makeSolidImage(4, 4, { 0.0f, 0.0f, 0.0f });
    fillRect(img, 1, 1, 2, 2, { 1.0f, 1.0f, 1.0f }); // (1,1) has luma 1.0; neighbours 0.0
    EXPECT_NEAR(sampleLumaBilinear(img, 1.0, 1.0), 1.0, 1e-6);
    EXPECT_NEAR(sampleLumaBilinear(img, 0.5, 1.0), 0.5, 1e-6);
    EXPECT_NEAR(sampleLumaBilinear(img, 0.5, 0.5), 0.25, 1e-6);
}

// ================================================================================================
// 2. Silhouette Mask, Foreground Mask & Diff Images
// ================================================================================================

TEST(TaaMetricsTest, EdgeMaskDetectsAndDilatesVerticalStepByOneTexel) {
    // Vertical step between x = 15 (0.1) and x = 16 (0.9) on a 32x32 image.
    LinearImage ref = makeSolidImage(32, 32, { 0.1f, 0.1f, 0.1f });
    fillRect(ref, 16, 0, 32, 32, { 0.9f, 0.9f, 0.9f });

    std::vector<uint8_t> const mask = edgeMask(ref, 0.08f);
    ASSERT_EQ(mask.size(), 32u * 32u);

    // Raw forward-difference gradient |l(x+1,y) - l(x,y)| > 0.08 fires at x = 15.
    // 3x3 dilation expands x = 15 to {14, 15, 16} for interior rows 2..29.
    for (uint32_t y = 2; y < 30; y++) {
        EXPECT_EQ(mask[y * 32 + 13], 0u);
        EXPECT_EQ(mask[y * 32 + 14], 1u);
        EXPECT_EQ(mask[y * 32 + 15], 1u);
        EXPECT_EQ(mask[y * 32 + 16], 1u);
        EXPECT_EQ(mask[y * 32 + 17], 0u);
    }
}

TEST(TaaMetricsTest, ForegroundMaskExcludesSkyboxRampAndIncludesObjectInterior) {
    // Smooth horizontal skybox ramp from (0.1, 0.2, 0.3) at x=0 to (0.3, 0.4, 0.5) at x=31.
    LinearImage ref(32, 32, 3);
    for (uint32_t y = 0; y < 32; y++) {
        for (uint32_t x = 0; x < 32; x++) {
            float const t = float(x) / 31.0f;
            float* p = ref.getPixelRef(x, y);
            p[0] = 0.1f * (1.0f - t) + 0.3f * t;
            p[1] = 0.2f * (1.0f - t) + 0.4f * t;
            p[2] = 0.3f * (1.0f - t) + 0.5f * t;
        }
    }
    // Place a solid object at [10..22) x [10..22) with distinct albedo (0.8, 0.5, 0.1).
    fillRect(ref, 10, 10, 22, 22, { 0.8f, 0.5f, 0.1f });

    std::vector<uint8_t> const sil = edgeMask(ref, 0.08f);
    std::vector<uint8_t> const fg = foregroundMask(ref, sil);

    // Skybox background corners/margins are excluded (0).
    EXPECT_EQ(fg[5 * 32 + 5], 0u);
    EXPECT_EQ(fg[5 * 32 + 27], 0u);
    // Flat interior pixel (16, 16) inside the object is included (1).
    EXPECT_EQ(fg[16 * 32 + 16], 1u);
}

// ================================================================================================
// 3. Spatial RMSE, Reference Alignment Self-Check & Percentile Stats
// ================================================================================================

TEST(TaaMetricsTest, RmseIdentityClosedFormAndMasking) {
    LinearImage const a = makeSolidImage(16, 16, { 0.2f, 0.4f, 0.6f });
    EXPECT_DOUBLE_EQ(rmse(a, a, nullptr), 0.0);

    LinearImage b = makeSolidImage(16, 16, { 0.3f, 0.6f, 0.9f }); // deltas: 0.1, 0.2, 0.3
    double const expected = std::sqrt((0.01 + 0.04 + 0.09) / 3.0);
    EXPECT_NEAR(rmse(a, b, nullptr), expected, 1e-6);

    // Mask selecting only the top-left quadrant where we reset b == a -> masked RMSE == 0.
    std::vector<uint8_t> mask(16 * 16, 0);
    for (uint32_t y = 0; y < 8; y++) {
        for (uint32_t x = 0; x < 8; x++) {
            mask[y * 16 + x] = 1;
            float* pb = b.getPixelRef(x, y);
            pb[0] = 0.2f;
            pb[1] = 0.4f;
            pb[2] = 0.6f;
        }
    }
    EXPECT_DOUBLE_EQ(rmse(a, b, &mask), 0.0);
}

TEST(TaaMetricsTest, MseToDbAndDistributionStatsClosedForm) {
    EXPECT_NEAR(mseToDb(1.0), 0.0, 1e-9);
    EXPECT_NEAR(mseToDb(1e-2), 20.0, 1e-9);
    EXPECT_NEAR(mseToDb(1e-4), 40.0, 1e-9);
    EXPECT_NEAR(mseToDb(0.0), 120.0, 1e-9); // clamped at 1e-12

    std::vector<double> const vals = { 1.0, 2.0, 3.0, 4.0, 5.0 };
    double p50 = 0, p95 = 0, iqr = 0, mean = 0, stddev = 0;
    computeDistributionStats(vals, &p50, &p95, &iqr, &mean, &stddev);
    EXPECT_DOUBLE_EQ(p50, 3.0);
    EXPECT_NEAR(p95, 4.8, 1e-9);
    EXPECT_DOUBLE_EQ(iqr, 2.0);
    EXPECT_DOUBLE_EQ(mean, 3.0);
    EXPECT_NEAR(stddev, std::sqrt(2.0), 1e-9);
}

TEST(TaaMetricsTest, ReferenceAlignmentDetectsSubtexelShift) {
    // Smooth 2D Gaussian blob so bilinear resampling is exact and free of step-aliasing.
    uint32_t const w = 48, h = 48;
    auto evalGaussian = [](double const x, double const y) -> float {
        double const dx = x - 24.0;
        double const dy = y - 24.0;
        return float(std::exp(-(dx * dx + dy * dy) / (2.0 * 4.5 * 4.5)));
    };

    LinearImage ref(w, h, 3);
    LinearImage capAligned(w, h, 3);
    LinearImage capShifted(w, h, 3);
    constexpr double kShiftX = 0.35;
    constexpr double kShiftY = -0.25;
    std::vector<uint8_t> mask(w * h, 1);

    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            float const vr = evalGaussian(double(x), double(y));
            // `shiftedRmse` evaluates b(x + dx, y + dy) against a(x, y): if capture(x, y) =
            // ref(x + kShiftX, y + kShiftY), best alignment offset is (kShiftX, kShiftY).
            float const vs = evalGaussian(double(x) + kShiftX, double(y) + kShiftY);
            for (int c = 0; c < 3; c++) {
                ref.getPixelRef(x, y)[c] = vr;
                capAligned.getPixelRef(x, y)[c] = vr;
                capShifted.getPixelRef(x, y)[c] = vs;
            }
        }
    }

    double3 const aligned = referenceAlignment(capAligned, ref, mask);
    EXPECT_NEAR(aligned.z, 0.0, 1e-6);

    double3 const misaligned = referenceAlignment(capShifted, ref, mask);
    EXPECT_NEAR(misaligned.x, kShiftX, 0.06);
    EXPECT_NEAR(misaligned.y, kShiftY, 0.06);
    EXPECT_GT(misaligned.z, 0.85);
}

// ================================================================================================
// 4. Laplacian Energy, Phase-Correlated Detail Transfer & Spurious HF
// ================================================================================================

TEST(TaaMetricsTest, HighFrequencyEnergyZeroOnLinearPlaneAndExactOnCheckerboard) {
    // A linear ramp f(x, y) = 0.02*x + 0.01*y + 0.1 has zero second derivative everywhere.
    LinearImage plane(16, 16, 3);
    for (uint32_t y = 0; y < 16; y++) {
        for (uint32_t x = 0; x < 16; x++) {
            float const v = 0.1f + 0.02f * float(x) + 0.01f * float(y);
            float* p = plane.getPixelRef(x, y);
            p[0] = p[1] = p[2] = v;
        }
    }
    EXPECT_NEAR(highFrequencyEnergy(plane), 0.0, 1e-10);

    // Checkerboard in {0, 1}: at every interior pixel, |4*1 - 0 - 0 - 0 - 0| = 4 -> L^2 = 16.
    LinearImage checker(16, 16, 3);
    for (uint32_t y = 0; y < 16; y++) {
        for (uint32_t x = 0; x < 16; x++) {
            float const v = ((x + y) & 1u) ? 1.0f : 0.0f;
            float* p = checker.getPixelRef(x, y);
            p[0] = p[1] = p[2] = v;
        }
    }
    EXPECT_NEAR(highFrequencyEnergy(checker), 16.0, 1e-5);
}

TEST(TaaMetricsTest, CompareLaplaciansSeparatesTrueDetailBlurOvershootAndGhostEdges) {
    // Reference has an isolated vertical bar at x = 10 on a 32x32 canvas.
    LinearImage ref = makeSolidImage(32, 32, { 0.2f, 0.2f, 0.2f });
    fillRect(ref, 10, 4, 11, 28, { 0.8f, 0.8f, 0.8f }); // delta = +0.6

    // 1. Identity -> detailTransfer = 1.0, spuriousHfRms = 0.0.
    LaplacianComparison const id = compareLaplacians(ref, ref);
    EXPECT_NEAR(id.detailTransfer, 1.0, 1e-6);
    EXPECT_NEAR(id.spuriousHfRms, 0.0, 1e-6);

    // 2. 50% attenuated amplitude (half-contrast blur) -> detailTransfer = 0.5, spurious = 0.0.
    LinearImage halfDetail = makeSolidImage(32, 32, { 0.2f, 0.2f, 0.2f });
    fillRect(halfDetail, 10, 4, 11, 28, { 0.5f, 0.5f, 0.5f }); // delta = +0.3
    LaplacianComparison const atten = compareLaplacians(halfDetail, ref);
    EXPECT_NEAR(atten.detailTransfer, 0.5, 1e-6);
    EXPECT_NEAR(atten.spuriousHfRms, 0.0, 1e-6);

    // 3. 130% oversharpened amplitude -> detailTransfer = 1.3, spuriousHfRms = 0.3 (overshoot).
    LinearImage overSharp = makeSolidImage(32, 32, { 0.2f, 0.2f, 0.2f });
    fillRect(overSharp, 10, 4, 11, 28, { 0.98f, 0.98f, 0.98f }); // delta = +0.78 = 1.3 * 0.6
    LaplacianComparison const over = compareLaplacians(overSharp, ref);
    EXPECT_NEAR(over.detailTransfer, 1.3, 1e-5);
    EXPECT_NEAR(over.spuriousHfRms, 0.3, 1e-5);

    // 4. Displaced ghost double-edge: 50% at true position x = 10 + 50% ghost copy at x = 20.
    //    Unaligned Laplacian energy increases, but phase-aligned `detailTransfer` stays at 0.5
    //    and `spuriousHfRms` isolates the orthogonal 0.5 ghost residual!
    LinearImage ghosted = cloneImage(halfDetail);
    fillRect(ghosted, 20, 4, 21, 28, { 0.5f, 0.5f, 0.5f });
    LaplacianComparison const ghost = compareLaplacians(ghosted, ref);
    EXPECT_NEAR(ghost.detailTransfer, 0.5, 1e-6);
    EXPECT_NEAR(ghost.spuriousHfRms, 0.5, 1e-6);

    // 5. Inverted phase -> detailTransfer = -1.0.
    LinearImage inverted = makeSolidImage(32, 32, { 0.8f, 0.8f, 0.8f });
    fillRect(inverted, 10, 4, 11, 28, { 0.2f, 0.2f, 0.2f });
    LaplacianComparison const inv = compareLaplacians(inverted, ref);
    EXPECT_NEAR(inv.detailTransfer, -1.0, 1e-5);
}

// ================================================================================================
// 5. Temporal Stability: Whole-Frame Variance, Top-1% RMS, Residual Drift RMS & SubpixelStar Rings
// ================================================================================================

TEST(TaaMetricsTest, TemporalVarianceAndTop1PctIsolationAndDriftCancellation) {
    // 100x100 = 10,000 pixels over 16 frames.
    // Top 1% = 100 pixels oscillate by +-0.20 around 0.50; remaining 9,900 pixels sit at 0.50.
    std::vector<LinearImage> captures;
    for (size_t k = 0; k < 16; k++) {
        LinearImage f = makeSolidImage(100, 100, { 0.5f, 0.5f, 0.5f });
        float const delta = (k % 2 == 0) ? 0.20f : -0.20f;
        fillRect(f, 10, 10, 20, 20, { 0.5f + delta, 0.5f + delta, 0.5f + delta }); // 10x10 = 100 px
        captures.push_back(std::move(f));
    }

    // Whole-frame variance is 0.01 * (0.20^2) = 0.0004 (diluted 100x in variance, 10x in RMS).
    EXPECT_NEAR(temporalVariance(captures, nullptr), 0.0004, 1e-7);
    // Top-1% RMS recovers the exact undiluted 0.20 shimmer amplitude!
    EXPECT_NEAR(topFractionTemporalRms(captures, nullptr, 0.01), 0.20, 1e-6);

    // Deterministic drift test: translating edge across 16 frames where capture[k] == reference[k].
    std::vector<LinearImage> driftRefs;
    std::vector<LinearImage> driftCapsClean;
    std::vector<LinearImage> driftCapsShimmer;
    for (size_t k = 0; k < 16; k++) {
        LinearImage ref = makeSolidImage(100, 100, { 0.1f, 0.1f, 0.1f });
        fillRect(ref, uint32_t(20 + k), 10, uint32_t(50 + k), 90, { 0.9f, 0.9f, 0.9f });
        LinearImage capShimmer = cloneImage(ref);
        float const d = (k % 2 == 0) ? 0.04f : -0.04f;
        fillRect(capShimmer, 0, 0, 10, 10, { 0.1f + d, 0.1f + d, 0.1f + d }); // 100 px = 1%
        driftCapsClean.push_back(cloneImage(ref));
        driftRefs.push_back(std::move(ref));
        driftCapsShimmer.push_back(std::move(capShimmer));
    }

    // Raw top-1% RMS sees the moving edge (> 0.3), while residual RMS cancels ground-truth motion!
    EXPECT_GT(topFractionTemporalRms(driftCapsClean, nullptr, 0.01), 0.30);
    EXPECT_NEAR(topFractionTemporalRms(driftCapsClean, &driftRefs, 0.01), 0.0, 1e-7);
    EXPECT_NEAR(topFractionTemporalRms(driftCapsShimmer, &driftRefs, 0.01), 0.04, 1e-6);
}

TEST(TaaMetricsTest, SubpixelStarRingsIsolateConcentricAnnuli) {
    constexpr double kRingMidRadius[4] = { 18.0, 28.0, 43.0, 65.0 };
    constexpr double kRingLo[4] = { 14.0, 22.0, 34.0, 52.0 };
    constexpr double kRingHi[4] = { 22.0, 34.0, 52.0, 78.0 };

    for (int targetRing = 0; targetRing < 4; targetRing++) {
        float const amp = 0.05f * float(targetRing + 1);
        std::vector<LinearImage> frames;
        for (size_t k = 0; k < 8; k++) {
            LinearImage img = makeSolidImage(512, 512, { 0.5f, 0.5f, 0.5f });
            float const v = 0.5f + ((k % 2 == 0) ? amp : -amp);
            for (uint32_t y = 190; y < 360; y++) {
                for (uint32_t x = 170; x < 345; x++) {
                    double const r = std::hypot(double(x) - 256.0, double(y) - 275.0);
                    if (r >= kRingLo[targetRing] && r < kRingHi[targetRing]) {
                        float* p = img.getPixelRef(x, y);
                        p[0] = p[1] = p[2] = v;
                    }
                }
            }
            (void) kRingMidRadius;
            frames.push_back(std::move(img));
        }

        SubpixelRingMetrics const res = subpixelRingFlicker(frames);
        for (int b = 0; b < 4; b++) {
            if (b == targetRing) {
                EXPECT_NEAR(res.ringStd[b], double(amp), 1e-5);
            } else {
                EXPECT_NEAR(res.ringStd[b], 0.0, 1e-7);
            }
        }
        // RMS across 4 rings when 1 ring has `amp` and 3 have 0 is sqrt(amp^2 / 4) = amp / 2.
        EXPECT_NEAR(res.rms, double(amp) * 0.5, 1e-5);
    }
}

// ================================================================================================
// 6. Motion Ghost Peak, Tail Error & Recovery Curve
// ================================================================================================

TEST(TaaMetricsTest, MotionCurveMetricsFloorSubtractionRecoveryAndFailure) {
    // 16-frame series, motion stops at frame 8.
    // Floor = 0.02, Peak = 0.10 -> transient = 0.08, 25% recovery threshold = 0.02 + 0.02 = 0.04.
    std::vector<double> const recoveredSeries = {
        0.02, 0.06, 0.09, 0.10, 0.09, 0.08, 0.08, 0.08, // moving 0..7
        0.07, 0.055, 0.045, 0.038, 0.025, 0.022, 0.021, 0.025 // static hold 8..15 (hits <= 0.04 at k=11 -> 3 frames)
    };
    MotionCurveMetrics const m = computeMotionCurveMetrics(recoveredSeries, 8);
    EXPECT_NEAR(m.edgeGhostPeak, 0.08, 1e-9);
    EXPECT_NEAR(m.edgeTailError, 0.005, 1e-9);
    EXPECT_NEAR(m.edgeEndRmse, 0.025, 1e-9);
    EXPECT_DOUBLE_EQ(m.edgeRecoveryFrames, 3.0);

    // Unrecovered series (stays at 0.05 > 0.04 threshold through frame 15) -> returns -1.0.
    std::vector<double> unrecovered = recoveredSeries;
    for (size_t k = 8; k < unrecovered.size(); k++) {
        unrecovered[k] = 0.05;
    }
    MotionCurveMetrics const unrec = computeMotionCurveMetrics(unrecovered, 8);
    EXPECT_DOUBLE_EQ(unrec.edgeRecoveryFrames, -1.0);
    EXPECT_NEAR(unrec.edgeTailError, 0.03, 1e-9);
}

TEST(TaaMetricsTest, HalfToFloatHandlesSpecialsAndSubnormals) {
    EXPECT_FLOAT_EQ(halfToFloat(0x0000), 0.0f);
    EXPECT_FLOAT_EQ(halfToFloat(0x8000), -0.0f);
    EXPECT_FLOAT_EQ(halfToFloat(0x3C00), 1.0f);
    EXPECT_FLOAT_EQ(halfToFloat(0xBC00), -1.0f);
    EXPECT_FLOAT_EQ(halfToFloat(0x4000), 2.0f);
    EXPECT_NEAR(halfToFloat(0x0001), std::ldexp(1.0f, -24), 1e-10f);
    EXPECT_TRUE(std::isinf(halfToFloat(0x7C00)) && halfToFloat(0x7C00) > 0.0f);
    EXPECT_TRUE(std::isinf(halfToFloat(0xFC00)) && halfToFloat(0xFC00) < 0.0f);
    EXPECT_TRUE(std::isnan(halfToFloat(0x7E00)));
}

TEST(TaaMetricsTest, WriteNpyFormatAndAlignment) {
    float const payload[6] = { 1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 6.0f };
    std::ostringstream ss(std::ios::binary);
    ASSERT_TRUE(writeNpy(ss, "<f4", { 2u, 3u }, payload, sizeof(payload)));
    std::string const bytes = ss.str();
    ASSERT_GE(bytes.size(), 64u + sizeof(payload));
    EXPECT_EQ(bytes.substr(0, 6), std::string("\x93NUMPY", 6));
    EXPECT_EQ(uint8_t(bytes[6]), 1u);
    EXPECT_EQ(uint8_t(bytes[7]), 0u);
    uint16_t const hdrLen = uint16_t(uint8_t(bytes[8])) | (uint16_t(uint8_t(bytes[9])) << 8);
    EXPECT_EQ((10u + hdrLen) % 64u, 0u);
    EXPECT_EQ(bytes.size(), 10u + hdrLen + sizeof(payload));
    std::string const hdr = bytes.substr(10, hdrLen);
    EXPECT_NE(hdr.find("'descr': '<f4'"), std::string::npos);
    EXPECT_NE(hdr.find("'shape': (2, 3)"), std::string::npos);
    EXPECT_EQ(hdr.back(), '\n');
    float decoded[6] = {};
    std::memcpy(decoded, bytes.data() + 10 + hdrLen, sizeof(decoded));
    for (int i = 0; i < 6; i++) {
        EXPECT_FLOAT_EQ(decoded[i], payload[i]);
    }
}

TEST(TaaMetricsTest, DevPreviewRenderersAndNanDetection) {
    // 2x1 RGBA16F: pixel 0 = (1.0, 0.0, 0.0, 1.0), pixel 1 = (NaN, 0.0, 0.0, 1.0)
    uint16_t const hdr[8] = { 0x3C00, 0x0000, 0x0000, 0x3C00, 0x7E00, 0x0000, 0x0000, 0x3C00 };
    BufferStats hdrStats{};
    LinearImage const hdrImg = renderHdrPreview(hdr, 2, 1, &hdrStats);
    ASSERT_EQ(hdrImg.getWidth(), 2u);
    EXPECT_EQ(hdrStats.nanCount, 1u);
    EXPECT_NEAR(hdrImg.getPixelRef(0, 0)[0], 0.5f, 1e-4f); // Reinhard(1) = 0.5
    // NaN pixel highlighted in bright magenta (1, 0, 1)
    EXPECT_FLOAT_EQ(hdrImg.getPixelRef(1, 0)[0], 1.0f);
    EXPECT_FLOAT_EQ(hdrImg.getPixelRef(1, 0)[1], 0.0f);
    EXPECT_FLOAT_EQ(hdrImg.getPixelRef(1, 0)[2], 1.0f);

    // 2x1 Depth: sky (0.0) and foreground (0.25)
    float const depth[2] = { 0.0f, 0.25f };
    BufferStats depthStats{};
    LinearImage const depthImg = renderDepthPreview(depth, 2, 1, &depthStats);
    ASSERT_EQ(depthImg.getWidth(), 2u);
    EXPECT_EQ(depthStats.nanCount, 0u);
    EXPECT_GT(luma(depthImg.getPixelRef(1, 0)), luma(depthImg.getPixelRef(0, 0)));

    // 2x1 Motion vectors: zero vs moving (+0.05 UV * -100 = -5 px)
    uint16_t const mv[4] = { 0x0000, 0x0000, 0x2A66, 0x0000 }; // ~0.05 in f16
    BufferStats mvStats{};
    LinearImage const mvImg = renderMotionVectorsPreview(mv, 2, 1, { -100.0f, -100.0f }, &mvStats);
    EXPECT_FLOAT_EQ(luma(mvImg.getPixelRef(0, 0)), 0.0f);
    EXPECT_GT(luma(mvImg.getPixelRef(1, 0)), 0.01f);
    EXPECT_GT(mvStats.maxVal, 4.0);

}

TEST(TaaMetricsTest, ComputeTimingDiscrepancyMsBimodalAndSpoofing) {
    // Bimodal clock step mid-window: 76 frames at 8.8 ms then 52 frames at 22.2 ms. Median stays
    // at 8.8 ms while window mean (and wall-clock per frame) is ~14.24 ms. Mean-vs-mean
    // cross-check must pass instead of fabricating a >5 ms discrepancy from p50 vs wall mean.
    std::vector<double> bimodalFrame(76, 8.8);
    bimodalFrame.insert(bimodalFrame.end(), 52, 22.2);
    std::vector<double> steadyBase(128, 0.72);
    double fP50 = 0.0, fP95 = 0.0, fIqr = 0.0, fMean = 0.0, fStd = 0.0;
    double bP50 = 0.0, bP95 = 0.0, bIqr = 0.0, bMean = 0.0, bStd = 0.0;
    computeDistributionStats(bimodalFrame, &fP50, &fP95, &fIqr, &fMean, &fStd);
    computeDistributionStats(steadyBase, &bP50, &bP95, &bIqr, &bMean, &bStd);
    EXPECT_NEAR(fP50, 8.8, 1e-6);
    EXPECT_GT(fMean - fP50, 5.0);
    double const bimodalDisc = computeTimingDiscrepancyMs(fMean, bMean, fMean + 0.05, bMean + 0.08);
    EXPECT_NEAR(bimodalDisc, 0.0, 1e-6);
    EXPECT_LE(bimodalDisc, std::max(0.5, 0.25 * fP50));

    // Slightly higher upscaled wall overhead still stays well within tolerance.
    EXPECT_NEAR(computeTimingDiscrepancyMs(fMean, bMean, fMean + 0.15, bMean + 0.05), 0.10, 1e-6);

    // All three spoofing directions are caught when means disagree with wall-clock means:
    // 1. Under-reported upscaler GPU cost vs incremental wall time.
    EXPECT_NEAR(computeTimingDiscrepancyMs(4.0, 1.0, 10.0, 1.2), 5.8, 1e-6);
    // 2. Over-reported baseline GPU time above baseline wall time.
    EXPECT_NEAR(computeTimingDiscrepancyMs(8.0, 3.5, 7.5, 1.5), 2.0, 1e-6);
    // 3. Over-reported upscaled frame GPU time above upscaled wall time.
    EXPECT_NEAR(computeTimingDiscrepancyMs(12.0, 1.0, 9.0, 1.1), 3.0, 1e-6);
}

TEST(TaaMetricsTest, WriteTextFileCreatesParentsAndFailsOnUnwritablePath) {
    namespace fs = std::filesystem;
    char const* const tmpEnv = std::getenv("TMPDIR");
    fs::path const baseDir = (tmpEnv && tmpEnv[0] != '\0')
            ? fs::path(tmpEnv)
            : fs::current_path();
    fs::path const rootDir = baseDir / "test_taa_metrics_write_text_file";
    std::error_code ec;
    fs::remove_all(rootDir, ec);
    ASSERT_TRUE(fs::create_directories(rootDir, ec));

    // Nested non-existent parent directories are created and exact contents are written.
    fs::path const nestedFile = rootDir / "nested" / "sub" / "dir" / "out.json";
    std::string const payload = "{\n  \"ok\": true\n}\n";
    std::string err;
    EXPECT_TRUE(writeTextFile(utils::Path(nestedFile.string()), payload, &err)) << err;
    EXPECT_TRUE(err.empty());
    ASSERT_TRUE(fs::is_regular_file(nestedFile));
    {
        std::ifstream in(nestedFile, std::ios::binary);
        std::string const readBack(
                (std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(readBack, payload);
    }

    // Empty output path fails cleanly.
    err.clear();
    EXPECT_FALSE(writeTextFile(utils::Path(""), payload, &err));
    EXPECT_FALSE(err.empty());

    // Parent component that is an existing regular file fails cleanly (both direct and nested).
    fs::path const blocker = rootDir / "blocker_file";
    ASSERT_TRUE(writeTextFile(utils::Path(blocker.string()), "x", &err)) << err;

    err.clear();
    EXPECT_FALSE(writeTextFile(utils::Path((blocker / "out.json").string()), payload, &err));
    EXPECT_FALSE(err.empty());

    err.clear();
    EXPECT_FALSE(writeTextFile(
            utils::Path((blocker / "deeper" / "out.json").string()), payload, &err));
    EXPECT_FALSE(err.empty());

    // Existing directory as target file fails cleanly.
    err.clear();
    EXPECT_FALSE(writeTextFile(utils::Path((rootDir / "nested").string()), payload, &err));
    EXPECT_FALSE(err.empty());

    fs::remove_all(rootDir, ec);
}

} // namespace

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
