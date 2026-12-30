/*
 * Copyright (C) 2019 The Android Open Source Project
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

#ifndef TNT_FILAMENT_DRIVER_DATARESHAPER_H
#define TNT_FILAMENT_DRIVER_DATARESHAPER_H

#include <backend/PixelBufferDescriptor.h>

#include <utils/debug.h>
#include <utils/Logger.h>

#include <math/half.h>
#include <math/scalar.h>

#include <cstdint>
#include <cstring>
#include <limits>

#include <stddef.h>
#include <stdint.h>

namespace filament {
namespace backend {

namespace {

// Provides an alpha value when expanding 3-channel images to 4-channel.
// Also used as a normalization scale when converting between numeric types.
template<typename componentType> inline componentType getMaxValue();

template<> inline constexpr float getMaxValue() { return 1.0f; }
template<> inline constexpr int32_t getMaxValue() { return 0x7fffffff; }
template<> inline constexpr uint32_t getMaxValue() { return 0xffffffff; }
template<> inline constexpr uint16_t getMaxValue() { return 0x3c00; } // 0x3c00 is 1.0 in half-float.
template<> inline constexpr uint8_t getMaxValue() { return 0xff; }
template<> inline math::half getMaxValue() { return math::half(1.0f); }

// We use template below to reduce code duplication across the different input/output
// type/channle-count permutations. Morever, templates help us reduce the number of conditionals
// in the inner-loop of the reshape operation. However, this needs to be a carefully considered
// because too many templated params will cause a large binary size increase.

// Note that we intentionally do not want to expand the template params to include the channel count
// because of the size increase.
template<typename dstComponentType, bool hasAlpha>
void grayscaleFill(dstComponentType* dst, uint8_t, uint8_t) {
    for (uint8_t channel = 1; channel < 3; ++channel) {
        dst[channel] = dst[0];
    }
    if constexpr (hasAlpha) {
        dst[3] = getMaxValue<dstComponentType>();
    }
}

// Note that we intentionally do not want to expand the template params to include the channel count
// because of the size increase.
template<typename dstComponentType>
inline void maxValFill(dstComponentType* dst, uint8_t srcChannelCount, uint8_t dstChannelCount) {
    dstComponentType dstMaxValue = getMaxValue<dstComponentType>();
    for (uint8_t channel = srcChannelCount; channel < dstChannelCount; ++channel) {
        dst[channel] = dstMaxValue;
    }
}

// Converts a n-channel image of UBYTE, INT, UINT, HALF, or FLOAT to a different type.
template<typename dstComponentType, typename srcComponentType>
void reshapeImageImpl(uint8_t* UTILS_RESTRICT dest, const uint8_t* UTILS_RESTRICT src,
        size_t srcBytesPerRow, size_t srcChannelCount, size_t dstRowOffset, size_t dstColumnOffset,
        size_t dstBytesPerRow, size_t dstChannelCount, size_t width, size_t height, bool swizzle) {

    static_assert(!std::is_same_v<dstComponentType, math::half>);
    const size_t minChannelCount = math::min(srcChannelCount, dstChannelCount);
    const dstComponentType dstMaxValue = getMaxValue<dstComponentType>();
    const srcComponentType srcMaxValue = getMaxValue<srcComponentType>();
    double const mFactor = dstMaxValue / ((double) srcMaxValue);
    assert_invariant(minChannelCount <= 4);
    UTILS_ASSUME(minChannelCount <= 4);
    dest += (dstRowOffset * dstBytesPerRow);

    void (*fill)(dstComponentType*, uint8_t, uint8_t);
    if (srcChannelCount == 1 && dstChannelCount == 3) {
        fill = grayscaleFill<dstComponentType, false>;
    } else if (srcChannelCount == 1 && dstChannelCount == 4) {
        fill = grayscaleFill<dstComponentType, true>;
    } else {
        fill = maxValFill<dstComponentType>;
    }

    const int inds[4] = { swizzle ? 2 : 0, 1, swizzle ? 0 : 2, 3 };
    for (size_t row = 0; row < height; ++row) {
        const srcComponentType* in = (const srcComponentType*) src;
        dstComponentType* out = (dstComponentType*) dest + (dstColumnOffset * dstChannelCount);
        for (size_t column = 0; column < width; ++column) {
            for (size_t channel = 0; channel < minChannelCount; ++channel) {
                if constexpr (std::is_same_v<dstComponentType, srcComponentType>) {
                    out[channel] = in[inds[channel]];
                } else {
                    // convert to double then clamp and cast to dst type.
                    out[channel] = static_cast<dstComponentType>(std::clamp(
                            in[inds[channel]] * mFactor, 0.0,
                            static_cast<double>(std::numeric_limits<dstComponentType>::max())));
                }
            }

            // This will fill in all the channels that are not copied.
            fill(out, srcChannelCount, dstChannelCount);
            in += srcChannelCount;
            out += dstChannelCount;
        }
        src += srcBytesPerRow;
        dest += dstBytesPerRow;
    }
}

void swizzleBGRAtoRGBA(uint8_t* UTILS_RESTRICT dest, const uint8_t* UTILS_RESTRICT src,
        size_t srcBytesPerRow, size_t /*srcChannelCount*/, size_t dstRowOffset,
        size_t dstColumnOffset, size_t dstBytesPerRow, size_t /*dstChannelCount*/,
        size_t width, size_t height, bool /*swizzle*/) {
    dest += (dstRowOffset * dstBytesPerRow) + (dstColumnOffset * 4);
    for (size_t row = 0; row < height; ++row) {
        uint8_t const* in = src;
        uint8_t* out = dest;
        for (size_t column = 0; column < width; ++column) {
            out[0] = in[2];
            out[1] = in[1];
            out[2] = in[0];
            out[3] = in[3];
            in += 4;
            out += 4;
        }
        src += srcBytesPerRow;
        dest += dstBytesPerRow;
    }
}

