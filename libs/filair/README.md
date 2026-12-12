# filair

`filair` is Filament's Universal Shader IR runtime library. It reads the `MAT_UIR ` material chunk
(the "universal IR", `irVersion = 1`) and rehydrates a single structured, pre-optimized shader
representation into the shading language required by the active backend:

| Backend | Output                                          | Entry point       |
|---------|-------------------------------------------------|-------------------|
| OpenGL  | ESSL 3.00 / 3.10, or desktop GLSL 4.10 / 4.30   | `rehydrateGlsl()` |
| Vulkan  | SPIR-V 1.3                                      | `rehydrateSpirv()`|
| Metal   | MSL                                             | `rehydrateMsl()`  |
| WebGPU  | WGSL (not implemented yet)                      | —                 |

The binary format is specified in [SPEC.md](SPEC.md).

## Status

`filair` is **private to Filament**. Its headers are not installed in the public SDK, and the format
may still evolve before the universal IR becomes the default material format. Today:

- The reader and the GLSL, SPIR-V, and MSL emitters are implemented and tested for vertex and
  fragment entries, supporting both single-function payloads (`UirHeader::flags == 0`, fast path)
  and multi-function acyclic-DAG payloads (`HDR_HAS_FUNC_EXT`, opcodes `StmtCall = 41` and
  `ExprCall = 42`, `StmtReturnVal = 11`, `FUNC_NOINLINE`, by-value / `Function`-pointer /
  first-class `UniformConstant` sampler parameters, and structural `FUNC_EXTERNAL_IMPORT`
  reservation). Compute entries can be read and rehydrated to SPIR-V for opcodes 1..33, 41, and 42
  (the reserved compute opcodes 34..40 are not emitted yet and are rejected by the encoder).
- An experimental, opt-in offline encoder lives in `libs/filamat/src/uir/`, exposed via the
  internal `matc --universal-ir` (and `--no-legacy`) flags, the root CMake option
  `FILAMENT_USE_UNIVERSAL_IR` (`OFF` by default), and the private
  `MaterialBuilder::useUniversalIr()` API. `irVersion = 1` is not yet frozen, and the Filament
  runtime does not consume `MAT_UIR ` yet. Default legacy `.filamat` generation and loading are
  unchanged.

## Layout

```
include/filair/EncoderHelpers.h  Private tables, type inference, and offline encoder helpers
include/filair/Format.h          Wire-format structures, enums, and LEB128 helpers (irVersion = 1)
include/filair/Reader.h          UirPackageView (zero-copy validating reader) and RehydrateOptions
include/filair/Rehydrate.h       TextBuffer, rehydrateGlsl(), rehydrateSpirv(), rehydrateMsl()
src/UirReader.cpp                Parsing, validation, and specialization-constant evaluation
src/UirEmitCommon.{h,cpp}        Built-in tables, type inference, call-graph helpers, and formatters
src/UirToGlsl.cpp                GLSL / ESSL emitter
src/UirToSpirv.cpp               SPIR-V emitter
src/UirToMsl.cpp                 MSL emitter
tests/test_filair.cpp            Unit, adversarial, and zero-allocation tests
tests/test_filair_fuzz.cpp       Malformed-input fuzz tests
```

## Usage

```c++
#include <filair/Reader.h>
#include <filair/Rehydrate.h>

// `data` points at the MAT_UIR chunk payload. It must outlive the view, and must be 8-byte
// aligned (or preceded by 1 to 7 zero padding bytes up to an 8-byte boundary).
filair::UirPackageView pkg;
if (!pkg.parse(data, size)) {
    // Malformed or unsupported payload.
}

int32_t const entry = pkg.findEntry(shaderModel, variant, stage);
if (entry >= 0) {
    filair::RehydrateOptions options;
    options.specMode = filair::SpecConstMode::FOLD_AND_PRUNE;

    filair::TextBuffer glsl;
    bool const ok = filair::rehydrateGlsl(pkg, uint32_t(entry), options, glsl);
}
```

- `UirPackageView::parse()` is strictly metadata-only (zero heap allocations and zero bytecode
  scans). It validates every section, cross-section reference, and the type and constant graphs
  before returning `true`; call-graph acyclicity is checked during rehydration. After a successful
  parse, the view is read-only and can be shared between threads.
- The `rehydrate*()` functions reuse `thread_local` scratch storage. After the first call on a
  thread, they perform no heap allocation beyond growing the caller's output container.
