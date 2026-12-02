# MAT_UIR Binary Format Specification (`irVersion = 1`)

This document specifies the `MAT_UIR ` material chunk: Filament's universal shader IR. One
`MAT_UIR ` chunk carries every shader of a material (all shader models, variants, and stages) in a
single structured, pre-optimized, and deduplicated form. At runtime, `libs/filair` turns it into
GLSL / ESSL, SPIR-V, or MSL.

The normative definitions are the structures and enums in
[`include/filair/Format.h`](include/filair/Format.h). Validation rules are those implemented by
`UirPackageView::parse()` in [`src/UirReader.cpp`](src/UirReader.cpp) and by the emitters in
`src/UirTo*.cpp`. If this document and the code disagree, the code is authoritative and this
document must be fixed.

The key words MUST, MUST NOT, SHOULD, and MAY are used as in RFC 2119. Requirements on *encoders*
apply to producers of `MAT_UIR ` (such as Filament's offline encoder in `libs/filamat/src/uir/`,
invoked via `matc --universal-ir`). Requirements on *readers* apply to `libs/filair`.

## 1. Overview

A `MAT_UIR ` payload is a 112-byte header followed by 10 sections. The IR model is:

- **Pools.** Types, constants, and globals are stored once per material and referenced by 16-bit
  IDs. Built-in types and constants are implicit and never stored. A range of *shared* type and
  global IDs is assigned by the encoder (typically so that the same engine block gets the same ID
  in every material); the format attaches no meaning to them, and they cost a record only when
  used.
- **Entries.** One entry per `(shaderModel, variant, stage)`. An entry names a root function and
  the interface globals it uses.
- **Functions and blocks.** A function body is a tree of *blocks*. Control flow is already
  structured (if / loop / switch); there is no CFG and no phi.
- **Expression trees.** A block is a sequence of statements. Statements and their expression
  operands are encoded in prefix order across three parallel streams (structure of arrays):
  opcodes, type tags, and operands. Blocks are deduplicated across all variants.
- **Precision.** Every value carries a 2-bit precision class that maps to `mediump` / `highp`
  in ESSL, `RelaxedPrecision` in SPIR-V, and `half` / `float` in MSL.

## 2. Container

### 2.1 EIFF chunks

`MAT_UIR ` lives in Filament's EIFF material container next to the existing chunks. The chunk tags
are defined in `libs/filabridge/include/filament/MaterialChunkType.h`:

| Tag        | `ChunkType`           | Content |
|------------|-----------------------|---------|
| `MAT_UIR ` | `MaterialUir`         | The universal IR payload specified by this document. |
| `MAT_UIRS` | `MaterialUirSideband` | Metal descriptor sideband (section 9). |
| `MAT_UDBG` | `MaterialUirDebug`    | Reserved for debug information (symbols, line maps). Not defined by `irVersion = 1`. |
| `MAT_OVRD` | `MaterialOverride`    | Reserved for per-entry shader overrides (for example from `matdbg`). Not defined by `irVersion = 1`. |

### 2.2 Alignment

- The `MAT_UIR ` payload MUST start on an 8-byte boundary. Readers accept, and skip, 1 to 7
  leading zero bytes before the header when needed to reach an 8-byte boundary (EIFF alignment
  padding).
- The `MAT_UIRS` payload MUST start on a 4-byte boundary. Readers accept 1 to 3 leading zero
  bytes.
- All section offsets are relative to the first byte of the header (after any padding).

### 2.3 Encoding conventions

- All multi-byte fixed-width fields are little-endian.
- *ULEB128* and *SLEB128* are the standard unsigned and signed LEB128 encodings of 32-bit values.
  Encodings MUST NOT exceed 5 bytes: emitters decode the streams with `readLebChecked()`, which
  rejects longer encodings. (The `readUleb()` / `readSleb()` helpers in `Format.h` are lenient and
  meant for trusted data only.)
- Strings are NUL-terminated byte strings in `SEC_STRINGS`, referenced by their byte offset.
  Offset `0` means "no name". Encoders MUST therefore make byte 0 of a non-empty string pool a NUL
  byte (the empty string).
- `TypeId`, `ConstId`, and `GlobalId` are 16-bit.

## 3. Header

```c++
struct alignas(8) UirHeader {           // 112 bytes
    uint32_t magic;                     // UIR_MAGIC = 0x52495546 ('FUIR')
    uint16_t irVersion;                 // UIR_VERSION = 1
    uint16_t flags;                     // reserved, 0
    uint16_t supportedApiMask;          // ApiMask bits
    uint16_t shaderModelMask;
    uint32_t entryCount;
    uint32_t uniqueFuncCount;
    uint32_t typeCount;                 // TypeId upper bound, 96..65535
    uint32_t constCount;                // ConstId upper bound, 32..65535
    uint32_t globalCount;               // GlobalId upper bound, 64..65535
    SectionDesc sections[SEC_COUNT];    // { uint32_t byteOffset; uint32_t countOrByteLen; }
};
```

`ApiMask`: `API_OPENGL = 1`, `API_VULKAN = 2`, `API_METAL = 4`, `API_WEBGPU = 8`.
`flags`, `supportedApiMask`, and `shaderModelMask` are informative; `irVersion = 1` readers do not
interpret them.

Every section is described by a byte offset and a byte length. Section offsets MUST satisfy the
following alignment, and `byteOffset + countOrByteLen` MUST NOT exceed the payload size:

| Id | Section        | Alignment | Content |
|----|----------------|-----------|---------|
| 0  | `SEC_STRINGS`  | 1 | String pool |
| 1  | `SEC_TYPES`    | 4 | Type pool |
| 2  | `SEC_CONSTS`   | 4 | Constant pool |
| 3  | `SEC_GLOBALS`  | 4 | Global pool and interface lists |
| 4  | `SEC_ENTRIES`  | 8 | Entries and compute metadata |
| 5  | `SEC_FUNCS`    | 4 | Functions and local variables |
| 6  | `SEC_BLOCKS`   | 4 | Block records |
| 7  | `SEC_OPCODES`  | 1 | Opcode stream |
| 8  | `SEC_TYPETAGS` | 1 | Type-tag stream |
| 9  | `SEC_OPERANDS` | 1 | Operand stream |

## 4. ID ranges

| Pool | Built-in (implicit) | Shared (encoder-assigned) | Material |
|------|---------------------|---------------------------|----------|
| `TypeId` | 0..63 | 64..95 (`kSharedTypeBase`, `kSharedTypeCount` = 32) | 96.. (`kMaterialTypeBase`) |
| `ConstId` | 0..31 | — | 32.. |
| `GlobalId` | — | 0..63 (`kSharedGlobalCount` = 64) | 64.. (`kMaterialGlobalBase`) |

