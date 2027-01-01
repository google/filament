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

#include <math/scalar.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <ostream>
#include <string>

namespace filament::tools::taa {

using namespace filament::math;
using namespace image;

float haltonSample(unsigned int i, unsigned int const b) noexcept {
    i += 409u;
    float f = 1.0f;
    float r = 0.0f;
    while (i > 0u) {
        f /= float(b);
        r += f * float(i % b);
        i /= b;
    }
    return r;
}

float filterRadius(ReferenceFilter const filter) noexcept {
    return filter == ReferenceFilter::BOX ? 0.5f : 2.0f;
}

float sinc(float const x) noexcept {
    if (x == 0.0f) {
        return 1.0f;
    }
    float const px = float(F_PI) * x;
    return std::sin(px) / px;
}

float lanczos2(float const x) noexcept {
    return std::abs(x) >= 2.0f ? 0.0f : sinc(x) * sinc(x * 0.5f);
}

float lanczos2Filament(float const x) noexcept {
    if (std::abs(x) >= 2.0f) {
        return 0.0f;
    }
    float const x2 = x * x;
    float const wA = x2 - 4.0f;
    float const wA2 = wA * wA;
    float const wC = x2 - 1.0f;
    float const wD = -0.354377f * x2 + 1.0f;
    float const wE = wC * wD;
    return wA2 * wE * (-1.0f / 16.0f);
}

float filterWeight(float2 const offset, ReferenceFilter const filter) noexcept {
    switch (filter) {
        case ReferenceFilter::BOX:
            return 1.0f;
        case ReferenceFilter::LANCZOS:
            return lanczos2(offset.x) * lanczos2(offset.y);
        case ReferenceFilter::LANCZOS_FILAMENT:
            return lanczos2Filament(offset.x) * lanczos2Filament(offset.y);
    }
    return 1.0f;
}

float2 haltonJitter(size_t const index, ReferenceFilter const filter) noexcept {
    float const scale = 2.0f * filterRadius(filter);
    return { (haltonSample(unsigned(index), 2u) - 0.5f) * scale,
             (haltonSample(unsigned(index), 3u) - 0.5f) * scale };
}

char const* referenceFilterName(ReferenceFilter const filter) noexcept {
    switch (filter) {
        case ReferenceFilter::BOX: return "box";
        case ReferenceFilter::LANCZOS: return "lanczos";
        case ReferenceFilter::LANCZOS_FILAMENT: return "lanczos-filament";
    }
    return "box";
}

float srgbToLinear(float const c) noexcept {
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

LinearImage decode(uint8_t const* rgba, uint32_t const w, uint32_t const h) {
    LinearImage out(w, h, 3);
    float* dst = out.getPixelRef();
    for (uint32_t y = 0; y < h; y++) {
        uint8_t const* src = rgba + size_t(h - 1 - y) * w * 4;
        for (uint32_t x = 0; x < w; x++) {
            for (uint32_t c = 0; c < 3; c++) {
                dst[(size_t(y) * w + x) * 3 + c] =
                        srgbToLinear(float(src[x * 4 + c]) * (1.0f / 255.0f));
            }
        }
    }
    return out;
}

float luma(float const* p) noexcept {
    return 0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2];
}

double sampleLumaBilinear(LinearImage const& img, double const sx, double const sy) noexcept {
    uint32_t const w = img.getWidth();
    uint32_t const h = img.getHeight();
    if (w == 0 || h == 0) {
        return 0.0;
    }
    double const cx = std::clamp(sx, 0.0, double(w - 1));
    double const cy = std::clamp(sy, 0.0, double(h - 1));
    uint32_t const x0 = uint32_t(std::floor(cx));
    uint32_t const y0 = uint32_t(std::floor(cy));
    uint32_t const x1 = std::min(w - 1, x0 + 1);
    uint32_t const y1 = std::min(h - 1, y0 + 1);
    double const fx = cx - double(x0);
    double const fy = cy - double(y0);
    double const l00 = double(luma(img.getPixelRef(x0, y0)));
    double const l10 = double(luma(img.getPixelRef(x1, y0)));
    double const l01 = double(luma(img.getPixelRef(x0, y1)));
    double const l11 = double(luma(img.getPixelRef(x1, y1)));
    double const top = l00 * (1.0 - fx) + l10 * fx;
    double const bot = l01 * (1.0 - fx) + l11 * fx;
    return top * (1.0 - fy) + bot * fy;
}

std::vector<uint8_t> edgeMask(LinearImage const& reference, float const threshold) {
    uint32_t const w = reference.getWidth();
    uint32_t const h = reference.getHeight();
    std::vector<uint8_t> raw(size_t(w) * h, 0);
    for (uint32_t y = 1; y + 1 < h; y++) {
        for (uint32_t x = 1; x + 1 < w; x++) {
            float const l  = luma(reference.getPixelRef(x, y));
            float const lx = luma(reference.getPixelRef(x + 1, y));
            float const ly = luma(reference.getPixelRef(x, y + 1));
            float const gradient = std::abs(lx - l) + std::abs(ly - l);
            raw[size_t(y) * w + x] = gradient > threshold ? 1 : 0;
        }
    }
    std::vector<uint8_t> mask(size_t(w) * h, 0);
    for (uint32_t y = 1; y + 1 < h; y++) {
        for (uint32_t x = 1; x + 1 < w; x++) {
            uint8_t v = 0;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    v |= raw[size_t(y + dy) * w + (x + dx)];
                }
            }
            mask[size_t(y) * w + x] = v;
        }
    }
    return mask;
}

