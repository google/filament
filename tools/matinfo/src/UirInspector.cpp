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

#include "UirInspector.h"

#include <private/filament/EngineEnums.h>
#include <private/filament/Variant.h>

#include <filament/MaterialChunkType.h>
#include <filament/MaterialEnums.h>

#include <filaflat/ChunkContainer.h>
#include <filaflat/Unflattener.h>

#include <filair/EncoderHelpers.h>
#include <filair/Format.h>
#include <filair/Reader.h>

#include <spirv/unified1/spirv.hpp11>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits>
#include <ostream>
#include <sstream>
#include <string>
#include <variant>
#include <vector>

namespace matinfo {

namespace {

constexpr uint32_t MAX_TYPE_DEPTH = 32u;
constexpr uint32_t MAX_CONST_DEPTH = 32u;
constexpr uint32_t MAX_BLOCK_DEPTH = 64u;
constexpr uint32_t MAX_EXPR_DEPTH = 256u;
constexpr uint32_t MAX_BLOCK_VISITS = 65536u;
constexpr uint32_t MAX_EXPR_VISITS = 2097152u;
constexpr uint32_t MAX_CHAIN_INDICES = 128u;
constexpr uint32_t MAX_SWITCH_CASES = 32766u;
constexpr uint32_t MAX_INLINE_COMPOSITE_ELEMS = 32u;
constexpr uint32_t MAX_REACHABLE_FUNCS = 4096u;

constexpr const char* SECTION_NAMES[filair::SEC_COUNT] = {
    "SEC_STRINGS",
    "SEC_TYPES",
    "SEC_CONSTS",
    "SEC_GLOBALS",
    "SEC_ENTRIES",
    "SEC_FUNCS",
    "SEC_BLOCKS",
    "SEC_OPCODES",
    "SEC_TYPETAGS",
    "SEC_OPERANDS",
};

constexpr const char* UNARY_OP_NAMES[filair::UOP_COUNT] = {
    "FNegate",
    "LogicalNot",
    "DPdx",
    "DPdy",
    "Fwidth",
    "DPdxFine",
    "DPdyFine",
    "FwidthFine",
    "DPdxCoarse",
    "DPdyCoarse",
    "FwidthCoarse",
    "Transpose",
    "Any",
    "All",
    "IsNan",
    "IsInf",
    "CopyObject",
    "QuantizeToF16",
    "SNegate",
    "BitNot",
    "BitCount",
    "BitReverse",
    "ConvertFToS",
    "ConvertFToU",
    "ConvertSToF",
    "ConvertUToF",
    "SConvert",
    "UConvert",
    "FConvert",
    "Bitcast",
};

constexpr const char* BINARY_OP_NAMES[filair::BOP_COUNT] = {
    "FAdd",
    "FSub",
    "FMul",
    "FDiv",
    "VecTimesScalar",
    "MatTimesVec",
    "MatTimesScalar",
    "Dot",
    "FMod",
    "FRem",
    "LogicalAnd",
    "LogicalOr",
    "LogicalEq",
    "LogicalNe",
    "FOrdEq",
    "FOrdNe",
    "FOrdLt",
    "FOrdGt",
    "FOrdLe",
    "FOrdGe",
    "IEq",
    "INe",
    "SLt",
    "SGt",
    "SLe",
    "SGe",
    "ULt",
    "UGt",
    "ULe",
    "UGe",
    "FUnordEq",
    "FUnordNe",
    "FUnordLt",
    "FUnordGt",
    "FUnordLe",
    "FUnordGe",
    "IAdd",
    "ISub",
    "IMul",
    "UDiv",
    "SDiv",
    "UMod",
    "SMod",
    "SRem",
    "ShiftRightLogical",
    "ShiftRightArith",
    "ShiftLeft",
    "BitOr",
    "BitXor",
    "BitAnd",
    "VecTimesMat",
    "MatTimesMat",
    "OuterProduct",
};

constexpr const char* EXT_OP_NAMES[filair::EOP_COUNT] = {
    "FClamp",
    "FMin",
    "FMax",
    "FMix",
    "FAbs",
    "Floor",
    "Fract",
    "Sqrt",
    "InverseSqrt",
    "Normalize",
    "Pow",
    "Exp2",
    "Log2",
    "Sin",
    "Cos",
    "Step",
    "SmoothStep",
    "Fma",
    "Cross",
    "Reflect",
    "Refract",
    "Length",
    "Distance",
    "Ceil",
    "Trunc",
    "Round",
    "RoundEven",
    "FSign",
    "Exp",
    "Log",
    "NMin",
    "NMax",
    "NClamp",
    "Tan",
    "Asin",
    "Acos",
    "Atan",
    "Atan2",
    "Sinh",
    "Cosh",
    "Tanh",
    "Asinh",
    "Acosh",
    "Atanh",
    "Radians",
    "Degrees",
    "Determinant",
    "MatrixInverse",
    "FaceForward",
    "Ldexp",
    "PackHalf2x16",
    "PackUnorm4x8",
    "PackSnorm4x8",
    "PackUnorm2x16",
    "PackSnorm2x16",
    "UnpackHalf2x16",
    "UnpackUnorm2x16",
    "UnpackSnorm2x16",
    "UnpackUnorm4x8",
    "UnpackSnorm4x8",
    "SAbs",
    "SSign",
    "SMin",
    "SMax",
    "SClamp",
    "UMin",
    "UMax",
    "UClamp",
    "IMix",
    "FindILsb",
    "FindSMsb",
    "FindUMsb",
};

uint32_t readLebChecked(const uint8_t*& p, const uint8_t* end, bool& failed,
        bool isSigned = false) noexcept {
    uint32_t result = 0u;
    unsigned shift = 0u;
    for (uint32_t n = 0u; n < 5u && p < end; ++n) {
        uint8_t const b = *p++;
        result |= uint32_t(b & 0x7Fu) << shift;
        shift += 7u;
        if ((b & 0x80u) == 0u) {
            if (isSigned && shift < 32u && (b & 0x40u) != 0u) {
                result |= (~0u << shift);
            }
            return result;
        }
    }
    failed = true;
    return 0u;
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

void appendFlag(std::string& dst, const char* name) {
    if (!dst.empty()) {
        dst += "|";
    }
    dst += name;
}

void appendCommaItem(std::string& dst, const char* name) {
    if (!dst.empty()) {
        dst += ", ";
    }
    dst += name;
}

std::string formatHex(uint64_t value, int width) {
    std::ostringstream ss;
    ss << "0x" << std::hex << std::setfill('0') << std::setw(width) << value;
    return ss.str();
}

std::string formatFloatBits(uint32_t bits) {
    float f = 0.0f;
    std::memcpy(&f, &bits, sizeof(f));
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.9g", static_cast<double>(f));
    for (char* p = buf; *p != '\0'; ++p) {
        if (*p == ',') {
            *p = '.';
        }
    }
    std::string s(buf);
    if (std::isfinite(f) && s.find('.') == std::string::npos &&
            s.find('e') == std::string::npos && s.find('E') == std::string::npos) {
        s += ".0";
    }
    return s;
}

filament::MaterialDomain readMaterialDomain(const filaflat::ChunkContainer& container) noexcept {
    filament::MaterialDomain domain = filament::MaterialDomain::SURFACE;
    filaflat::ChunkContainer::ChunkDesc desc{};
    if (container.hasChunk(filamat::ChunkType::MaterialDomain, &desc)) {
        filaflat::Unflattener unflattener(desc.start, desc.start + desc.size);
        uint8_t raw = 0;
        if (unflattener.read(&raw)) {
            domain = static_cast<filament::MaterialDomain>(raw);
        }
    }
    return domain;
}

std::string formatVariantLabel(filament::Variant variant,
        filament::MaterialDomain domain) {
    using filament::MaterialDomain;
    using filament::PostProcessVariant;
    using filament::Variant;

    if (domain == MaterialDomain::COMPUTE) {
        return "---";
    }
    if (domain == MaterialDomain::POST_PROCESS) {
        switch (PostProcessVariant(variant.key)) {
            case PostProcessVariant::OPAQUE:      return "OPA";
            case PostProcessVariant::TRANSLUCENT: return "TRN";
        }
        return "UNK";
    }
    if (variant.key == 0u) {
        return "";
    }
    if (Variant::isSSRVariant(variant)) {
        return "SSR";
    }
    std::string out;
    if (variant.key & Variant::SRE) appendFlag(out, "SRE");
    if (variant.key & Variant::SKN) appendFlag(out, "SKN");
    if (variant.key & Variant::DEP) {
        appendFlag(out, "DEP");
        if (Variant::isMotionVectorsVariant(variant)) {
            appendFlag(out, "MOT");
        } else {
            if (variant.key & Variant::PCK) appendFlag(out, "PCK");
            if (variant.key & Variant::MNT) appendFlag(out, "MNT");
        }
    } else if (variant.key & Variant::S2D) {
        appendFlag(out, "S2D");
    }
    if (variant.key & Variant::STE) appendFlag(out, "STE");
    return out;
}

std::string formatHeaderFlags(uint16_t flags) {
    std::string out;
    if (flags & filair::HDR_HAS_FUNC_EXT) {
        appendFlag(out, "HDR_HAS_FUNC_EXT");
    }
    uint16_t const unknown = uint16_t(flags & ~uint16_t(filair::HDR_HAS_FUNC_EXT));
    if (unknown != 0u) {
        appendFlag(out, formatHex(unknown, 4).c_str());
    }
    return out.empty() ? "none" : out;
}

std::string formatShaderModelMask(uint16_t mask) {
    std::string out;
    if (mask & (1u << 0u)) {
        appendCommaItem(out, "mobile");
    }
    if (mask & (1u << 1u)) {
        appendCommaItem(out, "desktop");
    }
    uint16_t const unknown = uint16_t(mask & ~0x3u);
    if (unknown != 0u) {
        appendCommaItem(out, formatHex(unknown, 4).c_str());
    }
    return out.empty() ? "none" : out;
}

std::string formatCompactApiMask(uint8_t mask) {
    std::string out;
    if (mask & filair::API_OPENGL) appendFlag(out, "gl");
    if (mask & filair::API_VULKAN) appendFlag(out, "vk");
    if (mask & filair::API_METAL)  appendFlag(out, "mtl");
    if (mask & filair::API_WEBGPU) appendFlag(out, "wgpu");
    return out.empty() ? "none" : out;
}

std::string formatFeatureFlags(uint32_t flags) {
    static constexpr struct { uint32_t bit; const char* name; } BITS[] = {
        { filair::FEAT_USES_DERIVATIVES,   "DERIV" },
        { filair::FEAT_USES_IMAGE_QUERY,   "IMG_QUERY" },
        { filair::FEAT_USES_PACK_HALF2X16, "PACK_H2X16" },
        { filair::FEAT_USES_BITCOUNT,      "BITCOUNT" },
        { filair::FEAT_USES_CLIP_DISTANCE, "CLIP_DIST" },
        { filair::FEAT_USES_MULTIVIEW,     "MULTIVIEW" },
        { filair::FEAT_USES_DEPTH_CAST,    "DEPTH_CAST" },
        { filair::FEAT_USES_UNSAFE_ARRAY,  "UNSAFE_ARR" },
        { filair::FEAT_USES_SMOD,          "SMOD" },
        { filair::FEAT_USES_TEX_GATHER,    "TEX_GATHER" },
        { filair::FEAT_USES_MAT_INV,       "MAT_INV" },
        { filair::FEAT_USES_FRAG_DEPTH,    "FRAG_DEPTH" },
        { filair::FEAT_USES_SUBPASS,       "SUBPASS" },
        { filair::FEAT_USES_PACK_4X8,      "PACK_4X8" },
        { filair::FEAT_COMPUTE_BARRIER,    "CS_BARRIER" },
        { filair::FEAT_COMPUTE_ATOMICS,    "CS_ATOMICS" },
        { filair::FEAT_COMPUTE_SHARED_MEM, "CS_SHARED" },
        { filair::FEAT_USES_STORAGE_IMAGE, "STORAGE_IMG" },
        { filair::FEAT_USES_ARRAY_LENGTH,  "ARRAY_LEN" },
        { filair::FEAT_USES_SUBGROUPS,     "SUBGROUPS" },
    };
    std::string out;
    uint32_t known = 0u;
    for (const auto& entry : BITS) {
        known |= entry.bit;
        if (flags & entry.bit) {
            appendFlag(out, entry.name);
        }
    }
    if ((flags & ~known) != 0u) {
        appendFlag(out, formatHex(flags & ~known, 8).c_str());
    }
    return out.empty() ? "none" : out;
}

const char* precShortName(uint32_t prec) noexcept {
    switch (prec) {
        case uint32_t(filair::PrecisionClass::High32):             return "high";
        case uint32_t(filair::PrecisionClass::RelaxedHalf16):      return "med16";
        case uint32_t(filair::PrecisionClass::RelaxedKeep32OnMsl): return "med32";
        case uint32_t(filair::PrecisionClass::Explicit16):         return "f16";
        default:                                                   return "prec?";
    }
}

const char* localVarFlagName(uint8_t flags) noexcept {
    switch (flags) {
        case filair::LVF_LOCAL:        return "local";
        case filair::LVF_PARAM_VAL:    return "val";
        case filair::LVF_PARAM_IN:     return "in";
        case filair::LVF_PARAM_OUT:    return "out";
        case filair::LVF_PARAM_INOUT:  return "inout";
        case filair::LVF_PARAM_UC:     return "sampler";
        case filair::LVF_PARAM_UC_EXT: return "sampler_ext";
        default:                       return "lvf?";
    }
}

std::string storageClassName(uint8_t sc) {
    switch (spv::StorageClass(sc)) {
        case spv::StorageClass::UniformConstant: return "UniformConstant";
        case spv::StorageClass::Input:           return "Input";
        case spv::StorageClass::Uniform:         return "Uniform";
        case spv::StorageClass::Output:          return "Output";
        case spv::StorageClass::Workgroup:       return "Workgroup";
        case spv::StorageClass::CrossWorkgroup:  return "CrossWorkgroup";
        case spv::StorageClass::Private:         return "Private";
        case spv::StorageClass::Function:        return "Function";
        case spv::StorageClass::PushConstant:    return "PushConstant";
        case spv::StorageClass::AtomicCounter:   return "AtomicCounter";
        case spv::StorageClass::Image:           return "Image";
        case spv::StorageClass::StorageBuffer:   return "StorageBuffer";
        default:                                 return "SC(" + std::to_string(sc) + ")";
    }
}

std::string builtInName(uint16_t bi) {
    switch (spv::BuiltIn(bi)) {
        case spv::BuiltIn::Position:             return "Position";
        case spv::BuiltIn::PointSize:            return "PointSize";
        case spv::BuiltIn::ClipDistance:         return "ClipDistance";
        case spv::BuiltIn::CullDistance:         return "CullDistance";
        case spv::BuiltIn::VertexId:             return "VertexId";
        case spv::BuiltIn::InstanceId:           return "InstanceId";
        case spv::BuiltIn::PrimitiveId:          return "PrimitiveId";
        case spv::BuiltIn::InvocationId:         return "InvocationId";
        case spv::BuiltIn::Layer:                return "Layer";
        case spv::BuiltIn::ViewportIndex:        return "ViewportIndex";
        case spv::BuiltIn::FragCoord:            return "FragCoord";
        case spv::BuiltIn::PointCoord:           return "PointCoord";
        case spv::BuiltIn::FrontFacing:          return "FrontFacing";
        case spv::BuiltIn::SampleId:             return "SampleId";
        case spv::BuiltIn::SamplePosition:       return "SamplePosition";
        case spv::BuiltIn::SampleMask:           return "SampleMask";
        case spv::BuiltIn::FragDepth:            return "FragDepth";
        case spv::BuiltIn::HelperInvocation:     return "HelperInvocation";
        case spv::BuiltIn::NumWorkgroups:        return "NumWorkgroups";
        case spv::BuiltIn::WorkgroupSize:        return "WorkgroupSize";
        case spv::BuiltIn::WorkgroupId:          return "WorkgroupId";
        case spv::BuiltIn::LocalInvocationId:    return "LocalInvocationId";
        case spv::BuiltIn::GlobalInvocationId:   return "GlobalInvocationId";
        case spv::BuiltIn::LocalInvocationIndex: return "LocalInvocationIndex";
        case spv::BuiltIn::VertexIndex:          return "VertexIndex";
        case spv::BuiltIn::InstanceIndex:        return "InstanceIndex";
        case spv::BuiltIn::ViewIndex:            return "ViewIndex";
        default:                                 return "BuiltIn(" + std::to_string(bi) + ")";
    }
}

std::string dimName(uint8_t dim) {
    switch (spv::Dim(dim)) {
        case spv::Dim::Dim1D:       return "1D";
        case spv::Dim::Dim2D:       return "2D";
        case spv::Dim::Dim3D:       return "3D";
        case spv::Dim::Cube:        return "Cube";
        case spv::Dim::Rect:        return "Rect";
        case spv::Dim::Buffer:      return "Buffer";
        case spv::Dim::SubpassData: return "SubpassData";
        default:                    return "Dim" + std::to_string(dim);
    }
}

std::string spvOpName(uint32_t op) {
    switch (spv::Op(op)) {
        case spv::Op::OpImageSampleImplicitLod:         return "SampleImplicitLod";
        case spv::Op::OpImageSampleExplicitLod:         return "SampleExplicitLod";
        case spv::Op::OpImageSampleDrefImplicitLod:     return "SampleDrefImplicitLod";
        case spv::Op::OpImageSampleDrefExplicitLod:     return "SampleDrefExplicitLod";
        case spv::Op::OpImageSampleProjImplicitLod:     return "SampleProjImplicitLod";
        case spv::Op::OpImageSampleProjExplicitLod:     return "SampleProjExplicitLod";
        case spv::Op::OpImageSampleProjDrefImplicitLod: return "SampleProjDrefImplicitLod";
        case spv::Op::OpImageSampleProjDrefExplicitLod: return "SampleProjDrefExplicitLod";
        case spv::Op::OpImageFetch:                     return "ImageFetch";
        case spv::Op::OpImageGather:                    return "ImageGather";
        case spv::Op::OpImageDrefGather:                return "ImageDrefGather";
        case spv::Op::OpImageRead:                      return "ImageRead";
        case spv::Op::OpImageQuerySizeLod:              return "QuerySizeLod";
        case spv::Op::OpImageQuerySize:                 return "QuerySize";
        case spv::Op::OpImageQueryLod:                  return "QueryLod";
        case spv::Op::OpImageQueryLevels:               return "QueryLevels";
        case spv::Op::OpImageQuerySamples:              return "QuerySamples";
        case spv::Op::OpUConvert:                       return "OpUConvert";
        case spv::Op::OpSConvert:                       return "OpSConvert";
        case spv::Op::OpFConvert:                       return "OpFConvert";
        case spv::Op::OpSNegate:                        return "OpSNegate";
        case spv::Op::OpIAdd:                           return "OpIAdd";
        case spv::Op::OpISub:                           return "OpISub";
        case spv::Op::OpIMul:                           return "OpIMul";
        case spv::Op::OpUDiv:                           return "OpUDiv";
        case spv::Op::OpSDiv:                           return "OpSDiv";
        case spv::Op::OpUMod:                           return "OpUMod";
        case spv::Op::OpSRem:                           return "OpSRem";
        case spv::Op::OpSMod:                           return "OpSMod";
        case spv::Op::OpLogicalEqual:                   return "OpLogicalEqual";
        case spv::Op::OpLogicalNotEqual:                return "OpLogicalNotEqual";
        case spv::Op::OpLogicalOr:                      return "OpLogicalOr";
        case spv::Op::OpLogicalAnd:                     return "OpLogicalAnd";
        case spv::Op::OpLogicalNot:                     return "OpLogicalNot";
        case spv::Op::OpSelect:                         return "OpSelect";
        case spv::Op::OpIEqual:                         return "OpIEqual";
        case spv::Op::OpINotEqual:                      return "OpINotEqual";
        case spv::Op::OpUGreaterThan:                   return "OpUGreaterThan";
        case spv::Op::OpSGreaterThan:                   return "OpSGreaterThan";
        case spv::Op::OpUGreaterThanEqual:              return "OpUGreaterThanEqual";
        case spv::Op::OpSGreaterThanEqual:              return "OpSGreaterThanEqual";
        case spv::Op::OpULessThan:                      return "OpULessThan";
        case spv::Op::OpSLessThan:                      return "OpSLessThan";
        case spv::Op::OpULessThanEqual:                 return "OpULessThanEqual";
        case spv::Op::OpSLessThanEqual:                 return "OpSLessThanEqual";
        case spv::Op::OpShiftRightLogical:              return "OpShiftRightLogical";
        case spv::Op::OpShiftRightArithmetic:           return "OpShiftRightArithmetic";
        case spv::Op::OpShiftLeftLogical:               return "OpShiftLeftLogical";
        case spv::Op::OpBitwiseOr:                      return "OpBitwiseOr";
        case spv::Op::OpBitwiseXor:                     return "OpBitwiseXor";
        case spv::Op::OpBitwiseAnd:                     return "OpBitwiseAnd";
        case spv::Op::OpNot:                            return "OpNot";
        default:                                        return "SpvOp(" + std::to_string(op) + ")";
    }
}

std::string formatImageOperands(uint32_t mask) {
    if (mask == 0u) {
        return "";
    }
    static constexpr struct { uint32_t bit; const char* name; } BITS[] = {
        { uint32_t(spv::ImageOperandsMask::Bias),        "Bias" },
        { uint32_t(spv::ImageOperandsMask::Lod),         "Lod" },
        { uint32_t(spv::ImageOperandsMask::Grad),        "Grad" },
        { uint32_t(spv::ImageOperandsMask::ConstOffset), "ConstOffset" },
        { uint32_t(spv::ImageOperandsMask::Offset),      "Offset" },
        { uint32_t(spv::ImageOperandsMask::ConstOffsets),"ConstOffsets" },
        { uint32_t(spv::ImageOperandsMask::Sample),      "Sample" },
        { uint32_t(spv::ImageOperandsMask::MinLod),      "MinLod" },
    };
    std::string out;
    uint32_t known = 0u;
    for (const auto& entry : BITS) {
        known |= entry.bit;
        if (mask & entry.bit) {
            appendFlag(out, entry.name);
        }
    }
    if ((mask & ~known) != 0u) {
        appendFlag(out, formatHex(mask & ~known, 2).c_str());
    }
    return out;
}

const char* mslDescKindName(uint8_t kind) noexcept {
    static constexpr const char* NAMES[] = {
        "UBO", "SSBO", "Tex2D", "Tex2DArr", "TexCube",
        "Tex3D", "TexExt", "TexCubeArr", "Tex2DMS", "Tex2DMSArr",
    };
    return kind < (sizeof(NAMES) / sizeof(NAMES[0])) ? NAMES[kind] : "Kind?";
}

const char* mslDescFmtName(uint8_t fmt) noexcept {
    switch (fmt) {
        case 0u: return "float";
        case 1u: return "int";
        case 2u: return "uint";
        default: return "fmt?";
    }
}

std::string formatGlobalFlags(uint16_t flags) {
    static constexpr struct { uint16_t bit; const char* name; } BITS[] = {
        { filair::GF_RELAXED,             "relaxed" },
        { filair::GF_FLAT,                "flat" },
        { filair::GF_CENTROID,            "centroid" },
        { filair::GF_INVARIANT,           "invariant" },
        { filair::GF_EXTERNAL_2D,         "external2d" },
        { filair::GF_READONLY,            "readonly" },
        { filair::GF_WRITEONLY,           "writeonly" },
        { filair::GF_COHERENT,            "coherent" },
        { filair::GF_VOLATILE,            "volatile" },
        { filair::GF_RESTRICT,            "restrict" },
        { filair::GF_IS_ATOMIC,           "atomic" },
        { filair::GF_OUTPUT_FLOAT3_WIDEN, "widen_f3" },
    };
    std::string out;
    for (const auto& entry : BITS) {
        if (flags & entry.bit) {
            appendFlag(out, entry.name);
        }
    }
    return out;
}

std::string formatFieldFlags(uint16_t flags) {
    static constexpr struct { uint16_t bit; const char* name; } BITS[] = {
        { filair::FF_COL_MAJOR,    "col_major" },
        { filair::FF_RELAXED_PREC, "relaxed" },
        { filair::FF_BUILTIN_POS,  "builtin(Position)" },
        { filair::FF_BUILTIN_CLIP, "builtin(ClipDistance)" },
        { filair::FF_BUILTIN_PTSZ, "builtin(PointSize)" },
        { filair::FF_IS_ATOMIC,    "atomic" },
        { filair::FF_READONLY,     "readonly" },
        { filair::FF_WRITEONLY,    "writeonly" },
        { filair::FF_COHERENT,     "coherent" },
        { filair::FF_VOLATILE,     "volatile" },
        { filair::FF_INVARIANT,    "invariant" },
    };
    std::string out;
    for (const auto& entry : BITS) {
        if (flags & entry.bit) {
            appendFlag(out, entry.name);
        }
    }
    return out;
}

std::string formatFuncFlags(uint8_t flags) {
    std::string out;
    if (flags & filair::FUNC_ENTRY)           appendFlag(out, "entry");
    if (flags & filair::FUNC_NOINLINE)        appendFlag(out, "noinline");
    if (flags & filair::FUNC_EXTERNAL_IMPORT) appendFlag(out, "external_import");
    return out;
}

std::string formatTypeRef(const filair::UirPackageView& pkg, uint16_t typeId,
        uint32_t depth = 0u) {
    if (depth > MAX_TYPE_DEPTH) {
        return "<type-depth-limit:t" + std::to_string(typeId) + ">";
    }
    if (!pkg.isTypePresent(typeId)) {
        return "<invalid-type:t" + std::to_string(typeId) + ">";
    }
    filair::TypeRecord const& tr = pkg.type(typeId);
    uint8_t const bits = tr.widthOrDim == 0u ? 32u : tr.widthOrDim;
    switch (filair::TypeKind(tr.kind)) {
        case filair::TypeKind::Void:
            return "void";
        case filair::TypeKind::Bool:
            return "bool";
        case filair::TypeKind::Int:
            return bits == 32u ? "int" : ("i" + std::to_string(bits));
        case filair::TypeKind::UInt:
            return bits == 32u ? "uint" : ("u" + std::to_string(bits));
        case filair::TypeKind::Float:
            return bits == 32u ? "float" : ("f" + std::to_string(bits));
        case filair::TypeKind::Vector: {
            std::string const elem = formatTypeRef(pkg, tr.subTypeId, depth + 1u);
            if (elem == "float") return "vec" + std::to_string(tr.widthOrDim);
            if (elem == "int")   return "ivec" + std::to_string(tr.widthOrDim);
            if (elem == "uint")  return "uvec" + std::to_string(tr.widthOrDim);
            if (elem == "bool")  return "bvec" + std::to_string(tr.widthOrDim);
            return "vec" + std::to_string(tr.widthOrDim) + "<" + elem + ">";
        }
        case filair::TypeKind::Matrix:
            return "mat" + std::to_string(tr.widthOrDim) + "x" + std::to_string(tr.rowsOrFmt);
        case filair::TypeKind::Array: {
            std::string s = formatTypeRef(pkg, tr.subTypeId, depth + 1u) + "[";
            if (pkg.isConstPresent(tr.countOrNameId)) {
                filair::ConstRecord const& cr = pkg.constant(tr.countOrNameId);
                filair::TypeKind const lenKind = filair::TypeKind(pkg.type(cr.typeId).kind);
                if (filair::ConstKind(cr.kind) == filair::ConstKind::Scalar32 &&
                        (lenKind == filair::TypeKind::Int || lenKind == filair::TypeKind::UInt)) {
                    uint32_t const word = (tr.countOrNameId < filair::kBuiltinConstCount)
                            ? filair::kBuiltinConstLit32[tr.countOrNameId]
                            : pkg.constLiteral32(cr.payloadIdx);
                    s += (lenKind == filair::TypeKind::Int)
                            ? std::to_string(static_cast<int32_t>(word))
                            : std::to_string(word);
                } else if (filair::ConstKind(cr.kind) == filair::ConstKind::SpecScalar) {
                    s += "c" + std::to_string(tr.countOrNameId) + "(spec=" +
                            std::to_string(cr.specIdOrOp) + ")";
                } else {
                    s += "c" + std::to_string(tr.countOrNameId);
                }
            } else {
                s += "?";
            }
            s += "]";
            uint32_t const stride = pkg.arrayStride(tr);
            if (stride != 0u) {
                s += "@stride(" + std::to_string(stride) + ")";
            }
            return s;
        }
        case filair::TypeKind::RuntimeArray: {
            std::string s = formatTypeRef(pkg, tr.subTypeId, depth + 1u) + "[]";
            uint32_t const stride = pkg.arrayStride(tr);
            if (stride != 0u) {
                s += "@stride(" + std::to_string(stride) + ")";
            }
            return s;
        }
        case filair::TypeKind::Struct: {
            const char* name = tr.countOrNameId != 0u ? pkg.getString(tr.countOrNameId) : "";
            if (name[0] != '\0') {
                return std::string("struct ") + name + " (t" + std::to_string(typeId) + ")";
            }
            return "struct t" + std::to_string(typeId);
        }
        case filair::TypeKind::Image: {
            std::string s = "image" + dimName(tr.widthOrDim);
            if (tr.flags & filair::TF_IMAGE_DEPTH)   s += "Shadow";
            if (tr.flags & filair::TF_IMAGE_MS)      s += "MS";
            if (tr.flags & filair::TF_IMAGE_ARRAYED) s += "Array";
            if (tr.flags & filair::TF_IMAGE_STORAGE) {
                s += "(storage,fmt=" + std::to_string(tr.subTypeId) + ")";
            }
            if (tr.rowsOrFmt == 1u) s += "<i32>";
            if (tr.rowsOrFmt == 2u) s += "<u32>";
            return s;
        }
        case filair::TypeKind::Sampler:
            return "sampler";
        case filair::TypeKind::SampledImage:
            return "sampled(" + formatTypeRef(pkg, tr.subTypeId, depth + 1u) + ")";
        case filair::TypeKind::Pointer:
            return "ptr<" + storageClassName(tr.widthOrDim) + ", " +
                    formatTypeRef(pkg, tr.subTypeId, depth + 1u) + ">";
    }
    return "type?" + std::to_string(typeId);
}

std::string formatScalarWord(filair::TypeKind kind, uint32_t word) {
    switch (kind) {
        case filair::TypeKind::Bool:
            return word != 0u ? "true" : "false";
        case filair::TypeKind::Int:
            return std::to_string(static_cast<int32_t>(word));
        case filair::TypeKind::UInt:
            return std::to_string(word) + "u";
        case filair::TypeKind::Float:
            return formatFloatBits(word);
        default:
            return formatHex(word, 8);
    }
}

std::string formatConstValue(const filair::UirPackageView& pkg, uint16_t constId,
        uint32_t depth = 0u) {
    if (depth > MAX_CONST_DEPTH) {
        return "<const-depth-limit:c" + std::to_string(constId) + ">";
    }
    if (!pkg.isConstPresent(constId)) {
        return "<invalid-const:c" + std::to_string(constId) + ">";
    }
    filair::ConstRecord const& cr = pkg.constant(constId);
    filair::TypeKind const kind = filair::TypeKind(pkg.type(cr.typeId).kind);
    switch (filair::ConstKind(cr.kind)) {
        case filair::ConstKind::Bool:
            return cr.payloadIdx != 0u ? "true" : "false";
        case filair::ConstKind::Scalar32: {
            uint32_t const word = (constId < filair::kBuiltinConstCount)
                    ? filair::kBuiltinConstLit32[constId]
                    : pkg.constLiteral32(cr.payloadIdx);
            return formatScalarWord(kind, word);
        }
        case filair::ConstKind::Null:
            return formatTypeRef(pkg, cr.typeId) + "(0)";
        case filair::ConstKind::Composite: {
            uint16_t const arity = pkg.constArity(cr);
            uint16_t const limit = std::min<uint16_t>(arity, MAX_INLINE_COMPOSITE_ELEMS);
            std::string s = formatTypeRef(pkg, cr.typeId) + "(";
            for (uint16_t i = 0u; i < limit; ++i) {
                if (i > 0u) s += ", ";
                uint16_t const child = pkg.constChildOf(constId, i);
                s += (depth == 0u && arity <= 4u)
                        ? formatConstValue(pkg, child, depth + 1u)
                        : ("c" + std::to_string(child));
            }
            if (arity > limit) {
                s += ", ... (" + std::to_string(arity) + " total)";
            }
            s += ")";
            return s;
        }
        case filair::ConstKind::SpecBool:
            return "spec(id=" + std::to_string(cr.specIdOrOp) + ", default=" +
                    (cr.payloadIdx != 0u ? "true" : "false") + ")";
        case filair::ConstKind::SpecScalar:
            return "spec(id=" + std::to_string(cr.specIdOrOp) + ", default=" +
                    formatScalarWord(kind, pkg.constLiteral32(cr.payloadIdx)) + ")";
        case filair::ConstKind::SpecOp: {
            std::string s = "specOp(" + spvOpName(cr.specIdOrOp);
            for (uint8_t i = 0u; i < cr.arity; ++i) {
                s += ", c" + std::to_string(pkg.constChildOf(constId, i));
            }
            s += ")";
            return s;
        }
    }
    return "<const?:c" + std::to_string(constId) + ">";
}

std::string formatGlobalRef(const filair::UirPackageView& pkg, uint32_t globalId) {
    if (globalId > 0xFFFFu || !pkg.isGlobalPresent(uint16_t(globalId))) {
        return "<invalid-global:g" + std::to_string(globalId) + ">";
    }
    filair::GlobalRecord const& gr = pkg.global(uint16_t(globalId));
    std::string out = "g" + std::to_string(globalId);
    if (gr.abiNameStrId != 0u) {
        const char* name = pkg.getString(gr.abiNameStrId);
        if (name[0] != '\0') {
            out += "(";
            out += name;
            out += ")";
        }
    } else if (gr.flags & filair::GF_HAS_BUILTIN) {
        out += "(" + builtInName(gr.builtIn()) + ")";
    }
    return out;
}

std::string formatGlobalDecl(const filair::UirPackageView& pkg, uint16_t globalId) {
    filair::GlobalRecord const& gr = pkg.global(globalId);
    std::ostringstream ss;
    ss << "g" << globalId << " "
       << (globalId < filair::kMaterialGlobalBase ? "[shared] " : "[mat] ")
       << storageClassName(gr.storageClass) << " "
       << precShortName(gr.precClass) << " "
       << formatTypeRef(pkg, gr.valueTypeId);
    if (gr.abiNameStrId != 0u) {
        ss << " \"" << pkg.getString(gr.abiNameStrId) << "\"";
    }
    if (gr.flags & filair::GF_HAS_BUILTIN) {
        ss << " builtin=" << builtInName(gr.builtIn());
    }
    if (gr.flags & filair::GF_HAS_LOC) {
        ss << " loc=" << unsigned(gr.bindingOrLoc);
    }
    if (gr.flags & filair::GF_HAS_SET_BND) {
        ss << " set=" << unsigned(gr.setOrBuiltIn & 0x0Fu)
           << " binding=" << unsigned(gr.bindingOrLoc);
    }
    if (gr.flags & filair::GF_HAS_INPUT_ATT) {
        ss << " inputAttachment=" << unsigned((gr.setOrBuiltIn >> 4u) & 0x0Fu);
    }
    std::string const flagsStr = formatGlobalFlags(gr.flags);
    if (!flagsStr.empty()) {
        ss << " [" << flagsStr << "]";
    }
    return ss.str();
}

struct PoolCounts {
    uint32_t sharedTypes = 0;
    uint32_t materialTypes = 0;
    uint32_t storedTypes = 0;
    uint32_t structFields = 0;
    uint32_t storedConsts = 0;
    uint32_t constLit32 = 0;
    uint32_t constChildren = 0;
    uint32_t constKindCounts[7] = {};
    uint32_t sharedGlobals = 0;
    uint32_t materialGlobals = 0;
    uint32_t storedGlobals = 0;
    uint32_t ifaceGlobals = 0;
    uint32_t computeMeta = 0;
    uint32_t entryFuncs = 0;
    uint32_t helperFuncs = 0;
    uint32_t noinlineFuncs = 0;
    uint32_t importFuncs = 0;
    uint32_t paramLocalVars = 0;
    uint32_t bodyLocalVars = 0;
    uint32_t stringCount = 0;
    uint32_t mobileEntries = 0;
    uint32_t desktopEntries = 0;
    uint32_t otherModelEntries = 0;
    uint32_t vsEntries = 0;
    uint32_t fsEntries = 0;
    uint32_t csEntries = 0;
    uint32_t otherStageEntries = 0;
};

PoolCounts computePoolCounts(const filair::UirPackageView& pkg) noexcept {
    PoolCounts c;
    const filair::UirHeader* const hdr = pkg.header();
    const uint8_t* const base = reinterpret_cast<const uint8_t*>(hdr);

    uint32_t const strLen = hdr->sections[filair::SEC_STRINGS].countOrByteLen;
    const uint8_t* const strBase = base + hdr->sections[filair::SEC_STRINGS].byteOffset;
    for (uint32_t i = 0u; i < strLen; ++i) {
        if (strBase[i] == 0u) {
            ++c.stringCount;
        }
    }

    for (uint16_t id = filair::kSharedTypeBase; id < filair::kMaterialTypeBase; ++id) {
        if (pkg.isTypePresent(id)) {
            ++c.sharedTypes;
        }
    }
    c.materialTypes = hdr->typeCount - filair::kMaterialTypeBase;
    c.storedTypes = c.sharedTypes + c.materialTypes;
    uint32_t const typeRecBytes = 8u + c.storedTypes * uint32_t(sizeof(filair::TypeRecord));
    c.structFields = (hdr->sections[filair::SEC_TYPES].countOrByteLen - typeRecBytes) /
            uint32_t(sizeof(filair::StructFieldRecord));

    c.storedConsts = hdr->constCount - filair::kBuiltinConstCount;
    c.constLit32 = pkg.constLitCount();
    std::memcpy(&c.constChildren, base + hdr->sections[filair::SEC_CONSTS].byteOffset + 4u, 4u);
    for (uint32_t id = filair::kBuiltinConstCount; id < hdr->constCount; ++id) {
        uint8_t const kind = pkg.constant(uint16_t(id)).kind;
        if (kind < 7u) {
            ++c.constKindCounts[kind];
        }
    }

    for (uint16_t id = 0u; id < filair::kSharedGlobalCount; ++id) {
        if (pkg.isGlobalPresent(id)) {
            ++c.sharedGlobals;
        }
    }
    c.materialGlobals = hdr->globalCount - filair::kMaterialGlobalBase;
    c.storedGlobals = c.sharedGlobals + c.materialGlobals;
    c.ifaceGlobals = pkg.ifaceGlobalCount();

    uint32_t const entryRecBytes = hdr->entryCount * uint32_t(sizeof(filair::EntryRecord));
    c.computeMeta = (hdr->sections[filair::SEC_ENTRIES].countOrByteLen - entryRecBytes) /
            uint32_t(sizeof(filair::ComputeEntryMeta));
    for (uint32_t i = 0u; i < hdr->entryCount; ++i) {
        filair::EntryRecord const& e = pkg.entry(i);
        if (e.shaderModel == 1u) {
            ++c.mobileEntries;
        } else if (e.shaderModel == 2u) {
            ++c.desktopEntries;
        } else {
            ++c.otherModelEntries;
        }
        if (e.stage == 0u) {
            ++c.vsEntries;
        } else if (e.stage == 1u) {
            ++c.fsEntries;
        } else if (e.stage == 2u) {
            ++c.csEntries;
        } else {
            ++c.otherStageEntries;
        }
    }

    for (uint32_t i = 0u; i < hdr->uniqueFuncCount; ++i) {
        uint8_t const ff = pkg.func(uint16_t(i)).funcFlags;
        if (ff & filair::FUNC_NOINLINE) {
            ++c.noinlineFuncs;
        }
        if (ff & filair::FUNC_ENTRY) {
            ++c.entryFuncs;
        } else if (ff & filair::FUNC_EXTERNAL_IMPORT) {
            ++c.importFuncs;
        } else {
            ++c.helperFuncs;
        }
    }
    for (uint32_t i = 0u; i < pkg.localVarCount(); ++i) {
        if (pkg.localVar(i).flags == filair::LVF_LOCAL) {
            ++c.bodyLocalVars;
        } else {
            ++c.paramLocalVars;
        }
    }
    return c;
}

std::string formatSpecConstSliceInline(const filair::UirPackageView& pkg,
        const filair::EntryRecord& entry) {
    if (entry.specConstCount == 0u) {
        return "0";
    }
    std::string s = std::to_string(entry.specConstCount) + " [";
    for (uint32_t i = 0u; i < entry.specConstCount; ++i) {
        if (i > 0u) {
            s += ",";
        }
        uint16_t const cid = pkg.entrySpecConstId(entry, i);
        if (cid == filair::kInvalidConstId) {
            s += "INVALID";
        } else {
            s += std::to_string(pkg.constant(cid).specIdOrOp);
        }
    }
    s += "]";
    return s;
}

std::string makeIndent(uint32_t level) {
    return std::string(size_t(level) * 2u, ' ');
}

struct BlockCursor {
    const uint8_t* opP;
    const uint8_t* opEnd;
    const uint8_t* tagP;
    const uint8_t* tagEnd;
    const uint8_t* opndP;
    const uint8_t* opndEnd;
    bool failed = false;

    uint32_t readTag() noexcept {
        return readLebChecked(tagP, tagEnd, failed, false);
    }
    uint32_t readOpnd() noexcept {
        return readLebChecked(opndP, opndEnd, failed, false);
    }
    int32_t readSignedOpnd() noexcept {
        return static_cast<int32_t>(readLebChecked(opndP, opndEnd, failed, true));
    }
};

BlockCursor makeBlockCursor(const filair::UirPackageView& pkg, uint32_t blockId) noexcept {
    filair::UirPackageView::BlockView const bv = pkg.block(blockId);
    return { bv.opPtr, bv.opPtr + bv.opCount, bv.tagPtr, bv.tagEnd, bv.opndPtr, bv.opndEnd, false };
}

struct IrDumper {
    const filair::UirPackageView& pkg;
    std::ostream& out;
    std::ostream& errOut;
    bool hadError = false;
    bool suppressErrors = false;
    uint32_t curFuncParamCount = 0u;
    uint32_t curFuncLocalVarCount = 0u;
    uint32_t blockVisits = 0u;
    uint32_t exprVisits = 0u;
    std::vector<uint32_t> activeBlocks;
    std::vector<uint8_t> calleesScanned;
    std::vector<std::vector<uint16_t>> directCalleesCache;
    std::vector<uint8_t> reportedCycleFuncs;

    void recordError(const std::string& msg) {
        if (suppressErrors) {
            return;
        }
        hadError = true;
        errOut << "IR decode error: " << msg << "\n";
    }

    std::string formatLocalRef(uint32_t lv) {
        if (lv >= curFuncLocalVarCount) {
            recordError("local variable l" + std::to_string(lv) + " out of range");
            return "<invalid-local:l" + std::to_string(lv) + ">";
        }
        return "l" + std::to_string(lv);
    }

    std::string formatParamRef(uint32_t paramIdx) {
        if (!pkg.hasFuncExt() || paramIdx >= curFuncParamCount) {
            recordError("parameter index l" + std::to_string(paramIdx) + " out of range");
            return "<invalid-param:l" + std::to_string(paramIdx) + ">";
        }
        return "param(l" + std::to_string(paramIdx) + ")";
    }

    std::string checkedGlobalRef(uint32_t globalId) {
        if (globalId > 0xFFFFu || !pkg.isGlobalPresent(uint16_t(globalId))) {
            recordError("global ID g" + std::to_string(globalId) + " out of range");
        }
        return formatGlobalRef(pkg, globalId);
    }

    std::string checkedSamplerRef(uint32_t rawRef) {
        if ((rawRef & 0xFFFFFF00u) == filair::kSamplerParamFlag) {
            return formatParamRef(rawRef & 0xFFu);
        }
        return checkedGlobalRef(rawRef);
    }

    void validateImageTypeId(uint32_t imgTypeId) {
        if (imgTypeId > 0xFFFFu || !pkg.isTypePresent(uint16_t(imgTypeId))) {
            recordError("image TypeId t" + std::to_string(imgTypeId) + " out of range");
        }
    }

    std::string formatTag(uint32_t rawTag) const {
        uint32_t const typeId = rawTag >> 2u;
        uint32_t const prec = rawTag & 3u;
        std::string const ty = (typeId <= 0xFFFFu)
                ? formatTypeRef(pkg, uint16_t(typeId))
                : ("<invalid-type:t" + std::to_string(typeId) + ">");
        return ty + ":" + precShortName(prec);
    }

    std::string formatCallArgs(uint32_t funcId, const std::vector<uint32_t>& ptrArgs,
            const std::vector<std::string>& valArgs) {
        if (funcId < pkg.uniqueFuncCount()) {
            filair::FuncRecord const& callee = pkg.func(uint16_t(funcId));
            uint32_t const lvStart = pkg.funcLocalVarStart(uint16_t(funcId));
            uint32_t expectedPtrs = 0u;
            for (uint32_t p = 0u; p < callee.paramCount; ++p) {
                if (pkg.localVar(lvStart + p).flags != filair::LVF_PARAM_VAL) {
                    ++expectedPtrs;
                }
            }
            if (ptrArgs.size() == expectedPtrs &&
                    ptrArgs.size() + valArgs.size() == callee.paramCount) {
                std::string s;
                size_t pi = 0u;
                size_t vi = 0u;
                for (uint32_t p = 0u; p < callee.paramCount; ++p) {
                    if (p > 0u) s += ", ";
                    uint8_t const lvf = pkg.localVar(lvStart + p).flags;
                    if (lvf == filair::LVF_PARAM_VAL) {
                        s += valArgs[vi++];
                    } else if (lvf == filair::LVF_PARAM_UC || lvf == filair::LVF_PARAM_UC_EXT) {
                        uint32_t const raw = ptrArgs[pi++];
                        bool const isParam = (raw & 1u) != 0u;
                        uint32_t const id = raw >> 1u;
                        s += localVarFlagName(lvf);
                        s += ":";
                        s += isParam ? formatParamRef(id) : checkedGlobalRef(id);
                    } else {
                        s += localVarFlagName(lvf);
                        s += ":&" + formatLocalRef(ptrArgs[pi++]);
                    }
                }
                return s;
            }
            recordError("call argument count mismatch for fn" + std::to_string(funcId));
        } else {
            recordError("call target fn" + std::to_string(funcId) + " out of range");
        }
        std::string s = "ptr=[";
        for (size_t i = 0u; i < ptrArgs.size(); ++i) {
            if (i > 0u) s += ", ";
            s += std::to_string(ptrArgs[i]);
        }
        s += "], val=[";
        for (size_t i = 0u; i < valArgs.size(); ++i) {
            if (i > 0u) s += ", ";
            s += valArgs[i];
        }
        s += "]";
        return s;
    }

    std::string decodeCall(BlockCursor& cur, uint32_t letDepth, uint32_t exprDepth, bool isExpr,
            std::vector<uint16_t>* outCallees) {
        uint32_t const funcId = cur.readOpnd();
        uint32_t const ptrCnt = cur.readOpnd();
        uint32_t const valCnt = cur.readOpnd();
        if (cur.failed || ptrCnt > 255u || valCnt > 255u) {
            cur.failed = true;
            recordError("malformed call header");
            return "<call-error>";
        }
        if (funcId < pkg.uniqueFuncCount()) {
            if (isExpr && pkg.func(uint16_t(funcId)).retTypeId == filair::TYPE_VOID) {
                recordError("ExprCall targets void function fn" + std::to_string(funcId));
            }
            if (outCallees != nullptr) {
                outCallees->push_back(uint16_t(funcId));
            }
        }
        std::vector<uint32_t> ptrArgs;
        ptrArgs.reserve(ptrCnt);
        for (uint32_t i = 0u; i < ptrCnt; ++i) {
            ptrArgs.push_back(cur.readOpnd());
        }
        if (cur.failed) {
            recordError("truncated call pointer arguments");
            return "<call-error>";
        }
        std::vector<std::string> valArgs;
        valArgs.reserve(valCnt);
        for (uint32_t i = 0u; i < valCnt; ++i) {
            valArgs.push_back(decodeExpr(cur, letDepth, exprDepth + 1u, outCallees));
            if (cur.failed) {
                return "<call-error>";
            }
        }
        return "fn" + std::to_string(funcId) + "(" + formatCallArgs(funcId, ptrArgs, valArgs) + ")";
    }

    std::string decodeExpr(BlockCursor& cur, uint32_t letDepth, uint32_t exprDepth,
            std::vector<uint16_t>* outCallees) {
        if (cur.failed) {
            return "<err>";
        }
        if (exprDepth > MAX_EXPR_DEPTH) {
            cur.failed = true;
            recordError("expression nesting depth exceeded limit");
            return "<expr-depth-limit>";
        }
        if (++exprVisits > MAX_EXPR_VISITS) {
            cur.failed = true;
            recordError("expression visit budget exceeded");
            return "<expr-budget>";
        }
        if (cur.opP >= cur.opEnd) {
            cur.failed = true;
            recordError("unexpected end of opcode stream inside expression");
            return "<eof>";
        }
        filair::IrOp const op = filair::IrOp(*cur.opP++);
        switch (op) {
            case filair::IrOp::ExprLocalLet: {
                uint32_t const dist = cur.readOpnd();
                if (cur.failed) return "<err>";
                if (dist < letDepth) {
                    return "%" + std::to_string(letDepth - 1u - dist);
                }
                recordError("ExprLocalLet distance " + std::to_string(dist) +
                        " exceeds active let depth " + std::to_string(letDepth));
                return "%<oob:^" + std::to_string(dist) + ">";
            }
            case filair::IrOp::ExprConst: {
                uint32_t const raw = cur.readOpnd();
                if (cur.failed) return "<err>";
                uint32_t const cid = raw >> 1u;
                bool const isHalf = (raw & 1u) != 0u;
                std::string s = "c" + std::to_string(cid);
                if (cid <= 0xFFFFu && pkg.isConstPresent(uint16_t(cid))) {
                    s += "[" + formatConstValue(pkg, uint16_t(cid)) + "]";
                } else {
                    recordError("ExprConst references invalid ConstId " + std::to_string(cid));
                    s += "[INVALID]";
                }
                if (isHalf) {
                    s += ":h";
                }
                return s;
            }
            case filair::IrOp::ExprLoadLocal: {
                uint32_t const raw = cur.readOpnd();
                if (cur.failed) return "<err>";
                return formatLocalRef(raw >> 2u) + ":" + precShortName(raw & 3u);
            }
            case filair::IrOp::ExprLoadGlobal: {
                uint32_t const raw = cur.readOpnd();
                if (cur.failed) return "<err>";
                return checkedGlobalRef(raw >> 2u) + ":" + precShortName(raw & 3u);
            }
            case filair::IrOp::ExprLoadChainLocal:
            case filair::IrOp::ExprLoadChainGlobal: {
                uint32_t const baseId = cur.readOpnd();
                uint32_t const raw = cur.readOpnd();
                uint32_t const count = raw >> 2u;
                uint32_t const prec = raw & 3u;
                if (cur.failed || count > MAX_CHAIN_INDICES) {
                    cur.failed = true;
                    recordError("malformed load access chain");
                    return "<err>";
                }
                std::string s = (op == filair::IrOp::ExprLoadChainLocal)
                        ? formatLocalRef(baseId)
                        : checkedGlobalRef(baseId);
                for (uint32_t i = 0u; i < count; ++i) {
                    s += "[" + decodeExpr(cur, letDepth, exprDepth + 1u, outCallees) + "]";
                    if (cur.failed) return "<err>";
                }
                s += ":";
                s += precShortName(prec);
                return s;
            }
            case filair::IrOp::ExprWidthCast: {
                uint32_t const tag = cur.readTag();
                if (cur.failed) return "<err>";
                std::string const src = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                return "WidthCast<" + formatTag(tag) + ">(" + src + ")";
            }
            case filair::IrOp::ExprConstruct: {
                uint32_t const tag = cur.readTag();
                uint32_t const arity = cur.readOpnd();
                if (cur.failed || arity > static_cast<size_t>(cur.opEnd - cur.opP)) {
                    cur.failed = true;
                    recordError("malformed ExprConstruct arity");
                    return "<err>";
                }
                std::string s = "Construct<" + formatTag(tag) + ">(";
                for (uint32_t i = 0u; i < arity; ++i) {
                    if (i > 0u) s += ", ";
                    s += decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                    if (cur.failed) return "<err>";
                }
                s += ")";
                return s;
            }
            case filair::IrOp::ExprExtract: {
                uint32_t const raw = cur.readOpnd();
                uint32_t const count = raw >> 2u;
                uint32_t const prec = raw & 3u;
                if (cur.failed || count == 0u || count > 8u) {
                    cur.failed = true;
                    recordError("invalid ExprExtract index count");
                    return "<err>";
                }
                std::string indices;
                for (uint32_t i = 0u; i < count; ++i) {
                    if (i > 0u) indices += ",";
                    indices += std::to_string(cur.readOpnd());
                }
                if (cur.failed) return "<err>";
                std::string const comp = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                return "Extract:" + std::string(precShortName(prec)) + "(" + comp + ", [" +
                        indices + "])";
            }
            case filair::IrOp::ExprInsert: {
                uint32_t const tag = cur.readTag();
                uint32_t const count = cur.readOpnd();
                if (cur.failed || count == 0u || count > 8u) {
                    cur.failed = true;
                    recordError("invalid ExprInsert index count");
                    return "<err>";
                }
                std::string indices;
                for (uint32_t i = 0u; i < count; ++i) {
                    if (i > 0u) indices += ",";
                    indices += std::to_string(cur.readOpnd());
                }
                if (cur.failed) return "<err>";
                std::string const val = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                std::string const comp = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                return "Insert<" + formatTag(tag) + ">(" + comp + ", [" + indices + "] = " +
                        val + ")";
            }
            case filair::IrOp::ExprSwizzle: {
                uint32_t const lf = cur.readOpnd();
                uint32_t const len = lf & 0x07u;
                uint32_t const prec = (lf >> 3u) & 0x03u;
                bool const sameVec = (lf & 0x20u) != 0u;
                if (cur.failed || len == 0u || len > 4u) {
                    cur.failed = true;
                    recordError("invalid ExprSwizzle length");
                    return "<err>";
                }
                static constexpr char XYZW[4] = { 'x', 'y', 'z', 'w' };
                if (sameVec) {
                    uint32_t const mask = cur.readOpnd();
                    if (cur.failed) return "<err>";
                    std::string const v1 = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                    std::string swz;
                    for (uint32_t i = 0u; i < len; ++i) {
                        swz.push_back(XYZW[(mask >> (i * 2u)) & 3u]);
                    }
                    return "(" + v1 + ")." + swz + ":" + precShortName(prec);
                }
                std::string comps;
                for (uint32_t i = 0u; i < len; ++i) {
                    if (i > 0u) comps += ",";
                    uint32_t const idx = cur.readOpnd();
                    comps += (idx == 0xFFFFFFFFu) ? "undef" : std::to_string(idx);
                }
                if (cur.failed) return "<err>";
                std::string const v1 = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                std::string const v2 = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                return "Shuffle:" + std::string(precShortName(prec)) + "(" + v1 + ", " + v2 +
                        ", [" + comps + "])";
            }
            case filair::IrOp::ExprVecDynExtract: {
                uint32_t const prec = cur.readOpnd();
                if (cur.failed) return "<err>";
                std::string const vec = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                std::string const idx = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                return "VecDynExtract:" + std::string(precShortName(prec)) + "(" + vec + ", " +
                        idx + ")";
            }
            case filair::IrOp::ExprVecDynInsert: {
                uint32_t const prec = cur.readOpnd();
                if (cur.failed) return "<err>";
                std::string const vec = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                std::string const val = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                std::string const idx = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                return "VecDynInsert:" + std::string(precShortName(prec)) + "(" + vec + ", [" +
                        idx + "] = " + val + ")";
            }
            case filair::IrOp::ExprSpvUnary: {
                uint32_t const raw = cur.readOpnd();
                uint32_t const subOp = raw >> 2u;
                uint32_t const prec = raw & 3u;
                if (cur.failed || subOp >= filair::UOP_COUNT) {
                    cur.failed = true;
                    recordError("invalid unary sub-opcode " + std::to_string(subOp));
                    return "<err>";
                }
                std::string s = UNARY_OP_NAMES[subOp];
                if (filair::opNeedsExplicitTag(op, subOp)) {
                    uint32_t const tag = cur.readTag();
                    if (cur.failed) return "<err>";
                    s += "<" + formatTag(tag) + ">";
                } else {
                    s += ":";
                    s += precShortName(prec);
                }
                s += "(" + decodeExpr(cur, letDepth, exprDepth + 1u, outCallees) + ")";
                return s;
            }
            case filair::IrOp::ExprSpvBinary: {
                uint32_t const raw = cur.readOpnd();
                uint32_t const subOp = raw >> 2u;
                uint32_t const prec = raw & 3u;
                if (cur.failed || subOp >= filair::BOP_COUNT) {
                    cur.failed = true;
                    recordError("invalid binary sub-opcode " + std::to_string(subOp));
                    return "<err>";
                }
                std::string s = BINARY_OP_NAMES[subOp];
                if (filair::opNeedsExplicitTag(op, subOp)) {
                    uint32_t const tag = cur.readTag();
                    if (cur.failed) return "<err>";
                    s += "<" + formatTag(tag) + ">";
                } else {
                    s += ":";
                    s += precShortName(prec);
                }
                std::string const a = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                std::string const b = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                return s + "(" + a + ", " + b + ")";
            }
            case filair::IrOp::ExprSelect: {
                uint32_t const tag = cur.readTag();
                if (cur.failed) return "<err>";
                std::string const cond = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                std::string const tVal = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                std::string const fVal = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                return "Select<" + formatTag(tag) + ">(" + cond + ", " + tVal + ", " + fVal + ")";
            }
            case filair::IrOp::ExprExtInst: {
                uint32_t const raw = cur.readOpnd();
                uint32_t const subOp = raw >> 2u;
                uint32_t const prec = raw & 3u;
                if (cur.failed || subOp >= filair::EOP_COUNT) {
                    cur.failed = true;
                    recordError("invalid extended sub-opcode " + std::to_string(subOp));
                    return "<err>";
                }
                std::string s = std::string("ext.") + EXT_OP_NAMES[subOp];
                if (filair::opNeedsExplicitTag(op, subOp)) {
                    uint32_t const tag = cur.readTag();
                    if (cur.failed) return "<err>";
                    s += "<" + formatTag(tag) + ">";
                } else {
                    s += ":";
                    s += precShortName(prec);
                }
                uint8_t const arity = filair::kExtOpTable[subOp].arity;
                s += "(";
                for (uint8_t i = 0u; i < arity; ++i) {
                    if (i > 0u) s += ", ";
                    s += decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                    if (cur.failed) return "<err>";
                }
                s += ")";
                return s;
            }
            case filair::IrOp::ExprTexOp: {
                uint32_t const tag = cur.readTag();
                uint32_t const imgOp = cur.readOpnd();
                uint32_t const imgMask = cur.readOpnd();
                uint32_t const samplerRef = cur.readOpnd();
                uint32_t const imgTypeId = cur.readOpnd();
                uint32_t const extraCnt = cur.readOpnd();
                if (cur.failed || extraCnt > 8u) {
                    cur.failed = true;
                    recordError("malformed ExprTexOp operands");
                    return "<err>";
                }
                validateImageTypeId(imgTypeId);
                std::string s = "Tex." + spvOpName(imgOp) + "<" + formatTag(tag) + ">(" +
                        checkedSamplerRef(samplerRef) + ", imgTy=t" +
                        std::to_string(imgTypeId) + ", coord=" +
                        decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                if (texOpHasDrefOrGather(imgOp)) {
                    s += (spv::Op(imgOp) == spv::Op::OpImageGather) ? ", comp=" : ", dref=";
                    s += decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                }
                if (imgMask != 0u) {
                    s += ", mask=" + formatImageOperands(imgMask);
                }
                for (uint32_t i = 0u; i < extraCnt; ++i) {
                    s += ", " + decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                    if (cur.failed) return "<err>";
                }
                s += ")";
                return s;
            }
            case filair::IrOp::ExprImageQuery: {
                uint32_t const tag = cur.readTag();
                uint32_t const queryOp = cur.readOpnd();
                uint32_t const samplerRef = cur.readOpnd();
                uint32_t const imgTypeId = cur.readOpnd();
                uint32_t const hasArg = cur.readOpnd();
                if (cur.failed || hasArg > 1u) {
                    cur.failed = true;
                    recordError("malformed ExprImageQuery operands");
                    return "<err>";
                }
                validateImageTypeId(imgTypeId);
                std::string s = "Img." + spvOpName(queryOp) + "<" + formatTag(tag) + ">(" +
                        checkedSamplerRef(samplerRef) + ", imgTy=t" +
                        std::to_string(imgTypeId);
                if (hasArg == 1u) {
                    s += ", " + decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                }
                s += ")";
                return s;
            }
            case filair::IrOp::ExprClipSpaceFixup: {
                uint32_t const uboPlus1 = cur.readOpnd();
                uint32_t const fieldIdx = cur.readOpnd();
                if (cur.failed) return "<err>";
                std::string const pos = decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                if (uboPlus1 == 0u) {
                    return "ClipSpaceFixup(identity, " + pos + ")";
                }
                return "ClipSpaceFixup(" + checkedGlobalRef(uboPlus1 - 1u) + "._f" +
                        std::to_string(fieldIdx) + ", " + pos + ")";
            }
            case filair::IrOp::ExprAtomicChainGlobal: {
                uint32_t const tag = cur.readTag();
                uint32_t const atomicOp = cur.readOpnd();
                uint32_t const memScope = cur.readOpnd();
                uint32_t const memSem = cur.readOpnd();
                uint32_t const globId = cur.readOpnd();
                uint32_t const nChain = cur.readOpnd();
                uint32_t const nVals = cur.readOpnd();
                if (cur.failed || nChain > MAX_CHAIN_INDICES || nVals > 8u) {
                    cur.failed = true;
                    recordError("malformed ExprAtomicChainGlobal operands");
                    return "<err>";
                }
                std::string s = "Atomic<" + formatTag(tag) + ">(op=" + std::to_string(atomicOp) +
                        ", scope=" + std::to_string(memScope) +
                        ", sem=" + std::to_string(memSem) + ", " + checkedGlobalRef(globId);
                for (uint32_t i = 0u; i < nChain; ++i) {
                    s += "[" + decodeExpr(cur, letDepth, exprDepth + 1u, outCallees) + "]";
                    if (cur.failed) return "<err>";
                }
                for (uint32_t i = 0u; i < nVals; ++i) {
                    s += ", " + decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                    if (cur.failed) return "<err>";
                }
                s += ")";
                return s;
            }
            case filair::IrOp::ExprAtomicImage: {
                uint32_t const tag = cur.readTag();
                uint32_t const atomicOp = cur.readOpnd();
                uint32_t const memScope = cur.readOpnd();
                uint32_t const memSem = cur.readOpnd();
                uint32_t const imgGlobId = cur.readOpnd();
                uint32_t const nVals = cur.readOpnd();
                if (cur.failed || nVals > 8u) {
                    cur.failed = true;
                    recordError("malformed ExprAtomicImage operands");
                    return "<err>";
                }
                std::string s = "AtomicImage<" + formatTag(tag) + ">(op=" +
                        std::to_string(atomicOp) + ", scope=" + std::to_string(memScope) +
                        ", sem=" + std::to_string(memSem) + ", " +
                        checkedGlobalRef(imgGlobId) + ", coord=" +
                        decodeExpr(cur, letDepth, exprDepth + 1u, outCallees) + ", sample=" +
                        decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                for (uint32_t i = 0u; i < nVals; ++i) {
                    s += ", " + decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                    if (cur.failed) return "<err>";
                }
                s += ")";
                return s;
            }
            case filair::IrOp::ExprArrayLength: {
                uint32_t const globId = cur.readOpnd();
                uint32_t const memberIdx = cur.readOpnd();
                if (cur.failed) return "<err>";
                return "ArrayLength(" + checkedGlobalRef(globId) + ", _f" +
                        std::to_string(memberIdx) + ")";
            }
            case filair::IrOp::ExprSubgroupOp: {
                uint32_t const tag = cur.readTag();
                uint32_t const groupOp = cur.readOpnd();
                uint32_t const execScope = cur.readOpnd();
                uint32_t const operation = cur.readOpnd();
                uint32_t const argCnt = cur.readOpnd();
                if (cur.failed || argCnt > static_cast<size_t>(cur.opEnd - cur.opP)) {
                    cur.failed = true;
                    recordError("malformed ExprSubgroupOp operands");
                    return "<err>";
                }
                std::string s = "Subgroup<" + formatTag(tag) + ">(op=" + std::to_string(groupOp) +
                        ", scope=" + std::to_string(execScope) +
                        ", groupOp=" + std::to_string(operation);
                for (uint32_t i = 0u; i < argCnt; ++i) {
                    s += ", " + decodeExpr(cur, letDepth, exprDepth + 1u, outCallees);
                    if (cur.failed) return "<err>";
                }
                s += ")";
                return s;
            }
            case filair::IrOp::ExprCall:
                if (!pkg.hasFuncExt()) {
                    recordError("ExprCall encountered without HDR_HAS_FUNC_EXT");
                }
                return "call " + decodeCall(cur, letDepth, exprDepth, /*isExpr=*/true, outCallees);
            default:
                cur.failed = true;
                recordError("unexpected opcode " + std::to_string(unsigned(op)) +
                        " in expression context");
                return "<bad-op:" + std::to_string(unsigned(op)) + ">";
        }
    }

    void walkBlock(uint32_t blockId, uint32_t indent, uint32_t letDepth, bool emit,
            std::vector<uint16_t>* outCallees) {
        if (blockId >= pkg.blockCount()) {
            recordError("block ID " + std::to_string(blockId) + " out of range");
            if (emit) {
                out << makeIndent(indent) << "<invalid-block:b" << blockId << ">\n";
            }
            return;
        }
        if (activeBlocks.size() >= MAX_BLOCK_DEPTH) {
            recordError("block nesting depth exceeded limit at b" + std::to_string(blockId));
            if (emit) {
                out << makeIndent(indent) << "<block-depth-limit:b" << blockId << ">\n";
            }
            return;
        }
        if (std::find(activeBlocks.begin(), activeBlocks.end(), blockId) != activeBlocks.end()) {
            recordError("cycle detected in block graph at b" + std::to_string(blockId));
            if (emit) {
                out << makeIndent(indent) << "<block-cycle:b" << blockId << ">\n";
            }
            return;
        }
        if (++blockVisits > MAX_BLOCK_VISITS) {
            recordError("block visit budget exceeded");
            if (emit) {
                out << makeIndent(indent) << "<block-budget>\n";
            }
            return;
        }

        activeBlocks.push_back(blockId);
        BlockCursor cur = makeBlockCursor(pkg, blockId);
        while (cur.opP < cur.opEnd && !cur.failed) {
            filair::IrOp const op = filair::IrOp(*cur.opP++);
            std::string const pad = emit ? makeIndent(indent) : std::string();
            switch (op) {
                case filair::IrOp::StmtStoreLocal: {
                    uint32_t const lv = cur.readOpnd();
                    if (cur.failed) break;
                    std::string const lhs = formatLocalRef(lv);
                    std::string const val = decodeExpr(cur, letDepth, 0u, outCallees);
                    if (emit && !cur.failed) {
                        out << pad << lhs << " = " << val << ";\n";
                    }
                    break;
                }
                case filair::IrOp::StmtStoreGlobal: {
                    uint32_t const gid = cur.readOpnd();
                    if (cur.failed) break;
                    std::string const lhs = checkedGlobalRef(gid);
                    std::string const val = decodeExpr(cur, letDepth, 0u, outCallees);
                    if (emit && !cur.failed) {
                        out << pad << lhs << " = " << val << ";\n";
                    }
                    break;
                }
                case filair::IrOp::StmtStoreChainLocal:
                case filair::IrOp::StmtStoreChainGlobal: {
                    uint32_t const baseId = cur.readOpnd();
                    uint32_t const count = cur.readOpnd();
                    if (cur.failed || count > MAX_CHAIN_INDICES) {
                        cur.failed = true;
                        recordError("malformed store access chain in b" + std::to_string(blockId));
                        break;
                    }
                    std::string lhs = (op == filair::IrOp::StmtStoreChainLocal)
                            ? formatLocalRef(baseId)
                            : checkedGlobalRef(baseId);
                    for (uint32_t i = 0u; i < count; ++i) {
                        lhs += "[" + decodeExpr(cur, letDepth, 0u, outCallees) + "]";
                        if (cur.failed) break;
                    }
                    if (cur.failed) break;
                    std::string const val = decodeExpr(cur, letDepth, 0u, outCallees);
                    if (emit && !cur.failed) {
                        out << pad << lhs << " = " << val << ";\n";
                    }
                    break;
                }
                case filair::IrOp::StmtIfElse: {
                    uint32_t const thenPlus1 = cur.readOpnd();
                    uint32_t const elsePlus1 = cur.readOpnd();
                    if (cur.failed) break;
                    std::string const cond = decodeExpr(cur, letDepth, 0u, outCallees);
                    if (cur.failed) break;
                    if (emit) {
                        out << pad << "if (" << cond << ") { // b";
                        if (thenPlus1 != 0u) {
                            out << (thenPlus1 - 1u);
                        } else {
                            out << "none";
                        }
                        out << "\n";
                    }
                    if (thenPlus1 != 0u) {
                        walkBlock(thenPlus1 - 1u, indent + 1u, letDepth, emit, outCallees);
                    }
                    if (elsePlus1 != 0u) {
                        if (emit) {
                            out << pad << "} else { // b" << (elsePlus1 - 1u) << "\n";
                        }
                        walkBlock(elsePlus1 - 1u, indent + 1u, letDepth, emit, outCallees);
                    }
                    if (emit) {
                        out << pad << "}\n";
                    }
                    break;
                }
                case filair::IrOp::StmtLoop: {
                    uint32_t const bodyId = cur.readOpnd();
                    uint32_t const contPlus1 = cur.readOpnd();
                    uint32_t const flags = cur.readOpnd();
                    if (cur.failed) break;
                    if (emit) {
                        out << pad << "loop (flags=" << formatHex(flags, 2);
                        if (flags & 1u) out << ", pureStores";
                        if (flags & 2u) out << ", bodyHasContinue";
                        out << ") { // b" << bodyId << "\n";
                    }
                    walkBlock(bodyId, indent + 1u, letDepth, emit, outCallees);
                    if (contPlus1 != 0u) {
                        if (emit) {
                            out << pad << "} continue { // b" << (contPlus1 - 1u) << "\n";
                        }
                        walkBlock(contPlus1 - 1u, indent + 1u, letDepth, emit, outCallees);
                    }
                    if (emit) {
                        out << pad << "}\n";
                    }
                    break;
                }
                case filair::IrOp::StmtSwitch: {
                    uint32_t const defaultPlus1 = cur.readOpnd();
                    uint32_t const caseCount = cur.readOpnd();
                    if (cur.failed || caseCount > MAX_SWITCH_CASES ||
                            caseCount > static_cast<size_t>(cur.opndEnd - cur.opndP) / 2u) {
                        cur.failed = true;
                        recordError("invalid StmtSwitch case count in b" + std::to_string(blockId));
                        break;
                    }
                    struct SwitchCase {
                        int32_t value;
                        uint32_t blockPlus1;
                    };
                    std::vector<SwitchCase> cases;
                    cases.reserve(caseCount);
                    for (uint32_t i = 0u; i < caseCount; ++i) {
                        int32_t const value = cur.readSignedOpnd();
                        uint32_t const targetPlus1 = cur.readOpnd();
                        if (cur.failed) break;
                        cases.push_back({ value, targetPlus1 });
                    }
                    if (cur.failed) break;
                    std::string const sel = decodeExpr(cur, letDepth, 0u, outCallees);
                    if (cur.failed) break;
                    if (emit) {
                        out << pad << "switch (" << sel << ") {\n";
                    }
                    for (const SwitchCase& sc : cases) {
                        if (emit) {
                            out << makeIndent(indent + 1u) << "case " << sc.value << ": // b";
                            if (sc.blockPlus1 != 0u) {
                                out << (sc.blockPlus1 - 1u);
                            } else {
                                out << "none";
                            }
                            out << "\n";
                        }
                        if (sc.blockPlus1 != 0u) {
                            walkBlock(sc.blockPlus1 - 1u, indent + 2u, letDepth, emit, outCallees);
                        }
                    }
                    if (defaultPlus1 != 0u) {
                        if (emit) {
                            out << makeIndent(indent + 1u) << "default: // b"
                                << (defaultPlus1 - 1u) << "\n";
                        }
                        walkBlock(defaultPlus1 - 1u, indent + 2u, letDepth, emit, outCallees);
                    }
                    if (emit) {
                        out << pad << "}\n";
                    }
                    break;
                }
                case filair::IrOp::StmtBreak:
                    if (emit) out << pad << "break;\n";
                    break;
                case filair::IrOp::StmtContinue:
                    if (emit) out << pad << "continue;\n";
                    break;
                case filair::IrOp::StmtReturn:
                    if (emit) out << pad << "return;\n";
                    break;
                case filair::IrOp::StmtReturnVal: {
                    std::string const val = decodeExpr(cur, letDepth, 0u, outCallees);
                    if (emit && !cur.failed) {
                        out << pad << "return " << val << ";\n";
                    }
                    break;
                }
                case filair::IrOp::StmtDiscard:
                    if (emit) out << pad << "discard;\n";
                    break;
                case filair::IrOp::StmtLet: {
                    std::string const rhs = decodeExpr(cur, letDepth, 0u, outCallees);
                    if (!cur.failed) {
                        if (emit) {
                            out << pad << "let %" << letDepth << " = " << rhs << ";\n";
                        }
                        ++letDepth;
                    }
                    break;
                }
                case filair::IrOp::StmtImageStore: {
                    uint32_t const imgGlobId = cur.readOpnd();
                    uint32_t const imgMask = cur.readOpnd();
                    uint32_t const extraCnt = cur.readOpnd();
                    if (cur.failed || extraCnt > 8u) {
                        cur.failed = true;
                        recordError("malformed StmtImageStore in b" + std::to_string(blockId));
                        break;
                    }
                    std::string const imgRef = checkedGlobalRef(imgGlobId);
                    std::string const coord = decodeExpr(cur, letDepth, 0u, outCallees);
                    std::string const texel = decodeExpr(cur, letDepth, 0u, outCallees);
                    std::string extras;
                    if (imgMask != 0u) {
                        extras += ", mask=" + formatImageOperands(imgMask);
                    }
                    for (uint32_t i = 0u; i < extraCnt; ++i) {
                        extras += ", " + decodeExpr(cur, letDepth, 0u, outCallees);
                        if (cur.failed) break;
                    }
                    if (emit && !cur.failed) {
                        out << pad << "ImageStore(" << imgRef
                            << ", coord=" << coord << ", texel=" << texel << extras << ");\n";
                    }
                    break;
                }
                case filair::IrOp::StmtControlBarrier: {
                    uint32_t const execScope = cur.readOpnd();
                    uint32_t const memScope = cur.readOpnd();
                    uint32_t const memSem = cur.readOpnd();
                    if (emit && !cur.failed) {
                        out << pad << "ControlBarrier(exec=" << execScope
                            << ", mem=" << memScope << ", sem=" << memSem << ");\n";
                    }
                    break;
                }
                case filair::IrOp::StmtMemoryBarrier: {
                    uint32_t const memScope = cur.readOpnd();
                    uint32_t const memSem = cur.readOpnd();
                    if (emit && !cur.failed) {
                        out << pad << "MemoryBarrier(mem=" << memScope
                            << ", sem=" << memSem << ");\n";
                    }
                    break;
                }
                case filair::IrOp::StmtCall: {
                    if (!pkg.hasFuncExt()) {
                        recordError("StmtCall encountered without HDR_HAS_FUNC_EXT");
                    }
                    std::string const callStr =
                            decodeCall(cur, letDepth, 0u, /*isExpr=*/false, outCallees);
                    if (emit && !cur.failed) {
                        out << pad << "call " << callStr << ";\n";
                    }
                    break;
                }
                default:
                    cur.failed = true;
                    recordError("unexpected statement opcode " + std::to_string(unsigned(op)) +
                            " in b" + std::to_string(blockId));
                    break;
            }
        }
        if (cur.failed) {
            recordError("truncated or malformed bytecode in b" + std::to_string(blockId));
            if (emit) {
                out << makeIndent(indent) << "<error in b" << blockId << ">\n";
            }
        } else if (cur.tagP != cur.tagEnd || cur.opndP != cur.opndEnd) {
            recordError("trailing stream bytes in b" + std::to_string(blockId));
        }
        activeBlocks.pop_back();
    }

    // Collects non-entry helper functions transitively called from rootFuncId in post-order.
    std::vector<uint16_t> collectHelpers(uint16_t rootFuncId) {
        std::vector<uint16_t> postOrder;
        if (!pkg.hasFuncExt() || rootFuncId >= pkg.uniqueFuncCount()) {
            return postOrder;
        }
        if (calleesScanned.size() != pkg.uniqueFuncCount()) {
            calleesScanned.assign(pkg.uniqueFuncCount(), 0u);
            directCalleesCache.assign(pkg.uniqueFuncCount(), {});
            reportedCycleFuncs.assign(pkg.uniqueFuncCount(), 0u);
        }
        std::vector<uint8_t> state(pkg.uniqueFuncCount(), 0u); // 0=unvisited, 1=visiting, 2=done
        struct Frame {
            uint16_t funcId;
            size_t cursor = 0u;
        };
        auto ensureDirectCallees = [&](uint16_t fid) -> const std::vector<uint16_t>& {
            if (calleesScanned[fid] != 0u) {
                return directCalleesCache[fid];
            }
            calleesScanned[fid] = 1u;
            filair::FuncRecord const& fn = pkg.func(fid);
            if ((fn.funcFlags & filair::FUNC_EXTERNAL_IMPORT) != 0u) {
                return directCalleesCache[fid];
            }
            std::vector<uint16_t> callees;
            bool const prevSuppress = suppressErrors;
            suppressErrors = true;
            curFuncParamCount = fn.paramCount;
            curFuncLocalVarCount = fn.localVarCount;
            blockVisits = 0u;
            exprVisits = 0u;
            activeBlocks.clear();
            walkBlock(fn.rootBlockId, 0u, 0u, /*emit=*/false, &callees);
            suppressErrors = prevSuppress;
            std::vector<uint16_t>& unique = directCalleesCache[fid];
            for (uint16_t callee : callees) {
                if (std::find(unique.begin(), unique.end(), callee) == unique.end()) {
                    unique.push_back(callee);
                }
            }
            return unique;
        };

        std::vector<Frame> stack;
        state[rootFuncId] = 1u;
        (void)ensureDirectCallees(rootFuncId);
        stack.push_back({ rootFuncId, 0u });
        while (!stack.empty()) {
            Frame& top = stack.back();
            std::vector<uint16_t> const& callees = directCalleesCache[top.funcId];
            if (top.cursor < callees.size()) {
                uint16_t const callee = callees[top.cursor++];
                if (state[callee] == 1u) {
                    if (reportedCycleFuncs[callee] == 0u) {
                        reportedCycleFuncs[callee] = 1u;
                        recordError("call graph cycle involving fn" + std::to_string(callee));
                    }
                    continue;
                }
                if (state[callee] == 0u) {
                    if (postOrder.size() + stack.size() >= MAX_REACHABLE_FUNCS) {
                        recordError("reachable helper function limit exceeded");
                        break;
                    }
                    state[callee] = 1u;
                    (void)ensureDirectCallees(callee);
                    stack.push_back({ callee, 0u });
                }
            } else {
                uint16_t const finished = top.funcId;
                state[finished] = 2u;
                stack.pop_back();
                if (finished != rootFuncId) {
                    postOrder.push_back(finished);
                }
            }
        }
        return postOrder;
    }

    void printFunction(uint16_t funcId) {
        filair::FuncRecord const& fn = pkg.func(funcId);
        uint32_t const lvStart = pkg.funcLocalVarStart(funcId);
        std::string const flagsStr = formatFuncFlags(fn.funcFlags);

        out << "func fn" << funcId << "(";
        for (uint32_t p = 0u; p < fn.paramCount; ++p) {
            if (p > 0u) out << ", ";
            filair::LocalVarDecl const& lvd = pkg.localVar(lvStart + p);
            out << localVarFlagName(lvd.flags) << " l" << p << ": "
                << formatTypeRef(pkg, lvd.valueTypeId) << ":" << precShortName(lvd.precClass);
        }
        out << ") -> " << formatTypeRef(pkg, fn.retTypeId);
        if (fn.retTypeId != filair::TYPE_VOID) {
            out << ":" << precShortName(uint32_t(fn.retPrec()));
        }
        if (!flagsStr.empty()) {
            out << " [" << flagsStr << "]";
        }
        out << " // hash=" << formatHex(fn.contentHash32, 8);
        if (fn.funcFlags & filair::FUNC_EXTERNAL_IMPORT) {
            out << " importId=" << fn.rootBlockId << "\n\n";
            return;
        }
        out << " root=b" << fn.rootBlockId << "\n";

        if (const filair::FuncExtMeta* ext = pkg.funcExt(funcId)) {
            if (ext->ifaceCount > 0u) {
                out << "  // ext.iface (" << ext->ifaceCount << "): ";
                for (uint32_t i = 0u; i < ext->ifaceCount; ++i) {
                    if (i > 0u) out << ", ";
                    out << formatGlobalRef(pkg, pkg.ifaceGlobalId(ext->ifaceStart + i));
                }
                out << "\n";
            }
        }

        out << "{\n";
        for (uint32_t i = fn.paramCount; i < fn.localVarCount; ++i) {
            filair::LocalVarDecl const& lvd = pkg.localVar(lvStart + i);
            out << "  var l" << i << ": " << formatTypeRef(pkg, lvd.valueTypeId) << ":"
                << precShortName(lvd.precClass);
            if (lvd.flags != filair::LVF_LOCAL) {
                out << " [" << localVarFlagName(lvd.flags) << "]";
            }
            out << ";\n";
        }
        curFuncParamCount = fn.paramCount;
        curFuncLocalVarCount = fn.localVarCount;
        blockVisits = 0u;
        exprVisits = 0u;
        activeBlocks.clear();
        walkBlock(fn.rootBlockId, 1u, 0u, /*emit=*/true, nullptr);
        out << "}\n\n";
    }
};

void printMslSidebandTable(std::ostream& out, const UirPackageInfo& info) {
    filair::UirPackageView const& pkg = info.view;
    out << "Metal Sideband (MAT_UIRS): ";
    if (!info.hasSideband) {
        out << "absent\n\n";
        return;
    }
    out << info.rawSidebandSize << " bytes (padding=" << info.sidebandPaddingBytes
        << ", profiles=" << pkg.mslProfileCount()
        << ", descriptors=" << pkg.mslDescCount() << ")\n";
    const filair::MslSidebandDesc* const descs = pkg.mslDescs();
    auto printSlice = [&](uint16_t start, uint16_t count) {
        for (uint32_t i = 0u; i < count; ++i) {
            filair::MslSidebandDesc const& d = descs[start + i];
            uint8_t const kind = uint8_t(d.kindAndFlags & 0x1Fu);
            uint8_t const fmt = uint8_t((d.kindAndFlags >> 5u) & 0x03u);
            bool const dyn = (d.kindAndFlags & 0x80u) != 0u;
            uint8_t const dynSlotPlus1 = uint8_t((d.stageMask >> 2u) & 0x03u);
            std::string stages;
            if (d.stageMask & 0x01u) appendFlag(stages, "vs");
            if (d.stageMask & 0x02u) appendFlag(stages, "fs");
            if (d.stageMask & 0x10u) appendFlag(stages, "cs");
            out << "    set=" << unsigned(d.set)
                << " binding=" << unsigned(d.binding)
                << " stages=" << (stages.empty() ? "none" : stages)
                << " kind=" << mslDescKindName(kind)
                << " fmt=" << mslDescFmtName(fmt);
            if (dyn) {
                out << " dynOffset(slot=" << (dynSlotPlus1 > 0u ? dynSlotPlus1 - 1u : 0u) << ")";
            }
            if (d.nameStrId != 0u) {
                out << " name=\"" << pkg.getString(d.nameStrId) << "\"";
            }
            if (d.typeNameStrId != 0u) {
                out << " type=\"" << pkg.getString(d.typeNameStrId) << "\"";
            }
            out << "\n";
        }
    };
    if (pkg.mslProfileCount() == 0u && pkg.mslDescCount() > 0u) {
        out << "  unprofiled fallback (start=0, count=" << pkg.mslDescCount() << "):\n";
        printSlice(0u, uint16_t(pkg.mslDescCount()));
    } else {
        for (uint32_t p = 0u; p < pkg.mslProfileCount(); ++p) {
            filair::MslProfileSlice const slice = pkg.mslProfile(p);
            out << "  profile " << p << " (start=" << slice.start << ", count=" << slice.count
                << "):\n";
            printSlice(slice.start, slice.count);
        }
    }
    out << "\n";
}

void printEntryMetadata(std::ostream& out, const UirPackageInfo& info,
        filament::MaterialDomain domain, uint32_t index,
        const std::vector<uint16_t>* helpers, IrDumper* dumper) {
    filair::UirPackageView const& pkg = info.view;
    filair::EntryRecord const& e = pkg.entry(index);
    uint8_t const apiBits = uint8_t(e.supportedApiMask & 0x0Fu);
    uint8_t const mslProfile = uint8_t((e.supportedApiMask >> 4u) & 0x0Fu);
    std::string const variantLabel = formatVariantLabel(filament::Variant(e.variant), domain);
    out << "entry #" << index << ": "
        << uirShaderModelName(e.shaderModel) << " "
        << uirStageName(e.stage) << " "
        << formatHex(e.variant, 2);
    if (!variantLabel.empty()) {
        out << " (" << variantLabel << ")";
    }
    out << " root=fn" << e.rootFuncId
        << " apis=" << formatCompactApiMask(apiBits)
        << " mslProfile=" << unsigned(mslProfile);
    if (info.hasSideband && (apiBits & filair::API_METAL) != 0u &&
            mslProfile >= pkg.mslProfileCount()) {
        out << "(fallback)";
    }
    out << " hash=" << formatHex(e.contentHash32, 8) << "\n";
    out << "  features: " << formatHex(e.featureFlags, 8)
        << " (" << formatFeatureFlags(e.featureFlags) << ")\n";
    if (e.stage == 2u) {
        uint32_t groupSize[3] = {};
        filair::RehydrateOptions const defaultOpts;
        if (pkg.getComputeGroupSize(index, defaultOpts, groupSize)) {
            out << "  local_size: (" << groupSize[0] << ", " << groupSize[1] << ", "
                << groupSize[2] << ")\n";
        }
    }
    out << "  interface (" << e.ifaceCount << "):";
    if (e.ifaceCount == 0u) {
        out << " none\n";
    } else {
        out << "\n";
        for (uint32_t i = 0u; i < e.ifaceCount; ++i) {
            out << "    " << formatGlobalDecl(pkg, pkg.ifaceGlobalId(e.ifaceStart + i)) << "\n";
        }
    }
    out << "  specConsts (" << e.specConstCount << ", start=" << e.specConstStart << "):";
    if (e.specConstCount == 0u) {
        out << " none\n";
    } else {
        out << "\n";
        for (uint32_t i = 0u; i < e.specConstCount; ++i) {
            uint16_t const cid = pkg.entrySpecConstId(e, i);
            if (cid == filair::kInvalidConstId) {
                out << "    [" << i << "] <INVALID>\n";
                if (dumper != nullptr) {
                    dumper->recordError("entry #" + std::to_string(index) + " specConst[" +
                            std::to_string(i) + "] is invalid or out of range");
                }
            } else {
                filair::ConstRecord const& cr = pkg.constant(cid);
                out << "    c" << cid << ": " << formatTypeRef(pkg, cr.typeId) << " "
                    << formatConstValue(pkg, cid) << "\n";
            }
        }
    }
    if (helpers != nullptr && pkg.hasFuncExt()) {
        out << "  helpers (" << helpers->size() << "):";
        if (helpers->empty()) {
            out << " none\n";
        } else {
            for (size_t i = 0u; i < helpers->size(); ++i) {
                out << (i == 0u ? " fn" : ", fn") << (*helpers)[i];
            }
            out << "\n";
        }
    }
}

void printPools(std::ostream& out, const filair::UirPackageView& pkg) {
    filair::UirHeader const* const hdr = pkg.header();
    out << "Types (logical 0.." << (hdr->typeCount - 1u) << "):\n";
    for (uint32_t id = filair::kSharedTypeBase; id < hdr->typeCount; ++id) {
        uint16_t const tid = uint16_t(id);
        if (!pkg.isTypePresent(tid)) {
            continue;
        }
        filair::TypeRecord const& tr = pkg.type(tid);
        out << "  t" << tid << (tid < filair::kMaterialTypeBase ? " [shared] " : " [mat] ")
            << formatTypeRef(pkg, tid);
        if (filair::TypeKind(tr.kind) == filair::TypeKind::Struct) {
            std::string flags;
            if (tr.flags & filair::TF_IS_BLOCK)         appendFlag(flags, "block");
            if (tr.flags & filair::TF_HAS_HIGHP_MEMBER) appendFlag(flags, "highp");
            if (tr.flags & filair::TF_STD430)           appendFlag(flags, "std430");
            if (!flags.empty()) {
                out << " [" << flags << "]";
            }
            out << " {\n";
            for (uint32_t f = 0u; f < tr.rowsOrFmt; ++f) {
                filair::StructFieldRecord const& fld = pkg.field(tr.subTypeId + f);
                out << "    _f" << f << ": " << formatTypeRef(pkg, fld.fieldTypeId);
                if (fld.byteOffset != 0xFFFFu) {
                    out << " @offset(" << fld.byteOffset << ")";
                }
                if (fld.stride != 0u) {
                    out << " strideOrName=" << fld.stride;
                }
                std::string const fflags = formatFieldFlags(fld.flags);
                if (!fflags.empty()) {
                    out << " [" << fflags << "]";
                }
                out << "\n";
            }
            out << "  }\n";
        } else {
            out << "\n";
        }
    }
    out << "\nConstants (stored " << (hdr->constCount - filair::kBuiltinConstCount) << "):\n";
    for (uint32_t id = filair::kBuiltinConstCount; id < hdr->constCount; ++id) {
        uint16_t const cid = uint16_t(id);
        filair::ConstRecord const& cr = pkg.constant(cid);
        out << "  c" << cid << ": " << formatTypeRef(pkg, cr.typeId) << " = "
            << formatConstValue(pkg, cid) << "\n";
    }
    out << "\nGlobals (logical 0.." << (hdr->globalCount - 1u) << "):\n";
    for (uint32_t id = 0u; id < hdr->globalCount; ++id) {
        uint16_t const gid = uint16_t(id);
        if (!pkg.isGlobalPresent(gid)) {
            continue;
        }
        out << "  " << formatGlobalDecl(pkg, gid) << "\n";
    }
    out << "\n";
}

bool isValidDecimalFloatLiteral(std::string const& text) noexcept {
    size_t i = 0u;
    size_t const n = text.size();
    if (i < n && (text[i] == '+' || text[i] == '-')) {
        ++i;
    }
    size_t intDigits = 0u;
    while (i < n && text[i] >= '0' && text[i] <= '9') {
        ++intDigits;
        ++i;
    }
    size_t fracDigits = 0u;
    if (i < n && text[i] == '.') {
        ++i;
        while (i < n && text[i] >= '0' && text[i] <= '9') {
            ++fracDigits;
            ++i;
        }
    }
    if (intDigits + fracDigits == 0u) {
        return false;
    }
    if (i < n && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        if (i < n && (text[i] == '+' || text[i] == '-')) {
            ++i;
        }
        size_t expDigits = 0u;
        while (i < n && text[i] >= '0' && text[i] <= '9') {
            ++expDigits;
            ++i;
        }
        if (expDigits == 0u) {
            return false;
        }
    }
    return i == n;
}

bool hasNonZeroSignificandDigit(std::string const& text) noexcept {
    for (char const ch : text) {
        if (ch == 'e' || ch == 'E') {
            break;
        }
        if (ch >= '1' && ch <= '9') {
            return true;
        }
    }
    return false;
}

const char* typeKindLabel(filair::TypeKind kind) noexcept {
    switch (kind) {
        case filair::TypeKind::Bool:  return "bool";
        case filair::TypeKind::Int:   return "int";
        case filair::TypeKind::UInt:  return "uint";
        case filair::TypeKind::Float: return "float";
        default:                      return "other";
    }
}

bool specOverrideMatchesKind(const filair::SpecConstValue& value, filair::TypeKind kind,
        std::string& detail) {
    if (std::holds_alternative<bool>(value)) {
        if (kind == filair::TypeKind::Bool) {
            return true;
        }
        detail = std::string("got bool for ") + typeKindLabel(kind) + " specialization constant";
        return false;
    }
    if (std::holds_alternative<float>(value)) {
        if (kind == filair::TypeKind::Float) {
            return true;
        }
        detail = std::string("got float for ") + typeKindLabel(kind) + " specialization constant";
        return false;
    }
    if (const int32_t* iv = std::get_if<int32_t>(&value)) {
        if (kind == filair::TypeKind::Int || kind == filair::TypeKind::Bool) {
            return true;
        }
        if (kind == filair::TypeKind::UInt) {
            if (*iv >= 0) {
                return true;
            }
            detail = "got negative int for uint specialization constant";
            return false;
        }
        detail = std::string("got int for ") + typeKindLabel(kind) +
                " specialization constant (use a decimal point or 'f' suffix for float)";
        return false;
    }
    if (const uint32_t* uv = std::get_if<uint32_t>(&value)) {
        if (kind == filair::TypeKind::UInt || kind == filair::TypeKind::Bool) {
            return true;
        }
        if (kind == filair::TypeKind::Int) {
            if (*uv <= uint32_t(std::numeric_limits<int32_t>::max())) {
                return true;
            }
            detail = "unsigned value exceeds signed 32-bit int range";
            return false;
        }
        detail = std::string("got uint for ") + typeKindLabel(kind) +
                " specialization constant (use a decimal point or 'f' suffix for float)";
        return false;
    }
    detail = "unsupported override value type";
    return false;
}

} // namespace

bool parseUint64Strict(const char* str, uint64_t& out) noexcept {
    if (str == nullptr || str[0] == '\0') {
        return false;
    }
    uint64_t value = 0u;
    for (const char* p = str; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        uint64_t const digit = static_cast<uint64_t>(*p - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10u) {
            return false;
        }
        value = value * 10u + digit;
    }
    out = value;
    return true;
}

bool parseUint32Strict(const char* str, uint32_t& out) noexcept {
    uint64_t value = 0u;
    if (!parseUint64Strict(str, value) || value > std::numeric_limits<uint32_t>::max()) {
        return false;
    }
    out = static_cast<uint32_t>(value);
    return true;
}

bool parseMultiviewCountStrict(const char* str, uint8_t& out, std::string& error) {
    uint64_t value = 0u;
    if (!parseUint64Strict(str, value) || value < 1u || value > 255u) {
        error = std::string("Invalid --multiview-views value '") + (str ? str : "") +
                "': expected integer in range 1..255.";
        return false;
    }
    out = static_cast<uint8_t>(value);
    return true;
}

bool parseSpecModeStrict(const char* str, filair::SpecConstMode& out, std::string& error) {
    if (str != nullptr && std::strcmp(str, "fold") == 0) {
        out = filair::SpecConstMode::FOLD_AND_PRUNE;
        return true;
    }
    if (str != nullptr && std::strcmp(str, "native") == 0) {
        out = filair::SpecConstMode::NATIVE;
        return true;
    }
    error = std::string("Invalid --spec-mode value '") + (str ? str : "") +
            "': expected 'fold' or 'native'.";
    return false;
}

bool parseSpecConstOverride(const char* str, std::vector<filair::SpecConstOverride>& overrides,
        std::string& error) {
    if (str == nullptr) {
        error = "Missing argument for --spec-const (expected <id>=<value>).";
        return false;
    }
    std::string const input(str);
    size_t const eq = input.find('=');
    if (eq == std::string::npos || eq == 0u || eq + 1u >= input.size()) {
        error = "Invalid --spec-const '" + input + "': expected <id>=<value>.";
        return false;
    }
    std::string const idStr = input.substr(0u, eq);
    std::string const valStr = input.substr(eq + 1u);

    uint64_t rawId = 0u;
    if (!parseUint64Strict(idStr.c_str(), rawId) || rawId > 0xFFFFu) {
        error = "Invalid --spec-const ID '" + idStr + "': expected integer in range 0..65535.";
        return false;
    }

    filair::SpecConstValue parsedValue;
    if (valStr == "true") {
        parsedValue = true;
    } else if (valStr == "false") {
        parsedValue = false;
    } else if (valStr.back() == 'u' || valStr.back() == 'U') {
        size_t const start = (valStr[0] == '+') ? 1u : 0u;
        std::string const digits = valStr.substr(start, valStr.size() - 1u - start);
        uint64_t uval = 0u;
        if (!parseUint64Strict(digits.c_str(), uval) ||
                uval > std::numeric_limits<uint32_t>::max()) {
            error = "Invalid unsigned --spec-const value '" + valStr +
                    "': expected integer in range 0..4294967295 with 'u' suffix.";
            return false;
        }
        parsedValue = static_cast<uint32_t>(uval);
    } else if (valStr.find_first_of(".eEfF") != std::string::npos) {
        std::string floatText = valStr;
        if (floatText.back() == 'f' || floatText.back() == 'F') {
            floatText.pop_back();
        }
        if (!isValidDecimalFloatLiteral(floatText)) {
            error = "Invalid float --spec-const value '" + valStr + "'.";
            return false;
        }
        errno = 0;
        char* endPtr = nullptr;
        float const fval = std::strtof(floatText.c_str(), &endPtr);
        bool const underflowedToZero = (fval == 0.0f) && hasNonZeroSignificandDigit(floatText);
        if (endPtr != floatText.c_str() + floatText.size() || !std::isfinite(fval) ||
                underflowedToZero) {
            error = "Out-of-range float --spec-const value '" + valStr + "'.";
            return false;
        }
        parsedValue = fval;
    } else {
        bool const negative = valStr[0] == '-';
        size_t const start = (negative || valStr[0] == '+') ? 1u : 0u;
        std::string const digits = valStr.substr(start);
        uint64_t mag = 0u;
        if (!parseUint64Strict(digits.c_str(), mag)) {
            error = "Invalid --spec-const value '" + valStr +
                    "': expected true, false, int32, uint32, or finite float.";
            return false;
        }
        if (negative) {
            constexpr uint64_t MAX_NEG_MAG =
                    uint64_t(std::numeric_limits<int32_t>::max()) + 1ull;
            if (mag > MAX_NEG_MAG) {
                error = "Out-of-range signed --spec-const value '" + valStr +
                        "': below INT32_MIN (-2147483648).";
                return false;
            }
            parsedValue = static_cast<int32_t>(0u - static_cast<uint32_t>(mag));
        } else if (mag <= uint64_t(std::numeric_limits<int32_t>::max())) {
            parsedValue = static_cast<int32_t>(mag);
        } else if (mag <= uint64_t(std::numeric_limits<uint32_t>::max())) {
            parsedValue = static_cast<uint32_t>(mag);
        } else {
            error = "Out-of-range integer --spec-const value '" + valStr +
                    "': exceeds UINT32_MAX (4294967295).";
            return false;
        }
    }

    uint16_t const specId = static_cast<uint16_t>(rawId);
    for (filair::SpecConstOverride& existing : overrides) {
        if (existing.specId == specId) {
            existing.value = parsedValue;
            return true;
        }
    }
    overrides.push_back({ specId, parsedValue });
    return true;
}

bool parseUirPackage(const filaflat::ChunkContainer& container, UirPackageInfo& out,
        std::string& error) {
    out = UirPackageInfo{};
    filaflat::ChunkContainer::ChunkDesc uirDesc{};
    if (!container.hasChunk(filamat::ChunkType::MaterialUir, &uirDesc)) {
        error = "Material does not contain a MAT_UIR chunk.";
        return false;
    }
    out.present = true;
    out.rawUirSize = uirDesc.size;

    if ((reinterpret_cast<uintptr_t>(container.getData()) & 7u) != 0u) {
        error = "Internal error: material buffer is not 8-byte aligned for MAT_UIR parsing.";
        return false;
    }

    filaflat::ChunkContainer::ChunkDesc sbDesc{};
    bool const hasSideband = container.hasChunk(filamat::ChunkType::MaterialUirSideband, &sbDesc);
    out.hasSideband = hasSideband;
    out.rawSidebandSize = hasSideband ? sbDesc.size : 0u;

    if (hasSideband && sbDesc.size == 0u) {
        error = "Failed to parse MAT_UIRS sideband chunk: chunk is empty.";
        return false;
    }

    const uint8_t* const sbData = hasSideband ? sbDesc.start : nullptr;
    size_t const sbSize = hasSideband ? sbDesc.size : 0u;
    if (!out.view.parse(uirDesc.start, uirDesc.size, sbData, sbSize)) {
        if (hasSideband) {
            filair::UirPackageView probe;
            if (probe.parse(uirDesc.start, uirDesc.size)) {
                error = "Failed to parse MAT_UIRS sideband chunk (corrupt, misaligned, or "
                        "truncated).";
                return false;
            }
        }
        error = "Failed to parse MAT_UIR chunk (corrupt, misaligned, unsupported version/flags, "
                "or truncated).";
        return false;
    }

    const uint8_t* const hdrPtr = reinterpret_cast<const uint8_t*>(out.view.header());
    out.uirPaddingBytes = static_cast<size_t>(hdrPtr - uirDesc.start);
    out.alignedUirSize = uirDesc.size - out.uirPaddingBytes;
    if (hasSideband) {
        out.sidebandPaddingBytes = (4u - (reinterpret_cast<uintptr_t>(sbDesc.start) & 3u)) & 3u;
    }
    return true;
}

bool buildRehydrateOptions(const filair::UirPackageView& pkg, uint32_t entryIndex,
        const UirOptions& uirOpts, RehydrateTarget target, filair::RehydrateOptions& out,
        std::ostream& errOut, std::string& error) {
    bool const isGlslTarget = (target == RehydrateTarget::GLSL);
    filair::EntryRecord const& entry = pkg.entry(entryIndex);
    out = filair::RehydrateOptions{};
    out.specMode = uirOpts.specMode;
    out.workaroundPowerVr = uirOpts.workaroundPowerVr;
    out.stripTextureBiasOffset = uirOpts.stripTextureBiasOffset;
    out.multiviewViewCount = uirOpts.multiviewViewCount;
    out.emulateDesktopPacking = uirOpts.emulateDesktopPacking;
    out.useFramebufferFetch = uirOpts.useFramebufferFetch;
    out.omitVaryingLocations = uirOpts.omitVaryingLocations;
    if (!uirOpts.specOverrides.empty()) {
        out.specOverrides = uirOpts.specOverrides.data();
        out.specOverrideCount = uirOpts.specOverrides.size();
    }

    if (!isGlslTarget) {
        const char* const label =
                (target == RehydrateTarget::SPIRV) ? "Vulkan/SPIR-V" : "Metal/MSL";
        bool const hasGlslOnlyOption = uirOpts.glslTarget != GlslTarget::DEFAULT ||
                uirOpts.emulateDesktopPacking || uirOpts.useFramebufferFetch ||
                uirOpts.omitVaryingLocations || uirOpts.hasMultiviewViews;
        if (hasGlslOnlyOption) {
            errOut << "Warning: GLSL-only rehydration option(s) are ignored for " << label
                   << " target.\n";
        }
        if (target == RehydrateTarget::MSL && uirOpts.stripTextureBiasOffset) {
            errOut << "Warning: --strip-texture-bias-offset is ignored for Metal/MSL target.\n";
        }
    }

    switch (uirOpts.glslTarget) {
        case GlslTarget::DEFAULT:
            break;
        case GlslTarget::ES_300:
            if (isGlslTarget && entry.shaderModel != 1u) {
                error = "--es300 cannot be applied to " +
                        std::string(uirShaderModelName(entry.shaderModel)) + " entry " +
                        std::to_string(entryIndex) +
                        " (filair::RehydrateOptions only supports forcing desktop GLSL on mobile "
                        "entries).";
                return false;
            }
            out.forceDesktopGlsl = false;
            out.es310 = false;
            break;
        case GlslTarget::ES_310:
            if (isGlslTarget && entry.shaderModel != 1u) {
                error = "--es310 cannot be applied to " +
                        std::string(uirShaderModelName(entry.shaderModel)) + " entry " +
                        std::to_string(entryIndex) + " (use --gl430 for desktop GLSL 4.30).";
                return false;
            }
            out.forceDesktopGlsl = false;
            out.es310 = true;
            break;
        case GlslTarget::GL_410:
            out.forceDesktopGlsl = true;
            out.es310 = false;
            break;
        case GlslTarget::GL_430:
            out.forceDesktopGlsl = true;
            out.es310 = true;
            break;
    }

    for (filair::SpecConstOverride const& ov : uirOpts.specOverrides) {
        if (ov.specId == filair::SPEC_ID_EMULATE_TEXTURE_GATHER ||
                ov.specId == filair::SPEC_ID_FLIP_RT_Y) {
            errOut << "Warning: specialization constant " << ov.specId
                   << " is an intrinsic filair constant controlled by target/workaround options.\n";
            continue;
        }
        bool matchedEntry = false;
        for (uint32_t i = 0u; i < entry.specConstCount; ++i) {
            uint16_t const cid = pkg.entrySpecConstId(entry, i);
            if (cid == filair::kInvalidConstId) {
                continue;
            }
            filair::ConstRecord const& cr = pkg.constant(cid);
            if (cr.specIdOrOp != ov.specId) {
                continue;
            }
            matchedEntry = true;
            std::string detail;
            if (!specOverrideMatchesKind(ov.value, filair::TypeKind(pkg.type(cr.typeId).kind),
                    detail)) {
                error = "Type mismatch for --spec-const ID " + std::to_string(ov.specId) +
                        " on entry " + std::to_string(entryIndex) + ": " + detail + ".";
                return false;
            }
        }
        if (!matchedEntry) {
            errOut << "Warning: specialization constant " << ov.specId
                   << " is not referenced by MAT_UIR entry " << entryIndex << ".\n";
        }
    }
    return true;
}

void printUirSummary(std::ostream& out, const filaflat::ChunkContainer& container,
        const UirPackageInfo& info) {
    constexpr int LABEL_WIDTH = 27;
    filair::UirPackageView const& pkg = info.view;
    filair::UirHeader const* const hdr = pkg.header();
    PoolCounts const counts = computePoolCounts(pkg);
    filament::MaterialDomain const domain = readMaterialDomain(container);

    std::ios::fmtflags const savedFlags = out.flags();
    out << "Universal IR (MAT_UIR):\n";
    out << "    " << std::setw(LABEL_WIDTH) << std::left << "Version: "
        << hdr->irVersion << "\n";
    out << "    " << std::setw(LABEL_WIDTH) << std::left << "Flags: "
        << formatHex(hdr->flags, 4) << " (" << formatHeaderFlags(hdr->flags) << ")\n";
    out << "    " << std::setw(LABEL_WIDTH) << std::left << "Supported APIs: "
        << formatUirApiMask(hdr->supportedApiMask) << " ("
        << formatHex(hdr->supportedApiMask, 4) << ")\n";
    out << "    " << std::setw(LABEL_WIDTH) << std::left << "Shader models: "
        << formatShaderModelMask(hdr->shaderModelMask) << " ("
        << formatHex(hdr->shaderModelMask, 4) << ")\n";
    out << "    " << std::setw(LABEL_WIDTH) << std::left << "Payload size: "
        << info.alignedUirSize << " bytes (raw: " << info.rawUirSize
        << ", padding: " << info.uirPaddingBytes << ")\n";
    out << "    " << std::setw(LABEL_WIDTH) << std::left << "Pools: "
        << "types=" << counts.storedTypes << " (shared=" << counts.sharedTypes
        << ", mat=" << counts.materialTypes << "), consts=" << counts.storedConsts
        << ", globals=" << counts.storedGlobals << " (shared=" << counts.sharedGlobals
        << ", mat=" << counts.materialGlobals << ")\n";
    out << "    " << std::setw(LABEL_WIDTH) << std::left << "Functions / blocks: "
        << hdr->uniqueFuncCount << " funcs (entries=" << counts.entryFuncs
        << ", helpers=" << counts.helperFuncs << ", imports=" << counts.importFuncs
        << "), " << pkg.blockCount() << " blocks\n";
    out << "    " << std::setw(LABEL_WIDTH) << std::left << "Metal sideband (MAT_UIRS): ";
    if (info.hasSideband) {
        out << "present (" << info.rawSidebandSize << " bytes, padding: "
            << info.sidebandPaddingBytes << ", profiles=" << pkg.mslProfileCount()
            << ", descriptors=" << pkg.mslDescCount() << ")\n";
    } else {
        out << "absent\n";
    }
    out << "    Entries (" << hdr->entryCount << "):\n";
    for (uint32_t i = 0u; i < hdr->entryCount; ++i) {
        filair::EntryRecord const& e = pkg.entry(i);
        uint8_t const apiBits = uint8_t(e.supportedApiMask & 0x0Fu);
        uint8_t const mslProfile = uint8_t((e.supportedApiMask >> 4u) & 0x0Fu);
        std::string const variantLabel = formatVariantLabel(filament::Variant(e.variant), domain);
        out << "        #" << std::setw(4) << std::left << i
            << std::setw(8) << std::left << uirShaderModelName(e.shaderModel)
            << std::setw(3) << std::left << uirStageName(e.stage)
            << formatHex(e.variant, 2) << "  "
            << std::setw(12) << std::left << variantLabel
            << " apis=" << std::setw(10) << std::left << formatCompactApiMask(apiBits)
            << " fn=" << std::setw(4) << std::left << e.rootFuncId
            << " spec=" << formatSpecConstSliceInline(pkg, e);
        if (info.hasSideband && (apiBits & filair::API_METAL) != 0u) {
            out << " mslProf=" << unsigned(mslProfile);
            if (mslProfile >= pkg.mslProfileCount()) {
                out << "(fallback)";
            }
        }
        if (e.stage == 2u) {
            uint32_t groupSize[3] = {};
            filair::RehydrateOptions const defaultOpts;
            if (pkg.getComputeGroupSize(i, defaultOpts, groupSize)) {
                out << " local_size=(" << groupSize[0] << "," << groupSize[1] << ","
                    << groupSize[2] << ")";
            }
        }
        out << "\n";
    }
    out.flags(savedFlags);
    out << "\n";
}

void printUirStats(std::ostream& out, const UirPackageInfo& info) {
    filair::UirPackageView const& pkg = info.view;
    filair::UirHeader const* const hdr = pkg.header();
    PoolCounts const counts = computePoolCounts(pkg);

    out << "Universal IR (MAT_UIR) statistics:\n";
    out << "    Version:              " << hdr->irVersion << "\n";
    out << "    Flags:                " << formatHex(hdr->flags, 4)
        << " (" << formatHeaderFlags(hdr->flags) << ")\n";
    out << "    Raw chunk size:       " << info.rawUirSize << " bytes\n";
    out << "    Alignment padding:    " << info.uirPaddingBytes << " bytes\n";
    out << "    Aligned payload size: " << info.alignedUirSize << " bytes\n";
    out << "    Header size:          " << sizeof(filair::UirHeader) << " bytes\n\n";

    out << "Sections:\n";
    out << "    " << std::setw(3) << std::right << "ID" << "  "
        << std::setw(14) << std::left << "Name"
        << std::setw(10) << std::right << "Offset"
        << std::setw(10) << std::right << "Bytes"
        << std::setw(8) << std::right << "Share" << "\n";
    uint64_t totalSectionBytes = 0u;
    std::ios::fmtflags const savedFlags = out.flags();
    for (uint32_t i = 0u; i < filair::SEC_COUNT; ++i) {
        filair::SectionDesc const& sec = hdr->sections[i];
        totalSectionBytes += sec.countOrByteLen;
        double const pct = info.alignedUirSize > 0u
                ? (100.0 * double(sec.countOrByteLen) / double(info.alignedUirSize))
                : 0.0;
        out << "    " << std::setw(3) << std::right << i << "  "
            << std::setw(14) << std::left << SECTION_NAMES[i]
            << std::setw(10) << std::right << sec.byteOffset
            << std::setw(10) << std::right << sec.countOrByteLen
            << std::setw(7) << std::right << std::fixed << std::setprecision(1) << pct << "%\n";
    }
    out.flags(savedFlags);
    out << "    Section total:        " << totalSectionBytes << " bytes";
    if (info.alignedUirSize >= sizeof(filair::UirHeader) + totalSectionBytes) {
        uint64_t const overhead =
                info.alignedUirSize - sizeof(filair::UirHeader) - totalSectionBytes;
        out << " (inter-section/trailing padding: " << overhead << " bytes)";
    }
    out << "\n\n";

    out << "Pools (shared vs. material):\n";
    out << "    Strings:              " << counts.stringCount << " entries ("
        << hdr->sections[filair::SEC_STRINGS].countOrByteLen << " bytes)\n";
    out << "    Types:                " << counts.storedTypes << " stored (shared="
        << counts.sharedTypes << ", material=" << counts.materialTypes
        << ", logical upper bound=" << hdr->typeCount
        << ", implicit built-in slots=0.." << (filair::kBuiltinTypeCount - 1u) << ")\n";
    out << "    Struct fields:        " << counts.structFields << "\n";
    out << "    Constants:            " << counts.storedConsts << " stored (shared=0, material="
        << counts.storedConsts << ", logical upper bound=" << hdr->constCount
        << ", implicit built-in slots=0.." << (filair::kBuiltinConstCount - 1u) << ")\n";
    out << "      Const breakdown:    Bool=" << counts.constKindCounts[0]
        << ", Scalar32=" << counts.constKindCounts[1]
        << ", Null=" << counts.constKindCounts[2]
        << ", Composite=" << counts.constKindCounts[3]
        << ", SpecBool=" << counts.constKindCounts[4]
        << ", SpecScalar=" << counts.constKindCounts[5]
        << ", SpecOp=" << counts.constKindCounts[6] << "\n";
    out << "      Const pools:        lit32=" << counts.constLit32
        << ", children=" << counts.constChildren << "\n";
    out << "    Globals:              " << counts.storedGlobals << " stored (shared="
        << counts.sharedGlobals << ", material=" << counts.materialGlobals
        << ", logical upper bound=" << hdr->globalCount << ")\n";
    out << "    Interface refs:       " << counts.ifaceGlobals << "\n\n";

    out << "Entries & functions:\n";
    out << "    Entries:              " << hdr->entryCount
        << " (mobile=" << counts.mobileEntries
        << ", desktop=" << counts.desktopEntries;
    if (counts.otherModelEntries > 0u) {
        out << ", other=" << counts.otherModelEntries;
    }
    out << "; vs=" << counts.vsEntries
        << ", fs=" << counts.fsEntries
        << ", cs=" << counts.csEntries;
    if (counts.otherStageEntries > 0u) {
        out << ", other=" << counts.otherStageEntries;
    }
    out << ")\n";
    out << "    Compute metadata:     " << counts.computeMeta << "\n";
    out << "    Unique functions:     " << hdr->uniqueFuncCount
        << " (entries=" << counts.entryFuncs
        << ", helpers=" << counts.helperFuncs
        << ", noinline=" << counts.noinlineFuncs
        << ", imports=" << counts.importFuncs << ")\n";
    out << "    Local variables:      " << pkg.localVarCount()
        << " (params=" << counts.paramLocalVars
        << ", locals=" << counts.bodyLocalVars << ")\n";
    out << "    Blocks:               " << pkg.blockCount() << "\n";
    out << "    Streams:              opcodes="
        << hdr->sections[filair::SEC_OPCODES].countOrByteLen
        << " B, typeTags=" << hdr->sections[filair::SEC_TYPETAGS].countOrByteLen
        << " B, operands=" << hdr->sections[filair::SEC_OPERANDS].countOrByteLen << " B\n\n";

    out << "Metal sideband (MAT_UIRS):\n";
    if (info.hasSideband) {
        out << "    Status:               present\n";
        out << "    Raw chunk size:       " << info.rawSidebandSize
            << " bytes (padding: " << info.sidebandPaddingBytes << ")\n";
        out << "    Profiles:             " << pkg.mslProfileCount() << "\n";
        out << "    Descriptors:          " << pkg.mslDescCount() << "\n";
    } else {
        out << "    Status:               absent\n";
    }
}

bool printUir(std::ostream& out, std::ostream& errOut, const filaflat::ChunkContainer& container,
        const UirPackageInfo& info, bool singleEntry, uint32_t entryIndex) {
    filair::UirPackageView const& pkg = info.view;
    filair::UirHeader const* const hdr = pkg.header();
    filament::MaterialDomain const domain = readMaterialDomain(container);

    if (singleEntry && entryIndex >= hdr->entryCount) {
        errOut << "UIR entry index " << entryIndex << " out of range (entry count: "
               << hdr->entryCount << ").\n";
        return false;
    }

    out << "MAT_UIR v" << hdr->irVersion
        << " flags=" << formatHex(hdr->flags, 4) << " (" << formatHeaderFlags(hdr->flags) << ")"
        << " apis=" << formatUirApiMask(hdr->supportedApiMask)
        << " models=" << formatShaderModelMask(hdr->shaderModelMask)
        << " entries=" << hdr->entryCount
        << " funcs=" << hdr->uniqueFuncCount
        << " blocks=" << pkg.blockCount() << "\n\n";

    IrDumper dumper{ pkg, out, errOut };
    if (singleEntry) {
        filair::EntryRecord const& entry = pkg.entry(entryIndex);
        std::vector<uint16_t> const helpers = dumper.collectHelpers(entry.rootFuncId);
        printEntryMetadata(out, info, domain, entryIndex, &helpers, &dumper);
        out << "\n";
        for (uint16_t helperId : helpers) {
            dumper.printFunction(helperId);
        }
        dumper.printFunction(entry.rootFuncId);
        return !dumper.hadError;
    }

    printMslSidebandTable(out, info);
    printPools(out, pkg);

    out << "Entries (" << hdr->entryCount << "):\n";
    for (uint32_t i = 0u; i < hdr->entryCount; ++i) {
        filair::EntryRecord const& entry = pkg.entry(i);
        std::vector<uint16_t> const helpers = dumper.collectHelpers(entry.rootFuncId);
        printEntryMetadata(out, info, domain, i, &helpers, &dumper);
    }
    out << "\nFunctions (" << hdr->uniqueFuncCount << "):\n";
    for (uint32_t i = 0u; i < hdr->uniqueFuncCount; ++i) {
        dumper.printFunction(uint16_t(i));
    }
    return !dumper.hadError;
}

bool validateUirEntryForApi(const UirPackageInfo& info, uint32_t entryIndex,
        uint16_t requiredApiBit, const char* targetName, std::string& error) {
    filair::UirPackageView const& pkg = info.view;
    if (entryIndex >= pkg.entryCount()) {
        error = "UIR entry index " + std::to_string(entryIndex) + " out of range (entry count: " +
                std::to_string(pkg.entryCount()) + ").";
        return false;
    }
    filair::EntryRecord const& entry = pkg.entry(entryIndex);
    uint8_t const apiBits = uint8_t(entry.supportedApiMask & 0x0Fu);
    if ((apiBits & requiredApiBit) == 0u) {
        error = "UIR entry " + std::to_string(entryIndex) + " (" +
                uirShaderModelName(entry.shaderModel) + " " + uirStageName(entry.stage) + " " +
                formatHex(entry.variant, 2) + ") does not support " + targetName +
                " (supported APIs: " + formatUirApiMask(apiBits) + ").";
        return false;
    }
    return true;
}

bool validateMslSidebandForEntry(const UirPackageInfo& info, uint32_t entryIndex,
        std::string& error) {
    filair::UirPackageView const& pkg = info.view;
    if (entryIndex >= pkg.entryCount()) {
        error = "UIR entry index " + std::to_string(entryIndex) + " out of range (entry count: " +
                std::to_string(pkg.entryCount()) + ").";
        return false;
    }
    filair::EntryRecord const& entry = pkg.entry(entryIndex);
    uint8_t const stageBit = (entry.stage == 0u) ? 0x01u : 0x02u;
    uint32_t const profIdx = uint32_t(entry.supportedApiMask >> 4u);

    bool needsSideband = false;
    for (uint32_t i = 0u; i < entry.ifaceCount; ++i) {
        filair::GlobalRecord const& gr = pkg.global(pkg.ifaceGlobalId(entry.ifaceStart + i));
        if ((gr.flags & filair::GF_HAS_SET_BND) != 0u &&
                (gr.flags & filair::GF_HAS_INPUT_ATT) == 0u) {
            needsSideband = true;
            break;
        }
    }
    if (!needsSideband) {
        return true;
    }
    if (!info.hasSideband) {
        error = "Cannot rehydrate Metal shader from MAT_UIR entry " + std::to_string(entryIndex) +
                ": required MAT_UIRS sideband chunk is absent.";
        return false;
    }
    if (pkg.mslProfileCount() > 0u && profIdx >= pkg.mslProfileCount()) {
        error = "Cannot rehydrate Metal shader from MAT_UIR entry " + std::to_string(entryIndex) +
                ": MAT_UIRS profile index " + std::to_string(profIdx) +
                " out of range (profile count: " + std::to_string(pkg.mslProfileCount()) + ").";
        return false;
    }
    filair::MslProfileSlice const slice = pkg.mslProfile(profIdx);
    const filair::MslSidebandDesc* const descs = pkg.mslDescs();
    for (uint32_t i = 0u; i < entry.ifaceCount; ++i) {
        filair::GlobalRecord const& gr = pkg.global(pkg.ifaceGlobalId(entry.ifaceStart + i));
        if ((gr.flags & filair::GF_HAS_SET_BND) == 0u ||
                (gr.flags & filair::GF_HAS_INPUT_ATT) != 0u) {
            continue;
        }
        uint8_t const set = uint8_t(gr.setOrBuiltIn & 0x0Fu);
        uint8_t const binding = gr.bindingOrLoc;
        bool found = false;
        if (descs != nullptr) {
            for (uint32_t d = 0u; d < slice.count; ++d) {
                filair::MslSidebandDesc const& sd = descs[slice.start + d];
                if (sd.set == set && sd.binding == binding && (sd.stageMask & stageBit) != 0u) {
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            error = "Cannot rehydrate Metal shader from MAT_UIR entry " +
                    std::to_string(entryIndex) + ": MAT_UIRS profile " + std::to_string(profIdx) +
                    " is missing descriptor (set=" + std::to_string(set) + ", binding=" +
                    std::to_string(binding) + ").";
            return false;
        }
    }
    return true;
}

std::string formatUirApiMask(uint16_t mask) {
    std::string out;
    if (mask & filair::API_OPENGL) appendCommaItem(out, "opengl");
    if (mask & filair::API_VULKAN) appendCommaItem(out, "vulkan");
    if (mask & filair::API_METAL)  appendCommaItem(out, "metal");
    if (mask & filair::API_WEBGPU) appendCommaItem(out, "webgpu");
    uint16_t const unknown = uint16_t(mask & ~0x0Fu);
    if (unknown != 0u) {
        appendCommaItem(out, formatHex(unknown, 4).c_str());
    }
    return out.empty() ? "none" : out;
}

const char* uirShaderModelName(uint8_t shaderModel) noexcept {
    switch (shaderModel) {
        case 1u: return "mobile";
        case 2u: return "desktop";
        default: return "unknown";
    }
}

const char* uirStageName(uint8_t stage) noexcept {
    switch (stage) {
        case 0u: return "vs";
        case 1u: return "fs";
        case 2u: return "cs";
        default: return "??";
    }
}

} // namespace matinfo
