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

#include "UirEmitCommon.h"

#include <filair/Format.h>
#include <filair/Reader.h>
#include <filair/Rehydrate.h>

#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp11>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace filair {

// ============================================================================
// TextBuffer (minimal growable NUL-terminated buffer, replaces std::string)
// ============================================================================
namespace {

constexpr size_t kMaxTextBufferCapacity = ~size_t(0u) - 1u;

size_t nextTextCapacity(size_t curCap, size_t minCap) noexcept {
    if (FILAIR_UNLIKELY(minCap > kMaxTextBufferCapacity)) {
        FILAIR_TRAP();
    }
    size_t cap = (curCap >= 32u) ? curCap : 32u;
    while (cap < minCap) {
        if (cap > kMaxTextBufferCapacity / 2u) {
            return minCap;
        }
        cap *= 2u;
    }
    return cap;
}

} // namespace

TextBuffer::~TextBuffer() noexcept {
    delete[] mData;
}

TextBuffer::TextBuffer(TextBuffer&& other) noexcept
    : mData(other.mData), mSize(other.mSize), mCapacity(other.mCapacity) {
    other.mData = nullptr;
    other.mSize = 0u;
    other.mCapacity = 0u;
}

TextBuffer& TextBuffer::operator=(TextBuffer&& other) noexcept {
    if (this != &other) {
        reset();
        swap(other);
    }
    return *this;
}

void TextBuffer::clear() noexcept {
    mSize = 0u;
    if (mData != nullptr) {
        mData[0] = '\0';
    }
}

void TextBuffer::reset() noexcept {
    delete[] mData;
    mData = nullptr;
    mSize = 0u;
    mCapacity = 0u;
}

void TextBuffer::reserve(size_t newCapacity) {
    if (newCapacity <= mCapacity) {
        return;
    }
    if (FILAIR_UNLIKELY(newCapacity > kMaxTextBufferCapacity)) {
        FILAIR_TRAP();
    }
    char* const next = new char[newCapacity + 1u];
    if (mSize > 0u) {
        std::memcpy(next, mData, mSize);
    }
    next[mSize] = '\0';
    delete[] mData;
    mData = next;
    mCapacity = newCapacity;
}

void TextBuffer::swap(TextBuffer& other) noexcept {
    char* const d = mData;
    mData = other.mData;
    other.mData = d;
    const size_t s = mSize;
    mSize = other.mSize;
    other.mSize = s;
    const size_t c = mCapacity;
    mCapacity = other.mCapacity;
    other.mCapacity = c;
}

void TextBuffer::push_back(char c) {
    if (FILAIR_LIKELY(mSize < mCapacity)) {
        mData[mSize++] = c;
        mData[mSize] = '\0';
        return;
    }
    append(&c, 1u);
}

void TextBuffer::pop_back() noexcept {
    if (mSize > 0u) {
        mData[--mSize] = '\0';
    }
}

void TextBuffer::append(const char* s, size_t len) {
    if (len == 0u) {
        return;
    }
    if (FILAIR_UNLIKELY(len > kMaxTextBufferCapacity - mSize)) {
        FILAIR_TRAP();
    }
    const size_t newSize = mSize + len;
    if (newSize > mCapacity) {
        const size_t newCap = nextTextCapacity(mCapacity, newSize);
        char* const next = new char[newCap + 1u];
        if (mSize > 0u) {
            std::memcpy(next, mData, mSize);
        }
        std::memcpy(next + mSize, s, len);
        next[newSize] = '\0';
        delete[] mData;
        mData = next;
        mCapacity = newCap;
    } else {
        std::memmove(mData + mSize, s, len);
        mData[newSize] = '\0';
    }
    mSize = newSize;
}

void TextBuffer::append(const char* s) {
    append(s, std::strlen(s));
}

void TextBuffer::append(const TextBuffer& other) {
    append(other.mData, other.mSize);
}

void TextBuffer::assign(const char* s, size_t len) {
    mSize = 0u;
    if (len > 0u) {
        append(s, len);
    } else if (mData != nullptr) {
        mData[0] = '\0';
    }
}

void TextBuffer::assign(const char* s) {
    assign(s, std::strlen(s));
}

// ============================================================================
// Implicit Built-in Type Table (TypeIds 0..63, 0 bytes on wire!)
// ============================================================================
// TypeRecord { kind, widthOrDim, rowsOrFmt, flags, subTypeId, countOrNameId }
// Note: for TypeKind::Image, subTypeId stores spv::ImageFormat (0 = Unknown);
// sampled scalar type is derived from rowsOrFmt (0=f32, 1=i32, 2=u32).
const TypeRecord kBuiltinTypes[kBuiltinTypeCount] = {
    /*  0 Void           */ { uint8_t(TypeKind::Void),         0,  0, TF_NONE, 0, 0 },
    /*  1 Bool           */ { uint8_t(TypeKind::Bool),         1,  0, TF_NONE, 0, 0 },
    /*  2 bvec2          */ { uint8_t(TypeKind::Vector),       2,  0, TF_NONE, TYPE_BOOL, 0 },
    /*  3 bvec3          */ { uint8_t(TypeKind::Vector),       3,  0, TF_NONE, TYPE_BOOL, 0 },
    /*  4 bvec4          */ { uint8_t(TypeKind::Vector),       4,  0, TF_NONE, TYPE_BOOL, 0 },
    /*  5 Int            */ { uint8_t(TypeKind::Int),         32,  0, TF_NONE, 0, 0 },
    /*  6 ivec2          */ { uint8_t(TypeKind::Vector),       2,  0, TF_NONE, TYPE_INT, 0 },
    /*  7 ivec3          */ { uint8_t(TypeKind::Vector),       3,  0, TF_NONE, TYPE_INT, 0 },
    /*  8 ivec4          */ { uint8_t(TypeKind::Vector),       4,  0, TF_NONE, TYPE_INT, 0 },
    /*  9 UInt           */ { uint8_t(TypeKind::UInt),        32,  0, TF_NONE, 0, 0 },
    /* 10 uvec2          */ { uint8_t(TypeKind::Vector),       2,  0, TF_NONE, TYPE_UINT, 0 },
    /* 11 uvec3          */ { uint8_t(TypeKind::Vector),       3,  0, TF_NONE, TYPE_UINT, 0 },
    /* 12 uvec4          */ { uint8_t(TypeKind::Vector),       4,  0, TF_NONE, TYPE_UINT, 0 },
    /* 13 Float          */ { uint8_t(TypeKind::Float),       32,  0, TF_NONE, 0, 0 },
    /* 14 vec2           */ { uint8_t(TypeKind::Vector),       2,  0, TF_NONE, TYPE_FLOAT, 0 },
    /* 15 vec3           */ { uint8_t(TypeKind::Vector),       3,  0, TF_NONE, TYPE_FLOAT, 0 },
    /* 16 vec4           */ { uint8_t(TypeKind::Vector),       4,  0, TF_NONE, TYPE_FLOAT, 0 },
    /* 17 mat2x2         */ { uint8_t(TypeKind::Matrix),       2,  2, TF_NONE, TYPE_VEC2, 0 },
    /* 18 mat2x3         */ { uint8_t(TypeKind::Matrix),       2,  3, TF_NONE, TYPE_VEC3, 0 },
    /* 19 mat2x4         */ { uint8_t(TypeKind::Matrix),       2,  4, TF_NONE, TYPE_VEC4, 0 },
    /* 20 mat3x2         */ { uint8_t(TypeKind::Matrix),       3,  2, TF_NONE, TYPE_VEC2, 0 },
    /* 21 mat3x3         */ { uint8_t(TypeKind::Matrix),       3,  3, TF_NONE, TYPE_VEC3, 0 },
    /* 22 mat3x4         */ { uint8_t(TypeKind::Matrix),       3,  4, TF_NONE, TYPE_VEC4, 0 },
    /* 23 mat4x2         */ { uint8_t(TypeKind::Matrix),       4,  2, TF_NONE, TYPE_VEC2, 0 },
    /* 24 mat4x3         */ { uint8_t(TypeKind::Matrix),       4,  3, TF_NONE, TYPE_VEC3, 0 },
    /* 25 mat4x4         */ { uint8_t(TypeKind::Matrix),       4,  4, TF_NONE, TYPE_VEC4, 0 },
    /* 26 Sampler        */ { uint8_t(TypeKind::Sampler),      0,  0, TF_NONE, 0, 0 },
    /* 27 Image2D        */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::Dim2D),       0, TF_NONE, 0, 0 },
    /* 28 Image2DArr     */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::Dim2D),       0, TF_IMAGE_ARRAYED, 0, 0 },
    /* 29 ImageCube      */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::Cube),        0, TF_NONE, 0, 0 },
    /* 30 ImageCubeArr   */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::Cube),        0, TF_IMAGE_ARRAYED, 0, 0 },
    /* 31 Image3D        */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::Dim3D),       0, TF_NONE, 0, 0 },
    /* 32 Image2DShadow  */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::Dim2D),       0, TF_IMAGE_DEPTH, 0, 0 },
    /* 33 Image2DArrShw  */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::Dim2D),       0, TF_IMAGE_DEPTH | TF_IMAGE_ARRAYED, 0, 0 },
    /* 34 Image2DMS      */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::Dim2D),       0, TF_IMAGE_MS, 0, 0 },
    /* 35 ImageSubpass   */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::SubpassData), 0, TF_IMAGE_SUBPASS, 0, 0 },
    /* 36 Image2D_i32    */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::Dim2D),       1, TF_NONE, 0, 0 },
    /* 37 Image2D_u32    */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::Dim2D),       2, TF_NONE, 0, 0 },
    /* 38 Image2DArr_i32 */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::Dim2D),       1, TF_IMAGE_ARRAYED, 0, 0 },
    /* 39 SImg2D         */ { uint8_t(TypeKind::SampledImage), 0, 0, TF_NONE, TYPE_IMG_2D, 0 },
    /* 40 SImg2DArr      */ { uint8_t(TypeKind::SampledImage), 0, 0, TF_NONE, TYPE_IMG_2D_ARR, 0 },
    /* 41 SImgCube       */ { uint8_t(TypeKind::SampledImage), 0, 0, TF_NONE, TYPE_IMG_CUBE, 0 },
    /* 42 SImgCubeArr    */ { uint8_t(TypeKind::SampledImage), 0, 0, TF_NONE, TYPE_IMG_CUBE_ARR, 0 },
    /* 43 SImg3D         */ { uint8_t(TypeKind::SampledImage), 0, 0, TF_NONE, TYPE_IMG_3D, 0 },
    /* 44 SImg2DShadow   */ { uint8_t(TypeKind::SampledImage), 0, 0, TF_NONE, TYPE_IMG_2D_SHADOW, 0 },
    /* 45 SImg2DArrShw   */ { uint8_t(TypeKind::SampledImage), 0, 0, TF_NONE, TYPE_IMG_2D_ARR_SHW, 0 },
    /* 46 SImg2DMS       */ { uint8_t(TypeKind::SampledImage), 0, 0, TF_NONE, TYPE_IMG_2D_MS, 0 },
    /* 47 SImg2D_i32     */ { uint8_t(TypeKind::SampledImage), 0, 0, TF_NONE, TYPE_IMG_2D_I32, 0 },
    /* 48 SImg2D_u32     */ { uint8_t(TypeKind::SampledImage), 0, 0, TF_NONE, TYPE_IMG_2D_U32, 0 },
    /* 49 SImg2DArr_i32  */ { uint8_t(TypeKind::SampledImage), 0, 0, TF_NONE, TYPE_IMG_2D_ARR_I32, 0 },
    /* 50 Image2DArr_u32 */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::Dim2D),       2, TF_IMAGE_ARRAYED, 0, 0 },
    /* 51 SImg2DArr_u32  */ { uint8_t(TypeKind::SampledImage), 0, 0, TF_NONE, TYPE_IMG_2D_ARR_U32, 0 },
    /* 52 ImageCubeShw   */ { uint8_t(TypeKind::Image), uint8_t(spv::Dim::Cube),        0, TF_IMAGE_DEPTH, 0, 0 },
    /* 53 SImgCubeShw    */ { uint8_t(TypeKind::SampledImage), 0, 0, TF_NONE, TYPE_IMG_CUBE_SHADOW, 0 },
    /* 54..63 Reserved   */ {}, {}, {}, {}, {}, {}, {}, {}, {}, {}
};

// ============================================================================
// Implicit Built-in Const Table (ConstIds 0..31, 0 bytes on wire!)
// ============================================================================
const uint32_t kBuiltinConstLit32[kBuiltinConstCount] = {
    0u,          //  0 false
    1u,          //  1 true
    0u,          //  2 0i
    1u,          //  3 1i
    2u,          //  4 2i
    3u,          //  5 3i
    0xFFFFFFFFu, //  6 -1i
    0u,          //  7 0u
    1u,          //  8 1u
    2u,          //  9 2u
    3u,          // 10 3u
    0x00000000u, // 11 0.0f
    0x3F800000u, // 12 1.0f
    0xBF800000u, // 13 -1.0f
    0x3F000000u, // 14 0.5f
    0x40000000u, // 15 2.0f
    0x3E800000u, // 16 0.25f
    0x40800000u, // 17 4.0f
    0xBF000000u, // 18 -0.5f
    0u, 0u, 0u,  // 19..21 vec2/3/4(0)
    0u, 0u, 0u,  // 22..24 vec2/3/4(1)
    0u,          // 25 vec4(0,0,0,1)
    0u, 0u,      // 26..27 ivec2(0), uvec3(0)
    0u, 0u, 0u, 0u
};

const uint16_t kBuiltinConstChildren[16] = {
    /* [0..1]   vec2(1)       */ CONST_F1, CONST_F1,
    /* [2..4]   vec3(1)       */ CONST_F1, CONST_F1, CONST_F1,
    /* [5..8]   vec4(1)       */ CONST_F1, CONST_F1, CONST_F1, CONST_F1,
    /* [9..12]  vec4(0,0,0,1) */ CONST_F0, CONST_F0, CONST_F0, CONST_F1,
    0, 0, 0
};

const ConstRecord kBuiltinConsts[kBuiltinConstCount] = {
    /*  0 false        */ { uint8_t(ConstKind::Bool),      0, TYPE_BOOL,  0, 0 },
    /*  1 true         */ { uint8_t(ConstKind::Bool),      0, TYPE_BOOL,  0, 1 },
    /*  2 0i           */ { uint8_t(ConstKind::Scalar32),  0, TYPE_INT,   0, 2 },
    /*  3 1i           */ { uint8_t(ConstKind::Scalar32),  0, TYPE_INT,   0, 3 },
    /*  4 2i           */ { uint8_t(ConstKind::Scalar32),  0, TYPE_INT,   0, 4 },
    /*  5 3i           */ { uint8_t(ConstKind::Scalar32),  0, TYPE_INT,   0, 5 },
    /*  6 -1i          */ { uint8_t(ConstKind::Scalar32),  0, TYPE_INT,   0, 6 },
    /*  7 0u           */ { uint8_t(ConstKind::Scalar32),  0, TYPE_UINT,  0, 7 },
    /*  8 1u           */ { uint8_t(ConstKind::Scalar32),  0, TYPE_UINT,  0, 8 },
    /*  9 2u           */ { uint8_t(ConstKind::Scalar32),  0, TYPE_UINT,  0, 9 },
    /* 10 3u           */ { uint8_t(ConstKind::Scalar32),  0, TYPE_UINT,  0, 10 },
    /* 11 0.0f         */ { uint8_t(ConstKind::Scalar32),  0, TYPE_FLOAT, 0, 11 },
    /* 12 1.0f         */ { uint8_t(ConstKind::Scalar32),  0, TYPE_FLOAT, 0, 12 },
    /* 13 -1.0f        */ { uint8_t(ConstKind::Scalar32),  0, TYPE_FLOAT, 0, 13 },
    /* 14 0.5f         */ { uint8_t(ConstKind::Scalar32),  0, TYPE_FLOAT, 0, 14 },
    /* 15 2.0f         */ { uint8_t(ConstKind::Scalar32),  0, TYPE_FLOAT, 0, 15 },
    /* 16 0.25f        */ { uint8_t(ConstKind::Scalar32),  0, TYPE_FLOAT, 0, 16 },
    /* 17 4.0f         */ { uint8_t(ConstKind::Scalar32),  0, TYPE_FLOAT, 0, 17 },
    /* 18 -0.5f        */ { uint8_t(ConstKind::Scalar32),  0, TYPE_FLOAT, 0, 18 },
    /* 19 vec2(0)      */ { uint8_t(ConstKind::Null),      0, TYPE_VEC2,  0, 0 },
    /* 20 vec3(0)      */ { uint8_t(ConstKind::Null),      0, TYPE_VEC3,  0, 0 },
    /* 21 vec4(0)      */ { uint8_t(ConstKind::Null),      0, TYPE_VEC4,  0, 0 },
    /* 22 vec2(1)      */ { uint8_t(ConstKind::Composite), 2, TYPE_VEC2,  0, 0 },
    /* 23 vec3(1)      */ { uint8_t(ConstKind::Composite), 3, TYPE_VEC3,  0, 2 },
    /* 24 vec4(1)      */ { uint8_t(ConstKind::Composite), 4, TYPE_VEC4,  0, 5 },
    /* 25 vec4(0,0,0,1)*/ { uint8_t(ConstKind::Composite), 4, TYPE_VEC4,  0, 9 },
    /* 26 ivec2(0)     */ { uint8_t(ConstKind::Null),      0, TYPE_IVEC2, 0, 0 },
    /* 27 uvec3(0)     */ { uint8_t(ConstKind::Null),      0, TYPE_UVEC3, 0, 0 },
    /* 28..31 Reserved */ {}, {}, {}, {}
};

