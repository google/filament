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

#ifndef TNT_FILAIR_FORMAT_H
#define TNT_FILAIR_FORMAT_H

#include <cstddef>
#include <cstdint>
#if !defined(FILAIR_MIN_SIZE)
#include <cstdio>
#endif
#include <cstdlib>
#include <vector>

#if defined(__clang__) || defined(__GNUC__)
#define FILAIR_LIKELY(x)   (__builtin_expect(!!(x), 1))
#define FILAIR_UNLIKELY(x) (__builtin_expect(!!(x), 0))
#define FILAIR_TRAP()      __builtin_trap()
#else
#define FILAIR_LIKELY(x)   (!!(x))
#define FILAIR_UNLIKELY(x) (!!(x))
#define FILAIR_TRAP()      std::abort()
#endif

#if defined(FILAIR_MIN_SIZE)
#define FILAIR_ASSERT(cond) \
    do { \
        if (FILAIR_UNLIKELY(!(cond))) { \
            FILAIR_TRAP(); \
        } \
    } while (0)
#else
#define FILAIR_ASSERT(cond) \
    do { \
        if (FILAIR_UNLIKELY(!(cond))) { \
            std::fprintf(stderr, "FILAIR_ASSERT failed at %s:%d: %s\n", \
                    __FILE__, __LINE__, #cond); \
            std::abort(); \
        } \
    } while (0)
#endif

namespace filair {

// ============================================================================
// MAT_UIR (irVersion = 1) Binary Format Specification
//   - Built-in pools (TypeId 0..63, ConstId 0..31) + encoder-assigned shared slots
//     (TypeId 64..95, GlobalId 0..63) that readers and emitters never interpret
//   - Deducible-Type Elision in SEC_TYPETAGS via opNeedsExplicitTag()
//   - Compact dense Unary / Binary / GLSL.std.450 opcodes & packed swizzles
//   - Compute Shader Future-Proofing Hooks (0 B overhead on graphics materials)
// ============================================================================

inline constexpr uint32_t UIR_MAGIC = 0x52495546u;                       // 'FUIR' little-endian
inline constexpr uint16_t UIR_VERSION = 1u;
inline constexpr size_t   MAX_REHYDRATED_SHADER_SIZE = 4u * 1024u * 1024u; // 4 MiB
inline constexpr uint32_t kMaxInlineArrayStride = 0xFFFFu * 4u;          // 262,140 B
inline constexpr uint32_t kMaxArrayStrideBytes = 16u * 1024u * 1024u;    // 16 MiB

// Intrinsic specIds resolved by the rehydrator (even in SpecConstMode::NATIVE where required).
// The whole range [kIntrinsicSpecIdFirst, kIntrinsicSpecIdLast] is reserved for filair; encoders
// must not assign any other specId in it. Must stay < 0x7FF (2047) because glslang's
// TQualifier::layoutSpecConstantId is an 11-bit field
// (third_party/glslang/glslang/Include/Types.h: layoutSpecConstantIdEnd = 0x7FF).
inline constexpr uint16_t kIntrinsicSpecIdFirst          = 0x07F0u; // 2032
inline constexpr uint16_t kIntrinsicSpecIdLast           = 0x07FEu; // 2046
inline constexpr uint16_t SPEC_ID_EMULATE_TEXTURE_GATHER = 0x07FDu; // 2045: true on ES 3.00 or PowerVR VK
inline constexpr uint16_t SPEC_ID_FLIP_RT_Y              = 0x07FEu; // 2046: false on GL/ESSL3, true on VK/MSL/WGSL

// ============================================================================
// Pool ID Layout
// ============================================================================
//
// Built-in pools are fixed by this format and are never stored. Shared slots are assigned by the
// encoder (typically from a dictionary of engine blocks, so equal blocks get equal IDs across
// materials); their records are always stored and readers/emitters attach no meaning to a slot.

// Implicit Built-in TypeIds 0..63 (0 bytes stored in SEC_TYPES)
inline constexpr uint16_t kBuiltinTypeCount = 64u;
// Shared TypeIds 64..95 (sparse via uint32_t mask in SEC_TYPES)
inline constexpr uint16_t kSharedTypeBase   = 64u;
inline constexpr uint16_t kSharedTypeCount  = 32u;
inline constexpr uint16_t kMaterialTypeBase = 96u;

enum BuiltinTypeId : uint16_t {
    TYPE_VOID           = 0,
    TYPE_BOOL           = 1,
    TYPE_BVEC2          = 2,
    TYPE_BVEC3          = 3,
    TYPE_BVEC4          = 4,
    TYPE_INT            = 5,
    TYPE_IVEC2          = 6,
    TYPE_IVEC3          = 7,
    TYPE_IVEC4          = 8,
    TYPE_UINT           = 9,
    TYPE_UVEC2          = 10,
    TYPE_UVEC3          = 11,
    TYPE_UVEC4          = 12,
    TYPE_FLOAT          = 13,
    TYPE_VEC2           = 14,
    TYPE_VEC3           = 15,
    TYPE_VEC4           = 16,
    TYPE_MAT2X2         = 17,
    TYPE_MAT2X3         = 18,
    TYPE_MAT2X4         = 19,
    TYPE_MAT3X2         = 20,
    TYPE_MAT3X3         = 21,
    TYPE_MAT3X4         = 22,
    TYPE_MAT4X2         = 23,
    TYPE_MAT4X3         = 24,
    TYPE_MAT4X4         = 25,
    TYPE_SAMPLER        = 26,
    TYPE_IMG_2D         = 27,
    TYPE_IMG_2D_ARR     = 28,
    TYPE_IMG_CUBE       = 29,
    TYPE_IMG_CUBE_ARR   = 30,
    TYPE_IMG_3D         = 31,
    TYPE_IMG_2D_SHADOW  = 32,
    TYPE_IMG_2D_ARR_SHW = 33,
    TYPE_IMG_2D_MS      = 34,
    TYPE_IMG_SUBPASS    = 35,
    TYPE_IMG_2D_I32     = 36,
    TYPE_IMG_2D_U32     = 37,
    TYPE_IMG_2D_ARR_I32 = 38,
    TYPE_SIMG_2D        = 39,
    TYPE_SIMG_2D_ARR    = 40,
    TYPE_SIMG_CUBE      = 41,
    TYPE_SIMG_CUBE_ARR  = 42,
    TYPE_SIMG_3D        = 43,
    TYPE_SIMG_2D_SHADOW = 44,
    TYPE_SIMG_2D_ARR_SHW= 45,
    TYPE_SIMG_2D_MS     = 46,
    TYPE_SIMG_2D_I32    = 47,
    TYPE_SIMG_2D_U32    = 48,
    TYPE_SIMG_2D_ARR_I32= 49,
    TYPE_IMG_2D_ARR_U32 = 50,
    TYPE_SIMG_2D_ARR_U32= 51,
    TYPE_IMG_CUBE_SHADOW= 52,
    TYPE_SIMG_CUBE_SHW  = 53,
    // 54..63 reserved for f16/i16/u16 & canonical storage images
};

// Recommended encoder convention (informative): the gl_PerVertex output block, when present, uses
// shared TypeId kSharedTypeBase + kSharedTypeSlotPerVertex. Engine structs use the remaining slots.
inline constexpr uint16_t kSharedTypeSlotPerVertex = 0u;

// Implicit Built-in ConstIds 0..31 (0 bytes stored in SEC_CONSTS)
inline constexpr uint16_t kBuiltinConstCount = 32u;
inline constexpr uint16_t kInvalidConstId    = 0xFFFFu; // never a valid ConstId

enum BuiltinConstId : uint16_t {
    CONST_FALSE        = 0,
    CONST_TRUE         = 1,
    CONST_I0           = 2,
    CONST_I1           = 3,
    CONST_I2           = 4,
    CONST_I3           = 5,
    CONST_IM1          = 6,
    CONST_U0           = 7,
    CONST_U1           = 8,
    CONST_U2           = 9,
    CONST_U3           = 10,
    CONST_F0           = 11,
    CONST_F1           = 12,
    CONST_FM1          = 13,
    CONST_F0P5         = 14,
    CONST_F2           = 15,
    CONST_F0P25        = 16,
    CONST_F4           = 17,
    CONST_FM0P5        = 18,
    CONST_VEC2_0       = 19,
    CONST_VEC3_0       = 20,
    CONST_VEC4_0       = 21,
    CONST_VEC2_1       = 22,
    CONST_VEC3_1       = 23,
    CONST_VEC4_1       = 24,
    CONST_VEC4_0001    = 25,
    CONST_IVEC2_0      = 26,
    CONST_UVEC3_0      = 27,
    // 28..31 reserved
};

// Shared GlobalIds 0..63 (sparse via uint64_t mask in SEC_GLOBALS)
inline constexpr uint16_t kSharedGlobalCount  = 64u;
inline constexpr uint16_t kMaterialGlobalBase = 64u;

// Recommended encoder convention for shared GlobalIds (informative; readers and emitters never
// interpret slots). Language built-ins use 0..13; engine resources start at
// SGLOB_FIRST_RESOURCE.
enum SharedGlobalSlot : uint8_t {
    SGLOB_POSITION             = 0,  // gl_PerVertex output block or BuiltIn::Position
    SGLOB_VERTEX_INDEX         = 1,
    SGLOB_INSTANCE_INDEX       = 2,
    SGLOB_FRAG_COORD           = 3,
    SGLOB_FRONT_FACING         = 4,
    SGLOB_VIEW_INDEX           = 5,
    SGLOB_CLIP_DISTANCE        = 6,
    SGLOB_FRAG_DEPTH           = 7,
    SGLOB_POINT_SIZE           = 8,
    SGLOB_WORKGROUP_ID         = 9,
    SGLOB_NUM_WORKGROUPS       = 10,
    SGLOB_LOCAL_INVOC_ID       = 11,
    SGLOB_GLOBAL_INVOC_ID      = 12,
    SGLOB_LOCAL_INVOC_INDEX    = 13,
    // 14..15 reserved for future language built-ins
    SGLOB_FIRST_RESOURCE       = 16,
};

// ============================================================================
// Core Enums & Header Structures
// ============================================================================

enum class PrecisionClass : uint8_t {
    High32             = 0, // 32-bit float/int/uint across all targets
    RelaxedHalf16      = 1, // Metal: half/short/ushort; ESSL3: mediump; SPIR-V: F32+RelaxedPrecision
    RelaxedKeep32OnMsl = 2, // Metal: float (coords/dref/struct); ESSL3/SPIR-V: mediump/RelaxedPrecision
    Explicit16         = 3, // Native 16-bit across all targets
};

enum class SpecConstMode : uint8_t {
    FOLD_AND_PRUNE = 0, // Default on GL, VK, WGSL: fold SpecConst + prune dead IfElse/Select
    NATIVE         = 1, // MSL [[function_constant]], VK OpSpecConstant, GLSL #define (UBO sizes always concrete!)
};

enum ApiMask : uint16_t {
    API_OPENGL = 1u << 0,
    API_VULKAN = 1u << 1,
    API_METAL  = 1u << 2,
    API_WEBGPU = 1u << 3,
};

enum FeatureFlags : uint32_t {
    FEAT_NONE               = 0,
    FEAT_USES_DERIVATIVES   = 1u << 0,
    FEAT_USES_IMAGE_QUERY   = 1u << 1,
    FEAT_USES_PACK_HALF2X16 = 1u << 2,
    FEAT_USES_BITCOUNT      = 1u << 3,
    FEAT_USES_CLIP_DISTANCE = 1u << 4,
    FEAT_USES_MULTIVIEW     = 1u << 5,
    FEAT_USES_DEPTH_CAST    = 1u << 6,
    FEAT_USES_UNSAFE_ARRAY  = 1u << 7,
    FEAT_USES_SMOD          = 1u << 8,
    FEAT_USES_TEX_GATHER    = 1u << 9,
    FEAT_USES_MAT_INV       = 1u << 10,
    FEAT_USES_FRAG_DEPTH    = 1u << 11,
    FEAT_USES_SUBPASS       = 1u << 12,
    FEAT_USES_PACK_4X8      = 1u << 13,
    // Compute shader feature flags (Workstream 3 Hooks #2, #3, #4, #5, #6)
    FEAT_COMPUTE_BARRIER    = 1u << 14,
    FEAT_COMPUTE_ATOMICS    = 1u << 15,
    FEAT_COMPUTE_SHARED_MEM = 1u << 16,
    FEAT_USES_STORAGE_IMAGE = 1u << 17,
    FEAT_USES_ARRAY_LENGTH  = 1u << 18,
    FEAT_USES_SUBGROUPS     = 1u << 19,
};

struct SectionDesc {
    uint32_t byteOffset;
    uint32_t countOrByteLen;
};
static_assert(sizeof(SectionDesc) == 8, "SectionDesc must be 8 bytes");

enum SectionId : uint32_t {
    SEC_STRINGS   = 0, // ABI String Pool
    SEC_TYPES     = 1, // [u32 sharedTypeMask, u32 storedTypeCount] + TypeRecord[] + FieldRecord[]
    SEC_CONSTS    = 2, // [u32 lit32Count, u32 childCount] + ConstRecord[constCount - 32] + u32[] + u16[]
    SEC_GLOBALS   = 3, // [u64 sharedGlobalMask, u32 storedGlobalCount] + GlobalRecord[] + u16[]
    SEC_ENTRIES   = 4, // EntryRecord[entryCount] + optional trailing ComputeEntryMeta[] (0 B on graphics!)
    SEC_FUNCS     = 5, // FuncRecord[uniqueFuncCount] + LocalVarDecl[] (+meta if HDR_HAS_FUNC_EXT)
    SEC_BLOCKS    = 6, // RawBlockRecord[] (deduplicated across all variants!)
    SEC_OPCODES   = 7, // uint8_t[] SoA opcode stream
    SEC_TYPETAGS  = 8, // ULEB128[] SoA (typeId << 2) | precClass stream (non-deducible ops ONLY!)
    SEC_OPERANDS  = 9, // ULEB128[] SoA operand stream
    SEC_COUNT     = 10
};

enum HeaderFlags : uint16_t {
    HDR_NONE         = 0,
    HDR_HAS_FUNC_EXT = 1u << 0, // Extended SEC_FUNCS: [u32 lvCnt], Funcs, Locals, FuncExtMeta[]
};

// Exact 112-byte header (8-byte aligned): 32B header fields + 10 * 8B SectionDesc = 112B
struct alignas(8) UirHeader {
    uint32_t magic;             // 'FUIR' = 0x52495546
    uint16_t irVersion;         // 1
    uint16_t flags;             // HeaderFlags
    uint16_t supportedApiMask;
    uint16_t shaderModelMask;
    uint32_t entryCount;
    uint32_t uniqueFuncCount;
    uint32_t typeCount;         // Logical TypeId upper bound (96..65535)
    uint32_t constCount;        // Logical ConstId upper bound (32..65535)
    uint32_t globalCount;       // Logical GlobalId upper bound (64..65535)
    SectionDesc sections[SEC_COUNT];
};
static_assert(sizeof(UirHeader) == 112, "UirHeader must be 112 bytes");
static_assert(alignof(UirHeader) == 8, "UirHeader must be 8-byte aligned");

enum class TypeKind : uint8_t {
    Void         = 0,
    Bool         = 1,
    Int          = 2,
    UInt         = 3,
    Float        = 4,
    Vector       = 5,
    Matrix       = 6,
    Array        = 7,
    Struct       = 8,
    Image        = 9,
    Sampler      = 10,
    SampledImage = 11,
    Pointer      = 12,
    RuntimeArray = 13, // Workstream 3 Hook #2: SSBO unsized array (full u16 byte stride in countOrNameId)
};

enum TypeFlags : uint8_t {
    TF_NONE               = 0,
    // Struct / Array / RuntimeArray flags
    TF_IS_BLOCK           = 1u << 0, // UBO / SSBO / PushConstant interface block (distinct from TF_HAS_HIGHP_MEMBER)
    TF_HAS_HIGHP_MEMBER   = 1u << 1, // Direct or transitive highp member (for ADRENO_HIGHP_STRUCT_SCALARIZE)
    TF_SPEC_CONST_SIZED   = 1u << 2, // Array length is a SpecConst
    // Array / RuntimeArray extended stride flag (disjoint TypeKind namespace from TF_IMAGE_DEPTH)
    TF_ARRAY_STRIDE_LIT32 = 1u << 3, // (widthOrDim << 8) | rowsOrFmt indexes SEC_CONSTS mConstLit32[]
    // Image-only flags (bits 3..7 on TypeKind::Image)
    TF_IMAGE_DEPTH        = 1u << 3,
    TF_IMAGE_ARRAYED      = 1u << 4,
    TF_IMAGE_MS           = 1u << 5,
    TF_IMAGE_SUBPASS      = 1u << 6,
    TF_IMAGE_STORAGE      = 1u << 7, // Workstream 3 Hook #3: Storage image (subTypeId holds spv::ImageFormat)
    // Struct / Array / RuntimeArray std430 flag (disjoint TypeKind namespace from TF_IMAGE_STORAGE)
    TF_STD430             = 1u << 7, // Workstream 3 Hook #2: std430 SSBO layout
};

// 8-byte TypeRecord
struct TypeRecord {
    uint8_t  kind;          // TypeKind
    uint8_t  widthOrDim;    // Scalar: bitWidth (16/32); Vec: len; Mat: cols; Image: spv::Dim; Ptr: StorageClass; Array/RuntimeArray: high byte of inline 4B-word stride or escaped lit32 index
    uint8_t  rowsOrFmt;     // Mat: rows; Image: sampledTypeKind (0=f32,1=i32,2=u32); Array/RuntimeArray: low byte of inline 4B-word stride or escaped lit32 index; Struct: fieldCount
    uint8_t  flags;         // TypeFlags
    uint16_t subTypeId;     // Elem/Col/Sampled/Pointee TypeId, Struct fieldStart, or Image spv::ImageFormat (Hook #3)
    uint16_t countOrNameId; // Array: constId of length; RuntimeArray: u16 byte stride (!TF_ARRAY_STRIDE_LIT32); Struct: nameStrId

    constexpr uint16_t arrayStrideRaw16() const noexcept {
        return uint16_t(uint32_t(rowsOrFmt) | (uint32_t(widthOrDim) << 8u));
    }
    // Applies to TypeKind::Array only (TypeKind::RuntimeArray stores inline stride in
    // countOrNameId).
    constexpr void setInlineArrayStride(uint32_t strideBytes) noexcept {
        FILAIR_ASSERT((strideBytes & 3u) == 0u && strideBytes <= kMaxInlineArrayStride);
        flags = uint8_t(flags & ~uint8_t(TF_ARRAY_STRIDE_LIT32));
        const uint32_t words = strideBytes >> 2u;
        rowsOrFmt = uint8_t(words & 0xFFu);
        widthOrDim = uint8_t((words >> 8u) & 0xFFu);
    }
    constexpr void setEscapedArrayStride(uint16_t litIdx) noexcept {
        flags = uint8_t(flags | uint8_t(TF_ARRAY_STRIDE_LIT32));
        rowsOrFmt = uint8_t(litIdx & 0xFFu);
        widthOrDim = uint8_t((litIdx >> 8u) & 0xFFu);
    }
};
static_assert(sizeof(TypeRecord) == 8, "TypeRecord must be 8 bytes");
static_assert(alignof(TypeRecord) <= 2, "TypeRecord alignment must not exceed 2 bytes");

enum FieldFlags : uint16_t {
    FF_NONE         = 0,
    FF_COL_MAJOR    = 1u << 0,
    FF_RELAXED_PREC = 1u << 1,
    FF_BUILTIN_POS  = 1u << 2,
    FF_BUILTIN_CLIP = 1u << 3,
    FF_BUILTIN_PTSZ = 1u << 4,
    // Compute SSBO member qualifiers (Workstream 3 Hook #5)
    FF_IS_ATOMIC    = 1u << 5, // Stamped offline when any OpAtomic* targets this field (WGSL atomic<T> / MSL atomic_*)
    FF_READONLY     = 1u << 6, // NonWritable member decoration
    FF_WRITEONLY    = 1u << 7, // NonReadable member decoration
    FF_COHERENT     = 1u << 8,
    FF_VOLATILE     = 1u << 9,
    FF_INVARIANT    = 1u << 10, // Member Invariant decoration (e.g., gl_PerVertex.gl_Position)
};

// 8-byte StructFieldRecord
struct StructFieldRecord {
    uint16_t fieldTypeId;
    uint16_t byteOffset;    // Exact std140/std430 byte offset (0xFFFF if non-block value struct)
    uint16_t stride;        // MatrixStride, or PushConstant field name strId
    uint16_t flags;         // FieldFlags
};
static_assert(sizeof(StructFieldRecord) == 8, "StructFieldRecord must be 8 bytes");
static_assert(alignof(StructFieldRecord) <= 2, "StructFieldRecord alignment must not exceed 2 bytes");

enum class ConstKind : uint8_t {
    Bool       = 0, // payloadIdx = 0 or 1
    Scalar32   = 1, // payloadIdx = index into u32 literal pool
    Null       = 2, // OpConstantNull / zero-init
    Composite  = 3, // arity > 0, payloadIdx = start index in u16 child pool (u16 count stored in specIdOrOp if arity==255)
    SpecBool   = 4, // specIdOrOp = specId, payloadIdx = 0 or 1
    SpecScalar = 5, // specIdOrOp = specId, payloadIdx = index into u32 literal pool
    SpecOp     = 6, // specIdOrOp = spvOpcode, arity = operand count, payloadIdx = start index in u16 child pool
};

struct ConstRecord {
    uint8_t  kind;          // ConstKind
    uint8_t  arity;         // Operand count (if Composite has >254 elems, arity=255 and specIdOrOp holds full count)
    uint16_t typeId;
    uint16_t specIdOrOp;
    uint16_t payloadIdx;
};
static_assert(sizeof(ConstRecord) == 8, "ConstRecord must be 8 bytes");
static_assert(alignof(ConstRecord) <= 2, "ConstRecord alignment must not exceed 2 bytes");

struct RawBlockRecord {
    uint32_t opStart;
    uint16_t opCount;
    uint16_t flags;
    uint32_t tagStart;
    uint32_t opndStart;
};
static_assert(sizeof(RawBlockRecord) == 16, "RawBlockRecord must be 16 bytes");
static_assert(alignof(RawBlockRecord) <= 4, "RawBlockRecord alignment must not exceed 4 bytes");

enum GlobalFlags : uint16_t {
    GF_NONE                = 0,
    GF_RELAXED             = 1u << 0,
    GF_FLAT                = 1u << 1,
    GF_CENTROID            = 1u << 2,
    GF_INVARIANT           = 1u << 3,
    GF_EXTERNAL_2D         = 1u << 4,
    GF_HAS_BUILTIN         = 1u << 5,
    GF_HAS_LOC             = 1u << 6,
    GF_HAS_SET_BND         = 1u << 7,
    GF_HAS_INPUT_ATT       = 1u << 8,
    // Compute resource & memory qualifiers (Workstream 3 Hooks #2, #3, #5)
    GF_READONLY            = 1u << 9,  // NonWritable (SSBO / Storage Image)
    GF_WRITEONLY           = 1u << 10, // NonReadable (SSBO / Storage Image)
    GF_COHERENT            = 1u << 11, // Coherent memory qualifier
    GF_VOLATILE            = 1u << 12, // Volatile memory qualifier
    GF_RESTRICT            = 1u << 13, // Restrict qualifier
    GF_IS_ATOMIC           = 1u << 14, // Stamped offline when any OpAtomic* targets this global (e.g. Workgroup atomic)
    GF_OUTPUT_FLOAT3_WIDEN = 1u << 15, // Metal/WGSL FLOAT3 -> FLOAT4 color output widening
};

// 12-byte GlobalRecord
struct GlobalRecord {
    uint8_t  storageClass;  // spv::StorageClass
    uint8_t  setOrBuiltIn;  // DescriptorSet (bits 0..3) | (inputAttachIdx << 4 if GF_HAS_INPUT_ATT), or low byte of spv::BuiltIn if GF_HAS_BUILTIN
    uint8_t  bindingOrLoc;  // Binding, or Location if GF_HAS_LOC, or high byte of spv::BuiltIn if GF_HAS_BUILTIN
    uint8_t  precClass;     // PrecisionClass
    uint16_t valueTypeId;   // Pointed-to TypeId
    uint16_t ptrTypeId;     // Pointer TypeId
    uint16_t abiNameStrId;  // Index into SEC_STRINGS (0 if synthetic)
    uint16_t flags;         // GlobalFlags

    constexpr uint16_t builtIn() const noexcept {
        return uint16_t(uint32_t(setOrBuiltIn) | (uint32_t(bindingOrLoc) << 8u));
    }
    constexpr void setBuiltIn(uint16_t bi) noexcept {
        setOrBuiltIn = uint8_t(bi & 0xFFu);
        bindingOrLoc = uint8_t(bi >> 8u);
    }
};
static_assert(sizeof(GlobalRecord) == 12, "GlobalRecord must be 12 bytes");
static_assert(alignof(GlobalRecord) <= 2, "GlobalRecord alignment must not exceed 2 bytes");

// 32-byte EntryRecord (8-byte aligned, binary-searchable by (shaderModel, variant, stage))
struct alignas(8) EntryRecord {
    uint8_t  shaderModel;       // 1 = MOBILE, 2 = DESKTOP
    uint8_t  stage;             // 0 = VERTEX, 1 = FRAGMENT, 2 = COMPUTE
    uint8_t  variant;           // Variant::type_t (0x00..0x3F)
    uint8_t  supportedApiMask;  // bits 0..3: ApiMask; bits 4..7: MSL sideband profile idx
    uint16_t rootFuncId;
    uint16_t ifaceCount;
    uint32_t ifaceStart;        // Slice into trailing u16[] interface global IDs in SEC_GLOBALS
    uint32_t featureFlags;      // FeatureFlags
    uint32_t specConstStart;    // Slice into the SEC_CONSTS u16[] children pool listing the
    uint16_t specConstCount;    //   SpecBool/SpecScalar ConstIds this entry references
    uint16_t reserved0;         // 0
    uint16_t auxMetaIdx;        // 0xFFFF for VS/FS; index into trailing ComputeEntryMeta[] in SEC_ENTRIES (Hook #1)
    uint16_t reserved1;         // 0 (reserved for future extended flags)
    uint32_t contentHash32;     // Fast 32-bit entry digest (paired with FuncRecord::contentHash32 for BlobCacheKey)
};
static_assert(sizeof(EntryRecord) == 32, "EntryRecord must be 32 bytes");
static_assert(alignof(EntryRecord) == 8, "EntryRecord must be 8-byte aligned");

// Optional 16-byte trailing ComputeEntryMeta in SEC_ENTRIES (0 bytes emitted for graphics-only materials!)
struct ComputeEntryMeta {
    uint32_t localSizeOrConstId[3]; // Concrete local_size_{x,y,z} or ConstId if bit i in isSpecConstMask is set
    uint8_t  isSpecConstMask;       // bit 0=X, bit 1=Y, bit 2=Z (OpExecutionMode LocalSizeId)
    uint8_t  pad[3];
};
static_assert(sizeof(ComputeEntryMeta) == 16, "ComputeEntryMeta must be 16 bytes");
static_assert(alignof(ComputeEntryMeta) <= 4, "ComputeEntryMeta alignment must not exceed 4 bytes");

enum FuncFlags : uint8_t {
    FUNC_NONE            = 0,
    FUNC_ENTRY           = 1u << 0,
    FUNC_NOINLINE        = 1u << 1,
    FUNC_EXTERNAL_IMPORT = 1u << 2,
    FUNC_RET_PREC_SHIFT  = 3u,
    FUNC_RET_PREC_MASK   = 3u << 3u,
};

// 16-byte FuncRecord
struct FuncRecord {
    uint16_t retTypeId;
    uint8_t  paramCount;        // Number of leading parameter slots in LocalVarDecl[] slice
    uint8_t  funcFlags;         // FuncFlags
    uint16_t localVarStart;     // Low 16 bits of slice offset into LocalVarDecl[] in SEC_FUNCS
    uint16_t localVarCount;
    uint32_t rootBlockId;
    uint32_t contentHash32;     // Fast 32-bit hash (combined with EntryRecord::contentHash32 for 64-bit BlobCacheKey)

    constexpr PrecisionClass retPrec() const noexcept {
        return PrecisionClass((funcFlags & FUNC_RET_PREC_MASK) >> FUNC_RET_PREC_SHIFT);
    }
    constexpr void setRetPrec(PrecisionClass pc) noexcept {
        funcFlags = uint8_t((funcFlags & ~uint8_t(FUNC_RET_PREC_MASK)) |
                ((uint8_t(pc) & 3u) << FUNC_RET_PREC_SHIFT));
    }
};
static_assert(sizeof(FuncRecord) == 16, "FuncRecord must be 16 bytes");
static_assert(alignof(FuncRecord) <= 4, "FuncRecord alignment must not exceed 4 bytes");

enum LocalVarFlags : uint8_t {
    LVF_LOCAL        = 0u, // Regular Function-scope local variable (lv >= paramCount)
    LVF_PARAM_VAL    = 1u, // By-value SSA OpFunctionParameter (ptrTypeId == 0)
    LVF_PARAM_IN     = 2u, // Read-only Function-pointer param (GLSL: in, MSL: thread const T&)
    LVF_PARAM_OUT    = 3u, // Write-only Function-pointer param (GLSL: out, MSL: thread T&)
    LVF_PARAM_INOUT  = 4u, // Read-write Function-pointer param (GLSL: inout, MSL: thread T&)
    LVF_PARAM_UC     = 5u, // UniformConstant ptr param (SampledImage/Image/Sampler)
    LVF_PARAM_UC_EXT = 6u, // External-2D UniformConstant ptr param (ESSL: samplerExternalOES)
};

struct LocalVarDecl {
    uint16_t valueTypeId;
    uint16_t ptrTypeId;
    uint8_t  precClass;         // PrecisionClass
    uint8_t  flags;             // LocalVarFlags
    uint8_t  pad[2];
};
static_assert(sizeof(LocalVarDecl) == 8, "LocalVarDecl must be 8 bytes");
static_assert(alignof(LocalVarDecl) <= 2, "LocalVarDecl alignment must not exceed 2 bytes");

// Bit 16 of the sampler operand in ExprTexOp / ExprImageQuery selects a function's
// LVF_PARAM_UC / LVF_PARAM_UC_EXT parameter index (low 8 bits) instead of a GlobalId.
inline constexpr uint32_t kSamplerParamFlag = 0x10000u;

// Extended per-function metadata appended to SEC_FUNCS only when HDR_HAS_FUNC_EXT is set.
struct FuncExtMeta {
    uint32_t ifaceStart;      // Slice into SEC_GLOBALS ifaceGlobals[] (GlobalId 0..65535)
    uint16_t ifaceCount;      // Transitive global count referenced by this function
    uint16_t localVarStartHi; // High 16 bits of FuncRecord::localVarStart (0 when < 65536)
};
static_assert(sizeof(FuncExtMeta) == 8, "FuncExtMeta must be 8 bytes");
static_assert(alignof(FuncExtMeta) <= 4, "FuncExtMeta alignment must not exceed 4 bytes");

// Metal Sideband (`MAT_UIRS`) profile slice + descriptor entry
struct MslProfileSlice {
    uint16_t start;
    uint16_t count;
};
static_assert(sizeof(MslProfileSlice) == 4, "MslProfileSlice must be 4 bytes");
static_assert(alignof(MslProfileSlice) <= 2, "MslProfileSlice alignment must not exceed 2 bytes");

struct MslSidebandDesc {
    uint8_t  set;               // 0..3 (MSL argument buffer [[buffer(21 + set)]])
    uint8_t  binding;           // binding index (MSL id = 2 * binding [+ 1 for sampler])
    uint8_t  stageMask;         // bits 0..1: VS|FS (bit 4: CS); bits 2..3: (dynOffsetSlot + 1) if dynamic, else 0
    uint8_t  kindAndFlags;      // bits 0..4: descKind (0=UBO,1=SSBO,2=2D,3=2DArr,4=Cube,5=3D,6=Ext,7=CubeArr,8=2DMS,9=2DMSArr); bits 5..6: fmt(0=float,1=int,2=uint); bit 7: DYNAMIC_OFFSET
    uint16_t nameStrId;         // ABI name in SEC_STRINGS (for struct/field naming)
    uint16_t typeNameStrId;     // Block type name in SEC_STRINGS (for UBO/SSBO, else 0)
};
static_assert(sizeof(MslSidebandDesc) == 8, "MslSidebandDesc must be 8 bytes");
static_assert(alignof(MslSidebandDesc) <= 2, "MslSidebandDesc alignment must not exceed 2 bytes");

// ============================================================================
// Compact Dense Unary / Binary / GLSL.std.450 Sub-Opcodes
//   - Tag-free ops come FIRST (0 .. FIRST_TAGGED - 1) so opNeedsExplicitTag()
//     is a single comparison, and the hottest 32 ops fit in 1-byte ULEB128
//     even after packing 2-bit PrecisionClass: (subOp << 2) | precClass!
// ============================================================================

enum UirUnaryOp : uint8_t {
    // Tag-free unary ops (0..17)
    UOP_FNEGATE        = 0,
    UOP_LOGICAL_NOT    = 1,
    UOP_DPDX           = 2,
    UOP_DPDY           = 3,
    UOP_FWIDTH         = 4,
    UOP_DPDX_FINE      = 5,
    UOP_DPDY_FINE      = 6,
    UOP_FWIDTH_FINE    = 7,
    UOP_DPDX_COARSE    = 8,
    UOP_DPDY_COARSE    = 9,
    UOP_FWIDTH_COARSE  = 10,
    UOP_TRANSPOSE      = 11,
    UOP_ANY            = 12,
    UOP_ALL            = 13,
    UOP_IS_NAN         = 14,
    UOP_IS_INF         = 15,
    UOP_COPY_OBJECT    = 16,
    UOP_QUANTIZE_F16   = 17,
    // Explicitly tagged unary ops (18..29)
    UNARY_FIRST_TAGGED = 18,
    UOP_SNEGATE        = 18,
    UOP_BIT_NOT        = 19,
    UOP_BIT_COUNT      = 20,
    UOP_BIT_REVERSE    = 21,
    UOP_CONV_F_TO_S    = 22,
    UOP_CONV_F_TO_U    = 23,
    UOP_CONV_S_TO_F    = 24,
    UOP_CONV_U_TO_F    = 25,
    UOP_SCONVERT       = 26,
    UOP_UCONVERT       = 27,
    UOP_FCONVERT       = 28,
    UOP_BITCAST        = 29,
    UOP_COUNT          = 30,
};

enum UirBinaryOp : uint8_t {
    // Hot tag-free binary ops (0..31 -> 1-byte ULEB128 with precClass!)
    BOP_FADD          = 0,
    BOP_FSUB          = 1,
    BOP_FMUL          = 2,
    BOP_FDIV          = 3,
    BOP_VEC_TIMES_S   = 4,
    BOP_MAT_TIMES_V   = 5,
    BOP_MAT_TIMES_S   = 6,
    BOP_DOT           = 7,
    BOP_FMOD          = 8,
    BOP_FREM          = 9,
    BOP_LOGICAL_AND   = 10,
    BOP_LOGICAL_OR    = 11,
    BOP_LOGICAL_EQ    = 12,
    BOP_LOGICAL_NE    = 13,
    BOP_FORD_EQ       = 14,
    BOP_FORD_NE       = 15,
    BOP_FORD_LT       = 16,
    BOP_FORD_GT       = 17,
    BOP_FORD_LE       = 18,
    BOP_FORD_GE       = 19,
    BOP_IEQ           = 20,
    BOP_INE           = 21,
    BOP_SLT           = 22,
    BOP_SGT           = 23,
    BOP_SLE           = 24,
    BOP_SGE           = 25,
    BOP_ULT           = 26,
    BOP_UGT           = 27,
    BOP_ULE           = 28,
    BOP_UGE           = 29,
    // Remaining tag-free unordered float comparisons (30..35)
    BOP_FUNORD_EQ     = 30,
    BOP_FUNORD_NE     = 31,
    BOP_FUNORD_LT     = 32,
    BOP_FUNORD_GT     = 33,
    BOP_FUNORD_LE     = 34,
    BOP_FUNORD_GE     = 35,
    // Explicitly tagged binary ops (36..52: integer signedness + mixed matrix ops)
    BIN_FIRST_TAGGED  = 36,
    BOP_IADD          = 36,
    BOP_ISUB          = 37,
    BOP_IMUL          = 38,
    BOP_UDIV          = 39,
    BOP_SDIV          = 40,
    BOP_UMOD          = 41,
    BOP_SMOD          = 42,
    BOP_SREM          = 43,
    BOP_SHR_LOGICAL   = 44,
    BOP_SHR_ARITH     = 45,
    BOP_SHL           = 46,
    BOP_BIT_OR        = 47,
    BOP_BIT_XOR       = 48,
    BOP_BIT_AND       = 49,
    BOP_VEC_TIMES_M   = 50,
    BOP_MAT_TIMES_M   = 51,
    BOP_OUTER_PROD    = 52,
    BOP_COUNT         = 53,
};

enum UirExtOp : uint8_t {
    // Hot tag-free GLSL.std.450 ops (0..31 -> 1-byte ULEB128 with precClass!)
    EOP_FCLAMP        = 0,
    EOP_FMIN          = 1,
    EOP_FMAX          = 2,
    EOP_FMIX          = 3,
    EOP_FABS          = 4,
    EOP_FLOOR         = 5,
    EOP_FRACT         = 6,
    EOP_SQRT          = 7,
    EOP_INV_SQRT      = 8,
    EOP_NORMALIZE     = 9,
    EOP_POW           = 10,
    EOP_EXP2          = 11,
    EOP_LOG2          = 12,
    EOP_SIN           = 13,
    EOP_COS           = 14,
    EOP_STEP          = 15,
    EOP_SMOOTHSTEP    = 16,
    EOP_FMA           = 17,
    EOP_CROSS         = 18,
    EOP_REFLECT       = 19,
    EOP_REFRACT       = 20,
    EOP_LENGTH        = 21,
    EOP_DISTANCE      = 22,
    EOP_CEIL          = 23,
    EOP_TRUNC         = 24,
    EOP_ROUND         = 25,
    EOP_ROUND_EVEN    = 26,
    EOP_FSIGN         = 27,
    EOP_EXP           = 28,
    EOP_LOG           = 29,
    EOP_NMIN          = 30,
    EOP_NMAX          = 31,
    // Remaining tag-free GLSL.std.450 ops (32..59)
    EOP_NCLAMP        = 32,
    EOP_TAN           = 33,
    EOP_ASIN          = 34,
    EOP_ACOS          = 35,
    EOP_ATAN          = 36,
    EOP_ATAN2         = 37,
    EOP_SINH          = 38,
    EOP_COSH          = 39,
    EOP_TANH          = 40,
    EOP_ASINH         = 41,
    EOP_ACOSH         = 42,
    EOP_ATANH         = 43,
    EOP_RADIANS       = 44,
    EOP_DEGREES       = 45,
    EOP_DETERMINANT   = 46,
    EOP_MAT_INVERSE   = 47,
    EOP_FACEFORWARD   = 48,
    EOP_LDEXP         = 49,
    EOP_PACK_HALF2X16 = 50,
    EOP_PACK_UNORM4X8 = 51,
    EOP_PACK_SNORM4X8 = 52,
    EOP_PACK_UNORM2X16= 53,
    EOP_PACK_SNORM2X16= 54,
    EOP_UNPACK_H2X16  = 55,
    EOP_UNPACK_U2X16  = 56,
    EOP_UNPACK_S2X16  = 57,
    EOP_UNPACK_U4X8   = 58,
    EOP_UNPACK_S4X8   = 59,
    // Explicitly tagged integer GLSL.std.450 ops (60..71)
    EXT_FIRST_TAGGED  = 60,
    EOP_SABS          = 60,
    EOP_SSIGN         = 61,
    EOP_SMIN          = 62,
    EOP_SMAX          = 63,
    EOP_SCLAMP        = 64,
    EOP_UMIN          = 65,
    EOP_UMAX          = 66,
    EOP_UCLAMP        = 67,
    EOP_IMIX          = 68,
    EOP_FIND_ILSB     = 69,
    EOP_FIND_SMSB     = 70,
    EOP_FIND_UMSB     = 71,
    EOP_COUNT         = 72,
};

// ============================================================================
// Structured IR Opcodes (1 byte each in SEC_OPCODES)
// ============================================================================
enum class IrOp : uint8_t {
    // Structured Statements (do not produce a value)
    StmtStoreLocal        = 1,  // opnd: localVarIdx; child: valExpr
    StmtStoreGlobal       = 2,  // opnd: globalIdx; child: valExpr
    StmtStoreChainLocal   = 3,  // opnd: localVarIdx, numIdx; children: idx0..idxK-1, valExpr
    StmtStoreChainGlobal  = 4,  // opnd: globalIdx, numIdx; children: idx0..idxK-1, valExpr
    StmtIfElse            = 5,  // opnd: thenBlockIdPlus1, elseBlockIdPlus1; child: condExpr
    StmtLoop              = 6,  // opnd: bodyBlockId, contBlockIdPlus1, flags (bit0=pureStores, bit1=bodyHasContinue)
    StmtSwitch            = 7,  // opnd: defaultBlockIdPlus1, caseCount, [slebVal, blockIdPlus1]...; child: selExpr
    StmtBreak             = 8,
    StmtContinue          = 9,
    StmtReturn            = 10,
    StmtReturnVal         = 11, // child: valExpr
    StmtDiscard           = 12, // OpKill

    // Value-Binding Statement (pushes 1 lexical De Bruijn binding; infers RHS (typeId, precClass)!)
    StmtLet               = 13, // child: rhsExpr

    // Leaf Expressions (tag-free!)
    ExprLocalLet          = 14, // opnd: De Bruijn backward distance in active Let stack
    ExprConst             = 15, // opnd: (constId<<1)|isHalf
    ExprLoadLocal         = 16, // tag-free! opnd: (localVarIdx<<2)|precClass
    ExprLoadGlobal        = 17, // tag-free! opnd: (globalIdx<<2)|precClass

    // Fused AccessChain + Load (tag-free!)
    ExprLoadChainLocal    = 18, // tag-free! opnd: localVarIdx, (numIdx<<2)|precClass; children: idx0..idxK-1
    ExprLoadChainGlobal   = 19, // tag-free! opnd: globalIdx, (numIdx<<2)|precClass; children: idx0..idxK-1

    // Explicit Dual-Precision Cast (Metal: half<->float; ESSL3/SPIR-V/WGSL: no-op pass-through!)
    ExprWidthCast         = 20, // tagged: (typeId<<2)|dstPrecClass; child: srcExpr

    // Composite & Swizzle Operations
    ExprConstruct         = 21, // tagged; opnd: arity; children: arg0..argN-1
    ExprExtract           = 22, // tag-free! opnd: (numLitIdx<<2)|precClass, lit0...; child: compExpr
    ExprInsert            = 23, // tagged; opnd: numLitIdx, lit0...; children: valExpr, compExpr
    ExprSwizzle           = 24, // tag-free! opnd: maskLen|(prec<<3)|(sameVec?0x20:0), [packedMask if sameVec else c0..cK-1]; children: v1, [v2]
    ExprVecDynExtract     = 25, // tag-free! opnd: precClass; children: vecExpr, idxExpr
    ExprVecDynInsert      = 26, // tag-free! opnd: precClass; children: vecExpr, valExpr, idxExpr

    // Core SPIR-V Unary / Binary / Select
    ExprSpvUnary          = 27, // tag iff opNeedsExplicitTag; opnd: (UirUnaryOp<<2)|precClass; child: aExpr
    ExprSpvBinary         = 28, // tag iff opNeedsExplicitTag; opnd: (UirBinaryOp<<2)|precClass; children: aExpr, bExpr
    ExprSelect            = 29, // tagged; children: condExpr, tExpr, fExpr

    // GLSL.std.450 Extended Instruction (arity looked up from UirExtOp table!)
    ExprExtInst           = 30, // tag iff opNeedsExplicitTag; opnd: (UirExtOp<<2)|precClass; children: arg0..argN-1

    // Texture / Image Operations
    ExprTexOp             = 31, // tagged; opnd: spvImgOp, imgOperandsMask, samplerGlobalIdx, imgTypeId, extraCount; children: coordExpr, [drefExpr], extra0...
    ExprImageQuery        = 32, // tagged; opnd: spvQueryOp, samplerGlobalIdx, imgTypeId, hasLod; children: [lodExpr]

    // Per-API clip-space fixup (tag-free: always vec4 High32!):
    //   p' = vec4(p.xy, p.z * c.x + p.w * c.y, p.w), c = vec2..vec4 field of a uniform block
    //   (identity if uboGlobIdxPlus1 == 0)
    ExprClipSpaceFixup    = 33, // opnd: uboGlobIdxPlus1, vecFieldIdx; child: posExpr

    // Reserved Compute Shader Opcodes (Workstream 3 Hooks #2, #3, #5, #6 — 0 B on graphics!)
    StmtImageStore        = 34, // OpImageWrite: opnd: imgGlobIdx, imgOperandsMask, extraCount; children: coordExpr, texelExpr, [extra...]
    StmtControlBarrier    = 35, // OpControlBarrier: opnd: execScope, memScope, memSemantics
    StmtMemoryBarrier     = 36, // OpMemoryBarrier: opnd: memScope, memSemantics
    ExprAtomicChainGlobal = 37, // tagged; opnd: spvAtomicOp, memScope, memSemantics, globalIdx, numChainIdx, numValArgs; children: chain..., vals...
    ExprAtomicImage       = 38, // tagged; opnd: spvAtomicOp, memScope, memSemantics, imgGlobIdx, numValArgs; children: coord, sample, vals...
    ExprArrayLength       = 39, // tag-free (always TYPE_UINT High32); opnd: globalIdx, memberIdx
    ExprSubgroupOp        = 40, // tagged; opnd: spvGroupOp, execScope, groupOperation, argCount; children: arg0..argN-1

    // Multi-function Call Opcodes (tag-free; valid only when HDR_HAS_FUNC_EXT is set)
    StmtCall              = 41, // opnd: funcId, ptrCnt, valCnt, ptrArg[]; children: valArg[]
    ExprCall              = 42, // opnd: funcId, ptrCnt, valCnt, ptrArg[]; children: valArg[]
};

// Shared encoder/runtime deducible-type elision contract
inline constexpr bool opNeedsExplicitTag(IrOp op, uint32_t subOp = 0) noexcept {
    switch (op) {
        case IrOp::ExprWidthCast:
        case IrOp::ExprConstruct:
        case IrOp::ExprInsert:
        case IrOp::ExprSelect:
        case IrOp::ExprTexOp:
        case IrOp::ExprImageQuery:
        case IrOp::ExprAtomicChainGlobal:
        case IrOp::ExprAtomicImage:
        case IrOp::ExprSubgroupOp:
            return true;
        case IrOp::ExprSpvUnary:
            return subOp >= UNARY_FIRST_TAGGED;
        case IrOp::ExprSpvBinary:
            return subOp >= BIN_FIRST_TAGGED;
        case IrOp::ExprExtInst:
            return subOp >= EXT_FIRST_TAGGED;
        default:
            return false;
    }
}

inline void writeUleb(std::vector<uint8_t>& out, uint32_t v) {
    while (v >= 0x80u) {
        out.push_back(uint8_t((v & 0x7Fu) | 0x80u));
        v >>= 7u;
    }
    out.push_back(uint8_t(v));
}

inline uint32_t readUleb(const uint8_t*& p, const uint8_t* end) noexcept {
    uint32_t result = 0;
    unsigned shift = 0;
    while (p < end && shift < 32u) {
        const uint8_t b = *p++;
        result |= uint32_t(b & 0x7Fu) << shift;
        shift += 7u;
        if ((b & 0x80u) == 0u) {
            return result;
        }
    }
    return result;
}

inline void writeSleb(std::vector<uint8_t>& out, int32_t v) {
    bool more = true;
    while (more) {
        uint8_t byte = uint8_t(v & 0x7F);
        v >>= 7;
        if ((v == 0 && (byte & 0x40u) == 0u) || (v == -1 && (byte & 0x40u) != 0u)) {
            more = false;
        } else {
            byte = uint8_t(byte | 0x80u);
        }
        out.push_back(byte);
    }
}

inline int32_t readSleb(const uint8_t*& p, const uint8_t* end) noexcept {
    uint32_t ures = 0;
    unsigned shift = 0;
    uint8_t byte = 0;
    while (p < end && shift < 32u) {
        byte = *p++;
        ures |= uint32_t(byte & 0x7Fu) << shift;
        shift += 7u;
        if ((byte & 0x80u) == 0u) {
            break;
        }
    }
    if (shift < 32u && (byte & 0x40u) != 0u) {
        ures |= (~0u << shift);
    }
    return int32_t(ures);
}

} // namespace filair

#endif // TNT_FILAIR_FORMAT_H