std::vector<uint8_t> foregroundMask(LinearImage const& reference,
        std::vector<uint8_t> const& silhouetteMask) {
    uint32_t const w = reference.getWidth();
    uint32_t const h = reference.getHeight();
    std::vector<uint8_t> fg(size_t(w) * h, 0);
    if (w < 3 || h < 3) {
        std::fill(fg.begin(), fg.end(), uint8_t(1));
        return fg;
    }
    size_t activeCount = 0;
    double const invWm1 = 1.0 / double(std::max<uint32_t>(1u, w - 1));
    for (uint32_t y = 0; y < h; y++) {
        float const* leftBg = reference.getPixelRef(0, y);
        float const* rightBg = reference.getPixelRef(w - 1, y);
        for (uint32_t x = 0; x < w; x++) {
            size_t const idx = size_t(y) * w + x;
            if (idx < silhouetteMask.size() && silhouetteMask[idx]) {
                fg[idx] = 1;
                activeCount++;
                continue;
            }
            float const* p = reference.getPixelRef(x, y);
            double const t = double(x) * invWm1;
            double rgbDiffSq = 0.0;
            for (int c = 0; c < 3; c++) {
                double const bg = double(leftBg[c]) * (1.0 - t) + double(rightBg[c]) * t;
                double const d = double(p[c]) - bg;
                rgbDiffSq += d * d;
            }
            bool isFg = std::sqrt(rgbDiffSq * (1.0 / 3.0)) > 0.025;
            if (!isFg && x > 0 && x + 1 < w && y > 0 && y + 1 < h) {
                float const l = luma(p);
                float const gx = std::abs(luma(reference.getPixelRef(x + 1, y)) - l);
                float const gy = std::abs(luma(reference.getPixelRef(x, y + 1)) - l);
                isFg = (gx + gy) > 0.01f;
            }
            if (isFg) {
                fg[idx] = 1;
                activeCount++;
            }
        }
    }
    if (activeCount < 64) {
        std::fill(fg.begin(), fg.end(), uint8_t(1));
    }
    return fg;
}

LinearImage maskImage(std::vector<uint8_t> const& mask, uint32_t const w, uint32_t const h) {
    LinearImage out(w, h, 3);
    float* dst = out.getPixelRef();
    for (size_t i = 0; i < size_t(w) * h; i++) {
        float const v = mask[i] ? 1.0f : 0.0f;
        dst[i * 3 + 0] = dst[i * 3 + 1] = dst[i * 3 + 2] = v;
    }
    return out;
}

LinearImage differenceImage(LinearImage const& a, LinearImage const& b, float const gain) {
    uint32_t const w = a.getWidth();
    uint32_t const h = a.getHeight();
    LinearImage out(w, h, 3);
    float* dst = out.getPixelRef();
    float const* pa = a.getPixelRef();
    float const* pb = b.getPixelRef();
    for (size_t i = 0; i < size_t(w) * h * 3; i++) {
        dst[i] = std::min(1.0f, std::abs(pa[i] - pb[i]) * gain);
    }
    return out;
}

double mseToDb(double const mse) noexcept {
    return -10.0 * std::log10(std::max(mse, 1e-12));
}