struct UnpackerR11G11B10 {
    static void unpack(const uint8_t* src, float* out) {
        uint32_t p;
        std::memcpy(&p, src, 4);

        using R11 = math::fp<0, 5, 6>;
        using G11 = math::fp<0, 5, 6>;
        using B10 = math::fp<0, 5, 5>;

        out[0] = R11::tof(R11(uint16_t((p >> 21) & 0x7FF)));
        out[1] = G11::tof(G11(uint16_t((p >> 10) & 0x7FF)));
        out[2] = B10::tof(B10(uint16_t(p & 0x3FF)));
    }
};

template<typename dstComponentType, typename Unpacker, bool Swizzle>
static void reshapeImagePacked(uint8_t* UTILS_RESTRICT dest, const uint8_t* UTILS_RESTRICT src,
        size_t srcBytesPerRow, size_t srcChannelCount, size_t dstRowOffset, size_t dstColumnOffset,
        size_t dstBytesPerRow, size_t dstChannelCount, size_t width, size_t height, bool /*swizzle*/) {

    dest += (dstRowOffset * dstBytesPerRow);
    const dstComponentType dstMaxValue = getMaxValue<dstComponentType>();

    for (size_t row = 0; row < height; ++row) {
        const uint8_t* inPtr = src;
        dstComponentType* out = (dstComponentType*) dest + (dstColumnOffset * dstChannelCount);

        for (size_t column = 0; column < width; ++column) {
            float rgba[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            Unpacker::unpack(inPtr, rgba);

            if constexpr (Swizzle) {
                std::swap(rgba[0], rgba[2]);
            }

            for (size_t c = 0; c < dstChannelCount; ++c) {
                if constexpr (std::is_same_v<dstComponentType, float>) {
                    out[c] = rgba[c];
                } else if constexpr (std::is_same_v<dstComponentType, math::half>) {
                    out[c] = math::half(rgba[c]);
                } else {
                    out[c] = static_cast<dstComponentType>(std::clamp(
                        static_cast<double>(rgba[c]) * static_cast<double>(dstMaxValue),
                        0.0,
                        static_cast<double>(std::numeric_limits<dstComponentType>::max())
                    ));
                }
            }

            inPtr += 4;
            out += dstChannelCount;
        }
        src += srcBytesPerRow;
        dest += dstBytesPerRow;
    }
}

} // anonymous namespace