The built-in tables (4.1, 4.3) are part of the format and fixed by `irVersion = 1`; their records
are never stored. Shared IDs (4.2, 4.4) are stored with a regular record, only when present, and
readers and emitters never interpret a shared slot number: a shared record is processed like a
material record. The format therefore has no knowledge of any engine's uniform blocks,
samplers, or structs.

### 4.1 Built-in types: `TypeId` 0..63

| TypeId | Type | TypeId | Type |
|--------|------|--------|------|
| 0 | `void` | 27 | image 2D |
| 1 | `bool` | 28 | image 2D array |
| 2..4 | `bvec2..4` | 29 | image cube |
| 5 | `int` | 30 | image cube array |
| 6..8 | `ivec2..4` | 31 | image 3D |
| 9 | `uint` | 32 | image 2D shadow |
| 10..12 | `uvec2..4` | 33 | image 2D array shadow |
| 13 | `float` | 34 | image 2D multisample |
| 14..16 | `vec2..4` | 35 | subpass input |
| 17..25 | `mat2x2` .. `mat4x4` (column-major, `matCxR`) | 36, 37 | image 2D `int` / `uint` |
| 26 | sampler | 38, 50 | image 2D array `int` / `uint` |
| | | 52 | image cube shadow |

TypeIds 39..49, 51, and 53 are the sampled-image (combined image + sampler) counterparts of the
image types above, as enumerated by `BuiltinTypeId` in `Format.h`. TypeIds 54..63 are reserved for
16-bit scalar types and storage images.

### 4.2 Shared types: `TypeId` 64..95

Shared types let an encoder give a struct the same `TypeId` in every material, which keeps
identical engine blocks byte-identical across materials (better deduplication and compression).
The encoder decides which structs are shared, typically from a dictionary generated from the
engine's interface descriptions, and encodes everything else as material types. Shared and
material types may reference each other in any order (5.2).

Recommended encoder convention (informative): the per-vertex output block (`gl_PerVertex`,
identified by its built-in members) uses shared slot `kSharedTypeSlotPerVertex` = 0
(`TypeId` 64).

For example, Filament's encoder could assign `FrameUniforms`, `ObjectUniforms`, `BonesUniforms`,
and the element structs they contain to shared slots; adding, renaming, or removing such a block
only changes the encoder's dictionary, never this format.

### 4.3 Built-in constants: `ConstId` 0..31

| ConstId | Value | ConstId | Value |
|---------|-------|---------|-------|
| 0, 1 | `false`, `true` | 15 | `2.0` |
| 2..5 | `0`, `1`, `2`, `3` (`int`) | 16 | `0.25` |
| 6 | `-1` (`int`) | 17 | `4.0` |
| 7..10 | `0u`, `1u`, `2u`, `3u` | 18 | `-0.5` |
| 11 | `0.0` | 19..21 | `vec2(0)`, `vec3(0)`, `vec4(0)` |
| 12 | `1.0` | 22..24 | `vec2(1)`, `vec3(1)`, `vec4(1)` |
| 13 | `-1.0` | 25 | `vec4(0, 0, 0, 1)` |
| 14 | `0.5` | 26, 27 | `ivec2(0)`, `uvec3(0)` |

ConstIds 28..31 are reserved and MUST NOT be referenced. Material constants start at `ConstId` 32.

### 4.4 Shared globals: `GlobalId` 0..63

Shared globals play the same role as shared types for globals. Recommended encoder convention
(informative, enumerated by `SharedGlobalSlot` in `Format.h`):

| GlobalId | Global | GlobalId | Global |
|----------|--------|----------|--------|
| 0 | position (`gl_Position` / `gl_PerVertex`) | 8 | `gl_PointSize` |
| 1 | `gl_VertexIndex` | 9 | `gl_WorkGroupID` |
| 2 | `gl_InstanceIndex` | 10 | `gl_NumWorkGroups` |
| 3 | `gl_FragCoord` | 11 | `gl_LocalInvocationID` |
| 4 | `gl_FrontFacing` | 12 | `gl_GlobalInvocationID` |
| 5 | `gl_ViewIndex` | 13 | `gl_LocalInvocationIndex` |
| 6 | `gl_ClipDistance` | 14, 15 | reserved for language built-ins |
| 7 | `gl_FragDepth` | 16..63 | engine resources (`SGLOB_FIRST_RESOURCE`) |

Engine resources (uniform blocks, push constants, samplers) should be matched by storage class,
descriptor set, binding, and (for samplers) depth-ness, not by name, so that renaming a resource
does not change its ID. Built-in globals are still identified by their `GF_HAS_BUILTIN` record,
never by their ID.

## 5. Sections

### 5.1 `SEC_STRINGS`

A byte pool of NUL-terminated strings. If non-empty, its first byte MUST be `0` (see 2.3) and its
last byte MUST be `0`. Strings hold ABI names (UBO block names, uniform, sampler, and interface
names) that backends bind by name.

### 5.2 `SEC_TYPES`

```
uint32_t   sharedTypeMask;             // bit i set => shared TypeId 64 + i is present
uint32_t   storedTypeCount;            // == popcount(sharedTypeMask) + (typeCount - 96)
TypeRecord types[storedTypeCount];     // present shared types (ascending), then TypeId 96..
StructFieldRecord fields[];            // remainder of the section
```

`TypeRecord` (8 bytes):

| Field | Width | Meaning by `kind` |
|-------|-------|-------------------|
| `kind` | u8 | `TypeKind`: `Void`, `Bool`, `Int`, `UInt`, `Float`, `Vector`, `Matrix`, `Array`, `Struct`, `Image`, `Sampler`, `SampledImage`, `Pointer`, `RuntimeArray` |
| `widthOrDim` | u8 | int / uint / float: bit width (16 or 32; 0 means 32); vector: component count (2..4); matrix: column count (2..4); image: `spv::Dim` (at most `SubpassData`); pointer: `spv::StorageClass`; array: high byte of the stride field |
| `rowsOrFmt` | u8 | matrix: row count (2..4); image: sampled type (0 = float, 1 = int, 2 = uint); struct: field count (at most 255); array: low byte of the stride field |
| `flags` | u8 | `TypeFlags` (below) |
| `subTypeId` | u16 | vector: scalar element type; matrix: column type (a float vector with `rowsOrFmt` components); array: element type (not `void`); sampled image: image type; pointer: pointee type (may be `void`); struct: index of the first field in `fields[]`; storage image: `spv::ImageFormat`; all other kinds: 0 |
| `countOrNameId` | u16 | array: `ConstId` of the length (an `int` or `uint` constant ≥ 1); runtime array: byte stride; struct: name string offset |