double sortedPercentile(std::vector<double> const& sorted, double const q) noexcept {
    if (sorted.empty()) {
        return 0.0;
    }
    if (sorted.size() == 1) {
        return sorted.front();
    }
    double const pos = std::clamp(q, 0.0, 1.0) * double(sorted.size() - 1);
    size_t const lo = size_t(std::floor(pos));
    size_t const hi = std::min(sorted.size() - 1, lo + 1);
    double const frac = pos - double(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

void computeDistributionStats(std::vector<double> values, double* outP50, double* outP95,
        double* outIqr, double* outMean, double* outStddev) {
    if (values.empty()) {
        *outP50 = 0.0;
        *outP95 = 0.0;
        *outIqr = 0.0;
        *outMean = 0.0;
        *outStddev = 0.0;
        return;
    }
    std::sort(values.begin(), values.end());
    *outP50 = sortedPercentile(values, 0.50);
    *outP95 = sortedPercentile(values, 0.95);
    *outIqr = sortedPercentile(values, 0.75) - sortedPercentile(values, 0.25);
    double sum = 0.0;
    for (double const v : values) {
        sum += v;
    }
    double const mean = sum / double(values.size());
    *outMean = mean;
    double varSum = 0.0;
    for (double const v : values) {
        double const d = v - mean;
        varSum += d * d;
    }
    *outStddev = std::sqrt(varSum / double(values.size()));
}

double computeTimingDiscrepancyMs(double const frameGpuMsMean, double const baselineGpuMsMean,
        double const windowWallFrameMs, double const windowWallBaselineMs) noexcept {
    // Compare per-frame GPU means against per-frame flushed window wall-clock means so bimodal
    // mid-window clock steps (where p50 diverges from the window mean) do not fabricate error:
    // 1. Under-reporting upscaler GPU cost causes wall-clock delta to exceed timer-query delta.
    // 2. Over-reporting baseline or upscaler GPU time above total wall-clock frame time is
    //    physically impossible across a flushed N-frame window.
    double const upscalerGpuMsMean = frameGpuMsMean - baselineGpuMsMean;
    double const windowWallUpscalerMs = windowWallFrameMs - windowWallBaselineMs;
    double const underReportDiscrepancy =
            std::max(0.0, windowWallUpscalerMs - upscalerGpuMsMean);
    double const overReportBaselineDiscrepancy =
            std::max(0.0, baselineGpuMsMean - windowWallBaselineMs);
    double const overReportUpscalerDiscrepancy =
            std::max(0.0, frameGpuMsMean - windowWallFrameMs);
    return std::max({
            underReportDiscrepancy,
            overReportBaselineDiscrepancy,
            overReportUpscalerDiscrepancy });
}

double rmse(LinearImage const& a, LinearImage const& b,
        std::vector<uint8_t> const* mask) noexcept {
    uint32_t const w = a.getWidth();
    uint32_t const h = a.getHeight();
    double sum = 0.0;
    size_t count = 0;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            if (mask && !(*mask)[size_t(y) * w + x]) {
                continue;
            }
            float const* pa = a.getPixelRef(x, y);
            float const* pb = b.getPixelRef(x, y);
            for (int c = 0; c < 3; c++) {
                double const d = double(pa[c]) - double(pb[c]);
                sum += d * d;
            }
            count += 3;
        }
    }
    return count ? std::sqrt(sum / double(count)) : 0.0;
}

double shiftedRmse(LinearImage const& a, LinearImage const& b, std::vector<uint8_t> const& mask,
        double const dx, double const dy) noexcept {
    uint32_t const w = a.getWidth();
    uint32_t const h = a.getHeight();
    double sum = 0.0;
    size_t count = 0;
    for (uint32_t y = 1; y + 2 < h; y++) {
        for (uint32_t x = 1; x + 2 < w; x++) {
            if (!mask[size_t(y) * w + x]) {
                continue;
            }
            double const sx = double(x) + dx;
            double const sy = double(y) + dy;
            int const ix0 = int(std::floor(sx));
            int const iy0 = int(std::floor(sy));
            if (ix0 < 1 || iy0 < 1 || uint32_t(ix0 + 2) >= w || uint32_t(iy0 + 2) >= h) {
                continue;
            }
            uint32_t const x0 = uint32_t(ix0);
            uint32_t const y0 = uint32_t(iy0);
            double const fx = sx - double(x0);
            double const fy = sy - double(y0);
            float const* pa = a.getPixelRef(x, y);
            float const* p00 = b.getPixelRef(x0, y0);
            float const* p10 = b.getPixelRef(x0 + 1, y0);
            float const* p01 = b.getPixelRef(x0, y0 + 1);
            float const* p11 = b.getPixelRef(x0 + 1, y0 + 1);
            for (int c = 0; c < 3; c++) {
                double const top = double(p00[c]) * (1.0 - fx) + double(p10[c]) * fx;
                double const bottom = double(p01[c]) * (1.0 - fx) + double(p11[c]) * fx;
                double const d = double(pa[c]) - (top * (1.0 - fy) + bottom * fy);
                sum += d * d;
            }
            count += 3;
        }
    }
    return count ? std::sqrt(sum / double(count)) : 0.0;
}