// ============================================================================
// Compact Opcode Tables (shared by GLSL, MSL, SPIR-V, and Encoder)
// ============================================================================
const UnaryOpInfo kUnaryOpTable[UOP_COUNT] = {
    /*  0 UOP_FNEGATE       */ { uint16_t(spv::Op::OpFNegate),       nullptr,           nullptr },
    /*  1 UOP_LOGICAL_NOT   */ { uint16_t(spv::Op::OpLogicalNot),    nullptr,           nullptr },
    /*  2 UOP_DPDX          */ { uint16_t(spv::Op::OpDPdx),          "dFdx",            "dfdx" },
    /*  3 UOP_DPDY          */ { uint16_t(spv::Op::OpDPdy),          "dFdy",            "dfdy" },
    /*  4 UOP_FWIDTH        */ { uint16_t(spv::Op::OpFwidth),        "fwidth",          nullptr },
    /*  5 UOP_DPDX_FINE     */ { uint16_t(spv::Op::OpDPdxFine),      "dFdx",            "dfdx" },
    /*  6 UOP_DPDY_FINE     */ { uint16_t(spv::Op::OpDPdyFine),      "dFdy",            "dfdy" },
    /*  7 UOP_FWIDTH_FINE   */ { uint16_t(spv::Op::OpFwidthFine),    "fwidth",          nullptr },
    /*  8 UOP_DPDX_COARSE   */ { uint16_t(spv::Op::OpDPdxCoarse),    "dFdx",            "dfdx" },
    /*  9 UOP_DPDY_COARSE   */ { uint16_t(spv::Op::OpDPdyCoarse),    "dFdy",            "dfdy" },
    /* 10 UOP_FWIDTH_COARSE */ { uint16_t(spv::Op::OpFwidthCoarse),  "fwidth",          nullptr },
    /* 11 UOP_TRANSPOSE     */ { uint16_t(spv::Op::OpTranspose),     "transpose",       nullptr },
    /* 12 UOP_ANY           */ { uint16_t(spv::Op::OpAny),           "any",             nullptr },
    /* 13 UOP_ALL           */ { uint16_t(spv::Op::OpAll),           "all",             nullptr },
    /* 14 UOP_IS_NAN        */ { uint16_t(spv::Op::OpIsNan),         "isnan",           nullptr },
    /* 15 UOP_IS_INF        */ { uint16_t(spv::Op::OpIsInf),         "isinf",           nullptr },
    /* 16 UOP_COPY_OBJECT   */ { uint16_t(spv::Op::OpCopyObject),    nullptr,           nullptr },
    /* 17 UOP_QUANTIZE_F16  */ { uint16_t(spv::Op::OpQuantizeToF16), nullptr,           nullptr },
    /* 18 UOP_SNEGATE       */ { uint16_t(spv::Op::OpSNegate),       nullptr,           nullptr },
    /* 19 UOP_BIT_NOT       */ { uint16_t(spv::Op::OpNot),           nullptr,           nullptr },
    /* 20 UOP_BIT_COUNT     */ { uint16_t(spv::Op::OpBitCount),      nullptr,           nullptr },
    /* 21 UOP_BIT_REVERSE   */ { uint16_t(spv::Op::OpBitReverse),    "bitfieldReverse", "reverse_bits" },
    /* 22 UOP_CONV_F_TO_S   */ { uint16_t(spv::Op::OpConvertFToS),   nullptr,           nullptr },
    /* 23 UOP_CONV_F_TO_U   */ { uint16_t(spv::Op::OpConvertFToU),   nullptr,           nullptr },
    /* 24 UOP_CONV_S_TO_F   */ { uint16_t(spv::Op::OpConvertSToF),   nullptr,           nullptr },
    /* 25 UOP_CONV_U_TO_F   */ { uint16_t(spv::Op::OpConvertUToF),   nullptr,           nullptr },
    /* 26 UOP_SCONVERT      */ { uint16_t(spv::Op::OpSConvert),      nullptr,           nullptr },
    /* 27 UOP_UCONVERT      */ { uint16_t(spv::Op::OpUConvert),      nullptr,           nullptr },
    /* 28 UOP_FCONVERT      */ { uint16_t(spv::Op::OpFConvert),      nullptr,           nullptr },
    /* 29 UOP_BITCAST       */ { uint16_t(spv::Op::OpBitcast),       nullptr,           nullptr },
};

const BinaryOpInfo kBinaryOpTable[BOP_COUNT] = {
    /*  0 BOP_FADD        */ { uint16_t(spv::Op::OpFAdd),                  10, BOF_NONE,                    " + ",  nullptr },
    /*  1 BOP_FSUB        */ { uint16_t(spv::Op::OpFSub),                  10, BOF_NONE,                    " - ",  nullptr },
    /*  2 BOP_FMUL        */ { uint16_t(spv::Op::OpFMul),                  11, BOF_NONE,                    " * ",  nullptr },
    /*  3 BOP_FDIV        */ { uint16_t(spv::Op::OpFDiv),                  11, BOF_NONE,                    " / ",  nullptr },
    /*  4 BOP_VEC_TIMES_S */ { uint16_t(spv::Op::OpVectorTimesScalar),     11, BOF_NONE,                    " * ",  nullptr },
    /*  5 BOP_MAT_TIMES_V */ { uint16_t(spv::Op::OpMatrixTimesVector),     11, BOF_NONE,                    " * ",  nullptr },
    /*  6 BOP_MAT_TIMES_S */ { uint16_t(spv::Op::OpMatrixTimesScalar),     11, BOF_NONE,                    " * ",  nullptr },
    /*  7 BOP_DOT         */ { uint16_t(spv::Op::OpDot),                   14, BOF_SPECIAL,                 nullptr, nullptr },
    /*  8 BOP_FMOD        */ { uint16_t(spv::Op::OpFMod),                  14, BOF_SPECIAL,                 nullptr, nullptr },
    /*  9 BOP_FREM        */ { uint16_t(spv::Op::OpFRem),                  14, BOF_SPECIAL,                 nullptr, nullptr },
    /* 10 BOP_LOGICAL_AND */ { uint16_t(spv::Op::OpLogicalAnd),             3, BOF_NONE,                    " && ", nullptr },
    /* 11 BOP_LOGICAL_OR  */ { uint16_t(spv::Op::OpLogicalOr),              2, BOF_NONE,                    " || ", nullptr },
    /* 12 BOP_LOGICAL_EQ  */ { uint16_t(spv::Op::OpLogicalEqual),           7, BOF_CMP,                     " == ", "equal" },
    /* 13 BOP_LOGICAL_NE  */ { uint16_t(spv::Op::OpLogicalNotEqual),        7, BOF_CMP,                     " != ", "notEqual" },
    /* 14 BOP_FORD_EQ     */ { uint16_t(spv::Op::OpFOrdEqual),              7, BOF_CMP,                     " == ", "equal" },
    /* 15 BOP_FORD_NE     */ { uint16_t(spv::Op::OpFOrdNotEqual),           7, BOF_CMP,                     " != ", "notEqual" },
    /* 16 BOP_FORD_LT     */ { uint16_t(spv::Op::OpFOrdLessThan),           8, BOF_CMP,                     " < ",  "lessThan" },
    /* 17 BOP_FORD_GT     */ { uint16_t(spv::Op::OpFOrdGreaterThan),        8, BOF_CMP,                     " > ",  "greaterThan" },
    /* 18 BOP_FORD_LE     */ { uint16_t(spv::Op::OpFOrdLessThanEqual),      8, BOF_CMP,                     " <= ", "lessThanEqual" },
    /* 19 BOP_FORD_GE     */ { uint16_t(spv::Op::OpFOrdGreaterThanEqual),   8, BOF_CMP,                     " >= ", "greaterThanEqual" },
    /* 20 BOP_IEQ         */ { uint16_t(spv::Op::OpIEqual),                 7, BOF_CMP | BOF_EQ_INT,        " == ", "equal" },
    /* 21 BOP_INE         */ { uint16_t(spv::Op::OpINotEqual),              7, BOF_CMP | BOF_EQ_INT,        " != ", "notEqual" },
    /* 22 BOP_SLT         */ { uint16_t(spv::Op::OpSLessThan),              8, BOF_CMP | BOF_OP_SIGNED,     " < ",  "lessThan" },
    /* 23 BOP_SGT         */ { uint16_t(spv::Op::OpSGreaterThan),           8, BOF_CMP | BOF_OP_SIGNED,     " > ",  "greaterThan" },
    /* 24 BOP_SLE         */ { uint16_t(spv::Op::OpSLessThanEqual),         8, BOF_CMP | BOF_OP_SIGNED,     " <= ", "lessThanEqual" },
    /* 25 BOP_SGE         */ { uint16_t(spv::Op::OpSGreaterThanEqual),      8, BOF_CMP | BOF_OP_SIGNED,     " >= ", "greaterThanEqual" },
    /* 26 BOP_ULT         */ { uint16_t(spv::Op::OpULessThan),              8, BOF_CMP | BOF_OP_UNSIGNED,   " < ",  "lessThan" },
    /* 27 BOP_UGT         */ { uint16_t(spv::Op::OpUGreaterThan),           8, BOF_CMP | BOF_OP_UNSIGNED,   " > ",  "greaterThan" },
    /* 28 BOP_ULE         */ { uint16_t(spv::Op::OpULessThanEqual),         8, BOF_CMP | BOF_OP_UNSIGNED,   " <= ", "lessThanEqual" },
    /* 29 BOP_UGE         */ { uint16_t(spv::Op::OpUGreaterThanEqual),      8, BOF_CMP | BOF_OP_UNSIGNED,   " >= ", "greaterThanEqual" },
    /* 30 BOP_FUNORD_EQ   */ { uint16_t(spv::Op::OpFUnordEqual),            3, BOF_CMP | BOF_UNORD,         nullptr, nullptr },
    /* 31 BOP_FUNORD_NE   */ { uint16_t(spv::Op::OpFUnordNotEqual),        12, BOF_CMP | BOF_UNORD,         " == ", "equal" },
    /* 32 BOP_FUNORD_LT   */ { uint16_t(spv::Op::OpFUnordLessThan),        12, BOF_CMP | BOF_UNORD,         " >= ", "greaterThanEqual" },
    /* 33 BOP_FUNORD_GT   */ { uint16_t(spv::Op::OpFUnordGreaterThan),     12, BOF_CMP | BOF_UNORD,         " <= ", "lessThanEqual" },
    /* 34 BOP_FUNORD_LE   */ { uint16_t(spv::Op::OpFUnordLessThanEqual),   12, BOF_CMP | BOF_UNORD,         " > ",  "greaterThan" },
    /* 35 BOP_FUNORD_GE   */ { uint16_t(spv::Op::OpFUnordGreaterThanEqual),12, BOF_CMP | BOF_UNORD,         " < ",  "lessThan" },
    /* 36 BOP_IADD        */ { uint16_t(spv::Op::OpIAdd),                  10, BOF_INT_RES_SIGN,            " + ",  nullptr },
    /* 37 BOP_ISUB        */ { uint16_t(spv::Op::OpISub),                  10, BOF_INT_RES_SIGN,            " - ",  nullptr },
    /* 38 BOP_IMUL        */ { uint16_t(spv::Op::OpIMul),                  11, BOF_INT_RES_SIGN,            " * ",  nullptr },
    /* 39 BOP_UDIV        */ { uint16_t(spv::Op::OpUDiv),                  11, BOF_OP_UNSIGNED,             " / ",  nullptr },
    /* 40 BOP_SDIV        */ { uint16_t(spv::Op::OpSDiv),                  11, BOF_OP_SIGNED,               " / ",  nullptr },
    /* 41 BOP_UMOD        */ { uint16_t(spv::Op::OpUMod),                  11, BOF_OP_UNSIGNED,             " % ",  nullptr },
    /* 42 BOP_SMOD        */ { uint16_t(spv::Op::OpSMod),                  14, BOF_SPECIAL,                 nullptr, nullptr },
    /* 43 BOP_SREM        */ { uint16_t(spv::Op::OpSRem),                  11, BOF_OP_SIGNED,               " % ",  nullptr },
    /* 44 BOP_SHR_LOGICAL */ { uint16_t(spv::Op::OpShiftRightLogical),      9, BOF_SHIFT | BOF_OP_UNSIGNED, " >> ", nullptr },
    /* 45 BOP_SHR_ARITH   */ { uint16_t(spv::Op::OpShiftRightArithmetic),   9, BOF_SHIFT | BOF_OP_SIGNED,   " >> ", nullptr },
    /* 46 BOP_SHL         */ { uint16_t(spv::Op::OpShiftLeftLogical),       9, BOF_SHIFT | BOF_INT_RES_SIGN," << ", nullptr },
    /* 47 BOP_BIT_OR      */ { uint16_t(spv::Op::OpBitwiseOr),              4, BOF_INT_RES_SIGN,            " | ",  nullptr },
    /* 48 BOP_BIT_XOR     */ { uint16_t(spv::Op::OpBitwiseXor),             5, BOF_INT_RES_SIGN,            " ^ ",  nullptr },
    /* 49 BOP_BIT_AND     */ { uint16_t(spv::Op::OpBitwiseAnd),             6, BOF_INT_RES_SIGN,            " & ",  nullptr },
    /* 50 BOP_VEC_TIMES_M */ { uint16_t(spv::Op::OpVectorTimesMatrix),     11, BOF_NONE,                    " * ",  nullptr },
    /* 51 BOP_MAT_TIMES_M */ { uint16_t(spv::Op::OpMatrixTimesMatrix),     11, BOF_NONE,                    " * ",  nullptr },
    /* 52 BOP_OUTER_PROD  */ { uint16_t(spv::Op::OpOuterProduct),          14, BOF_SPECIAL,                 nullptr, nullptr },
};