class DataReshaper {
public:

    // Adds padding to multi-channel interleaved data by inserting dummy values, or discards
    // trailing channels. This is useful for platforms that only accept 4-component data, since
    // users often wish to submit (or receive) 3-component data.
    template<typename componentType, size_t srcChannelCount, size_t dstChannelCount>
    static void reshape(void* UTILS_RESTRICT dest, const void* UTILS_RESTRICT src,
            size_t numSrcBytes) {
        const componentType maxValue = getMaxValue<componentType>();
        const componentType* in = (const componentType*) src;
        componentType* out = (componentType*) dest;
        const size_t width = (numSrcBytes / sizeof(componentType)) / srcChannelCount;
        constexpr size_t minChannelCount = math::min(srcChannelCount, dstChannelCount);
        for (size_t column = 0; column < width; ++column) {
            for (size_t channel = 0; channel < minChannelCount; ++channel) {
                out[channel] = in[channel];
            }
            for (size_t channel = srcChannelCount; channel < dstChannelCount; ++channel) {
                out[channel] = maxValue;
            }
            in += srcChannelCount;
            out += dstChannelCount;
        }
    }

    static constexpr size_t getChannelCount(PixelDataFormat format) noexcept {
        switch (format) {
            case PixelDataFormat::R_INTEGER:
            case PixelDataFormat::R:
            case PixelDataFormat::DEPTH_COMPONENT:
                return 1;
            case PixelDataFormat::RG_INTEGER:
            case PixelDataFormat::RG:
            case PixelDataFormat::DEPTH_STENCIL:
                return 2;
            case PixelDataFormat::RGB_INTEGER:
            case PixelDataFormat::RGB:
                return 3;
            case PixelDataFormat::RGBA_INTEGER:
            case PixelDataFormat::RGBA:
                return 4;
            default:
                return 0;
        }
    }

    static constexpr bool canCopyDirectly(PixelDataFormat dstFormat, PixelDataType dstType,
            PixelDataType srcType, size_t srcChannelCount, bool swizzle) noexcept {
        size_t const dstChannelCount = getChannelCount(dstFormat);
        if (dstChannelCount == 0 || dstChannelCount != srcChannelCount || dstType != srcType ||
                swizzle) {
            return false;
        }
        switch (dstType) {
            case PixelDataType::UBYTE:
            case PixelDataType::FLOAT:
            case PixelDataType::INT:
            case PixelDataType::UINT:
            case PixelDataType::HALF:
                return true;
            default:
                return false;
        }
    }

    static void copyImage(uint8_t* UTILS_RESTRICT dest,
            const uint8_t* UTILS_RESTRICT src,
            size_t srcBytesPerRow, size_t dstRowOffset, size_t dstColumnOffset,
            size_t dstBytesPerRow, size_t width, size_t height, size_t pixelSize) {
        size_t const rowBytes = width * pixelSize;
        dest += (dstRowOffset * dstBytesPerRow) + (dstColumnOffset * pixelSize);
        if (dstColumnOffset == 0 && srcBytesPerRow == dstBytesPerRow &&
                rowBytes == srcBytesPerRow) {
            std::memcpy(dest, src, height * rowBytes);
            return;
        }
        for (size_t i = 0; i < height; ++i, src += srcBytesPerRow, dest += dstBytesPerRow) {
            std::memcpy(dest, src, rowBytes);
        }
    }