double3 referenceAlignment(LinearImage const& capture, LinearImage const& reference,
        std::vector<uint8_t> const& mask) noexcept {
    double2 offset = {};
    double best = std::numeric_limits<double>::max();
    for (double const step: { 0.25, 0.05 }) {
        double2 const centre = offset;
        for (int iy = -6; iy <= 6; iy++) {
            for (int ix = -6; ix <= 6; ix++) {
                double2 const candidate = { centre.x + step * ix, centre.y + step * iy };
                double const e = shiftedRmse(capture, reference, mask, candidate.x, candidate.y);
                if (e < best) {
                    best = e;
                    offset = candidate;
                }
            }
        }
    }
    double const unaligned = shiftedRmse(capture, reference, mask, 0.0, 0.0);
    double const gain = unaligned > 0.0 ? 1.0 - best / unaligned : 0.0;
    return { offset.x, offset.y, gain };
}

double highFrequencyEnergy(LinearImage const& img, std::vector<uint8_t> const* mask) noexcept {
    uint32_t const w = img.getWidth();
    uint32_t const h = img.getHeight();
    double sum = 0.0;
    size_t count = 0;
    for (uint32_t y = 1; y + 1 < h; y++) {
        for (uint32_t x = 1; x + 1 < w; x++) {
            if (mask && !(*mask)[size_t(y) * w + x]) {
                continue;
            }
            double const l = 4.0 * luma(img.getPixelRef(x, y))
                    - luma(img.getPixelRef(x - 1, y)) - luma(img.getPixelRef(x + 1, y))
                    - luma(img.getPixelRef(x, y - 1)) - luma(img.getPixelRef(x, y + 1));
            sum += l * l;
            count++;
        }
    }
    return count ? sum / double(count) : 0.0;
}

LaplacianComparison compareLaplacians(LinearImage const& capture, LinearImage const& reference,
        std::vector<uint8_t> const* mask) noexcept {
    uint32_t const w = capture.getWidth();
    uint32_t const h = capture.getHeight();
    double capSum = 0.0;
    double refSum = 0.0;
    double dotSum = 0.0;
    size_t count = 0;
    for (uint32_t y = 1; y + 1 < h; y++) {
        for (uint32_t x = 1; x + 1 < w; x++) {
            if (mask && !(*mask)[size_t(y) * w + x]) {
                continue;
            }
            double const lc = 4.0 * luma(capture.getPixelRef(x, y))
                    - luma(capture.getPixelRef(x - 1, y)) - luma(capture.getPixelRef(x + 1, y))
                    - luma(capture.getPixelRef(x, y - 1)) - luma(capture.getPixelRef(x, y + 1));
            double const lr = 4.0 * luma(reference.getPixelRef(x, y))
                    - luma(reference.getPixelRef(x - 1, y)) - luma(reference.getPixelRef(x + 1, y))
                    - luma(reference.getPixelRef(x, y - 1)) - luma(reference.getPixelRef(x, y + 1));
            capSum += lc * lc;
            refSum += lr * lr;
            dotSum += lc * lr;
            count++;
        }
    }
    if (count == 0 || refSum <= 0.0) {
        return {};
    }
    double const alpha = dotSum / refSum;
    double const sharpnessRatio = capSum / refSum;
    double const orthoEnergyRatio = std::max(0.0, sharpnessRatio - alpha * alpha);
    double const overshoot = std::max(0.0, alpha - 1.0);
    return {
        .detailTransfer = alpha,
        .spuriousHfRms = std::sqrt(orthoEnergyRatio + overshoot * overshoot),
    };
}

double temporalVariance(std::vector<LinearImage> const& frames,
        std::vector<uint8_t> const* mask) noexcept {
    if (frames.size() < 2) {
        return 0.0;
    }
    uint32_t const w = frames[0].getWidth();
    uint32_t const h = frames[0].getHeight();
    double total = 0.0;
    size_t count = 0;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            if (mask && !(*mask)[size_t(y) * w + x]) {
                continue;
            }
            for (int c = 0; c < 3; c++) {
                double mean = 0.0;
                for (auto const& f: frames) {
                    mean += double(f.getPixelRef(x, y)[c]);
                }
                mean /= double(frames.size());
                double variance = 0.0;
                for (auto const& f: frames) {
                    double const d = double(f.getPixelRef(x, y)[c]) - mean;
                    variance += d * d;
                }
                total += variance / double(frames.size());
                count++;
            }
        }
    }
    return count ? total / double(count) : 0.0;
}