const ExtOpInfo kExtOpTable[EOP_COUNT] = {
    /*  0 EOP_FCLAMP        */ { GLSLstd450FClamp,          3, ER_SAME,   ESM_NONE,          "clamp",           nullptr },
    /*  1 EOP_FMIN          */ { GLSLstd450FMin,            2, ER_SAME,   ESM_NONE,          "min",             "fmin" },
    /*  2 EOP_FMAX          */ { GLSLstd450FMax,            2, ER_SAME,   ESM_NONE,          "max",             "fmax" },
    /*  3 EOP_FMIX          */ { GLSLstd450FMix,            3, ER_SAME,   ESM_NONE,          "mix",             nullptr },
    /*  4 EOP_FABS          */ { GLSLstd450FAbs,            1, ER_SAME,   ESM_NONE,          "abs",             nullptr },
    /*  5 EOP_FLOOR         */ { GLSLstd450Floor,           1, ER_SAME,   ESM_NONE,          "floor",           nullptr },
    /*  6 EOP_FRACT         */ { GLSLstd450Fract,           1, ER_SAME,   ESM_NONE,          "fract",           nullptr },
    /*  7 EOP_SQRT          */ { GLSLstd450Sqrt,            1, ER_SAME,   ESM_NONE,          "sqrt",            nullptr },
    /*  8 EOP_INV_SQRT      */ { GLSLstd450InverseSqrt,     1, ER_SAME,   ESM_NONE,          "inversesqrt",     "rsqrt" },
    /*  9 EOP_NORMALIZE     */ { GLSLstd450Normalize,       1, ER_SAME,   ESM_NONE,          "normalize",       nullptr },
    /* 10 EOP_POW           */ { GLSLstd450Pow,             2, ER_SAME,   ESM_NONE,          "pow",             nullptr },
    /* 11 EOP_EXP2          */ { GLSLstd450Exp2,            1, ER_SAME,   ESM_NONE,          "exp2",            nullptr },
    /* 12 EOP_LOG2          */ { GLSLstd450Log2,            1, ER_SAME,   ESM_NONE,          "log2",            nullptr },
    /* 13 EOP_SIN           */ { GLSLstd450Sin,             1, ER_SAME,   ESM_NONE,          "sin",             nullptr },
    /* 14 EOP_COS           */ { GLSLstd450Cos,             1, ER_SAME,   ESM_NONE,          "cos",             nullptr },
    /* 15 EOP_STEP          */ { GLSLstd450Step,            2, ER_SAME,   ESM_NONE,          "step",            nullptr },
    /* 16 EOP_SMOOTHSTEP    */ { GLSLstd450SmoothStep,      3, ER_SAME,   ESM_NONE,          "smoothstep",      nullptr },
    /* 17 EOP_FMA           */ { GLSLstd450Fma,             3, ER_SAME,   ESM_NONE,          "fma",             nullptr },
    /* 18 EOP_CROSS         */ { GLSLstd450Cross,           2, ER_SAME,   ESM_NONE,          "cross",           nullptr },
    /* 19 EOP_REFLECT       */ { GLSLstd450Reflect,         2, ER_SAME,   ESM_NONE,          "reflect",         nullptr },
    /* 20 EOP_REFRACT       */ { GLSLstd450Refract,         3, ER_SAME,   ESM_NONE,          "refract",         nullptr },
    /* 21 EOP_LENGTH        */ { GLSLstd450Length,          1, ER_FLOAT,  ESM_NONE,          "length",          nullptr },
    /* 22 EOP_DISTANCE      */ { GLSLstd450Distance,        2, ER_FLOAT,  ESM_NONE,          "distance",        nullptr },
    /* 23 EOP_CEIL          */ { GLSLstd450Ceil,            1, ER_SAME,   ESM_NONE,          "ceil",            nullptr },
    /* 24 EOP_TRUNC         */ { GLSLstd450Trunc,           1, ER_SAME,   ESM_NONE,          "trunc",           nullptr },
    /* 25 EOP_ROUND         */ { GLSLstd450Round,           1, ER_SAME,   ESM_NONE,          "round",           "rint" },
    /* 26 EOP_ROUND_EVEN    */ { GLSLstd450RoundEven,       1, ER_SAME,   ESM_NONE,          "roundEven",       "rint" },
    /* 27 EOP_FSIGN         */ { GLSLstd450FSign,           1, ER_SAME,   ESM_NONE,          "sign",            nullptr },
    /* 28 EOP_EXP           */ { GLSLstd450Exp,             1, ER_SAME,   ESM_NONE,          "exp",             nullptr },
    /* 29 EOP_LOG           */ { GLSLstd450Log,             1, ER_SAME,   ESM_NONE,          "log",             nullptr },
    /* 30 EOP_NMIN          */ { GLSLstd450NMin,            2, ER_SAME,   ESM_NONE,          "min",             "fmin" },
    /* 31 EOP_NMAX          */ { GLSLstd450NMax,            2, ER_SAME,   ESM_NONE,          "max",             "fmax" },
    /* 32 EOP_NCLAMP        */ { GLSLstd450NClamp,          3, ER_SAME,   ESM_NONE,          "clamp",           nullptr },
    /* 33 EOP_TAN           */ { GLSLstd450Tan,             1, ER_SAME,   ESM_NONE,          "tan",             nullptr },
    /* 34 EOP_ASIN          */ { GLSLstd450Asin,            1, ER_SAME,   ESM_NONE,          "asin",            nullptr },
    /* 35 EOP_ACOS          */ { GLSLstd450Acos,            1, ER_SAME,   ESM_NONE,          "acos",            nullptr },
    /* 36 EOP_ATAN          */ { GLSLstd450Atan,            1, ER_SAME,   ESM_NONE,          "atan",            nullptr },
    /* 37 EOP_ATAN2         */ { GLSLstd450Atan2,           2, ER_SAME,   ESM_NONE,          "atan",            "atan2" },
    /* 38 EOP_SINH          */ { GLSLstd450Sinh,            1, ER_SAME,   ESM_NONE,          "sinh",            nullptr },
    /* 39 EOP_COSH          */ { GLSLstd450Cosh,            1, ER_SAME,   ESM_NONE,          "cosh",            nullptr },
    /* 40 EOP_TANH          */ { GLSLstd450Tanh,            1, ER_SAME,   ESM_NONE,          "tanh",            nullptr },
    /* 41 EOP_ASINH         */ { GLSLstd450Asinh,           1, ER_SAME,   ESM_NONE,          "asinh",           nullptr },
    /* 42 EOP_ACOSH         */ { GLSLstd450Acosh,           1, ER_SAME,   ESM_NONE,          "acosh",           nullptr },
    /* 43 EOP_ATANH         */ { GLSLstd450Atanh,           1, ER_SAME,   ESM_NONE,          "atanh",           nullptr },
    /* 44 EOP_RADIANS       */ { GLSLstd450Radians,         1, ER_SAME,   ESM_NONE,          "radians",         nullptr },
    /* 45 EOP_DEGREES       */ { GLSLstd450Degrees,         1, ER_SAME,   ESM_NONE,          "degrees",         nullptr },
    /* 46 EOP_DETERMINANT   */ { GLSLstd450Determinant,     1, ER_FLOAT,  ESM_NONE,          "determinant",     nullptr },
    /* 47 EOP_MAT_INVERSE   */ { GLSLstd450MatrixInverse,   1, ER_SAME,   ESM_NONE,          "inverse",         "_filair_inverse" },
    /* 48 EOP_FACEFORWARD   */ { GLSLstd450FaceForward,     3, ER_SAME,   ESM_NONE,          "faceforward",     nullptr },
    /* 49 EOP_LDEXP         */ { GLSLstd450Ldexp,           2, ER_SAME,   ESM_NONE,          "ldexp",           nullptr },
    /* 50 EOP_PACK_HALF2X16 */ { GLSLstd450PackHalf2x16,    1, ER_UINT,   ESM_NONE,          "packHalf2x16",    nullptr },
    /* 51 EOP_PACK_UNORM4X8 */ { GLSLstd450PackUnorm4x8,    1, ER_UINT,   ESM_NONE,          "packUnorm4x8",    "pack_float_to_unorm4x8" },
    /* 52 EOP_PACK_SNORM4X8 */ { GLSLstd450PackSnorm4x8,    1, ER_UINT,   ESM_NONE,          "packSnorm4x8",    "pack_float_to_snorm4x8" },
    /* 53 EOP_PACK_UNORM2X16*/ { GLSLstd450PackUnorm2x16,   1, ER_UINT,   ESM_NONE,          "packUnorm2x16",   "pack_float_to_unorm2x16" },
    /* 54 EOP_PACK_SNORM2X16*/ { GLSLstd450PackSnorm2x16,   1, ER_UINT,   ESM_NONE,          "packSnorm2x16",   "pack_float_to_snorm2x16" },
    /* 55 EOP_UNPACK_H2X16  */ { GLSLstd450UnpackHalf2x16,  1, ER_VEC2,   ESM_NONE,          "unpackHalf2x16",  nullptr },
    /* 56 EOP_UNPACK_U2X16  */ { GLSLstd450UnpackUnorm2x16, 1, ER_VEC2,   ESM_NONE,          "unpackUnorm2x16", "unpack_unorm2x16_to_float" },
    /* 57 EOP_UNPACK_S2X16  */ { GLSLstd450UnpackSnorm2x16, 1, ER_VEC2,   ESM_NONE,          "unpackSnorm2x16", "unpack_snorm2x16_to_float" },
    /* 58 EOP_UNPACK_U4X8   */ { GLSLstd450UnpackUnorm4x8,  1, ER_VEC4,   ESM_NONE,          "unpackUnorm4x8",  "unpack_unorm4x8_to_float" },
    /* 59 EOP_UNPACK_S4X8   */ { GLSLstd450UnpackSnorm4x8,  1, ER_VEC4,   ESM_NONE,          "unpackSnorm4x8",  "unpack_snorm4x8_to_float" },
    /* 60 EOP_SABS          */ { GLSLstd450SAbs,            1, ER_TAGGED, ESM_SIGNED_WRAP,   "abs",             nullptr },
    /* 61 EOP_SSIGN         */ { GLSLstd450SSign,           1, ER_TAGGED, ESM_SIGNED_WRAP,   "sign",            "_filair_ssign" },
    /* 62 EOP_SMIN          */ { GLSLstd450SMin,            2, ER_TAGGED, ESM_SIGNED_WRAP,   "min",             nullptr },
    /* 63 EOP_SMAX          */ { GLSLstd450SMax,            2, ER_TAGGED, ESM_SIGNED_WRAP,   "max",             nullptr },
    /* 64 EOP_SCLAMP        */ { GLSLstd450SClamp,          3, ER_TAGGED, ESM_SIGNED_WRAP,   "clamp",           nullptr },
    /* 65 EOP_UMIN          */ { GLSLstd450UMin,            2, ER_TAGGED, ESM_UNSIGNED_WRAP, "min",             nullptr },
    /* 66 EOP_UMAX          */ { GLSLstd450UMax,            2, ER_TAGGED, ESM_UNSIGNED_WRAP, "max",             nullptr },
    /* 67 EOP_UCLAMP        */ { GLSLstd450UClamp,          3, ER_TAGGED, ESM_UNSIGNED_WRAP, "clamp",           nullptr },
    /* 68 EOP_IMIX          */ { GLSLstd450IMix,            3, ER_TAGGED, ESM_NONE,          "mix",             "select" },
    /* 69 EOP_FIND_ILSB     */ { GLSLstd450FindILsb,        1, ER_TAGGED, ESM_NONE,          "findLSB",         "_filair_findLsb" },
    /* 70 EOP_FIND_SMSB     */ { GLSLstd450FindSMsb,        1, ER_TAGGED, ESM_SIGNED_ARGS,   "findMSB",         "_filair_findSMsb" },
    /* 71 EOP_FIND_UMSB     */ { GLSLstd450FindUMsb,        1, ER_TAGGED, ESM_UNSIGNED_ARGS, "findMSB",         "_filair_findUMsb" },
};

int spvToUirBinaryOp(uint32_t spvOp) noexcept {
    for (int i = 0; i < BOP_COUNT; ++i) {
        if (kBinaryOpTable[i].spvOp == spvOp) {
            return i;
        }
    }
    return -1;
}

#if !defined(FILAIR_RUNTIME_ONLY)
int spvToUirUnaryOp(uint32_t spvOp) noexcept {
    for (int i = 0; i < UOP_COUNT; ++i) {
        if (kUnaryOpTable[i].spvOp == spvOp) {
            return i;
        }
    }
    return -1;
}

int glsl450ToUirExtOp(uint32_t extOp) noexcept {
    for (int i = 0; i < EOP_COUNT; ++i) {
        if (kExtOpTable[i].glsl450Op == extOp) {
            return i;
        }
    }
    return -1;
}

int findBuiltinTypeId(const TypeRecord& tr) noexcept {
    for (int i = 0; i < 54; ++i) {
        const TypeRecord& b = kBuiltinTypes[i];
        if (b.kind == tr.kind && b.widthOrDim == tr.widthOrDim && b.rowsOrFmt == tr.rowsOrFmt &&
                b.flags == tr.flags && b.subTypeId == tr.subTypeId &&
                b.countOrNameId == tr.countOrNameId) {
            return i;
        }
    }
    return -1;
}

int findBuiltinConstId(const ConstRecord& cr, uint32_t lit32Word,
        const uint16_t* children, uint16_t childCnt) noexcept {
    const ConstKind ck = ConstKind(cr.kind);
    if (ck == ConstKind::Bool && cr.typeId == TYPE_BOOL) {
        return cr.payloadIdx ? CONST_TRUE : CONST_FALSE;
    }
    if (ck == ConstKind::Scalar32) {
        for (int i = CONST_I0; i <= CONST_FM0P5; ++i) {
            if (kBuiltinConsts[i].typeId == cr.typeId && kBuiltinConstLit32[i] == lit32Word) {
                return i;
            }
        }
        return -1;
    }
    if (ck == ConstKind::Null) {
        if (cr.typeId == TYPE_VEC2) {
            return CONST_VEC2_0;
        }
        if (cr.typeId == TYPE_VEC3) {
            return CONST_VEC3_0;
        }
        if (cr.typeId == TYPE_VEC4) {
            return CONST_VEC4_0;
        }
        if (cr.typeId == TYPE_IVEC2) {
            return CONST_IVEC2_0;
        }
        if (cr.typeId == TYPE_UVEC3) {
            return CONST_UVEC3_0;
        }
        return -1;
    }
    if (ck == ConstKind::Composite && children != nullptr) {
        // Also collapse all-zero vec2/3/4/ivec2/uvec3 composites to Null built-ins!
        if (cr.typeId == TYPE_VEC2 && childCnt == 2u &&
                children[0] == CONST_F0 && children[1] == CONST_F0) {
            return CONST_VEC2_0;
        }
        if (cr.typeId == TYPE_VEC3 && childCnt == 3u &&
                children[0] == CONST_F0 && children[1] == CONST_F0 && children[2] == CONST_F0) {
            return CONST_VEC3_0;
        }
        if (cr.typeId == TYPE_VEC4 && childCnt == 4u &&
                children[0] == CONST_F0 && children[1] == CONST_F0 &&
                children[2] == CONST_F0 && children[3] == CONST_F0) {
            return CONST_VEC4_0;
        }
        if (cr.typeId == TYPE_IVEC2 && childCnt == 2u &&
                children[0] == CONST_I0 && children[1] == CONST_I0) {
            return CONST_IVEC2_0;
        }
        if (cr.typeId == TYPE_UVEC3 && childCnt == 3u &&
                children[0] == CONST_U0 && children[1] == CONST_U0 && children[2] == CONST_U0) {
            return CONST_UVEC3_0;
        }
        for (int i = CONST_VEC2_1; i <= CONST_VEC4_0001; ++i) {
            const ConstRecord& bc = kBuiltinConsts[i];
            if (bc.typeId == cr.typeId && bc.arity == childCnt) {
                bool match = true;
                for (uint16_t k = 0; k < childCnt; ++k) {
                    if (kBuiltinConstChildren[bc.payloadIdx + k] != children[k]) {
                        match = false;
                        break;
                    }
                }
                if (match) {
                    return i;
                }
            }
        }
    }
    return -1;
}

int findSharedTypeSlot(const SharedIdDictionary& dict, const char* name,
        bool isPerVertex) noexcept {
    if (isPerVertex) {
        return kSharedTypeSlotPerVertex;
    }
    if (!name || !name[0]) {
        return -1;
    }
    const uint32_t n = dict.structCount < kSharedTypeCount ? dict.structCount : kSharedTypeCount;
    for (uint32_t i = 0; i < n; ++i) {
        const char* const s = dict.structNames[i];
        if (i != kSharedTypeSlotPerVertex && s && std::strcmp(name, s) == 0) {
            return int(i);
        }
    }
    return -1;
}