True 16-bit scalars are expressed with a bit width of 16, independently of the precision class.
SPIR-V and MSL emit native 16-bit types for them; GLSL emits the corresponding 32-bit type.

`TypeFlags` are interpreted per kind (bits 3 and 7 have different meanings for images and for
aggregates):

| Bit | Struct / Array / RuntimeArray | Image |
|-----|-------------------------------|-------|
| 0 | `TF_IS_BLOCK`: interface block (UBO, SSBO, push constants) | — |
| 1 | `TF_HAS_HIGHP_MEMBER`: direct or transitive `highp` member | — |
| 2 | `TF_SPEC_CONST_SIZED`: array length is a specialization constant | — |
| 3 | `TF_ARRAY_STRIDE_LIT32`: escaped array stride (5.2.1) | `TF_IMAGE_DEPTH` |
| 4 | — | `TF_IMAGE_ARRAYED` |
| 5 | — | `TF_IMAGE_MS` |
| 6 | — | `TF_IMAGE_SUBPASS` |
| 7 | `TF_STD430`: std430 layout | `TF_IMAGE_STORAGE`: storage image |

`StructFieldRecord` (8 bytes, four u16): `fieldTypeId` (not `void`); `byteOffset` (exact std140 /
std430 offset, or `0xFFFF` for non-block value structs); `stride` (matrix stride, or for
push-constant fields the field name string offset); `flags` (`FieldFlags`: `FF_COL_MAJOR`,
`FF_RELAXED_PREC`, `FF_BUILTIN_POS`, `FF_BUILTIN_CLIP`, `FF_BUILTIN_PTSZ`, `FF_IS_ATOMIC`,
`FF_READONLY`, `FF_WRITEONLY`, `FF_COHERENT`, `FF_VOLATILE`, `FF_INVARIANT`).

#### 5.2.1 Array strides

The array stride (`ArrayStride` in SPIR-V terms) is encoded as follows. Readers decode it with
`UirPackageView::arrayStride()`:

- **`Array`, inline:** `(widthOrDim << 8) | rowsOrFmt` is the stride in 4-byte words. This covers
  strides that are multiples of 4 up to `kMaxInlineArrayStride` = 262,140 bytes. A stride of 0
  means "no explicit stride" (for example arrays outside interface blocks).
- **`RuntimeArray`, inline:** `countOrNameId` is the stride in bytes (up to 65,535).
- **Escaped (`TF_ARRAY_STRIDE_LIT32` set, either kind):** `(widthOrDim << 8) | rowsOrFmt` is an
  index into the 32-bit literal pool of `SEC_CONSTS`, which holds the stride in bytes. The literal
  MUST be non-zero and at most `kMaxArrayStrideBytes` (16 MiB).

Encoders MUST use the escaped form for any stride that the inline form cannot represent exactly.

### 5.3 `SEC_CONSTS`

```
uint32_t    lit32Count;
uint32_t    childCount;
ConstRecord consts[constCount - 32];   // ConstId 32..
uint32_t    lit32[lit32Count];         // 32-bit literal pool
uint16_t    children[childCount];      // ConstId child pool
```

`ConstRecord` (8 bytes): `kind` (u8), `arity` (u8), `typeId` (u16), `specIdOrOp` (u16),
`payloadIdx` (u16).

| `ConstKind` | Type | Meaning |
|-------------|------|---------|
| `Bool` | bool | `payloadIdx` is 0 or 1. |
| `Scalar32` | int, uint, float | `payloadIdx` indexes `lit32` (bit pattern). |
| `Null` | scalar or composite | Zero value of `typeId`. |
| `Composite` | vector, matrix, array, struct | `arity` children starting at `children[payloadIdx]`. When `arity == 255`, the child count is `specIdOrOp`. |
| `SpecBool` | bool | Specialization constant: `specIdOrOp` is the spec ID, `payloadIdx` the default (0 or 1). |
| `SpecScalar` | int, uint, float | Specialization constant: `specIdOrOp` is the spec ID, `payloadIdx` indexes the default in `lit32`. |
| `SpecOp` | scalar (including bool) | `OpSpecConstantOp`: `specIdOrOp` is the SPIR-V opcode, `arity` the operand count, operands in `children[payloadIdx..]`. The opcode and arity MUST be accepted by `isSupportedSpecOp()`. |

Every child of a `Composite` or `SpecOp` constant MUST have a smaller `ConstId` than its parent, so
the constant pool is topologically ordered and acyclic.

### 5.4 `SEC_GLOBALS`

```
uint64_t     sharedGlobalMask;         // bit i set => shared GlobalId i is present
uint32_t     storedGlobalCount;        // == popcount(sharedGlobalMask) + (globalCount - 64)
GlobalRecord globals[storedGlobalCount]; // present shared globals (ascending), then GlobalId 64..
uint16_t     ifaceGlobals[];           // remainder of the section: interface lists of all entries
```

The header is 12 bytes with no padding (the section is only 4-byte aligned, so the mask may be at
an offset that is not a multiple of 8); `globals[]` starts at byte 12.

`GlobalRecord` (12 bytes):

| Field | Width | Meaning |
|-------|-------|---------|
| `storageClass` | u8 | `spv::StorageClass`. The SPIR-V emitter accepts `UniformConstant`, `Input`, `Uniform`, `Output`, `Workgroup`, `CrossWorkgroup`, `Private`, `PushConstant`, `AtomicCounter`, `Image`, and `StorageBuffer`. |
| `setOrBuiltIn` | u8 | Descriptor set (bits 0..3), plus input attachment index `<< 4` with `GF_HAS_INPUT_ATT`; or the low byte of `spv::BuiltIn` with `GF_HAS_BUILTIN` |
| `bindingOrLoc` | u8 | Binding; or location with `GF_HAS_LOC`; or the high byte of `spv::BuiltIn` with `GF_HAS_BUILTIN` |
| `precClass` | u8 | `PrecisionClass` |
| `valueTypeId` | u16 | Type of the value |
| `ptrTypeId` | u16 | Pointer type: MUST be a `Pointer` whose storage class is `storageClass` and whose pointee is `valueTypeId` |
| `abiNameStrId` | u16 | ABI name string offset (0 for synthetic globals) |
| `flags` | u16 | `GlobalFlags`: `GF_RELAXED`, `GF_FLAT`, `GF_CENTROID`, `GF_INVARIANT`, `GF_EXTERNAL_2D`, `GF_HAS_BUILTIN`, `GF_HAS_LOC`, `GF_HAS_SET_BND`, `GF_HAS_INPUT_ATT`, `GF_READONLY`, `GF_WRITEONLY`, `GF_COHERENT`, `GF_VOLATILE`, `GF_RESTRICT`, `GF_IS_ATOMIC`, `GF_OUTPUT_FLOAT3_WIDEN` |