double topFractionTemporalRms(std::vector<LinearImage> const& captures,
        std::vector<LinearImage> const* references, double const fraction) {
    if (captures.size() < 2) {
        return 0.0;
    }
    uint32_t const w = captures[0].getWidth();
    uint32_t const h = captures[0].getHeight();
    size_t const pixelCount = size_t(w) * h;
    std::vector<double> pixelVariances(pixelCount, 0.0);
    double const invN = 1.0 / double(captures.size());

    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            double channelVarSum = 0.0;
            for (int c = 0; c < 3; c++) {
                double mean = 0.0;
                for (size_t k = 0; k < captures.size(); k++) {
                    double v = double(captures[k].getPixelRef(x, y)[c]);
                    if (references && !references->empty()) {
                        size_t const rk = std::min(k, references->size() - 1);
                        v -= double((*references)[rk].getPixelRef(x, y)[c]);
                    }
                    mean += v;
                }
                mean *= invN;
                double var = 0.0;
                for (size_t k = 0; k < captures.size(); k++) {
                    double v = double(captures[k].getPixelRef(x, y)[c]);
                    if (references && !references->empty()) {
                        size_t const rk = std::min(k, references->size() - 1);
                        v -= double((*references)[rk].getPixelRef(x, y)[c]);
                    }
                    double const d = v - mean;
                    var += d * d;
                }
                channelVarSum += var * invN;
            }
            pixelVariances[size_t(y) * w + x] = channelVarSum / 3.0;
        }
    }

    size_t const topCount = std::clamp<size_t>(
            size_t(std::ceil(double(pixelCount) * fraction)), 1, pixelCount);
    auto pivot = pixelVariances.end() - ptrdiff_t(topCount);
    std::nth_element(pixelVariances.begin(), pivot, pixelVariances.end());
    double sum = 0.0;
    for (auto it = pivot; it != pixelVariances.end(); ++it) {
        sum += *it;
    }
    return std::sqrt(sum / double(topCount));
}

SubpixelRingMetrics subpixelRingFlicker(std::vector<LinearImage> const& captures) noexcept {
    SubpixelRingMetrics out = {};
    if (captures.size() < 2) {
        return out;
    }
    uint32_t const w = captures[0].getWidth();
    uint32_t const h = captures[0].getHeight();
    double const scale = double(h) / 512.0;
    double const cx = double(w) * 0.5;
    double const cy = 275.0 * scale;
    constexpr double kRingBounds[4][2] = {
        { 14.0, 22.0 },
        { 22.0, 34.0 },
        { 34.0, 52.0 },
        { 52.0, 78.0 },
    };
    double ringSum[4] = {};
    size_t ringCount[4] = {};
    double const invN = 1.0 / double(captures.size());

    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            double const r = std::hypot(double(x) - cx, double(y) - cy);
            int ringIdx = -1;
            for (int b = 0; b < 4; b++) {
                if (r >= kRingBounds[b][0] * scale && r < kRingBounds[b][1] * scale) {
                    ringIdx = b;
                    break;
                }
            }
            if (ringIdx < 0) {
                continue;
            }
            double mean = 0.0;
            for (auto const& f: captures) {
                mean += double(luma(f.getPixelRef(x, y)));
            }
            mean *= invN;
            double var = 0.0;
            for (auto const& f: captures) {
                double const d = double(luma(f.getPixelRef(x, y))) - mean;
                var += d * d;
            }
            ringSum[ringIdx] += std::sqrt(var * invN);
            ringCount[ringIdx]++;
        }
    }
    double rmsAccum = 0.0;
    int validRings = 0;
    for (int b = 0; b < 4; b++) {
        if (ringCount[b] > 0) {
            out.ringStd[b] = ringSum[b] / double(ringCount[b]);
            rmsAccum += out.ringStd[b] * out.ringStd[b];
            validRings++;
        }
    }
    out.rms = validRings > 0 ? std::sqrt(rmsAccum / double(validRings)) : 0.0;
    return out;
}

MotionCurveMetrics computeMotionCurveMetrics(std::vector<double> const& edgeErrors,
        size_t const motionFrames) noexcept {
    if (edgeErrors.empty()) {
        return {};
    }
    double const floor = edgeErrors.front();
    double const peak = *std::max_element(edgeErrors.begin(), edgeErrors.end());
    double recovery = 0.0;
    if (peak - floor > 0.0) {
        double const threshold = floor + 0.25 * (peak - floor);
        recovery = -1.0;
        for (size_t k = motionFrames; k < edgeErrors.size(); k++) {
            if (edgeErrors[k] <= threshold) {
                recovery = double(k - motionFrames);
                break;
            }
        }
    }
    return {
        .edgeGhostPeak = peak - floor,
        .edgeTailError = std::max(0.0, edgeErrors.back() - floor),
        .edgeEndRmse = edgeErrors.back(),
        .edgeRecoveryFrames = recovery,
    };
}