int findSharedGlobalSlot(const SharedIdDictionary& dict, const GlobalRecord& gr,
        bool isPerVertex, bool isDepthImg) noexcept {
    const auto sc = spv::StorageClass(gr.storageClass);
    if (isPerVertex && sc == spv::StorageClass::Output) {
        return SGLOB_POSITION;
    }
    if (gr.flags & GF_HAS_BUILTIN) {
        switch (spv::BuiltIn(gr.builtIn())) {
            case spv::BuiltIn::Position:             return SGLOB_POSITION;
            case spv::BuiltIn::VertexId:
            case spv::BuiltIn::VertexIndex:          return SGLOB_VERTEX_INDEX;
            case spv::BuiltIn::InstanceId:
            case spv::BuiltIn::InstanceIndex:        return SGLOB_INSTANCE_INDEX;
            case spv::BuiltIn::FragCoord:            return SGLOB_FRAG_COORD;
            case spv::BuiltIn::FrontFacing:          return SGLOB_FRONT_FACING;
            case spv::BuiltIn::ViewIndex:            return SGLOB_VIEW_INDEX;
            case spv::BuiltIn::ClipDistance:         return SGLOB_CLIP_DISTANCE;
            case spv::BuiltIn::FragDepth:            return SGLOB_FRAG_DEPTH;
            case spv::BuiltIn::PointSize:            return SGLOB_POINT_SIZE;
            case spv::BuiltIn::WorkgroupId:          return SGLOB_WORKGROUP_ID;
            case spv::BuiltIn::NumWorkgroups:        return SGLOB_NUM_WORKGROUPS;
            case spv::BuiltIn::LocalInvocationId:    return SGLOB_LOCAL_INVOC_ID;
            case spv::BuiltIn::GlobalInvocationId:   return SGLOB_GLOBAL_INVOC_ID;
            case spv::BuiltIn::LocalInvocationIndex: return SGLOB_LOCAL_INVOC_INDEX;
            default:                                 return -1;
        }
    }
    const bool hasSetBinding = (gr.flags & GF_HAS_SET_BND) != 0u;
    const uint8_t set = uint8_t(gr.setOrBuiltIn & 0x0Fu);
    for (uint32_t i = 0; i < dict.resourceCount; ++i) {
        const SharedIdDictionary::Resource& r = dict.resources[i];
        if (r.storageClass != gr.storageClass || r.globalSlot < SGLOB_FIRST_RESOURCE ||
                r.globalSlot >= kSharedGlobalCount) {
            continue;
        }
        if ((r.set != SharedIdDictionary::kAny || r.binding != SharedIdDictionary::kAny) &&
                (!hasSetBinding ||
                        (r.set != SharedIdDictionary::kAny && r.set != set) ||
                        (r.binding != SharedIdDictionary::kAny && r.binding != gr.bindingOrLoc))) {
            continue;
        }
        if ((r.depth == SharedIdDictionary::DEPTH_ONLY && !isDepthImg) ||
                (r.depth == SharedIdDictionary::NON_DEPTH_ONLY && isDepthImg)) {
            continue;
        }
        return r.globalSlot;
    }
    return -1;
}
#endif // !defined(FILAIR_RUNTIME_ONLY)

// ============================================================================
// Type Derivation & Inference
// ============================================================================
uint16_t makeBoolLikeType(const UirPackageView& pkg, uint16_t tyId) noexcept {
    if (FILAIR_UNLIKELY(!pkg.isTypePresent(tyId))) {
        return TYPE_BOOL;
    }
    const TypeRecord& tr = pkg.type(tyId);
    if (TypeKind(tr.kind) == TypeKind::Vector && tr.widthOrDim >= 2u && tr.widthOrDim <= 4u) {
        return uint16_t(TYPE_BOOL + tr.widthOrDim - 1u);
    }
    return TYPE_BOOL;
}

uint16_t makeVectorType(uint16_t scalarTyId, uint8_t dim) noexcept {
    if (FILAIR_UNLIKELY(dim == 0u || dim > 4u)) {
        return TYPE_VOID;
    }
    if (dim == 1u) {
        return scalarTyId;
    }
    if (scalarTyId == TYPE_BOOL || scalarTyId == TYPE_INT ||
            scalarTyId == TYPE_UINT || scalarTyId == TYPE_FLOAT) {
        return uint16_t(scalarTyId + (dim - 1u));
    }
    return TYPE_VOID;
}

uint16_t makeTransposedMatType(const TypeRecord& mtr) noexcept {
    if (FILAIR_UNLIKELY(TypeKind(mtr.kind) != TypeKind::Matrix)) {
        return TYPE_VOID;
    }
    const uint8_t newCols = mtr.rowsOrFmt;
    const uint8_t newRows = mtr.widthOrDim;
    if (FILAIR_UNLIKELY(newCols < 2u || newCols > 4u || newRows < 2u || newRows > 4u)) {
        return TYPE_VOID;
    }
    return uint16_t(TYPE_MAT2X2 + (newCols - 2u) * 3u + (newRows - 2u));
}

static bool isScalarOrVecKind(const UirPackageView& pkg, uint16_t tyId, TypeKind want) noexcept {
    if (FILAIR_UNLIKELY(!pkg.isTypePresent(tyId))) {
        return false;
    }
    const TypeRecord& tr = pkg.type(tyId);
    if (TypeKind(tr.kind) == want) {
        return true;
    }
    return TypeKind(tr.kind) == TypeKind::Vector && pkg.isTypePresent(tr.subTypeId) &&
            TypeKind(pkg.type(tr.subTypeId).kind) == want;
}

bool isUnsignedIntOrVec(const UirPackageView& pkg, uint16_t tyId) noexcept {
    return isScalarOrVecKind(pkg, tyId, TypeKind::UInt);
}

bool isSignedIntOrVec(const UirPackageView& pkg, uint16_t tyId) noexcept {
    return isScalarOrVecKind(pkg, tyId, TypeKind::Int);
}

bool isImplicitLodTexOp(uint32_t spvOp) noexcept {
    switch (spv::Op(spvOp)) {
        case spv::Op::OpImageSampleImplicitLod:
        case spv::Op::OpImageSampleDrefImplicitLod:
        case spv::Op::OpImageSampleProjImplicitLod:
        case spv::Op::OpImageSampleProjDrefImplicitLod:
            return true;
        default:
            return false;
    }
}

bool texOpHasDrefOrGather(uint32_t spvOp) noexcept {
    switch (spv::Op(spvOp)) {
        case spv::Op::OpImageSampleDrefImplicitLod:
        case spv::Op::OpImageSampleDrefExplicitLod:
        case spv::Op::OpImageSampleProjDrefImplicitLod:
        case spv::Op::OpImageSampleProjDrefExplicitLod:
        case spv::Op::OpImageGather:
        case spv::Op::OpImageDrefGather:
            return true;
        default:
            return false;
    }
}

uint32_t readLebChecked(const uint8_t*& p, const uint8_t* end, bool& failed,
        bool isSigned) noexcept {
    uint32_t res = 0u;
    unsigned shift = 0u;
    for (uint32_t n = 0u; n < 5u && p < end; ++n) {
        const uint8_t b = *p++;
        res |= uint32_t(b & 0x7Fu) << shift;
        shift += 7u;
        if ((b & 0x80u) == 0u) {
            if (isSigned && shift < 32u && (b & 0x40u) != 0u) {
                res |= (~0u << shift);
            }
            return res;
        }
    }
    failed = true;
    return 0u;
}

void pushU32(std::vector<uint32_t>& v, uint32_t w) {
    v.push_back(w);
}

const TypeRecord* tryGetType(const UirPackageView& pkg, uint16_t id) noexcept {
    return pkg.isTypePresent(id) ? &pkg.type(id) : nullptr;
}

uint32_t readUlebChecked(const uint8_t*& p, const uint8_t* end, bool& failed) noexcept {
    return readLebChecked(p, end, failed, false);
}

bool tryEvalConstBool(const UirPackageView& pkg, const uint32_t* evalWords,
        const uint8_t* isSpecConst, const uint8_t*& opP, const uint8_t* opEnd,
        const uint8_t*& opndP, const uint8_t* opndEnd, bool& failed, bool& outVal) noexcept {
    if (FILAIR_UNLIKELY(failed) || opP >= opEnd || IrOp(*opP) != IrOp::ExprConst) {
        return false;
    }
    const uint8_t* peekOpnd = opndP;
    const uint32_t raw = readUlebChecked(peekOpnd, opndEnd, failed);
    if (FILAIR_UNLIKELY(failed)) {
        return false;
    }
    const uint32_t cIdx = raw >> 1u;
    if (cIdx <= 0xFFFFu && pkg.isConstPresent(uint16_t(cIdx)) && !isSpecConst[cIdx]) {
        const ConstRecord& cr = pkg.constant(uint16_t(cIdx));
        if (ConstKind(cr.kind) != ConstKind::Composite &&
                TypeKind(pkg.type(cr.typeId).kind) == TypeKind::Bool) {
            outVal = (evalWords[cIdx] != 0u);
            ++opP;
            opndP = peekOpnd;
            return true;
        }
    }
    return false;
}

uint16_t stepCompositeLitIndex(const UirPackageView& pkg, uint16_t curTy, uint32_t lit,
        const uint32_t* evalWords, const uint8_t* isSpecConst,
        uint32_t structFieldLimit) noexcept {
    const TypeRecord* ct = tryGetType(pkg, curTy);
    if (FILAIR_UNLIKELY(ct == nullptr)) {
        return TYPE_VOID;
    }
    const TypeKind tk = TypeKind(ct->kind);
    if (tk == TypeKind::Struct) {
        const uint32_t lim = (structFieldLimit != 0xFFFFFFFFu)
                ? structFieldLimit : uint32_t(ct->rowsOrFmt);
        return (lit < lim) ? pkg.field(ct->subTypeId + lit).fieldTypeId : uint16_t(TYPE_VOID);
    }
    if (tk == TypeKind::Vector || tk == TypeKind::Matrix) {
        return (lit < ct->widthOrDim) ? ct->subTypeId : uint16_t(TYPE_VOID);
    }
    if (tk == TypeKind::Array) {
        if (evalWords != nullptr &&
                (isSpecConst == nullptr || isSpecConst[ct->countOrNameId] == 0u) &&
                FILAIR_UNLIKELY(lit >= evalWords[ct->countOrNameId])) {
            return TYPE_VOID;
        }
        return ct->subTypeId;
    }
    return TYPE_VOID;
}

bool validateSwizzle(const UirPackageView& pkg, uint16_t v1Ty, uint16_t v2Ty, bool sameVec,
        const uint32_t* mask, uint32_t maskLen, uint16_t* outElemTy,
        uint32_t* outV1Len) noexcept {
    const TypeRecord* v1 = tryGetType(pkg, v1Ty);
    if (FILAIR_UNLIKELY(v1 == nullptr || TypeKind(v1->kind) != TypeKind::Vector)) {
        return false;
    }
    const uint16_t elemTy = v1->subTypeId;
    uint32_t lim = v1->widthOrDim;
    if (!sameVec) {
        const TypeRecord* v2 = tryGetType(pkg, v2Ty);
        if (FILAIR_UNLIKELY(v2 == nullptr || TypeKind(v2->kind) != TypeKind::Vector ||
                v2->subTypeId != elemTy)) {
            return false;
        }
        lim += v2->widthOrDim;
    }
    for (uint32_t i = 0u; i < maskLen; ++i) {
        const uint32_t m = mask[i];
        if (FILAIR_UNLIKELY(m >= lim && (sameVec || m != 0xFFFFFFFFu))) {
            return false;
        }
    }
    if (outElemTy) {
        *outElemTy = elemTy;
    }
    if (outV1Len) {
        *outV1Len = v1->widthOrDim;
    }
    return true;
}

bool readValidatedStructFieldIdx(const UirPackageView& pkg, const uint32_t* evalWords,
        const uint8_t* isSpecConst, uint32_t rawConstOpnd, uint32_t fieldLimit,
        uint32_t& outFIdx) noexcept {
    const uint32_t cid = rawConstOpnd >> 1u;
    if (FILAIR_UNLIKELY(evalWords == nullptr || cid > 0xFFFFu ||
            !pkg.isConstPresent(uint16_t(cid)) ||
            (isSpecConst != nullptr && isSpecConst[cid] != 0u))) {
        return false;
    }
    const ConstRecord& icr = pkg.constant(uint16_t(cid));
    const TypeKind itk = TypeKind(pkg.type(icr.typeId).kind);
    const uint32_t fIdx = evalWords[cid];
    if (FILAIR_UNLIKELY(ConstKind(icr.kind) == ConstKind::Composite ||
            (itk != TypeKind::Int && itk != TypeKind::UInt) || fIdx >= fieldLimit)) {
        return false;
    }
    outFIdx = fIdx;
    return true;
}

static bool chargeBudget64(uint64_t& cur, uint64_t lim, uint64_t n) noexcept {
    if (FILAIR_UNLIKELY(cur > lim || n > lim - cur)) {
        cur = lim;
        return false;
    }
    cur += n;
    return true;
}

static bool chargeInferWork(const InferBudget* budget, uint64_t n) noexcept {
    if (budget == nullptr || budget->workUsed == nullptr) {
        return true;
    }
    uint64_t cur = *budget->workUsed;
    const bool ok = chargeBudget64(cur, budget->workLimit, n);
    *budget->workUsed = uint32_t(cur);
    return ok;
}

static bool chargeInferBytes(const InferBudget* budget, uint64_t n) noexcept {
    if (budget == nullptr || budget->bytesScanned == nullptr) {
        return true;
    }
    uint64_t cur = *budget->bytesScanned;
    const bool ok = chargeBudget64(cur, budget->bytesLimit, n);
    *budget->bytesScanned = size_t(cur);
    return ok;
}

static uint16_t walkAccessChainType(
        const UirPackageView& pkg,
        uint16_t curTy, uint32_t numIdx,
        const uint32_t* evalWords,
        const uint8_t* opP, const uint8_t* opEnd,
        const uint8_t* tagP, const uint8_t* tagEnd,
        const uint8_t* opndP, const uint8_t* opndEnd,
        const InferBudget* budget,
        bool& failed) noexcept {
    static constexpr uint32_t kMaxChainSteps = 128u;
    if (FILAIR_UNLIKELY(numIdx > kMaxChainSteps || numIdx > size_t(opEnd - opP))) {
        failed = true;
        return TYPE_VOID;
    }
    for (uint32_t i = 0; i < numIdx; ++i) {
        if (FILAIR_UNLIKELY(!pkg.isTypePresent(curTy) || !chargeInferWork(budget, 1u))) {
            failed = true;
            return TYPE_VOID;
        }
        const TypeRecord& ct = pkg.type(curTy);
        const TypeKind tk = TypeKind(ct.kind);
        if (tk == TypeKind::Struct) {
            if (FILAIR_UNLIKELY(opP >= opEnd || IrOp(*opP++) != IrOp::ExprConst)) {
                failed = true;
                return TYPE_VOID;
            }
            const uint32_t raw = readUlebChecked(opndP, opndEnd, failed);
            uint32_t fIdx = 0u;
            if (FILAIR_UNLIKELY(failed || !readValidatedStructFieldIdx(
                    pkg, evalWords, nullptr, raw, ct.rowsOrFmt, fIdx))) {
                failed = true;
                return TYPE_VOID;
            }
            curTy = pkg.field(ct.subTypeId + fIdx).fieldTypeId;
        } else if (tk == TypeKind::Vector || tk == TypeKind::Matrix ||
                tk == TypeKind::Array || tk == TypeKind::RuntimeArray) {
            curTy = ct.subTypeId;
            if (i + 1u < numIdx) {
                if (FILAIR_UNLIKELY(opP >= opEnd)) {
                    failed = true;
                    return TYPE_VOID;
                }
                const uint8_t* const opStart = opP;
                const uint8_t* const tagStart = tagP;
                const uint8_t* const opndStart = opndP;
                skipExprSubtree(opP, opEnd, tagP, tagEnd, opndP, opndEnd);
                const uint64_t opsSkipped = uint64_t(opP - opStart);
                const uint64_t scanned = uint64_t(opndP - opndStart) +
                        uint64_t(tagP - tagStart) + opsSkipped;
                if (FILAIR_UNLIKELY(!chargeInferBytes(budget, scanned) ||
                        !chargeInferWork(budget, opsSkipped))) {
                    failed = true;
                    return TYPE_VOID;
                }
            }
        } else {
            failed = true;
            return TYPE_VOID;
        }
    }
    if (FILAIR_UNLIKELY(!pkg.isTypePresent(curTy))) {
        failed = true;
        return TYPE_VOID;
    }
    return curTy;
}