The 16-bit built-in packing allows `spv::BuiltIn` values above 255 (for example `ViewIndex` =
4440).

### 5.5 `SEC_ENTRIES`

```
EntryRecord      entries[entryCount];
ComputeEntryMeta computeMeta[];        // remainder of the section; empty for graphics materials
```

`EntryRecord` (32 bytes, 8-byte aligned), in field order:

| Field | Width | Meaning |
|-------|-------|---------|
| `shaderModel` | u8 | 1 = mobile, 2 = desktop |
| `stage` | u8 | 0 = vertex, 1 = fragment, 2 = compute |
| `variant` | u8 | Filament `Variant` (opaque to readers) |
| `supportedApiMask` | u8 | Bits 0..3: `ApiMask`; bits 4..7: Metal sideband profile index (section 9) |
| `rootFuncId` | u16 | Entry function (`< uniqueFuncCount`) |
| `ifaceCount` | u16 | Number of interface globals |
| `ifaceStart` | u32 | First index in `ifaceGlobals[]` of the globals used by the entry |
| `featureFlags` | u32 | `FeatureFlags` used by the entry |
| `specConstStart` | u32 | First index in the `SEC_CONSTS` `children[]` pool of the entry's spec-constant list |
| `specConstCount` | u16 | Number of entries in that list |
| `reserved0` | u16 | MUST be 0 |
| `auxMetaIdx` | u16 | `0xFFFF` for vertex and fragment entries; index into `computeMeta[]` for compute entries |
| `reserved1` | u16 | MUST be 0 |
| `contentHash32` | u32 | Entry digest, opaque to readers (intended for cache keys) |

Entries MUST be sorted by strictly increasing key `(shaderModel << 16) | (variant << 8) | stage`.
`UirPackageView::findEntry()` binary-searches on this key.

`featureFlags` are not merely informative: emitters use them to enable extensions, capabilities,
and helpers (for example `FEAT_USES_CLIP_DISTANCE`, `FEAT_USES_IMAGE_QUERY`,
`FEAT_USES_MULTIVIEW`, `FEAT_USES_SUBPASS`, `FEAT_USES_FRAG_DEPTH`, `FEAT_USES_UNSAFE_ARRAY`, and
`FEAT_USES_DEPTH_CAST`). Encoders MUST set them accurately. `contentHash32` is not interpreted by
`irVersion = 1` emitters.

The spec-constant list names every `SpecBool` / `SpecScalar` constant the entry depends on
(directly or through `SpecOp` constants), so a runtime can, for example, key a program cache on
only the specialization values that matter to the entry. It places no restriction on spec IDs.
Each element MUST be the `ConstId` of a stored `SpecBool` or `SpecScalar` constant. Lists MAY
share storage with each other and with composite children. Encoders SHOULD list each constant
once, in ascending `ConstId` order. `irVersion = 1` emitters do not use the list, and `parse()`
does not inspect it: `UirPackageView::entrySpecConstId()` validates on read and returns
`kInvalidConstId` (`0xFFFF`) for an element outside the `children[]` pool or one that is not a
stored `SpecBool` / `SpecScalar` constant, so consumers never read out of bounds.

`ComputeEntryMeta` (16 bytes): `localSizeOrConstId[3]` (u32 each) and `isSpecConstMask` (u8). For
each dimension *d*, the workgroup size is the literal `localSizeOrConstId[d]`, or, when bit *d* of
`isSpecConstMask` is set, the value of constant `localSizeOrConstId[d]` (which may be a
specialization constant or a `SpecOp`). See `UirPackageView::getComputeGroupSize()`. Every
dimension MUST evaluate to a non-zero value. A compute entry SHOULD always have compute metadata;
without it, no workgroup size is emitted.

### 5.6 `SEC_FUNCS`

```
FuncRecord   funcs[uniqueFuncCount];
LocalVarDecl locals[];                 // remainder of the section
```

`FuncRecord` (16 bytes): `retTypeId` (u16), `paramCount` (u8, reserved), `funcFlags` (u8:
`FUNC_ENTRY`, `FUNC_NOINLINE`, `FUNC_EXTERNAL_IMPORT`), `localVarStart` (u16), `localVarCount`
(u16), `rootBlockId` (u32), `contentHash32` (u32, opaque).

There is no call instruction in `irVersion = 1`: every entry is a single, fully inlined `void`
function. `retTypeId`, `paramCount`, and `funcFlags` are reserved for future non-entry functions
and are not interpreted by `irVersion = 1` emitters.

`LocalVarDecl` (8 bytes): `valueTypeId` (u16, not `void`), `ptrTypeId` (u16, MUST be a
`Function` storage-class pointer to `valueTypeId`), `precClass` (u8). Local variable indices in
instructions are relative to `localVarStart` of the function being emitted.

### 5.7 `SEC_BLOCKS`

An array of `RawBlockRecord` (16 bytes): `opStart` (u32), `opCount` (u16), `flags` (u16),
`tagStart` (u32), `opndStart` (u32).

Block *b* owns opcode bytes `[opStart, opStart + opCount)` of `SEC_OPCODES`, type-tag bytes from
its `tagStart` up to the next block's `tagStart` (or the end of `SEC_TYPETAGS` for the last block),
and operand bytes delimited the same way by `opndStart`. Therefore `tagStart` and `opndStart` MUST
be non-decreasing across blocks. `flags` is reserved and not interpreted by `irVersion = 1`
readers.

Block IDs are global to the material. Blocks are shared: the same block MAY be referenced by any
number of functions, statements, variants, and stages, provided that every reference resolves the
block's local-variable indices and outer `ExprLocalLet` distances (6.4) to identically typed
variables and bindings.

### 5.8 Instruction streams

- `SEC_OPCODES`: one byte per `IrOp`.
- `SEC_TYPETAGS`: ULEB128 `(typeId << 2) | precClass`, present only for ops that need an explicit
  type (6.3).