// ------------------------------------------------------------------------------------------------
// Dev/debug mode tensor serialization (.npy) & quick-look preview renderers
// ------------------------------------------------------------------------------------------------

float halfToFloat(uint16_t const h) noexcept {
    uint32_t const sign = uint32_t(h & 0x8000u) << 16;
    uint32_t const exp = (h >> 10) & 0x1Fu;
    uint32_t const frac = h & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (frac == 0) {
            bits = sign;
        } else {
            uint32_t f = frac;
            int32_t e = -14;
            while ((f & 0x0400u) == 0) {
                f <<= 1;
                e--;
            }
            f &= 0x03FFu;
            bits = sign | (uint32_t(e + 127) << 23) | (f << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (frac << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (frac << 13);
    }
    float result = 0.0f;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

bool writeNpy(std::ostream& out, char const* const descr, std::vector<uint32_t> const& shape,
        void const* const data, size_t const byteSize) {
    if (!out.good() || !descr || shape.empty() || (!data && byteSize > 0)) {
        return false;
    }
    std::string shapeStr = "(";
    for (size_t i = 0; i < shape.size(); i++) {
        if (i > 0) {
            shapeStr += ", ";
        }
        shapeStr += std::to_string(shape[i]);
    }
    if (shape.size() == 1) {
        shapeStr += ",";
    }
    shapeStr += ")";

    std::string header = "{'descr': '";
    header += descr;
    header += "', 'fortran_order': False, 'shape': ";
    header += shapeStr;
    header += ", }";

    // NumPy v1.0 preamble is 10 bytes (6 magic + 2 version + 2 header_len). Pad header + '\n'
    // to a 64-byte alignment boundary for SIMD/mmap-friendly alignment.
    size_t const unpaddedTotal = 10 + header.size() + 1;
    size_t const pad = (64 - (unpaddedTotal % 64)) % 64;
    header.append(pad, ' ');
    header.push_back('\n');
    if (header.size() > 65535u) {
        return false;
    }

    uint8_t preamble[10] = {
        0x93, 'N', 'U', 'M', 'P', 'Y',
        0x01, 0x00,
        uint8_t(header.size() & 0xFFu),
        uint8_t((header.size() >> 8) & 0xFFu),
    };
    out.write(reinterpret_cast<char const*>(preamble), sizeof(preamble));
    out.write(header.data(), std::streamsize(header.size()));
    if (byteSize > 0) {
        out.write(reinterpret_cast<char const*>(data), std::streamsize(byteSize));
    }
    return out.good();
}

bool writeNpyFile(char const* const path, char const* const descr,
        std::vector<uint32_t> const& shape, void const* const data, size_t const byteSize) {
    if (!path || path[0] == '\0') {
        return false;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    return writeNpy(out, descr, shape, data, byteSize);
}

bool writeTextFile(utils::Path const& path, std::string_view const content,
        std::string* const outError) {
    if (path.isEmpty()) {
        if (outError) {
            *outError = "empty output path";
        }
        return false;
    }
    utils::Path const parent = path.getParent();
    if (!parent.isEmpty()) {
        errno = 0;
        if (!parent.mkdirRecursive()) {
            if (outError) {
                int const err = errno;
                *outError = "failed to create parent directory '" + parent.getPath() + "'"
                        + (err != 0 ? std::string(": ") + std::strerror(err) : std::string());
            }
            return false;
        }
    }
    errno = 0;
    std::ofstream out(path.c_str(), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        if (outError) {
            int const err = errno;
            *outError = "failed to open '" + path.getPath() + "' for writing"
                    + (err != 0 ? std::string(": ") + std::strerror(err) : std::string());
        }
        return false;
    }
    if (!content.empty()) {
        out.write(content.data(), std::streamsize(content.size()));
    }
    out.flush();
    bool const writeOk = out.good();
    out.close();
    if (!writeOk || !out.good()) {
        if (outError) {
            int const err = errno;
            *outError = "failed while writing '" + path.getPath() + "'"
                    + (err != 0 ? std::string(": ") + std::strerror(err) : std::string());
        }
        return false;
    }
    return true;
}

namespace {

void infernoLinearColor(float const tRaw, float outRgb[3]) noexcept {
    static constexpr float kStops[5][4] = {
        { 0.00f, 0.007f, 0.003f, 0.036f },
        { 0.25f, 0.095f, 0.005f, 0.156f },
        { 0.50f, 0.503f, 0.038f, 0.089f },
        { 0.75f, 0.947f, 0.270f, 0.003f },
        { 1.00f, 0.973f, 1.000f, 0.371f },
    };
    float const t = std::clamp(tRaw, 0.0f, 1.0f);
    for (int i = 0; i < 4; i++) {
        if (t <= kStops[i + 1][0] || i == 3) {
            float const u = std::clamp(
                    (t - kStops[i][0]) / std::max(1e-6f, kStops[i + 1][0] - kStops[i][0]),
                    0.0f, 1.0f);
            for (int c = 0; c < 3; c++) {
                outRgb[c] = kStops[i][c + 1] + u * (kStops[i + 1][c + 1] - kStops[i][c + 1]);
            }
            return;
        }
    }
}

void hsvToLinearRgb(float const hDeg, float const s, float const v, float outRgb[3]) noexcept {
    float h = std::fmod(hDeg, 360.0f);
    if (h < 0.0f) {
        h += 360.0f;
    }
    float const c = v * s;
    float const x = c * (1.0f - std::abs(std::fmod(h / 60.0f, 2.0f) - 1.0f));
    float const m = v - c;
    float r = 0.0f, g = 0.0f, b = 0.0f;
    if (h < 60.0f) { r = c; g = x; }
    else if (h < 120.0f) { r = x; g = c; }
    else if (h < 180.0f) { g = c; b = x; }
    else if (h < 240.0f) { g = x; b = c; }
    else if (h < 300.0f) { r = x; b = c; }
    else { r = c; b = x; }
    // Convert perceptual sRGB wheel color to linear RGB so writePng(fromLinearToSRGB) preserves hues.
    outRgb[0] = srgbToLinear(std::clamp(r + m, 0.0f, 1.0f));
    outRgb[1] = srgbToLinear(std::clamp(g + m, 0.0f, 1.0f));
    outRgb[2] = srgbToLinear(std::clamp(b + m, 0.0f, 1.0f));
}

} // anonymous namespace

LinearImage renderHdrPreview(uint16_t const* const rgba16f, uint32_t const w, uint32_t const h,
        BufferStats* const outStats) {
    LinearImage img(w, h, 3);
    if (!rgba16f || w == 0 || h == 0) {
        return img;
    }
    float* dst = img.getPixelRef();
    BufferStats stats{};
    double minV = std::numeric_limits<double>::infinity();
    double maxV = -std::numeric_limits<double>::infinity();
    double sumV = 0.0;
    size_t finiteCount = 0;

    size_t const n = size_t(w) * h;
    for (size_t i = 0; i < n; i++) {
        float const r = halfToFloat(rgba16f[i * 4 + 0]);
        float const g = halfToFloat(rgba16f[i * 4 + 1]);
        float const b = halfToFloat(rgba16f[i * 4 + 2]);
        bool anyNan = false;
        bool anyInf = false;
        float const ch[3] = { r, g, b };
        for (float const v : ch) {
            if (std::isnan(v)) {
                anyNan = true;
                stats.nanCount++;
            } else if (std::isinf(v)) {
                anyInf = true;
                stats.infCount++;
            } else {
                minV = std::min(minV, double(v));
                maxV = std::max(maxV, double(v));
                sumV += double(v);
                finiteCount++;
            }
        }
        if (anyNan || anyInf) {
            dst[i * 3 + 0] = 1.0f;
            dst[i * 3 + 1] = 0.0f;
            dst[i * 3 + 2] = 1.0f;
        } else {
            // Simple Reinhard curve so HDR highlights > 1.0 remain visible without clipping.
            for (int c = 0; c < 3; c++) {
                float const pos = std::max(0.0f, ch[c]);
                dst[i * 3 + c] = pos / (1.0f + pos);
            }
        }
    }
    if (finiteCount > 0) {
        stats.minVal = minV;
        stats.maxVal = maxV;
        stats.meanVal = sumV / double(finiteCount);
    }
    if (outStats) {
        *outStats = stats;
    }
    return img;
}

LinearImage renderDepthPreview(float const* const depth32f, uint32_t const w, uint32_t const h,
        BufferStats* const outStats) {
    LinearImage img(w, h, 3);
    if (!depth32f || w == 0 || h == 0) {
        return img;
    }
    size_t const n = size_t(w) * h;
    BufferStats stats{};
    double minV = std::numeric_limits<double>::infinity();
    double maxV = -std::numeric_limits<double>::infinity();
    double sumV = 0.0;
    size_t finiteCount = 0;

    std::vector<double> fgLogSamples;
    fgLogSamples.reserve(std::min<size_t>(n, 65536));
    size_t const stride = std::max<size_t>(1, n / 65536);
    for (size_t i = 0; i < n; i++) {
        float const z = depth32f[i];
        if (std::isnan(z)) {
            stats.nanCount++;
            continue;
        }
        if (std::isinf(z)) {
            stats.infCount++;
            continue;
        }
        minV = std::min(minV, double(z));
        maxV = std::max(maxV, double(z));
        sumV += double(z);
        finiteCount++;
        if (z > 1e-7f && (i % stride == 0)) {
            fgLogSamples.push_back(std::log2(double(z)));
        }
    }
    if (finiteCount > 0) {
        stats.minVal = minV;
        stats.maxVal = maxV;
        stats.meanVal = sumV / double(finiteCount);
    }
    if (outStats) {
        *outStats = stats;
    }

    double lo = -12.0;
    double hi = 0.0;
    if (!fgLogSamples.empty()) {
        std::sort(fgLogSamples.begin(), fgLogSamples.end());
        lo = sortedPercentile(fgLogSamples, 0.02);
        hi = sortedPercentile(fgLogSamples, 0.98);
        if (hi - lo < 1e-3) {
            lo -= 0.5;
            hi += 0.5;
        }
    }

    float* dst = img.getPixelRef();
    for (size_t i = 0; i < n; i++) {
        float const z = depth32f[i];
        if (std::isnan(z) || std::isinf(z)) {
            dst[i * 3 + 0] = 1.0f;
            dst[i * 3 + 1] = 0.0f;
            dst[i * 3 + 2] = 1.0f;
        } else if (z <= 1e-7f) {
            // Reversed-Z far plane / sky: near-black background.
            dst[i * 3 + 0] = 0.002f;
            dst[i * 3 + 1] = 0.003f;
            dst[i * 3 + 2] = 0.008f;
        } else {
            float const t = float((std::log2(double(z)) - lo) / (hi - lo));
            infernoLinearColor(t, dst + i * 3);
        }
    }
    return img;
}

LinearImage renderMotionVectorsPreview(uint16_t const* const rg16f, uint32_t const w,
        uint32_t const h, float2 const mvScale, BufferStats* const outStats) {
    LinearImage img(w, h, 3);
    if (!rg16f || w == 0 || h == 0) {
        return img;
    }
    float* dst = img.getPixelRef();
    BufferStats stats{};
    double minMag = std::numeric_limits<double>::infinity();
    double maxMag = 0.0;
    double sumMag = 0.0;
    size_t validCount = 0;

    float const scaleX = (mvScale.x != 0.0f) ? mvScale.x : -float(w);
    float const scaleY = (mvScale.y != 0.0f) ? mvScale.y : -float(h);
    constexpr float kMaxVisPx = 16.0f;

    size_t const n = size_t(w) * h;
    for (size_t i = 0; i < n; i++) {
        float const u = halfToFloat(rg16f[i * 2 + 0]);
        float const v = halfToFloat(rg16f[i * 2 + 1]);
        if (std::isnan(u) || std::isnan(v)) {
            stats.nanCount++;
            dst[i * 3 + 0] = 1.0f;
            dst[i * 3 + 1] = 0.0f;
            dst[i * 3 + 2] = 1.0f;
            continue;
        }
        if (std::isinf(u) || std::isinf(v)) {
            stats.infCount++;
            dst[i * 3 + 0] = 1.0f;
            dst[i * 3 + 1] = 0.0f;
            dst[i * 3 + 2] = 1.0f;
            continue;
        }
        // Sentinel invalid MVs (|u| >= 1 or |v| >= 1, e.g. 2.0 from resolveFullMotionVectors).
        if (std::abs(u) >= 1.0f || std::abs(v) >= 1.0f) {
            dst[i * 3 + 0] = 0.0f;
            dst[i * 3 + 1] = 0.12f;
            dst[i * 3 + 2] = 0.14f;
            continue;
        }
        float const dx = u * scaleX;
        float const dy = v * scaleY;
        float const mag = std::hypot(dx, dy);
        minMag = std::min(minMag, double(mag));
        maxMag = std::max(maxMag, double(mag));
        sumMag += double(mag);
        validCount++;
        if (mag < 1e-4f) {
            dst[i * 3 + 0] = 0.0f;
            dst[i * 3 + 1] = 0.0f;
            dst[i * 3 + 2] = 0.0f;
        } else {
            float const angleDeg = std::atan2(dy, dx) * (180.0f / float(F_PI));
            float const val = std::clamp(mag / kMaxVisPx, 0.15f, 1.0f);
            hsvToLinearRgb(angleDeg, 1.0f, val, dst + i * 3);
        }
    }
    if (validCount > 0) {
        stats.minVal = minMag;
        stats.maxVal = maxMag;
        stats.meanVal = sumMag / double(validCount);
    }
    if (outStats) {
        *outStats = stats;
    }
    return img;
}

} // namespace filament::tools::taa