ExprTypePrec inferExprTypeAndPrec(
        const UirPackageView& pkg,
        const FuncRecord& fn,
        const uint32_t* letTypePrecs,
        size_t letDepth,
        const uint32_t* evalWords,
        const uint8_t* opP, const uint8_t* opEnd,
        const uint8_t* tagP, const uint8_t* tagEnd,
        const uint8_t* opndP, const uint8_t* opndEnd,
        bool* outFailed,
        const InferBudget* budget,
        uint32_t fnLocalVarStart) noexcept {
    static constexpr uint32_t kMaxInferDepth = 256u;
    enum PostKind : uint8_t {
        POST_PASS_PREC = 0,
        POST_VEC_DYN_EXT,
        POST_BOOL_LIKE,
        POST_TRANSPOSE,
        POST_DOT,
        POST_MAT_TIMES_V,
        POST_SWIZZLE,
        POST_EXTRACT,
    };
    struct InferPostOp {
        uint32_t litsOff;
        uint8_t  kind;
        uint8_t  prec;
        uint8_t  aux;
        uint8_t  pad;
    };

    bool localFail = false;

    const uint8_t* const opndBase = opndP;
    InferPostOp post[kMaxInferDepth];
    uint32_t postCount = 0u;
    uint32_t depth = (budget != nullptr) ? budget->startDepth : 0u;

    uint16_t curTy = TYPE_VOID;
    PrecisionClass curPrec = PrecisionClass::High32;
    bool haveLeaf = false;

    while (!haveLeaf) {
        if (FILAIR_UNLIKELY(opP >= opEnd || depth++ >= kMaxInferDepth ||
                !chargeInferWork(budget, 1u))) {
            goto fail;
        }
        const IrOp op = IrOp(*opP++);
        switch (op) {
            case IrOp::ExprLocalLet: {
                const uint32_t dist = readUlebChecked(opndP, opndEnd, localFail);
                if (FILAIR_UNLIKELY(localFail || letTypePrecs == nullptr || dist >= letDepth)) {
                    goto fail;
                }
                const uint32_t packed = letTypePrecs[letDepth - 1u - dist];
                curTy = uint16_t(packed >> 2u);
                curPrec = PrecisionClass(packed & 3u);
                haveLeaf = true;
                break;
            }
            case IrOp::ExprConst: {
                const uint32_t raw = readUlebChecked(opndP, opndEnd, localFail);
                const uint32_t cid = raw >> 1u;
                if (FILAIR_UNLIKELY(localFail || cid >= pkg.constCount() ||
                        !pkg.isConstPresent(uint16_t(cid)))) {
                    goto fail;
                }
                curTy = pkg.constant(uint16_t(cid)).typeId;
                curPrec = (raw & 1u) ? PrecisionClass::RelaxedHalf16 : PrecisionClass::High32;
                haveLeaf = true;
                break;
            }
            case IrOp::ExprLoadLocal:
            case IrOp::ExprLoadGlobal:
            case IrOp::ExprLoadChainLocal:
            case IrOp::ExprLoadChainGlobal: {
                const bool isLoc = (op == IrOp::ExprLoadLocal || op == IrOp::ExprLoadChainLocal);
                const bool isChain =
                        (op == IrOp::ExprLoadChainLocal || op == IrOp::ExprLoadChainGlobal);
                const uint32_t w0 = readUlebChecked(opndP, opndEnd, localFail);
                const uint32_t w1 = isChain ? readUlebChecked(opndP, opndEnd, localFail) : w0;
                const uint32_t idx = isChain ? w0 : (w0 >> 2u);
                if (FILAIR_UNLIKELY(localFail)) {
                    goto fail;
                }
                if (isLoc) {
                    const uint32_t lvStart = (fnLocalVarStart != 0xFFFFFFFFu)
                            ? fnLocalVarStart : uint32_t(fn.localVarStart);
                    if (FILAIR_UNLIKELY(idx >= fn.localVarCount ||
                            uint64_t(lvStart) + idx >= pkg.localVarCount())) {
                        goto fail;
                    }
                    const LocalVarDecl& lvd = pkg.localVar(lvStart + idx);
                    if (FILAIR_UNLIKELY(isChain ? !isChainLoadableLocalFlag(lvd.flags)
                                                : !isReadableLocalFlag(lvd.flags))) {
                        goto fail;
                    }
                    curTy = lvd.valueTypeId;
                } else {
                    if (FILAIR_UNLIKELY(idx >= pkg.globalCount() ||
                            !pkg.isGlobalPresent(uint16_t(idx)))) {
                        goto fail;
                    }
                    curTy = pkg.global(uint16_t(idx)).valueTypeId;
                }
                if (isChain) {
                    curTy = walkAccessChainType(pkg, curTy, w1 >> 2u, evalWords,
                            opP, opEnd, tagP, tagEnd, opndP, opndEnd, budget, localFail);
                    if (FILAIR_UNLIKELY(localFail)) {
                        goto fail;
                    }
                }
                curPrec = PrecisionClass(w1 & 3u);
                haveLeaf = true;
                break;
            }
            case IrOp::ExprWidthCast:
            case IrOp::ExprConstruct:
            case IrOp::ExprInsert:
            case IrOp::ExprSelect:
            case IrOp::ExprTexOp:
            case IrOp::ExprImageQuery:
            case IrOp::ExprAtomicChainGlobal:
            case IrOp::ExprAtomicImage:
            case IrOp::ExprSubgroupOp:
            read_tag: {
                const uint32_t rawTag = readUlebChecked(tagP, tagEnd, localFail);
                const uint32_t ty32 = rawTag >> 2u;
                if (FILAIR_UNLIKELY(localFail || ty32 >= pkg.typeCount() ||
                        !pkg.isTypePresent(uint16_t(ty32)))) {
                    goto fail;
                }
                curTy = uint16_t(ty32);
                curPrec = PrecisionClass(rawTag & 3u);
                haveLeaf = true;
                break;
            }
            case IrOp::ExprExtract:
            case IrOp::ExprSwizzle: {
                const uint32_t w = readUlebChecked(opndP, opndEnd, localFail);
                const bool isExt = (op == IrOp::ExprExtract);
                const uint32_t aux = isExt ? (w >> 2u) : (w & 0x07u);
                const uint32_t nSkip = isExt ? aux : ((w & 0x20u) != 0u ? 1u : aux);
                if (FILAIR_UNLIKELY(localFail ||
                        (isExt ? (aux < 1u || aux > 8u) : (aux < 1u || aux > 4u)) ||
                        postCount >= kMaxInferDepth || !chargeInferWork(budget, nSkip))) {
                    goto fail;
                }
                const uint32_t litsOff = isExt ? uint32_t(opndP - opndBase) : 0u;
                for (uint32_t i = 0; i < nSkip; ++i) {
                    (void)readUlebChecked(opndP, opndEnd, localFail);
                }
                if (FILAIR_UNLIKELY(localFail)) {
                    goto fail;
                }
                const uint8_t pc = uint8_t(isExt ? (w & 3u) : ((w >> 3u) & 3u));
                const uint8_t pk = isExt ? uint8_t(POST_EXTRACT) : uint8_t(POST_SWIZZLE);
                post[postCount++] = { litsOff, pk, pc, uint8_t(aux), 0u };
                break;
            }
            case IrOp::ExprVecDynExtract:
            case IrOp::ExprVecDynInsert: {
                const uint32_t raw = readUlebChecked(opndP, opndEnd, localFail);
                if (FILAIR_UNLIKELY(localFail || postCount >= kMaxInferDepth)) {
                    goto fail;
                }
                const uint8_t pk = (op == IrOp::ExprVecDynExtract)
                        ? uint8_t(POST_VEC_DYN_EXT) : uint8_t(POST_PASS_PREC);
                post[postCount++] = { 0u, pk, uint8_t(raw & 3u), 0u, 0u };
                break;
            }
            case IrOp::ExprSpvUnary:
            case IrOp::ExprSpvBinary:
            case IrOp::ExprExtInst: {
                const uint32_t rawOp = readUlebChecked(opndP, opndEnd, localFail);
                const uint32_t subOp = rawOp >> 2u;
                const uint8_t pc = uint8_t(rawOp & 3u);
                const uint32_t limit = (op == IrOp::ExprSpvUnary) ? uint32_t(UOP_COUNT)
                        : ((op == IrOp::ExprSpvBinary) ? uint32_t(BOP_COUNT) : uint32_t(EOP_COUNT));
                if (FILAIR_UNLIKELY(localFail || subOp >= limit)) {
                    goto fail;
                }
                if (opNeedsExplicitTag(op, subOp)) {
                    goto read_tag;
                }
                uint8_t pk = POST_PASS_PREC;
                if (op == IrOp::ExprSpvUnary) {
                    if (subOp == UOP_ANY || subOp == UOP_ALL) {
                        curTy = TYPE_BOOL;
                        curPrec = PrecisionClass(pc);
                        haveLeaf = true;
                        break;
                    }
                    if (subOp == UOP_IS_NAN || subOp == UOP_IS_INF) {
                        pk = POST_BOOL_LIKE;
                    } else if (subOp == UOP_TRANSPOSE) {
                        pk = POST_TRANSPOSE;
                    }
                } else if (op == IrOp::ExprSpvBinary) {
                    if ((kBinaryOpTable[subOp].flags & BOF_CMP) != 0u) {
                        pk = POST_BOOL_LIKE;
                    } else if (subOp == BOP_DOT) {
                        pk = POST_DOT;
                    } else if (subOp == BOP_MAT_TIMES_V) {
                        pk = POST_MAT_TIMES_V;
                    }
                } else {
                    static constexpr uint16_t kExtRetTypes[4] = {
                        TYPE_FLOAT, TYPE_UINT, TYPE_VEC2, TYPE_VEC4
                    };
                    const uint8_t rr = kExtOpTable[subOp].retRule;
                    if (rr >= uint8_t(ER_FLOAT) && rr <= uint8_t(ER_VEC4)) {
                        curTy = kExtRetTypes[rr - uint8_t(ER_FLOAT)];
                        curPrec = PrecisionClass(pc);
                        haveLeaf = true;
                        break;
                    }
                }
                if (FILAIR_UNLIKELY(postCount >= kMaxInferDepth)) {
                    goto fail;
                }
                post[postCount++] = { 0u, pk, pc, 0u, 0u };
                break;
            }
            case IrOp::ExprClipSpaceFixup:
                curTy = TYPE_VEC4;
                curPrec = PrecisionClass::High32;
                haveLeaf = true;
                break;
            case IrOp::ExprArrayLength:
                curTy = TYPE_UINT;
                curPrec = PrecisionClass::High32;
                haveLeaf = true;
                break;
            case IrOp::ExprCall: {
                const uint8_t* const callOpndStart = opndP;
                const uint32_t funcId = readUlebChecked(opndP, opndEnd, localFail);
                const uint32_t ptrCnt = readUlebChecked(opndP, opndEnd, localFail);
                const uint32_t valCnt = readUlebChecked(opndP, opndEnd, localFail);
                if (FILAIR_UNLIKELY(localFail || !pkg.hasFuncExt() ||
                        funcId >= pkg.uniqueFuncCount() || ptrCnt > 255u || valCnt > 255u)) {
                    goto fail;
                }
                const FuncRecord& callee = pkg.func(uint16_t(funcId));
                if (FILAIR_UNLIKELY(
                        (callee.funcFlags & (FUNC_ENTRY | FUNC_EXTERNAL_IMPORT)) != 0u ||
                        callee.retTypeId == TYPE_VOID ||
                        ptrCnt + valCnt != uint32_t(callee.paramCount) ||
                        !chargeInferWork(budget, ptrCnt))) {
                    goto fail;
                }
                for (uint32_t i = 0u; i < ptrCnt && !localFail; ++i) {
                    (void)readUlebChecked(opndP, opndEnd, localFail);
                }
                if (FILAIR_UNLIKELY(localFail ||
                        !chargeInferBytes(budget, uint64_t(opndP - callOpndStart)))) {
                    goto fail;
                }
                curTy = callee.retTypeId;
                curPrec = callee.retPrec();
                haveLeaf = true;
                break;
            }
            default:
                goto fail;
        }
    }

    if (FILAIR_UNLIKELY(!pkg.isTypePresent(curTy))) {
        goto fail;
    }

    while (postCount > 0u) {
        const InferPostOp& p = post[--postCount];
        const PrecisionClass pc = PrecisionClass(p.prec);
        const PrecisionClass keptPrec =
                (curPrec == PrecisionClass::Explicit16) ? PrecisionClass::Explicit16 : pc;
        switch (PostKind(p.kind)) {
            case POST_PASS_PREC:
                curPrec = keptPrec;
                break;
            case POST_BOOL_LIKE:
                curTy = makeBoolLikeType(pkg, curTy);
                curPrec = pc;
                break;
            case POST_TRANSPOSE: {
                const uint16_t tTy = makeTransposedMatType(pkg.type(curTy));
                if (FILAIR_UNLIKELY(tTy == TYPE_VOID)) {
                    goto fail;
                }
                curTy = tTy;
                curPrec = keptPrec;
                break;
            }
            case POST_VEC_DYN_EXT:
            case POST_DOT:
            case POST_MAT_TIMES_V: {
                const TypeRecord& tr = pkg.type(curTy);
                const TypeKind want = (p.kind == POST_MAT_TIMES_V)
                        ? TypeKind::Matrix : TypeKind::Vector;
                if (FILAIR_UNLIKELY(TypeKind(tr.kind) != want ||
                        !pkg.isTypePresent(tr.subTypeId))) {
                    goto fail;
                }
                curTy = tr.subTypeId;
                curPrec = keptPrec;
                break;
            }
            case POST_SWIZZLE: {
                const TypeRecord& vtr = pkg.type(curTy);
                const bool isVec = (TypeKind(vtr.kind) == TypeKind::Vector);
                const uint16_t elemTy = isVec ? vtr.subTypeId : curTy;
                const TypeRecord* etr = tryGetType(pkg, elemTy);
                if (FILAIR_UNLIKELY(etr == nullptr || etr->kind < 1u || etr->kind > 4u)) {
                    goto fail;
                }
                const bool isExp16 = (etr->kind != uint8_t(TypeKind::Bool)) &&
                        (etr->widthOrDim == 16u || curPrec == PrecisionClass::Explicit16);
                const uint8_t maskLen = p.aux;
                if (maskLen == 1u) {
                    curTy = elemTy;
                } else if (!isVec || vtr.widthOrDim != maskLen) {
                    static constexpr uint16_t kBaseScalar[5] = {
                        TYPE_VOID, TYPE_BOOL, TYPE_INT, TYPE_UINT, TYPE_FLOAT
                    };
                    curTy = makeVectorType(kBaseScalar[etr->kind], maskLen);
                }
                curPrec = isExp16 ? PrecisionClass::Explicit16 : pc;
                break;
            }
            case POST_EXTRACT: {
                const uint8_t* lp = opndBase + p.litsOff;
                for (uint32_t i = 0; i < p.aux; ++i) {
                    const uint32_t lit = readUlebChecked(lp, opndEnd, localFail);
                    if (FILAIR_UNLIKELY(localFail)) {
                        goto fail;
                    }
                    curTy = stepCompositeLitIndex(pkg, curTy, lit, evalWords,
                            budget ? budget->isSpecConst : nullptr);
                    if (FILAIR_UNLIKELY(curTy == TYPE_VOID)) {
                        goto fail;
                    }
                }
                const TypeKind resK = TypeKind(pkg.type(curTy).kind);
                curPrec = (curPrec == PrecisionClass::Explicit16 && resK != TypeKind::Bool)
                        ? PrecisionClass::Explicit16 : pc;
                break;
            }
        }
    }

    if (FILAIR_UNLIKELY(!pkg.isTypePresent(curTy))) {
        goto fail;
    }
    return { curTy, curPrec };

fail:
    if (outFailed != nullptr) {
        *outFailed = true;
    }
    return { TYPE_VOID, PrecisionClass::High32 };
}