- `SEC_OPERANDS`: ULEB128 operands (SLEB128 for switch case values).

## 6. Instruction set

### 6.1 Structure

A block is a sequence of statements. Each statement is encoded in prefix order: its opcode, then
its operands and type tag (if any) in their streams, then its child expressions, each encoded the
same way recursively. Operands are always read from the operand stream in the order listed below.

Sub-blocks referenced by statements are encoded as block IDs. A "`PlusOne`" operand is a block ID
plus one, where 0 means "no block".

### 6.2 Statements

| Op | Name | Operands | Children |
|----|------|----------|----------|
| 1 | `StmtStoreLocal` | local index | value |
| 2 | `StmtStoreGlobal` | global ID | value |
| 3 | `StmtStoreChainLocal` | local index, index count *K* | *K* indices, value |
| 4 | `StmtStoreChainGlobal` | global ID, index count *K* | *K* indices, value |
| 5 | `StmtIfElse` | then block `PlusOne`, else block `PlusOne` | condition (scalar bool) |
| 6 | `StmtLoop` | body block, continue block `PlusOne`, flags | — |
| 7 | `StmtSwitch` | default block `PlusOne`, case count *N*, *N* × (SLEB128 value, block `PlusOne`) | selector (scalar int or uint) |
| 8 | `StmtBreak` | — | — |
| 9 | `StmtContinue` | — | — |
| 10 | `StmtReturn` | — | — |
| 11 | `StmtReturnVal` | — | value |
| 12 | `StmtDiscard` | — | — |
| 13 | `StmtLet` | — | value |

- **Access chains** (`Stmt*Chain*`, `ExprLoadChain*`): each index walks one level of the
  variable's type. A struct step MUST use an `ExprConst` of a non-specialization `int` or `uint`
  scalar below the struct's field count. Vector, matrix, array, and runtime-array steps accept any
  integer expression. A chain has at most 128 steps.
- **`StmtLoop`** is an unconditional loop that exits only through `StmtBreak`. Each iteration runs
  the body block, then the continue block (if any). Flags: bit 0 MUST be set only if the continue
  block contains nothing but store statements (GLSL and MSL then splice it into a `for`
  increment); bit 1 MUST be set if the body contains a `StmtContinue` targeting this loop
  (otherwise `continue` would skip the continue block in GLSL and MSL).
- **`StmtSwitch`** cases do not fall through: each case and the default end with an implicit
  break, and `StmtBreak` inside a case exits the switch. For a `uint` selector, case values are
  reinterpreted as 32-bit unsigned bit patterns. Encoders MUST NOT exceed 32,766 cases per switch
  (the SPIR-V limit). GLSL and MSL additionally limit the total number of cases across nested
  switches to 65,536.
- **`StmtReturnVal`** is reserved for future non-entry functions and MUST NOT appear in
  `irVersion = 1` packages. Entries return with `StmtReturn` or by reaching the end of their root
  block.
- **`StmtDiscard`** is only valid in fragment entries.

### 6.3 Expressions

| Op | Name | Tag | Operands | Children |
|----|------|-----|----------|----------|
| 14 | `ExprLocalLet` | — | De Bruijn distance | — |
| 15 | `ExprConst` | — | `(constId << 1) \| isHalf` | — |
| 16 | `ExprLoadLocal` | — | `(localIndex << 2) \| prec` | — |
| 17 | `ExprLoadGlobal` | — | `(globalId << 2) \| prec` | — |
| 18 | `ExprLoadChainLocal` | — | local index, `(K << 2) \| prec` | *K* indices |
| 19 | `ExprLoadChainGlobal` | — | global ID, `(K << 2) \| prec` | *K* indices |
| 20 | `ExprWidthCast` | yes | — | value |
| 21 | `ExprConstruct` | yes | arity *N* | *N* arguments |
| 22 | `ExprExtract` | — | `(K << 2) \| prec`, *K* literal indices | composite |
| 23 | `ExprInsert` | yes | *K*, *K* literal indices | value, composite |
| 24 | `ExprSwizzle` | — | `len \| (prec << 3) \| (same ? 0x20 : 0)`, then a packed mask if `same`, else *len* component indices | `v1` if `same`, else `v1`, `v2` |
| 25 | `ExprVecDynExtract` | — | prec | vector, index |
| 26 | `ExprVecDynInsert` | — | prec | vector, value, index |
| 27 | `ExprSpvUnary` | 6.4 | `(UirUnaryOp << 2) \| prec` | operand |
| 28 | `ExprSpvBinary` | 6.4 | `(UirBinaryOp << 2) \| prec` | 2 operands |
| 29 | `ExprSelect` | yes | — | condition, true value, false value |
| 30 | `ExprExtInst` | 6.4 | `(UirExtOp << 2) \| prec` | arity from the `UirExtOp` table |
| 31 | `ExprTexOp` | yes | `spv::Op`, image-operands mask, sampler global ID, image type ID, extra count *E* | coordinate, [Dref or gather component], *E* extra operands |
| 32 | `ExprImageQuery` | yes | query `spv::Op`, sampler global ID, image type ID, has-argument (0 or 1) | [argument] |
| 33 | `ExprClipSpaceFixup` | — | uniform-block global ID `PlusOne`, field index | position (float `vec4`) |

Details:

- **`ExprConst`**: `isHalf = 1` gives the value `RelaxedHalf16` precision (MSL emits a `half`
  literal); otherwise it is `High32`.
- **Loads**: the `prec` field is the precision of the loaded value. MSL inserts a `half` / `float`
  conversion when it differs from the variable's `precClass`.
- **`ExprConstruct`**: the tag type MUST be a vector, matrix, array, or struct. An arity of 0 is
  only valid for structs.
- **`ExprExtract` / `ExprInsert`**: *K* MUST be in 1..8. Each literal index walks one level, as
  in access chains. The precision is stored in the low 2 bits of `ExprExtract`'s first operand,
  while `ExprInsert` stores *K* unshifted (its type comes from the tag).
- **`ExprSwizzle`**: `len` (bits 0..2) is 1..4, `prec` occupies bits 3..4. In the single-vector
  form (`same`), the mask packs 2 bits per component, least significant first:
  `component[i] = (mask >> 2i) & 3`. In the two-vector form, an index below `len(v1)` selects from
  `v1` and higher indices select from `v2`; `0xFFFFFFFF` denotes an undefined component and is
  only allowed in the two-vector form. `v1` and `v2` MUST be vectors with the same element type.