    // Converts a n-channel image of UBYTE, INT, UINT, HALF, or FLOAT to a different type.
    static bool reshapeImage(PixelBufferDescriptor* UTILS_RESTRICT dst, PixelDataType srcType,
            uint32_t srcChannelCount, const uint8_t* UTILS_RESTRICT srcBytes, int srcBytesPerRow,
            int width, int height, bool swizzle) {
        size_t const dstChannelCount = getChannelCount(dst->format);
        if (dstChannelCount == 0) {
            LOG(ERROR) << "DataReshaper: unsupported dst->format: " << (int) dst->format;
            return false;
        }
        if (width < 0 || height < 0) {
            LOG(ERROR) << "DataReshaper: negative dimensions: " << width << "x" << height;
            return false;
        }
        size_t const w = static_cast<size_t>(width);
        size_t const h = static_cast<size_t>(height);
        if (w == 0 || h == 0) {
            return true;
        }
        if (dst->buffer == nullptr) {
            LOG(ERROR) << "DataReshaper: null destination buffer";
            return false;
        }
        size_t const effectiveStride = dst->stride ? dst->stride : w;
        if (dst->left > effectiveStride || w > effectiveStride - dst->left) {
            LOG(ERROR) << "DataReshaper: destination sub-region exceeds row stride";
            return false;
        }
        size_t const pixelSize = PixelBufferDescriptor::computePixelSize(dst->format, dst->type);
        if (pixelSize == 0 || dst->alignment == 0) {
            LOG(ERROR) << "DataReshaper: invalid destination pixel size or alignment";
            return false;
        }
        size_t const alignMask = size_t(dst->alignment) - 1;
        if (effectiveStride > (std::numeric_limits<size_t>::max() - alignMask) / pixelSize) {
            LOG(ERROR) << "DataReshaper: destination row size overflows";
            return false;
        }
        size_t const dstBytesPerRow = (effectiveStride * pixelSize + alignMask) & ~alignMask;
        size_t const dstTop = dst->top;
        if (h - 1 > std::numeric_limits<size_t>::max() - dstTop) {
            LOG(ERROR) << "DataReshaper: destination row offset overflows";
            return false;
        }
        size_t const lastRow = dstTop + (h - 1);
        if (dstBytesPerRow > 0 && lastRow > std::numeric_limits<size_t>::max() / dstBytesPerRow) {
            LOG(ERROR) << "DataReshaper: destination buffer offset overflows";
            return false;
        }
        size_t const lastRowStart = lastRow * dstBytesPerRow;
        size_t const lastRowEnd = (size_t(dst->left) + w) * pixelSize;
        if (lastRowStart > dst->size || lastRowEnd > dst->size - lastRowStart) {
            LOG(ERROR) << "DataReshaper: destination buffer too small";
            return false;
        }
        uint8_t* const dstBytes = static_cast<uint8_t*>(dst->buffer);
        if (canCopyDirectly(dst->format, dst->type, srcType, srcChannelCount, swizzle)) {
            copyImage(dstBytes, srcBytes, srcBytesPerRow, dstTop, dst->left, dstBytesPerRow,
                    w, h, pixelSize);
            return true;
        }
        void (*reshaper)(uint8_t* dest, const uint8_t* src, size_t srcBytesPerRow,
                size_t srcChannelCount, size_t srcRowOffset, size_t srcColumnOffset,
                size_t dstBytesPerRow, size_t dstChannelCount, size_t width, size_t height,
                bool swizzle) = nullptr;
        constexpr auto UBYTE = PixelDataType::UBYTE;
        constexpr auto FLOAT = PixelDataType::FLOAT;
        constexpr auto UINT = PixelDataType::UINT;
        constexpr auto INT = PixelDataType::INT;
        constexpr auto HALF = PixelDataType::HALF;
        constexpr auto UINT_10F_11F_11F_REV = PixelDataType::UINT_10F_11F_11F_REV;

        switch (dst->type) {
            case UBYTE:
                switch (srcType) {
                    case UBYTE:
                        if (swizzle && srcChannelCount == 4 && dstChannelCount == 4) {
                            reshaper = swizzleBGRAtoRGBA;
                        } else {
                            reshaper = reshapeImageImpl<uint8_t, uint8_t>;
                        }
                        break;
                    case FLOAT: reshaper = reshapeImageImpl<uint8_t, float>; break;
                    case INT: reshaper = reshapeImageImpl<uint8_t, int32_t>; break;
                    case UINT: reshaper = reshapeImageImpl<uint8_t, uint32_t>; break;
                    case HALF: reshaper = reshapeImageImpl<uint8_t, math::half>; break;
                    case UINT_10F_11F_11F_REV:
                        if (swizzle) reshaper = reshapeImagePacked<uint8_t, UnpackerR11G11B10, true>;
                        else reshaper = reshapeImagePacked<uint8_t, UnpackerR11G11B10, false>;
                        break;
                    default:
                        LOG(ERROR) << "DataReshaper: UBYTE dst, unsupported srcType: "
                                   << (int) srcType;
                        return false;
                }
                break;
            case FLOAT:
                switch (srcType) {
                    case UBYTE: reshaper = reshapeImageImpl<float, uint8_t>; break;
                    case FLOAT: reshaper = reshapeImageImpl<float, float>; break;
                    case HALF: reshaper = reshapeImageImpl<float, math::half>; break;
                    case INT: reshaper = reshapeImageImpl<float, int32_t>; break;
                    case UINT: reshaper = reshapeImageImpl<float, uint32_t>; break;
                    case UINT_10F_11F_11F_REV:
                        if (swizzle) reshaper = reshapeImagePacked<float, UnpackerR11G11B10, true>;
                        else reshaper = reshapeImagePacked<float, UnpackerR11G11B10, false>;
                        break;
                    default:
                        LOG(ERROR) << "DataReshaper: FLOAT dst, unsupported srcType: "
                                   << (int) srcType;
                        return false;
                }
                break;
            case INT:
                switch (srcType) {
                    case UBYTE: reshaper = reshapeImageImpl<int32_t, uint8_t>; break;
                    case FLOAT: reshaper = reshapeImageImpl<int32_t, float>; break;
                    case HALF: reshaper = reshapeImageImpl<int32_t, math::half>; break;
                    case INT: reshaper = reshapeImageImpl<int32_t, int32_t>; break;
                    case UINT: reshaper = reshapeImageImpl<int32_t, uint32_t>; break;
                    case UINT_10F_11F_11F_REV:
                        if (swizzle) reshaper = reshapeImagePacked<int32_t, UnpackerR11G11B10, true>;
                        else reshaper = reshapeImagePacked<int32_t, UnpackerR11G11B10, false>;
                        break;
                    default:
                        LOG(ERROR)
                                << "DataReshaper: INT dst, unsupported srcType: " << (int) srcType;
                        return false;
                }
                break;
            case UINT:
                switch (srcType) {
                    case UBYTE: reshaper = reshapeImageImpl<uint32_t, uint8_t>; break;
                    case FLOAT: reshaper = reshapeImageImpl<uint32_t, float>; break;
                    case HALF: reshaper = reshapeImageImpl<uint32_t, math::half>; break;
                    case INT: reshaper = reshapeImageImpl<uint32_t, int32_t>; break;
                    case UINT: reshaper = reshapeImageImpl<uint32_t, uint32_t>; break;
                    case UINT_10F_11F_11F_REV:
                        if (swizzle) reshaper = reshapeImagePacked<uint32_t, UnpackerR11G11B10, true>;
                        else reshaper = reshapeImagePacked<uint32_t, UnpackerR11G11B10, false>;
                        break;
                    default:
                        LOG(ERROR)
                                << "DataReshaper: UINT dst, unsupported srcType: " << (int) srcType;
                        return false;
                }
                break;
            case HALF:
                switch (srcType) {
                    case HALF:
                        LOG(ERROR) << "DataReshaper: HALF dst from HALF src requires matching "
                                      "channel count and no swizzle";
                        return false;
                    case UINT_10F_11F_11F_REV:
                        if (swizzle) reshaper = reshapeImagePacked<math::half, UnpackerR11G11B10, true>;
                        else reshaper = reshapeImagePacked<math::half, UnpackerR11G11B10, false>;
                        break;
                    default:
                        LOG(ERROR)
                                << "DataReshaper: HALF dst, unsupported srcType: " << (int) srcType;
                        return false;
                }
                break;
            default:
                LOG(ERROR) << "DataReshaper: unsupported dst->type: " << (int) dst->type;
                return false;
        }
        reshaper(dstBytes, srcBytes, srcBytesPerRow, srcChannelCount, dst->top, dst->left,
                dstBytesPerRow, dstChannelCount, width, height, swizzle);

        return true;
    }
};

} // namespace backend
} // namespace filament

#endif // TNT_FILAMENT_DRIVER_DATARESHAPER_H