// ============================================================================
// Fast Zero-Allocation Text Formatters (Locale-Safe, Zero Ryu)
// ============================================================================
void appendU32(TextBuffer& out, uint32_t v) {
    char buf[16];
    char* end = buf + sizeof(buf);
    char* p = end;
    do {
        *--p = char('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u);
    out.append(p, size_t(end - p));
}

void appendI32(TextBuffer& out, int32_t v, bool safeMin) {
    if (safeMin && v == (-2147483647 - 1)) {
        out.append("(-2147483647 - 1)", 17);
        return;
    }
    uint32_t mag = 0u;
    if (v < 0) {
        out.push_back('-');
        mag = uint32_t(-(v + 1)) + 1u;
    } else {
        mag = uint32_t(v);
    }
    appendU32(out, mag);
}

void appendPrefixedU32(TextBuffer& out, const char* pfx, uint32_t v) {
    out += pfx;
    appendU32(out, v);
}

uint32_t fp16ToFp32Bits(uint16_t h) noexcept {
    const uint32_t sign = uint32_t(h & 0x8000u) << 16u;
    const uint32_t exp = (uint32_t(h) >> 10u) & 0x1Fu;
    uint32_t mant = uint32_t(h) & 0x03FFu;
    if (exp == 0u) {
        if (mant == 0u) {
            return sign;
        }
        uint32_t e = 127u - 14u;
        while ((mant & 0x0400u) == 0u) {
            mant <<= 1u;
            --e;
        }
        return sign | (e << 23u) | ((mant & 0x03FFu) << 13u);
    }
    if (exp == 31u) {
        return sign | 0x7F800000u | (mant != 0u ? (0x00400000u | (mant << 13u)) : 0u);
    }
    return sign | ((exp + (127u - 15u)) << 23u) | (mant << 13u);
}

void appendFloatLit(TextBuffer& out, uint32_t bits, bool isMsl, bool asHalf) {
    // Fast-path common exact shader literals (0 B Ryu/snprintf overhead)
    static constexpr struct { uint32_t bits; const char* lit; } kFastFloats[] = {
        { 0x00000000u, "0.0" }, { 0x80000000u, "-0.0" }, { 0x3F800000u, "1.0" },
        { 0xBF800000u, "-1.0" }, { 0x3F000000u, "0.5" }, { 0xBF000000u, "-0.5" },
        { 0x40000000u, "2.0" },
    };
    const char* fast = nullptr;
    for (const auto& e : kFastFloats) {
        if (e.bits == bits) {
            fast = e.lit;
            break;
        }
    }
    if (fast) {
        out += fast;
        if (isMsl) {
            out.push_back(asHalf ? 'h' : 'f');
        }
        return;
    }
    float f = 0.0f;
    std::memcpy(&f, &bits, 4);
    if (FILAIR_UNLIKELY(std::isnan(f) || std::isinf(f))) {
        const bool isNan = std::isnan(f);
        if (isMsl) {
            if (asHalf) {
                out += "half(";
            }
            out += isNan ? "NAN" : (f < 0.0f ? (asHalf ? "-INFINITY" : "(-INFINITY)") : "INFINITY");
            if (asHalf) {
                out.push_back(')');
            }
        } else {
            out += isNan ? "(0.0 / 0.0)" : (f < 0.0f ? "(-1.0 / 0.0)" : "(1.0 / 0.0)");
        }
        return;
    }
    // Avoid pulling libc++_static.a Ryu float tables (+242 KB on Android c++_static);
    // %.9g (FLT_DECIMAL_DIG) guarantees bit-exact IEEE-754 float32 round-trip, and
    // normalizing ',' -> '.' keeps shader output 100% immune to LC_NUMERIC locales.
    char buf[32];
    int n = std::snprintf(buf, sizeof(buf), "%.9g", double(f));
    if (FILAIR_UNLIKELY(n <= 0)) {
        out += "0.0";
    } else {
        if (n >= int(sizeof(buf))) {
            n = int(sizeof(buf)) - 1;
        }
        char* const end = buf + n;
        bool hasDotOrExp = false;
        for (char* p = buf; p < end; ++p) {
            if (*p == ',') {
                *p = '.';
                hasDotOrExp = true;
            } else if (*p == '.' || *p == 'e' || *p == 'E') {
                hasDotOrExp = true;
            }
        }
        out.append(buf, size_t(end - buf));
        if (!hasDotOrExp) {
            out.append(".0", 2);
        }
    }
    if (isMsl) {
        out.push_back(asHalf ? 'h' : 'f');
    }
}

void appendIndent(TextBuffer& out, uint32_t indent) {
    static constexpr char kSpaces[65] =
            "                                                                ";
    uint32_t total = indent * 4u;
    while (total > 64u) {
        out.append(kSpaces, 64u);
        total -= 64u;
    }
    if (total > 0u) {
        out.append(kSpaces, total);
    }
}

static const char* specScalarCtor(TypeKind k) noexcept {
    static constexpr const char* kCtors[5] = { nullptr, "bool(", "int(", "uint(", "float(" };
    return (uint32_t(k) <= 4u) ? kCtors[uint32_t(k)] : nullptr;
}

static void appendSpecWrap(TextBuffer& out, const char* ctor, const TextBuffer& s) {
    if (ctor != nullptr) {
        out += ctor;
        out += s;
        out.push_back(')');
    } else {
        out += s;
    }
}

void emitSpecConstOpExpr(uint16_t spvOp, const TextBuffer& aS,
        const TextBuffer& bS, const TextBuffer& cS,
        TextBuffer& out, TypeKind resKind) {
    const auto sop = spv::Op(spvOp);
    const char* const resCtor = specScalarCtor(resKind);
    const char* wrapPfx = nullptr;
    if (sop == spv::Op::OpUConvert || sop == spv::Op::OpSConvert ||
            sop == spv::Op::OpFConvert) {
        appendSpecWrap(out, resCtor ? resCtor : "(", aS);
        out += ";\n";
        return;
    }
    if (sop == spv::Op::OpSMod) {
        if (resKind == TypeKind::UInt) {
            out += "uint(";
        }
        for (const char* p = "((((A % B) != 0) && ((A < 0) != (B < 0))) ? ((A % B) + B) : (A % B))";
                *p != '\0'; ++p) {
            if (*p == 'A' || *p == 'B') {
                appendSpecWrap(out, "int(", (*p == 'A') ? aS : bS);
            } else {
                out.push_back(*p);
            }
        }
        out += (resKind == TypeKind::UInt) ? ");\n" : ";\n";
        return;
    }
    if (sop == spv::Op::OpLogicalNot || sop == spv::Op::OpNot || sop == spv::Op::OpSNegate) {
        const bool isSneg = (sop == spv::Op::OpSNegate);
        if (isSneg && resKind == TypeKind::UInt) {
            out += "uint";
        }
        out += (sop == spv::Op::OpLogicalNot) ? "(!" : (isSneg ? "(-" : "(~");
        appendSpecWrap(out, isSneg ? "int(" : ((sop == spv::Op::OpNot) ? resCtor : nullptr), aS);
    } else if (sop == spv::Op::OpSelect) {
        out.push_back('(');
        out += aS;
        out += " ? ";
        appendSpecWrap(out, resCtor, bS);
        out += " : ";
        appendSpecWrap(out, resCtor, cS);
    } else {
        const int bIdx = spvToUirBinaryOp(spvOp);
        if (FILAIR_UNLIKELY(bIdx < 0 || kBinaryOpTable[bIdx].infix == nullptr)) {
            out += "0;\n";
            return;
        }
        const BinaryOpInfo& info = kBinaryOpTable[bIdx];
        const uint8_t fl = info.flags;
        const char* argCtor = nullptr;
        if ((fl & BOF_OP_UNSIGNED) != 0u) {
            argCtor = "uint(";
            if ((fl & BOF_CMP) == 0u && resKind == TypeKind::Int) {
                wrapPfx = "int";
            }
        } else if ((fl & (BOF_OP_SIGNED | BOF_EQ_INT)) != 0u) {
            argCtor = "int(";
            if ((fl & BOF_CMP) == 0u && resKind == TypeKind::UInt) {
                wrapPfx = "uint";
            }
        } else if ((fl & BOF_INT_RES_SIGN) != 0u) {
            argCtor = resCtor;
        }
        if (wrapPfx != nullptr) {
            out += wrapPfx;
        }
        out.push_back('(');
        appendSpecWrap(out, argCtor, aS);
        out += info.infix;
        appendSpecWrap(out, argCtor, bS);
    }
    out += ");\n";
}

// ============================================================================
// Multi-Function Call-Graph Traversal & Call-Site Validation Helpers
// ============================================================================

static void pushU8(std::vector<uint8_t>& v, uint8_t w) {
    v.push_back(w);
}

static void pushU16(std::vector<uint16_t>& v, uint16_t w) {
    v.push_back(w);
}

template <typename T>
static void trimVec(std::vector<T>& v, size_t maxCap) noexcept {
    if (FILAIR_UNLIKELY(v.capacity() > maxCap)) {
        std::vector<T>().swap(v);
    } else {
        v.clear();
    }
}

void CallGraphScratch::reset(uint32_t funcCount) noexcept {
    funcState.assign(funcCount, uint8_t(0u));
    subtreeHeight.assign(funcCount, uint8_t(0u));
    topoOrder.clear();
    calleeEdges.clear();
    dfsFrames.clear();
    blockStack.clear();
    exprStack.clear();
    callPtrArgs.clear();
}

void CallGraphScratch::trim() noexcept {
    trimVec(funcState, 4096u);
    trimVec(subtreeHeight, 4096u);
    trimVec(topoOrder, 4096u);
    trimVec(calleeEdges, 8192u);
    trimVec(dfsFrames, 512u);
    trimVec(blockStack, 4096u);
    trimVec(exprStack, 4096u);
    trimVec(callPtrArgs, 1024u);
}

bool collectReachableFuncs(const UirPackageView& pkg, uint16_t entryRootFuncId,
        const uint32_t* evalWords, const uint8_t* isSpecConst,
        CallGraphScratch& scratch, uint32_t maxBlockVisits) noexcept {
    static constexpr uint32_t kMaxBlockDepth    = 64u;
    static constexpr uint32_t kMaxSwitchCases   = 65536u;
    static constexpr uint32_t kMaxScanOps       = 2u * 1024u * 1024u;
    static constexpr size_t   kMaxBlockStackU32 = 262144u;
    static constexpr uint32_t kBlockResumedBit  = 0x80000000u;
    static_assert(sizeof(RawBlockRecord::opCount) == 2u, "opOff must fit in 16 bits");

    auto fail = [&]() noexcept -> bool {
        scratch.topoOrder.clear();
        scratch.calleeEdges.clear();
        scratch.dfsFrames.clear();
        scratch.blockStack.clear();
        scratch.exprStack.clear();
        if (!scratch.funcState.empty()) {
            std::memset(scratch.funcState.data(), 0, scratch.funcState.size());
        }
        return false;
    };

    const uint32_t funcCount = pkg.uniqueFuncCount();
    if (FILAIR_UNLIKELY(!pkg.hasFuncExt() || funcCount == 0u || funcCount > 0xFFFFu ||
            entryRootFuncId >= funcCount)) {
        return fail();
    }
    if (FILAIR_UNLIKELY((pkg.func(entryRootFuncId).funcFlags & FUNC_EXTERNAL_IMPORT) != 0u)) {
        return fail();
    }

    const uint32_t blockCount = pkg.blockCount();
    const bool canFoldConst = (evalWords != nullptr && isSpecConst != nullptr);
    scratch.reset(funcCount);

    uint32_t scheduledBlocks = 0u;
    uint32_t opVisits = 0u;

    auto chargeOps = [&](uint32_t n) noexcept -> bool {
        if (FILAIR_UNLIKELY(n > kMaxScanOps - opVisits)) {
            return false;
        }
        opVisits += n;
        return true;
    };

    auto readSkipUlebs = [](const uint8_t*& p, const uint8_t* end, uint32_t count,
            bool& lebFail) noexcept -> uint32_t {
        uint32_t last = 0u;
        for (uint32_t i = 0u; i < count && !lebFail; ++i) {
            last = readUlebChecked(p, end, lebFail);
        }
        return last;
    };

    auto foldChildHeight = [&](uint32_t parentId, uint32_t parentDepth,
            uint32_t childId) noexcept -> bool {
        const uint8_t ch = scratch.subtreeHeight[childId];
        // Check before adding 1 so uint8_t never wraps (parentDepth <= kMaxCallDepth always).
        if (FILAIR_UNLIKELY(ch >= kMaxCallDepth - parentDepth)) {
            return false;
        }
        const uint8_t cand = uint8_t(ch + 1u);
        if (cand > scratch.subtreeHeight[parentId]) {
            scratch.subtreeHeight[parentId] = cand;
        }
        return true;
    };

    auto pushFreshBlock = [&](uint32_t bid, uint32_t depth) noexcept -> bool {
        if (FILAIR_UNLIKELY(bid >= blockCount || depth >= kMaxBlockDepth ||
                scheduledBlocks >= maxBlockVisits ||
                scratch.blockStack.size() + 2u > kMaxBlockStackU32)) {
            return false;
        }
        ++scheduledBlocks;
        pushU32(scratch.blockStack, bid);
        pushU32(scratch.blockStack, depth);
        return true;
    };

    auto scanFunction = [&](uint32_t fnId, uint32_t curDepth, size_t edgeBase) noexcept -> bool {
        auto recordCallee = [&](uint32_t rawCalleeId) noexcept -> bool {
            if (FILAIR_UNLIKELY(rawCalleeId >= funcCount)) {
                return false;
            }
            const uint16_t cid = uint16_t(rawCalleeId);
            const FuncRecord& cfn = pkg.func(cid);
            if (FILAIR_UNLIKELY((cfn.funcFlags & (FUNC_ENTRY | FUNC_EXTERNAL_IMPORT)) != 0u)) {
                return false;
            }
            const uint8_t st = scratch.funcState[cid];
            if (st == 1u) {
                return false; // cycle (incl. call back to entryRootFuncId even without FUNC_ENTRY)
            }
            if (st == 2u) {
                return foldChildHeight(fnId, curDepth, cid);
            }
            if (st == 3u) {
                return true; // already queued for this frame
            }
            const size_t minNonEntry = scratch.topoOrder.size() + curDepth +
                    (scratch.calleeEdges.size() - edgeBase);
            if (FILAIR_UNLIKELY(minNonEntry >= kMaxReachableFuncs)) {
                return false;
            }
            scratch.funcState[cid] = 3u;
            pushU16(scratch.calleeEdges, cid);
            return true;
        };

        auto readCallOpnds = [&](const uint8_t*& opndP, const uint8_t* opndEnd,
                bool skip, uint32_t& outValCnt, bool& lebFail) noexcept -> bool {
            const uint32_t cid = readUlebChecked(opndP, opndEnd, lebFail);
            const uint32_t ptrCnt = readUlebChecked(opndP, opndEnd, lebFail);
            const uint32_t valCnt = readUlebChecked(opndP, opndEnd, lebFail);
            if (FILAIR_UNLIKELY(lebFail || ptrCnt > 255u || valCnt > 255u ||
                    !chargeOps(ptrCnt))) {
                return false;
            }
            (void)readSkipUlebs(opndP, opndEnd, ptrCnt, lebFail);
            if (FILAIR_UNLIKELY(lebFail)) {
                return false;
            }
            if (!skip && !recordCallee(cid)) {
                return false;
            }
            outValCnt = valCnt;
            return true;
        };

        auto scanExprCount = [&](const uint8_t*& opP, const uint8_t* opEnd,
                const uint8_t*& tagP, const uint8_t* tagEnd,
                const uint8_t*& opndP, const uint8_t* opndEnd,
                uint64_t rootCount) noexcept -> bool {
            const uint64_t initAvail = uint64_t(opEnd - opP);
            if (FILAIR_UNLIKELY(rootCount > initAvail)) {
                return false;
            }
            for (uint64_t k = 0u; k < rootCount; ++k) {
                pushU8(scratch.exprStack, 0u);
            }
            while (!scratch.exprStack.empty()) {
                const uint8_t mode = scratch.exprStack.back();
                scratch.exprStack.pop_back();
                const bool skip = (mode != 0u);
                if (FILAIR_UNLIKELY(opP >= opEnd || !chargeOps(1u))) {
                    return false;
                }
                const IrOp op = IrOp(*opP++);
                bool lebFail = false;
                uint64_t add = 0u;
                switch (op) {
                    case IrOp::ExprLocalLet:
                    case IrOp::ExprConst:
                    case IrOp::ExprLoadLocal:
                    case IrOp::ExprLoadGlobal:
                        (void)readUlebChecked(opndP, opndEnd, lebFail);
                        break;
                    case IrOp::ExprLoadChainLocal:
                    case IrOp::ExprLoadChainGlobal:
                        add = readSkipUlebs(opndP, opndEnd, 2u, lebFail) >> 2u;
                        break;
                    case IrOp::ExprWidthCast:
                        (void)readUlebChecked(tagP, tagEnd, lebFail);
                        add = 1u;
                        break;
                    case IrOp::ExprConstruct:
                        (void)readUlebChecked(tagP, tagEnd, lebFail);
                        add = readUlebChecked(opndP, opndEnd, lebFail);
                        break;
                    case IrOp::ExprExtract:
                    case IrOp::ExprInsert: {
                        const bool isIns = (op == IrOp::ExprInsert);
                        if (isIns) {
                            (void)readUlebChecked(tagP, tagEnd, lebFail);
                        }
                        const uint32_t w = readUlebChecked(opndP, opndEnd, lebFail);
                        const uint32_t n = isIns ? w : (w >> 2u);
                        if (FILAIR_UNLIKELY(lebFail || n > 8u || (!skip && n == 0u))) {
                            return false;
                        }
                        (void)readSkipUlebs(opndP, opndEnd, n, lebFail);
                        add = isIns ? 2u : 1u;
                        break;
                    }
                    case IrOp::ExprSwizzle: {
                        const uint32_t lf = readUlebChecked(opndP, opndEnd, lebFail);
                        const uint32_t maskLen = lf & 0x07u;
                        const bool sameVec = (lf & 0x20u) != 0u;
                        if (FILAIR_UNLIKELY(lebFail ||
                                (!skip && (maskLen < 1u || maskLen > 4u)))) {
                            return false;
                        }
                        (void)readSkipUlebs(opndP, opndEnd, sameVec ? 1u : maskLen, lebFail);
                        add = sameVec ? 1u : 2u;
                        break;
                    }
                    case IrOp::ExprVecDynExtract:
                    case IrOp::ExprVecDynInsert:
                        (void)readUlebChecked(opndP, opndEnd, lebFail);
                        add = (op == IrOp::ExprVecDynExtract) ? 2u : 3u;
                        break;
                    case IrOp::ExprSelect: {
                        (void)readUlebChecked(tagP, tagEnd, lebFail);
                        if (FILAIR_UNLIKELY(lebFail)) {
                            return false;
                        }
                        bool constCond = false;
                        if (!skip && canFoldConst && tryEvalConstBool(pkg, evalWords, isSpecConst,
                                opP, opEnd, opndP, opndEnd, lebFail, constCond)) {
                            const uint64_t avail = uint64_t(opEnd - opP);
                            if (FILAIR_UNLIKELY(avail < 2u ||
                                    scratch.exprStack.size() > avail - 2u)) {
                                return false;
                            }
                            // LIFO: push falseExpr first, trueExpr second so trueExpr pops first.
                            pushU8(scratch.exprStack, constCond ? uint8_t(1u) : uint8_t(0u));
                            pushU8(scratch.exprStack, constCond ? uint8_t(0u) : uint8_t(1u));
                            continue;
                        }
                        if (FILAIR_UNLIKELY(lebFail)) {
                            return false;
                        }
                        add = 3u;
                        break;
                    }
                    case IrOp::ExprSpvUnary:
                    case IrOp::ExprSpvBinary:
                    case IrOp::ExprExtInst: {
                        const uint32_t subOp = readUlebChecked(opndP, opndEnd, lebFail) >> 2u;
                        if (op == IrOp::ExprExtInst) {
                            if (FILAIR_UNLIKELY(lebFail || subOp >= EOP_COUNT)) {
                                return false;
                            }
                            add = kExtOpTable[subOp].arity;
                        } else {
                            const uint32_t lim = (op == IrOp::ExprSpvUnary)
                                    ? uint32_t(UOP_COUNT) : uint32_t(BOP_COUNT);
                            if (FILAIR_UNLIKELY(lebFail || (!skip && subOp >= lim))) {
                                return false;
                            }
                            add = (op == IrOp::ExprSpvUnary) ? 1u : 2u;
                        }
                        if (opNeedsExplicitTag(op, subOp)) {
                            (void)readUlebChecked(tagP, tagEnd, lebFail);
                        }
                        break;
                    }
                    case IrOp::ExprTexOp: {
                        (void)readUlebChecked(tagP, tagEnd, lebFail);
                        const uint32_t spvImgOp = readUlebChecked(opndP, opndEnd, lebFail);
                        (void)readSkipUlebs(opndP, opndEnd, 2u, lebFail); // mask, samplerRef
                        const uint32_t imgTyRaw = readUlebChecked(opndP, opndEnd, lebFail);
                        const uint32_t extraCnt = readUlebChecked(opndP, opndEnd, lebFail);
                        const bool hasDref = texOpHasDrefOrGather(spvImgOp);
                        // Prevent stream desync with UirToGlsl subpass fast-path on dref/gather.
                        if (FILAIR_UNLIKELY(lebFail || (!skip && hasDref &&
                                imgTyRaw < pkg.typeCount() &&
                                pkg.isTypePresent(uint16_t(imgTyRaw)) &&
                                (pkg.type(uint16_t(imgTyRaw)).flags & TF_IMAGE_SUBPASS) != 0u))) {
                            return false;
                        }
                        add = 1ull + (hasDref ? 1ull : 0ull) + uint64_t(extraCnt);
                        break;
                    }
                    case IrOp::ExprImageQuery: {
                        (void)readUlebChecked(tagP, tagEnd, lebFail);
                        const uint32_t hasLod = readSkipUlebs(opndP, opndEnd, 4u, lebFail);
                        // SPEC mandates hasLod in {0, 1}; prevent bool vs uint32_t desync.
                        if (FILAIR_UNLIKELY(lebFail || hasLod > 1u)) {
                            return false;
                        }
                        add = hasLod;
                        break;
                    }
                    case IrOp::ExprClipSpaceFixup:
                    case IrOp::ExprArrayLength:
                        (void)readSkipUlebs(opndP, opndEnd, 2u, lebFail);
                        add = (op == IrOp::ExprClipSpaceFixup) ? 1u : 0u;
                        break;
                    case IrOp::ExprAtomicChainGlobal: {
                        (void)readUlebChecked(tagP, tagEnd, lebFail);
                        const uint32_t nChain = readSkipUlebs(opndP, opndEnd, 5u, lebFail);
                        const uint32_t nVals = readUlebChecked(opndP, opndEnd, lebFail);
                        add = uint64_t(nChain) + uint64_t(nVals);
                        break;
                    }
                    case IrOp::ExprAtomicImage:
                        (void)readUlebChecked(tagP, tagEnd, lebFail);
                        add = 2ull + uint64_t(readSkipUlebs(opndP, opndEnd, 5u, lebFail));
                        break;
                    case IrOp::ExprSubgroupOp:
                        (void)readUlebChecked(tagP, tagEnd, lebFail);
                        add = readSkipUlebs(opndP, opndEnd, 4u, lebFail);
                        break;
                    case IrOp::ExprCall: {
                        uint32_t valCnt = 0u;
                        if (!readCallOpnds(opndP, opndEnd, skip, valCnt, lebFail)) {
                            return false;
                        }
                        add = valCnt;
                        break;
                    }
                    default:
                        return false; // 0, statements 1..13/34..36/41, and >= 43
                }
                if (FILAIR_UNLIKELY(lebFail)) {
                    return false;
                }
                if (add > 0u) {
                    const uint64_t avail = uint64_t(opEnd - opP);
                    if (FILAIR_UNLIKELY(add > avail || scratch.exprStack.size() > avail - add)) {
                        return false;
                    }
                    for (uint64_t k = 0u; k < add; ++k) {
                        pushU8(scratch.exprStack, mode);
                    }
                }
            }
            return true;
        };

        scratch.blockStack.clear();
        scratch.exprStack.clear();
        if (!pushFreshBlock(pkg.func(uint16_t(fnId)).rootBlockId, 0u)) {
            return false;
        }

        while (!scratch.blockStack.empty()) {
            const uint32_t tagWord = scratch.blockStack.back();
            scratch.blockStack.pop_back();
            const uint32_t depth = tagWord & 0xFFu;
            uint32_t blockId = 0u;
            uint32_t opOff = 0u;
            uint32_t tagOff = 0u;
            uint32_t opndOff = 0u;
            if ((tagWord & kBlockResumedBit) != 0u) {
                opOff = (tagWord >> 8u) & 0xFFFFu;
                opndOff = scratch.blockStack.back();
                scratch.blockStack.pop_back();
                tagOff = scratch.blockStack.back();
                scratch.blockStack.pop_back();
                blockId = scratch.blockStack.back();
                scratch.blockStack.pop_back();
            } else {
                blockId = scratch.blockStack.back();
                scratch.blockStack.pop_back();
            }

            const UirPackageView::BlockView bv = pkg.block(blockId);
            const uint8_t* opP = bv.opPtr + opOff;
            const uint8_t* const opEnd = bv.opPtr + bv.opCount;
            const uint8_t* tagP = bv.tagPtr + tagOff;
            const uint8_t* const tagEnd = bv.tagEnd;
            const uint8_t* opndP = bv.opndPtr + opndOff;
            const uint8_t* const opndEnd = bv.opndEnd;

            auto suspendAndPush = [&](bool has1, uint32_t id1, bool has2,
                    uint32_t id2) noexcept -> bool {
                if (!has1 && !has2) {
                    return true;
                }
                if (opP < opEnd) {
                    if (FILAIR_UNLIKELY(scratch.blockStack.size() + 4u > kMaxBlockStackU32)) {
                        return false;
                    }
                    pushU32(scratch.blockStack, blockId);
                    pushU32(scratch.blockStack, uint32_t(tagP - bv.tagPtr));
                    pushU32(scratch.blockStack, uint32_t(opndP - bv.opndPtr));
                    pushU32(scratch.blockStack,
                            kBlockResumedBit | (uint32_t(opP - bv.opPtr) << 8u) | depth);
                }
                // LIFO: push second first so first is visited first.
                if (has2 && !pushFreshBlock(id2, depth + 1u)) {
                    return false;
                }
                if (has1 && !pushFreshBlock(id1, depth + 1u)) {
                    return false;
                }
                return true;
            };

            bool suspended = false;
            // Scan past terminators to opEnd (matching UirToGlsl & UirToMsl emitBlock()).
            while (opP < opEnd && !suspended) {
                if (FILAIR_UNLIKELY(!chargeOps(1u))) {
                    return false;
                }
                const IrOp op = IrOp(*opP++);
                bool lebFail = false;
                switch (op) {
                    case IrOp::StmtStoreLocal:
                    case IrOp::StmtStoreGlobal:
                        (void)readUlebChecked(opndP, opndEnd, lebFail);
                        if (FILAIR_UNLIKELY(lebFail) ||
                                !scanExprCount(opP, opEnd, tagP, tagEnd, opndP, opndEnd, 1u)) {
                            return false;
                        }
                        break;
                    case IrOp::StmtStoreChainLocal:
                    case IrOp::StmtStoreChainGlobal: {
                        const uint32_t numIdx = readSkipUlebs(opndP, opndEnd, 2u, lebFail);
                        if (FILAIR_UNLIKELY(lebFail) || !scanExprCount(opP, opEnd, tagP, tagEnd,
                                opndP, opndEnd, uint64_t(numIdx) + 1ull)) {
                            return false;
                        }
                        break;
                    }
                    case IrOp::StmtIfElse: {
                        const uint32_t thenBPlus1 = readUlebChecked(opndP, opndEnd, lebFail);
                        const uint32_t elseBPlus1 = readUlebChecked(opndP, opndEnd, lebFail);
                        if (FILAIR_UNLIKELY(lebFail)) {
                            return false;
                        }
                        bool constCond = false;
                        if (canFoldConst && tryEvalConstBool(pkg, evalWords, isSpecConst,
                                opP, opEnd, opndP, opndEnd, lebFail, constCond)) {
                            const uint32_t chosen = constCond ? thenBPlus1 : elseBPlus1;
                            if (chosen != 0u) {
                                if (!suspendAndPush(true, chosen - 1u, false, 0u)) {
                                    return false;
                                }
                                suspended = true;
                            }
                            break;
                        }
                        if (FILAIR_UNLIKELY(lebFail) ||
                                !scanExprCount(opP, opEnd, tagP, tagEnd, opndP, opndEnd, 1u)) {
                            return false;
                        }
                        if (thenBPlus1 != 0u || elseBPlus1 != 0u) {
                            if (!suspendAndPush(
                                    thenBPlus1 != 0u, thenBPlus1 ? thenBPlus1 - 1u : 0u,
                                    elseBPlus1 != 0u, elseBPlus1 ? elseBPlus1 - 1u : 0u)) {
                                return false;
                            }
                            suspended = true;
                        }
                        break;
                    }
                    case IrOp::StmtLoop: {
                        const uint32_t bodyB = readUlebChecked(opndP, opndEnd, lebFail);
                        const uint32_t contBPlus1 = readUlebChecked(opndP, opndEnd, lebFail);
                        (void)readUlebChecked(opndP, opndEnd, lebFail); // loopFlags
                        if (FILAIR_UNLIKELY(lebFail) || !suspendAndPush(
                                true, bodyB,
                                contBPlus1 != 0u, contBPlus1 ? contBPlus1 - 1u : 0u)) {
                            return false;
                        }
                        suspended = true;
                        break;
                    }
                    case IrOp::StmtSwitch: {
                        const uint32_t defBPlus1 = readUlebChecked(opndP, opndEnd, lebFail);
                        const uint32_t caseCount = readUlebChecked(opndP, opndEnd, lebFail);
                        if (FILAIR_UNLIKELY(lebFail || caseCount > kMaxSwitchCases ||
                                caseCount > size_t(opndEnd - opndP) / 2u ||
                                !chargeOps(caseCount) ||
                                scratch.blockStack.size() + 4u > kMaxBlockStackU32)) {
                            return false;
                        }
                        const size_t parentSlot = scratch.blockStack.size();
                        for (uint32_t k = 0u; k < 4u; ++k) {
                            pushU32(scratch.blockStack, 0u);
                        }
                        const uint32_t childDepth = depth + 1u;
                        if (defBPlus1 != 0u && !pushFreshBlock(defBPlus1 - 1u, childDepth)) {
                            return false;
                        }
                        const size_t casesStart = scratch.blockStack.size();
                        for (uint32_t i = 0u; i < caseCount; ++i) {
                            (void)readLebChecked(opndP, opndEnd, lebFail, /*isSigned=*/true);
                            const uint32_t cbPlus1 = readUlebChecked(opndP, opndEnd, lebFail);
                            if (FILAIR_UNLIKELY(lebFail)) {
                                return false;
                            }
                            if (cbPlus1 != 0u && !pushFreshBlock(cbPlus1 - 1u, childDepth)) {
                                return false;
                            }
                        }
                        for (size_t lo = casesStart, hi = scratch.blockStack.size();
                                lo + 2u < hi; lo += 2u, hi -= 2u) {
                            const uint32_t tmp = scratch.blockStack[lo];
                            scratch.blockStack[lo] = scratch.blockStack[hi - 2u];
                            scratch.blockStack[hi - 2u] = tmp;
                        }
                        if (!scanExprCount(opP, opEnd, tagP, tagEnd, opndP, opndEnd, 1u)) {
                            return false;
                        }
                        if (scratch.blockStack.size() == parentSlot + 4u) {
                            for (uint32_t k = 0u; k < 4u; ++k) {
                                scratch.blockStack.pop_back();
                            }
                            break;
                        }
                        scratch.blockStack[parentSlot + 0u] = blockId;
                        scratch.blockStack[parentSlot + 1u] = uint32_t(tagP - bv.tagPtr);
                        scratch.blockStack[parentSlot + 2u] = uint32_t(opndP - bv.opndPtr);
                        scratch.blockStack[parentSlot + 3u] =
                                kBlockResumedBit | (uint32_t(opP - bv.opPtr) << 8u) | depth;
                        suspended = true;
                        break;
                    }
                    case IrOp::StmtBreak:
                    case IrOp::StmtContinue:
                    case IrOp::StmtReturn:
                    case IrOp::StmtDiscard:
                        break;
                    case IrOp::StmtReturnVal:
                    case IrOp::StmtLet:
                        if (!scanExprCount(opP, opEnd, tagP, tagEnd, opndP, opndEnd, 1u)) {
                            return false;
                        }
                        break;
                    case IrOp::StmtImageStore: {
                        const uint32_t extraCnt = readSkipUlebs(opndP, opndEnd, 3u, lebFail);
                        if (FILAIR_UNLIKELY(lebFail) || !scanExprCount(opP, opEnd, tagP, tagEnd,
                                opndP, opndEnd, 2ull + uint64_t(extraCnt))) {
                            return false;
                        }
                        break;
                    }
                    case IrOp::StmtControlBarrier:
                        (void)readSkipUlebs(opndP, opndEnd, 3u, lebFail);
                        if (FILAIR_UNLIKELY(lebFail)) {
                            return false;
                        }
                        break;
                    case IrOp::StmtMemoryBarrier:
                        (void)readSkipUlebs(opndP, opndEnd, 2u, lebFail);
                        if (FILAIR_UNLIKELY(lebFail)) {
                            return false;
                        }
                        break;
                    case IrOp::StmtCall: {
                        uint32_t valCnt = 0u;
                        if (!readCallOpnds(opndP, opndEnd, /*skip=*/false, valCnt, lebFail)) {
                            return false;
                        }
                        if (valCnt > 0u && !scanExprCount(opP, opEnd, tagP, tagEnd, opndP, opndEnd,
                                valCnt)) {
                            return false;
                        }
                        break;
                    }
                    default:
                        return false; // 0, expr ops 14..33/37..40/42, and >= 43
                }
            }
        }

        // Reset transient per-frame dedup marks (3u -> 0u) before descending into any child.
        for (size_t i = edgeBase; i < scratch.calleeEdges.size(); ++i) {
            scratch.funcState[scratch.calleeEdges[i]] = 0u;
        }
        return true;
    };

    // Seed entryRootFuncId as visiting (1u) upfront so calls back to entry fail even without
    // FUNC_ENTRY.
    scratch.funcState[entryRootFuncId] = 1u;
    pushU32(scratch.dfsFrames, entryRootFuncId);
    pushU32(scratch.dfsFrames, 0u); // edgeBase
    pushU32(scratch.dfsFrames, 0u); // edgeCursor
    if (!scanFunction(entryRootFuncId, 0u, 0u)) {
        return fail();
    }

    while (!scratch.dfsFrames.empty()) {
        const size_t fBase = scratch.dfsFrames.size() - 3u;
        const uint32_t curFn = scratch.dfsFrames[fBase + 0u];
        const uint32_t edgeBase = scratch.dfsFrames[fBase + 1u];
        const uint32_t edgeCursor = scratch.dfsFrames[fBase + 2u];
        const uint32_t curDepth = uint32_t(fBase / 3u);

        if (edgeCursor < scratch.calleeEdges.size()) {
            const uint16_t childId = scratch.calleeEdges[edgeCursor];
            scratch.dfsFrames[fBase + 2u] = edgeCursor + 1u;
            const uint8_t st = scratch.funcState[childId];
            if (st == 1u) {
                return fail();
            }
            if (st == 2u) {
                if (!foldChildHeight(curFn, curDepth, childId)) {
                    return fail();
                }
                continue;
            }
            // st == 0u: descend into unvisited callee.
            if (FILAIR_UNLIKELY(curDepth >= kMaxCallDepth)) {
                return fail();
            }
            scratch.funcState[childId] = 1u;
            const uint32_t childEdgeBase = uint32_t(scratch.calleeEdges.size());
            pushU32(scratch.dfsFrames, childId);
            pushU32(scratch.dfsFrames, childEdgeBase);
            pushU32(scratch.dfsFrames, childEdgeBase);
            if (!scanFunction(childId, curDepth + 1u, childEdgeBase)) {
                return fail();
            }
            continue;
        }

        // All direct callees finished: pop frame and truncate calleeEdges back to edgeBase.
        while (scratch.calleeEdges.size() > edgeBase) {
            scratch.calleeEdges.pop_back();
        }
        scratch.dfsFrames.pop_back();
        scratch.dfsFrames.pop_back();
        scratch.dfsFrames.pop_back();

        scratch.funcState[curFn] = 2u;
        if (curFn != entryRootFuncId) {
            if (FILAIR_UNLIKELY(scratch.topoOrder.size() >= kMaxReachableFuncs)) {
                return fail();
            }
            pushU16(scratch.topoOrder, uint16_t(curFn));
        }
        if (!scratch.dfsFrames.empty()) {
            const size_t pBase = scratch.dfsFrames.size() - 3u;
            const uint32_t parentId = scratch.dfsFrames[pBase + 0u];
            const uint32_t parentDepth = uint32_t(pBase / 3u);
            if (!foldChildHeight(parentId, parentDepth, curFn)) {
                return fail();
            }
        }
    }

    return true;
}

bool readAndValidateCallHeader(const UirPackageView& pkg, const FuncRecord& callerFn,
        uint32_t callerLvStart, bool isExpr, const CallGraphScratch& scratch,
        const uint8_t*& opndP, const uint8_t* opndEnd,
        std::vector<uint32_t>& ptrArgsBuf, CallHeader& out) noexcept {
    static constexpr size_t kMaxCallPtrArgs = 65536u;
    const size_t base = ptrArgsBuf.size();
    out = {};

    bool lebFail = false;
    const uint32_t funcId = readUlebChecked(opndP, opndEnd, lebFail);
    const uint32_t ptrCnt = readUlebChecked(opndP, opndEnd, lebFail);
    const uint32_t valCnt = readUlebChecked(opndP, opndEnd, lebFail);
    if (FILAIR_UNLIKELY(lebFail || !pkg.hasFuncExt() ||
            funcId >= pkg.uniqueFuncCount() ||
            funcId >= scratch.funcState.size() ||
            scratch.funcState[funcId] != 2u ||
            ptrCnt > 255u || valCnt > 255u ||
            base > kMaxCallPtrArgs || ptrCnt > kMaxCallPtrArgs - base)) {
        return false;
    }

    const FuncRecord& callee = pkg.func(uint16_t(funcId));
    const uint32_t calleeLvStart = pkg.funcLocalVarStart(uint16_t(funcId));
    if (FILAIR_UNLIKELY((callee.funcFlags & (FUNC_ENTRY | FUNC_EXTERNAL_IMPORT)) != 0u ||
            (isExpr && callee.retTypeId == TYPE_VOID) ||
            ptrCnt + valCnt != uint32_t(callee.paramCount) ||
            callerFn.paramCount > callerFn.localVarCount ||
            uint64_t(callerLvStart) + callerFn.localVarCount > pkg.localVarCount() ||
            callee.paramCount > callee.localVarCount ||
            uint64_t(calleeLvStart) + callee.localVarCount > pkg.localVarCount())) {
        return false;
    }

    for (uint32_t i = 0u; i < ptrCnt; ++i) {
        const uint32_t raw = readUlebChecked(opndP, opndEnd, lebFail);
        if (FILAIR_UNLIKELY(lebFail)) {
            goto fail;
        }
        pushU32(ptrArgsBuf, raw);
    }

    {
        uint32_t ptrSeen = 0u;
        for (uint32_t p = 0u; p < callee.paramCount; ++p) {
            const LocalVarDecl& calleeParam = pkg.localVar(calleeLvStart + p);
            const uint8_t pf = calleeParam.flags;
            if (pf == uint8_t(LVF_PARAM_VAL)) {
                continue;
            }
            if (FILAIR_UNLIKELY(ptrSeen >= ptrCnt)) {
                goto fail;
            }
            const uint32_t raw = ptrArgsBuf[base + ptrSeen++];
            if (pf >= uint8_t(LVF_PARAM_IN) && pf <= uint8_t(LVF_PARAM_INOUT)) {
                if (FILAIR_UNLIKELY(raw >= callerFn.localVarCount)) {
                    goto fail;
                }
                const LocalVarDecl& callerLv = pkg.localVar(callerLvStart + raw);
                const bool needWrite = (pf != uint8_t(LVF_PARAM_IN));
                if (FILAIR_UNLIKELY(!isChainLoadableLocalFlag(callerLv.flags) ||
                        (needWrite && !isWritableLocalFlag(callerLv.flags)) ||
                        callerLv.valueTypeId != calleeParam.valueTypeId ||
                        (callerLv.precClass | calleeParam.precClass) >
                                uint8_t(PrecisionClass::Explicit16) ||
                        isHalfPrec(PrecisionClass(callerLv.precClass)) !=
                                isHalfPrec(PrecisionClass(calleeParam.precClass)))) {
                    goto fail;
                }
            } else if (pf == uint8_t(LVF_PARAM_UC) || pf == uint8_t(LVF_PARAM_UC_EXT)) {
                const bool isExt = (pf == uint8_t(LVF_PARAM_UC_EXT));
                const bool isParam = (raw & 1u) != 0u;
                const uint32_t id = raw >> 1u;
                if (!isParam) {
                    if (FILAIR_UNLIKELY(id >= pkg.globalCount() ||
                            !pkg.isGlobalPresent(uint16_t(id)))) {
                        goto fail;
                    }
                    const GlobalRecord& gr = pkg.global(uint16_t(id));
                    if (FILAIR_UNLIKELY(
                            spv::StorageClass(gr.storageClass) !=
                                    spv::StorageClass::UniformConstant ||
                            gr.valueTypeId != calleeParam.valueTypeId ||
                            ((gr.flags & GF_EXTERNAL_2D) != 0u) != isExt)) {
                        goto fail;
                    }
                    const TypeRecord* const vtr = tryGetType(pkg, gr.valueTypeId);
                    if (FILAIR_UNLIKELY(vtr == nullptr)) {
                        goto fail;
                    }
                    const TypeKind vk = TypeKind(vtr->kind);
                    if (vk == TypeKind::SampledImage || vk == TypeKind::Image) {
                        const TypeRecord* const imgTr = (vk == TypeKind::SampledImage)
                                ? tryGetType(pkg, vtr->subTypeId) : vtr;
                        if (FILAIR_UNLIKELY(imgTr == nullptr ||
                                TypeKind(imgTr->kind) != TypeKind::Image ||
                                (imgTr->flags & (TF_IMAGE_SUBPASS | TF_IMAGE_STORAGE)) != 0u ||
                                spv::Dim(imgTr->widthOrDim) == spv::Dim::SubpassData)) {
                            goto fail;
                        }
                    } else if (FILAIR_UNLIKELY(vk != TypeKind::Sampler || isExt)) {
                        goto fail;
                    }
                } else {
                    if (FILAIR_UNLIKELY(id >= callerFn.paramCount)) {
                        goto fail;
                    }
                    const LocalVarDecl& callerLv = pkg.localVar(callerLvStart + id);
                    if (FILAIR_UNLIKELY(callerLv.flags != pf ||
                            callerLv.valueTypeId != calleeParam.valueTypeId)) {
                        goto fail;
                    }
                }
            } else {
                goto fail;
            }
        }
        if (FILAIR_UNLIKELY(ptrSeen != ptrCnt)) {
            goto fail;
        }
    }

    out = { uint16_t(funcId), uint8_t(ptrCnt), uint8_t(valCnt), uint32_t(base) };
    return true;

fail:
    // Avoid std::vector::resize() so -Oz does not pull in __append; capacity is preserved.
    while (ptrArgsBuf.size() > base) {
        ptrArgsBuf.pop_back();
    }
    return false;
}

bool resolveSamplerRef(const UirPackageView& pkg, const FuncRecord& fn,
        uint32_t fnLvStart, uint32_t rawRef, ResolvedSamplerRef& out) noexcept {
    out = {};
    if (rawRef < kSamplerParamFlag) {
        if (FILAIR_UNLIKELY(rawRef >= pkg.globalCount() ||
                !pkg.isGlobalPresent(uint16_t(rawRef)))) {
            return false;
        }
        const GlobalRecord& gr = pkg.global(uint16_t(rawRef));
        if (FILAIR_UNLIKELY(
                spv::StorageClass(gr.storageClass) != spv::StorageClass::UniformConstant)) {
            return false;
        }
        out.valueTypeId = gr.valueTypeId;
        out.idx = uint16_t(rawRef);
        out.isParam = false;
        out.isExternal = (gr.flags & GF_EXTERNAL_2D) != 0u;
        out.isRelaxed = (gr.flags & GF_RELAXED) != 0u;
    } else {
        const uint32_t pIdx = rawRef & 0xFFu;
        if (FILAIR_UNLIKELY(!pkg.hasFuncExt() ||
                (rawRef & 0xFFFFFF00u) != kSamplerParamFlag ||
                pIdx >= fn.paramCount ||
                uint64_t(fnLvStart) + pIdx >= pkg.localVarCount())) {
            return false;
        }
        const LocalVarDecl& lvd = pkg.localVar(fnLvStart + pIdx);
        if (FILAIR_UNLIKELY(lvd.flags != uint8_t(LVF_PARAM_UC) &&
                lvd.flags != uint8_t(LVF_PARAM_UC_EXT))) {
            return false;
        }
        out.valueTypeId = lvd.valueTypeId;
        out.idx = uint16_t(pIdx);
        out.isParam = true;
        out.isExternal = (lvd.flags == uint8_t(LVF_PARAM_UC_EXT));
        out.isRelaxed = (PrecisionClass(lvd.precClass) != PrecisionClass::High32);
    }
    const TypeRecord* const tr = tryGetType(pkg, out.valueTypeId);
    if (FILAIR_UNLIKELY(tr == nullptr ||
            (TypeKind(tr->kind) != TypeKind::SampledImage &&
             TypeKind(tr->kind) != TypeKind::Image))) {
        out = {};
        return false;
    }
    return true;
}

bool isValidParamImageType(const UirPackageView& pkg, const ResolvedSamplerRef& sref,
        uint32_t rawImgTy) noexcept {
    if (FILAIR_UNLIKELY(rawImgTy >= pkg.typeCount())) {
        return false;
    }
    const TypeRecord* const imgTr = tryGetType(pkg, uint16_t(rawImgTy));
    if (FILAIR_UNLIKELY(imgTr == nullptr ||
            TypeKind(imgTr->kind) != TypeKind::Image ||
            (imgTr->flags & (TF_IMAGE_SUBPASS | TF_IMAGE_STORAGE)) != 0u ||
            spv::Dim(imgTr->widthOrDim) == spv::Dim::SubpassData)) {
        return false;
    }
    const TypeRecord& vtr = pkg.type(sref.valueTypeId);
    const uint16_t expectedImgTy =
            (TypeKind(vtr.kind) == TypeKind::SampledImage) ? vtr.subTypeId : sref.valueTypeId;
    return uint16_t(rawImgTy) == expectedImgTy;
}

} // namespace filair