- **`ExprTexOp`**:
  - The image op MUST be in `OpImageSampleImplicitLod`..`OpImageRead`.
  - Has a second positional child when the image op is a Dref sample (`OpImageSample*Dref*`),
    `OpImageGather` (component), or `OpImageDrefGather` (Dref).
  - The extra operands follow the SPIR-V image-operand order of the mask bits (Bias, Lod,
    Grad dx and dy, ConstOffset / Offset, Sample, ...). *E* MUST equal the operand count implied by
    the mask, the mask MUST fit in 8 bits, and *E* is at most 8.
  - Explicit-LOD sample ops MUST have Lod or Grad.
  - The sampler global MUST be of a sampled-image type (or an image type for `OpImageFetch` and
    `OpImageRead`), and the image type ID MUST be that sampled image's image type.
  - For subpass inputs (`OpImageRead` on `TF_IMAGE_SUBPASS`), GLSL treats the coordinate as an
    offset added to `gl_FragCoord.xy`, SPIR-V preserves `OpImageRead`, and MSL uses framebuffer
    fetch (`[[color(N)]]` fragment parameters indexed by `GF_HAS_INPUT_ATT`) and ignores the
    coordinate.
- **`ExprImageQuery`**: the query op MUST be in `OpImageQuerySizeLod`..`OpImageQuerySamples`. The
  has-argument operand MUST be 1 exactly for `OpImageQuerySizeLod`
  (argument: LOD) and `OpImageQueryLod` (argument: sampling coordinate), and 0 otherwise.
- **`ExprClipSpaceFixup`** always produces a `highp` `vec4`. It marks the end of the vertex
  position computation, where each backend applies its clip-space convention:
  - GLSL remaps depth as `vec4(p.xy, p.z * c.x + p.w * c.y, p.w)`, where `c` is the given field
    of the given uniform-block global (for Filament, the `vec2` `frameUniforms.clipControl`). The
    field's type MUST be the built-in `vec2`, `vec3`, or `vec4` (`TypeId` 14..16); only `.x` and
    `.y` are read. If the global operand is 0, the
    position passes through unchanged.
  - SPIR-V negates `p.y` (Vulkan's Y axis points down) and ignores the operands.
  - MSL passes the position through unchanged.

Reserved compute opcodes:

| Op | Name | Tag | Operands | Children |
|----|------|-----|----------|----------|
| 34 | `StmtImageStore` | — | image global ID, image-operands mask, extra count *E* | coordinate, texel, *E* extra |
| 35 | `StmtControlBarrier` | — | execution scope, memory scope, memory semantics | — |
| 36 | `StmtMemoryBarrier` | — | memory scope, memory semantics | — |
| 37 | `ExprAtomicChainGlobal` | yes | atomic `spv::Op`, memory scope, memory semantics, global ID, chain length *K*, value count *V* | *K* indices, *V* values |
| 38 | `ExprAtomicImage` | yes | atomic `spv::Op`, memory scope, memory semantics, image global ID, value count *V* | coordinate, sample, *V* values |
| 39 | `ExprArrayLength` | — | global ID, member index | — (always `highp uint`) |
| 40 | `ExprSubgroupOp` | yes | group `spv::Op`, execution scope, group operation, argument count *N* | *N* arguments |

The encoding of opcodes 34..40 is defined above, and readers can skip and type them, but no
`irVersion = 1` emitter generates code for them yet: rehydration fails if they are reached.

Opcode values 0 and 41..255 are invalid.

### 6.4 Type tags and type inference

Most expressions do not store their type: emitters infer `(typeId, precClass)` from the opcode and
the operand types (`inferExprTypeAndPrec()` in `UirEmitCommon.cpp`). A type tag is present exactly
when `opNeedsExplicitTag(op, subOp)` in `Format.h` returns `true`:

- Always for `ExprWidthCast`, `ExprConstruct`, `ExprInsert`, `ExprSelect`, `ExprTexOp`,
  `ExprImageQuery`, `ExprAtomicChainGlobal`, `ExprAtomicImage`, and `ExprSubgroupOp`.
- For `ExprSpvUnary`, `ExprSpvBinary`, and `ExprExtInst`, only when the sub-op is at or above
  `UNARY_FIRST_TAGGED` (18), `BIN_FIRST_TAGGED` (36), or `EXT_FIRST_TAGGED` (60), respectively.
  These are the integer, conversion, bit, and mixed-matrix ops whose result type cannot be
  deduced from the operands alone.

For untagged ops, the inferred result type is:

- The type of the **first** operand for arithmetic, `ER_SAME` extended ops, and the other
  "same type" ops. Operand order therefore matters: for example `BOP_VEC_TIMES_S` takes the
  vector first.
- The bool scalar or vector of matching size for comparisons, `UOP_IS_NAN`, and `UOP_IS_INF`;
  `bool` for `UOP_ANY` and `UOP_ALL`.
- The element type for `BOP_DOT`, the column type for `BOP_MAT_TIMES_V`, and the transposed
  matrix for `UOP_TRANSPOSE`.
- `float`, `uint`, `vec2`, or `vec4` for extended ops whose return rule is `ER_FLOAT`, `ER_UINT`,
  `ER_VEC2`, or `ER_VEC4` (lengths, distances, determinants, and pack / unpack ops).

The precision of an untagged op is the low 2 bits of its sub-op operand, except that an
`Explicit16` operand keeps `Explicit16` through all non-boolean results (pass-through ops,
transpose, dot, matrix × vector, dynamic extract, extract, and swizzle). Swizzles of 16-bit
element types are always `Explicit16`.

Sub-op numbering is fixed by `UirUnaryOp`, `UirBinaryOp`, and `UirExtOp` in `Format.h`. The
untagged sub-ops come first, and the most frequent ones are numbered below 32, so that
`(subOp << 2) | prec` fits in a single ULEB128 byte.

### 6.5 Value bindings (`StmtLet`)

`StmtLet` evaluates its child once and pushes the result on a lexical binding stack. Its type and
precision are inferred from the child. `ExprLocalLet d` refers to the binding pushed `d` bindings
earlier (0 = the most recent). Bindings are visible to the following statements of the same block
and to all blocks nested within them, and are popped when their block ends. A distance that
reaches past the bottom of the stack is invalid.

### 6.6 Precision classes

| `PrecisionClass` | ESSL | SPIR-V | MSL |
|------------------|------|--------|-----|
| 0 `High32` | `highp` | no decoration | `float` / `int` / `uint` |
| 1 `RelaxedHalf16` | `mediump` | `RelaxedPrecision` | `half` / `short` / `ushort` |
| 2 `RelaxedKeep32OnMsl` | `mediump` | `RelaxedPrecision` | `float` (coordinates, Dref, struct members) |
| 3 `Explicit16` | `mediump` | `RelaxedPrecision` | `half` / `short` / `ushort` |

`Explicit16` differs from `RelaxedHalf16` only in type inference (6.4): it is never widened by
inference. Native 16-bit storage types are expressed by scalar types with a bit width of 16
(5.2).

The precision of every value is resolved offline. `ExprWidthCast` marks the points where MSL must
convert between `half` and `float`; it is a no-op on the other targets.

## 7. Specialization constants

### 7.1 Modes

Rehydration is controlled by `RehydrateOptions::specMode`:

- `FOLD_AND_PRUNE` (default): specialization constants are evaluated with their overridden or
  default values and emitted as ordinary constants.
- `NATIVE`: specialization constants are emitted natively (`OpSpecConstant*` in SPIR-V,
  function constants in MSL, preprocessor-style constants in GLSL). GLSL always emits concrete
  array sizes; SPIR-V and MSL MAY use the specialization constant as an array length.

In both modes, an `StmtIfElse` or `ExprSelect` whose condition is directly an `ExprConst`
referencing a non-specialization, non-composite `bool` constant is pruned to the taken branch.
Conditions computed by other expressions (for example `!c`) are not folded. Encoders SHOULD
express specialization-dependent conditions as `SpecOp` constants referenced by `ExprConst`, so
that they fold in `FOLD_AND_PRUNE` mode.

Overrides are passed in `RehydrateOptions::specOverrides`. An override is applied only if its
value kind matches the constant's type (`bool`; `int32_t` or `uint32_t` for integers and bools;
`float` for floats).