- On failure, the `rehydrate*()` functions return `false` and clear the output.

## Build options

`filair` is built as the `filair` static library (`libfilair.a`).

| Option                      | Default                                       | Effect |
|-----------------------------|-----------------------------------------------|--------|
| `FILAIR_BUILD_ALL_EMITTERS` | `ON` on host platforms or with `FILAMENT_ENABLE_MATDBG` | Build every emitter regardless of the enabled backends |
| `FILAIR_RUNTIME_ONLY`       | `ON` on device builds without `FILAMENT_BUILD_FILAMAT` | Strip encoder-only tables and helpers |
| `FILAIR_MIN_SIZE`           | Defined for `Release` and `MinSizeRel`, or with `-DFILAIR_MIN_SIZE=ON` | Failed `FILAIR_ASSERT`s trap without printing a diagnostic. Exported to dependents. |

Without `FILAIR_BUILD_ALL_EMITTERS`, emitters follow the enabled backends:
`FILAMENT_SUPPORTS_OPENGL` builds the GLSL emitter, `FILAMENT_SUPPORTS_VULKAN` the SPIR-V emitter,
and `FILAMENT_SUPPORTS_METAL` the MSL emitter. The corresponding `FILAIR_ENABLE_GLSL`,
`FILAIR_ENABLE_SPIRV`, and `FILAIR_ENABLE_MSL` definitions are exported to dependents.

Configuring `FILAIR_RUNTIME_ONLY=ON` together with `FILAMENT_BUILD_FILAMAT=ON` triggers a CMake
`FATAL_ERROR` because `filamat`'s offline encoder requires `filair`'s encoder-only helpers. On
host platforms, configuring `-DFILAIR_RUNTIME_ONLY=ON -DFILAMENT_BUILD_FILAMAT=OFF` is allowed
so runtime-only `filair` / `test_filair` builds can be tested, though root `CMakeLists.txt`
still defines `filamat` via `IS_HOST_PLATFORM` — build only `filair` / `test_filair` rather than
`filamat` or the default `all` target in that configuration.

`filair` compiles with `-Wall -Wextra -Werror -fno-exceptions -fno-rtti` (`/W4` with MSVC).

Float literals are formatted with an exact fast path for common values and a locale-independent
`snprintf("%.9g")` fallback. `filair` does not use `<charconv>`, whose floating-point tables add a
large amount of `.rodata` to Android builds linked with `c++_static`.

## Tests

`test_filair` and `test_filair_fuzz` are built with `FILAMENT_BUILD_TESTING` on host platforms and
are listed in `test/filament-unit-test/test_list.txt`.

```shell
./build.sh -p desktop debug test_filair test_filair_fuzz
./out/cmake-debug/libs/filair/test_filair
./out/cmake-debug/libs/filair/test_filair_fuzz
```

The tests cover:

- Hand-built IR packages rehydrated through all three emitters, with SPIR-V output validated by
  the SPIRV-Tools validator (SPIR-V 1.3 / Vulkan 1.1) when SPIRV-Tools is available.
- Adversarial inputs (malformed sections, cyclic type graphs, oversized counts, overlong LEB128)
  that must be rejected without crashing.
- Specialization-constant evaluation, array-stride encoding, compute workgroup sizes, and the
  driver workarounds.
- A hooked `::operator new` check that warm rehydration performs no heap allocation.
- Locale independence of float formatting (for example under `de_DE.UTF-8`).
- At least 20,000 malformed-input fuzz iterations (`MalformedWire20kIterations`).

## Binary size

`filair` links into `filament.so`, so keep its code and `.rodata` footprint as small as possible.
There is no fixed byte cap, but the following STL facilities must not be used in `include/` or
`src/` because they pull large amounts of `libc++` code or tables into static-STL builds (such as
Android `c++_static`):

- `std::string` (`<string>`) — use `filair::TextBuffer` instead.
- `std::iostream` / streams (`<iostream>`, `<sstream>`) — banned across `filament.so`.
- `<charconv>` float formatting (`std::to_chars`) — use the formatters in `src/UirEmitCommon.h`.

When changing the emitters, check the linked Android `arm64-v8a` (`-Oz`, `-static-libstdc++`,
`-Wl,--gc-sections`) size and verify no `basic_string`, `to_string`, stream, or `to_chars` symbols
are pulled in.