### 7.2 Intrinsic spec IDs

Spec IDs 2032..2046 (`kIntrinsicSpecIdFirst`..`kIntrinsicSpecIdLast`) are reserved for values the
rehydrator resolves itself, in both modes. Encoders MUST NOT assign any other spec ID in this
range, so new intrinsics can be added without colliding with engine or user spec constants. The
range stays below 2047 because glslang stores `constant_id` in 11 bits. All other spec IDs are
opaque to the format. The assigned intrinsics are:

| Spec ID | Name | Value |
|---------|------|-------|
| 2045 | `SPEC_ID_EMULATE_TEXTURE_GATHER` | `true` with `workaroundPowerVr`, or for ESSL 3.00 output |
| 2046 | `SPEC_ID_FLIP_RT_Y` | `false` for GLSL, `true` for SPIR-V and MSL |

### 7.3 Evaluation

`UirPackageView::evaluateConstants()` evaluates the constant pool in `ConstId` order. `SpecOp`
constants are evaluated with 32-bit integer semantics for the opcodes accepted by
`isSupportedSpecOp()` (conversions, integer arithmetic, comparisons, logical ops, `OpSelect`,
shifts, and bitwise ops). Division and remainder by zero, and `INT32_MIN / -1`, yield
well-defined results instead of trapping. In `NATIVE` mode, a `SpecOp` stays specialized only if it
still depends on a specialization constant after boolean absorption (`true || x`,
`false && x`, and `OpSelect` with a constant condition).

`getComputeGroupSize()` evaluates workgroup-size constants separately, with overrides applied but
without resolving the reserved spec IDs. Its evaluation is bounded (depth 16, 256 nodes); when the
bound is reached, the remaining sub-expression evaluates to 1. `Null` constants evaluate to 0
(which SPIR-V rehydration rejects), and composites evaluate to 1.

## 8. Driver workarounds

`RehydrateOptions` selects backend-specific workarounds at rehydration time. The IR itself stays
identical.

| Option | Effect |
|--------|--------|
| `es310` | Emit `#version 310 es` (or `430` for desktop GLSL) instead of `300 es` (or `410`). Version 3.10 / 4.30 is also selected automatically when the entry uses storage buffers or multisampled textures. |
| `forceDesktopGlsl` | Emit desktop GLSL even for mobile-shader-model entries. |
| `workaroundPowerVr` | Forces texture-gather emulation (`SPEC_ID_EMULATE_TEXTURE_GATHER`) in all emitters. In GLSL, also rewrites `gl_InstanceID` as `((1 + gl_InstanceID) - 1)`. |
| `stripTextureBiasOffset` | Adreno: drop the LOD bias and the offset (constant or not) from implicit-LOD sampling ops only (`isImplicitLodTexOp()`). Explicit-LOD, fetch, gradient, and gather ops are untouched. Implemented by the GLSL and SPIR-V emitters. |
| `scalarizeHighpStructs` | Adreno: scalarize structs flagged `TF_HAS_HIGHP_MEMBER`. Reserved; not implemented yet. |
| `symbolResolver` | Optional callback that supplies struct and UBO field names (for example for debugging tools). Without it, GLSL and MSL name fields `_f<index>`, and SPIR-V emits no member names. Push-constant fields are named from `StructFieldRecord::stride`; GLSL and MSL fall back to `_pc<index>`, and in SPIR-V a resolver name takes precedence. |
| `multiviewViewCount` | View count for GLSL `layout(num_views = N) in;` in vertex entries with `FEAT_USES_MULTIVIEW` (default 2). MUST be at least 1; it is not validated. |

## 9. `MAT_UIRS` Metal sideband

`MAT_UIRS` describes Metal argument-buffer layouts:

```
uint16_t        profileCount;
uint16_t        descCount;
MslProfileSlice profiles[profileCount];  // { uint16_t start; uint16_t count; } into descs
MslSidebandDesc descs[descCount];
```

`MslSidebandDesc` (8 bytes):

| Field | Width | Meaning |
|-------|-------|---------|
| `set` | u8 | Descriptor set (0..3; MSL argument buffer `[[buffer(21 + set)]]`). Descriptors in sets 4 and above are ignored. |
| `binding` | u8 | Binding. The MSL resource ID is `2 * binding`, plus 1 for the sampler. |
| `stageMask` | u8 | Bits 0..1: vertex, fragment; bit 4: compute; bits 2..3: dynamic-offset slot + 1, or 0 |
| `kindAndFlags` | u8 | Bits 0..4: kind (0 = UBO, 1 = SSBO, 2 = 2D, 3 = 2D array, 4 = cube, 5 = 3D, 6 = external, 7 = cube array, 8 = 2D MS, 9 = 2D MS array); bits 5..6: format (0 = float, 1 = int, 2 = uint); bit 7: dynamic offset |
| `nameStrId` | u16 | ABI name string offset |
| `typeNameStrId` | u16 | Block type name string offset (UBO / SSBO only, else 0) |

An entry selects its profile with bits 4..7 of `EntryRecord::supportedApiMask`. If the index is out
of range, all descriptors of the sideband apply.

The `irVersion = 1` MSL emitter declares argument-buffer resources only from sideband
descriptors, so MSL entries that use UBOs or textures currently require `MAT_UIRS`.

> **Future work:** the Metal runtime integration is expected to derive these layouts from the
> material's existing descriptor-set layout metadata, making `MAT_UIRS` unnecessary inside
> Filament. This does not change the format.

## 10. Validation

### 10.1 Reader

`UirPackageView::parse()` MUST reject a payload, without reading out of bounds and without
allocating, if any of the following holds:

- The magic or `irVersion` does not match, or `typeCount`, `constCount`, or `globalCount` is below
  its material base (96, 32, 64) or above 65,535.
- A section is misaligned or extends past the payload, or the string pool is not NUL-terminated.
- A pool's stored count does not match its header and presence mask, or its records overflow the
  section.
- A type has an invalid kind; a wrapper type (vector, matrix, array, runtime array, sampled image,
  pointer) references a missing type; an array, struct field, or local variable is
  `void`; or a type has an invalid vector, matrix, image, or scalar shape, or an invalid escaped
  array stride.
- With at most 2,048 stored types: the type graph contains a cycle, or a chain of nested types
  deeper than 32 (this includes a type that references itself). With more stored types, the
  reader only rejects wrapper chains longer than 64 hops (including wrapper self-references);
  struct cycles, including a struct containing itself, are left to the emitters, which bound type
  recursion to depth 32 and fail cleanly.
- A struct references more fields than available; the total number of struct field references
  exceeds 131,072.
- A constant has a type that does not match its kind, references a literal or child outside its
  pool, references a child with an equal or greater `ConstId`, or is a `SpecOp` with an
  unsupported opcode or arity; the total number of constant child references exceeds 262,144.
- A global or local variable has an inconsistent pointer type, or a global references a string
  outside the pool.
- An interface list references a missing global.
- An entry references a missing function, an interface slice outside the list, or invalid compute
  metadata. (The entry's spec-constant list is validated on read instead; see 5.5.)
- A function references a missing return type, block, or local-variable slice.
- A block extends past `SEC_OPCODES`, or block tag or operand offsets are out of range or
  decreasing.
- The `MAT_UIRS` sideband is truncated, a profile slice exceeds the descriptor array, or a
  descriptor references a string outside the pool.

Some encoder requirements in this document are not checked by the reader, notably entry ordering,
reserved fields, the intrinsic spec-ID range, and loop flags. (References to built-in `TypeId` 54..63
and `ConstId` 28..31 are rejected wherever the reader checks a reference.)

### 10.2 Emitters

Instruction streams are validated during rehydration: emitters check operands, IDs, block
references, and types against the pools as they decode, and enforce fixed work budgets:

| Limit | Value |
|-------|-------|
| Rehydrated shader size (`MAX_REHYDRATED_SHADER_SIZE`) | 4 MiB |
| Block nesting depth | 64 |
| Expression nesting depth | 256 |
| Type nesting depth | 32 |
| Constant nesting depth (GLSL / SPIR-V) | 32 / 64 |
| Block visits per entry (GLSL, SPIR-V) | 65,536 |
| Statement visits per entry (GLSL / SPIR-V) | 262,144 / 524,288 |
| Expression visits per entry (GLSL / SPIR-V) | 1,048,576 / 2,097,152 |
| Work operations per entry (MSL) | 8,388,608 |

When a budget is exceeded or any check fails, the emitter returns `false` and clears its output.

## 11. Rehydration targets

| Target | Function | Output |
|--------|----------|--------|
| GLSL | `rehydrateGlsl()` | `#version 300 es` / `310 es` for mobile entries, `#version 410` / `430` for desktop entries or with `forceDesktopGlsl`. Fragment ESSL shaders declare `precision mediump float` and `int`. |
| SPIR-V | `rehydrateSpirv()` | SPIR-V 1.3 module (generator magic `0x46554952`). Fragment entries use `OriginUpperLeft`; compute entries emit `LocalSize` from `getComputeGroupSize()`. |
| MSL | `rehydrateMsl()` | Vertex and fragment entries named `main0`. Push constants at `[[buffer(20)]]`, descriptor sets 0..3 as argument buffers at `[[buffer(21..24)]]`, dynamic offsets at `[[buffer(25)]]` (matching Filament's Metal backend). Subpass inputs bind as fragment `[[color(N)]]` framebuffer-fetch parameters. Rehydration fails if a resource used by the entry is in descriptor set 4 or higher; sideband descriptors in those sets are ignored. |

Compute entries can only be rehydrated to SPIR-V in `irVersion = 1`, and only if they use opcodes
1..33. The MSL emitter rejects compute entries, and the GLSL emitter does not emit workgroup
layouts.

Rehydration is deterministic: the same payload and options produce the same output. Float literals
are formatted independently of the C locale.

## 12. Compatibility

- Readers MUST reject payloads with `irVersion != 1`.
- `irVersion = 1` is **not yet frozen**: the offline encoder (`libs/filamat/src/uir/`, gated
  behind the opt-in `matc --universal-ir` flag) is pre-release and experimental, and the runtime
  does not consume `MAT_UIR ` yet. Until `irVersion = 1` is frozen for release, the format may
  still change without a version bump.
- Once frozen, the built-in ID tables and ID ranges (section 4), the record layouts (sections 3
  and 5), and the opcode and sub-op numbering (section 6) are fixed for `irVersion = 1`;
  changing them requires a new `irVersion`.
- Shared-ID assignments, spec IDs outside the intrinsic range, and all names are encoder
  conventions, not part of the format. Changes to the engine's shaders (new, renamed, or removed
  uniform blocks, samplers, structs, or spec constants) therefore never require a new `irVersion`;
  they only change the encoded materials, which Filament already versions with
  `MATERIAL_VERSION`.
- The compute hooks (stage 2, `ComputeEntryMeta`, `RuntimeArray`, storage images, `TF_STD430`,
  compute feature flags, the compute built-in globals, and the encoding of opcodes 34..40) are part
  of `irVersion = 1` and cost nothing in graphics-only materials. Implementing them in the
  emitters does not change the format.
- Encoders MUST NOT reference reserved IDs (built-in `TypeId` 54..63, built-in `ConstId` 28..31)
  and MUST set reserved fields to 0.
