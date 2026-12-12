/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "OpenGLBlobCache.h"

#include "OpenGLContext.h"

#include <backend/DriverEnums.h>
#include <backend/Platform.h>
#include <backend/Program.h>

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#include <filair/Format.h>
#endif
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
#include <filair/Reader.h>
#endif

#include <private/utils/Tracing.h>

#include <utils/compiler.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Logger.h>

#include <memory>
#include <string_view>
#include <utility>
#include <variant>

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

namespace filament::backend {

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
namespace {

bool isGlslIdentStart(char const c) noexcept {
    unsigned char const uc = static_cast<unsigned char>(c);
    return (uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z') || uc == '_';
}

bool isGlslIdentChar(char const c) noexcept {
    unsigned char const uc = static_cast<unsigned char>(c);
    return isGlslIdentStart(c) || (uc >= '0' && uc <= '9');
}

void skipWsAndComments(std::string_view const src, size_t& pos, bool& atLineStart) noexcept {
    size_t const n = src.size();
    while (pos < n) {
        char const c = src[pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v' || c == '\0') {
            ++pos;
        } else if (c == '\n') {
            ++pos;
            atLineStart = true;
        } else if (c == '/' && pos + 1u < n && src[pos + 1u] == '/') {
            pos += 2u;
            while (pos < n && src[pos] != '\n') {
                if (src[pos] == '\\' && pos + 1u < n) {
                    if (src[pos + 1u] == '\n') {
                        pos += 2u;
                        continue;
                    }
                    if (src[pos + 1u] == '\r' && pos + 2u < n && src[pos + 2u] == '\n') {
                        pos += 3u;
                        continue;
                    }
                }
                ++pos;
            }
        } else if (c == '/' && pos + 1u < n && src[pos + 1u] == '*') {
            pos += 2u;
            while (pos + 1u < n && !(src[pos] == '*' && src[pos + 1u] == '/')) {
                if (src[pos] == '\n') {
                    atLineStart = true;
                }
                ++pos;
            }
            pos = (pos + 1u < n) ? (pos + 2u) : n;
        } else {
            break;
        }
    }
}

void skipPpHorizontal(std::string_view const src, size_t& pos) noexcept {
    size_t const n = src.size();
    while (pos < n) {
        char const c = src[pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
            ++pos;
        } else if (c == '\\' && pos + 1u < n && src[pos + 1u] == '\n') {
            pos += 2u;
        } else if (c == '\\' && pos + 2u < n && src[pos + 1u] == '\r' && src[pos + 2u] == '\n') {
            pos += 3u;
        } else if (c == '/' && pos + 1u < n && src[pos + 1u] == '*') {
            pos += 2u;
            while (pos + 1u < n && !(src[pos] == '*' && src[pos + 1u] == '/')) {
                ++pos;
            }
            pos = (pos + 1u < n) ? (pos + 2u) : n;
        } else {
            break;
        }
    }
}

bool isAtEndOfPpDirective(std::string_view const src, size_t const pos) noexcept {
    size_t const n = src.size();
    return pos >= n || src[pos] == '\n' ||
            (src[pos] == '/' && pos + 1u < n && src[pos + 1u] == '/');
}

std::string_view readIdent(std::string_view const src, size_t& pos) noexcept {
    size_t const start = pos;
    while (pos < src.size() && isGlslIdentChar(src[pos])) {
        ++pos;
    }
    return src.substr(start, pos - start);
}

void skipRestOfPpDirective(std::string_view const src, size_t& pos) noexcept {
    size_t const n = src.size();
    while (pos < n) {
        char const c = src[pos];
        if (c == '\n') {
            ++pos;
            return;
        }
        if (c == '\\' && pos + 1u < n && src[pos + 1u] == '\n') {
            pos += 2u;
        } else if (c == '\\' && pos + 2u < n && src[pos + 1u] == '\r' && src[pos + 2u] == '\n') {
            pos += 3u;
        } else if (c == '/' && pos + 1u < n && src[pos + 1u] == '/') {
            pos += 2u;
            while (pos < n && src[pos] != '\n') {
                if (src[pos] == '\\' && pos + 1u < n) {
                    if (src[pos + 1u] == '\n') {
                        pos += 2u;
                        continue;
                    }
                    if (src[pos + 1u] == '\r' && pos + 2u < n && src[pos + 2u] == '\n') {
                        pos += 3u;
                        continue;
                    }
                }
                ++pos;
            }
            if (pos < n && src[pos] == '\n') {
                ++pos;
            }
            return;
        } else if (c == '/' && pos + 1u < n && src[pos + 1u] == '*') {
            pos += 2u;
            while (pos + 1u < n && !(src[pos] == '*' && src[pos + 1u] == '/')) {
                ++pos;
            }
            pos = (pos + 1u < n) ? (pos + 2u) : n;
        } else {
            ++pos;
        }
    }
}

enum class PpCond : uint8_t {
    UNKNOWN,
    KNOWN_FALSE,
    KNOWN_TRUE,
};

struct PpMacros {
    bool hasDefineVarying = false;
    bool hasDefineVariantHasMot = false;
    bool hasDefineTargetMobile = false;
    bool hasDefineVulkanSemantics = false;
};

struct PpIfFrame {
    bool parentActive = true;
    bool currentActive = true;
    bool seenKnownTrue = false;
};

PpCond evalTrackedMacroDefined(std::string_view const name, PpMacros const& macros) noexcept {
    if (name == "VARIANT_HAS_MOT") {
        return macros.hasDefineVariantHasMot ? PpCond::KNOWN_TRUE : PpCond::KNOWN_FALSE;
    }
    if (name == "TARGET_MOBILE") {
        return macros.hasDefineTargetMobile ? PpCond::KNOWN_TRUE : PpCond::KNOWN_FALSE;
    }
    if (name == "FILAMENT_VULKAN_SEMANTICS") {
        return macros.hasDefineVulkanSemantics ? PpCond::KNOWN_TRUE : PpCond::KNOWN_FALSE;
    }
    return PpCond::UNKNOWN;
}

PpCond ppCondNot(PpCond const v) noexcept {
    if (v == PpCond::KNOWN_TRUE) {
        return PpCond::KNOWN_FALSE;
    }
    if (v == PpCond::KNOWN_FALSE) {
        return PpCond::KNOWN_TRUE;
    }
    return PpCond::UNKNOWN;
}

PpCond ppCondAnd(PpCond const a, PpCond const b) noexcept {
    if (a == PpCond::KNOWN_FALSE || b == PpCond::KNOWN_FALSE) {
        return PpCond::KNOWN_FALSE;
    }
    if (a == PpCond::KNOWN_TRUE && b == PpCond::KNOWN_TRUE) {
        return PpCond::KNOWN_TRUE;
    }
    return PpCond::UNKNOWN;
}

PpCond ppCondOr(PpCond const a, PpCond const b) noexcept {
    if (a == PpCond::KNOWN_TRUE || b == PpCond::KNOWN_TRUE) {
        return PpCond::KNOWN_TRUE;
    }
    if (a == PpCond::KNOWN_FALSE && b == PpCond::KNOWN_FALSE) {
        return PpCond::KNOWN_FALSE;
    }
    return PpCond::UNKNOWN;
}

// Lightweight Kleene 3-valued boolean expression evaluator for `#if` / `#elif` directives
// referencing tracked Filament macros (`VARIANT_HAS_MOT`, `TARGET_MOBILE`,
// `FILAMENT_VULKAN_SEMANTICS`). Bounded recursion depth (`kMaxDepth`) guarantees O(1) stack
// space; any unrecognized syntax or trailing operator conservatively returns `PpCond::UNKNOWN`.
struct PpExprParser {
    std::string_view src;
    size_t& pos;
    PpMacros const& macros;
    bool ok = true;

    static constexpr unsigned kMaxDepth = 16u;

    PpCond parseOr(unsigned const depth) noexcept {
        PpCond lhs = parseAnd(depth);
        while (ok) {
            skipPpHorizontal(src, pos);
            if (pos + 1u < src.size() && src[pos] == '|' && src[pos + 1u] == '|') {
                pos += 2u;
                PpCond const rhs = parseAnd(depth);
                lhs = ppCondOr(lhs, rhs);
            } else {
                break;
            }
        }
        return lhs;
    }

    PpCond parseAnd(unsigned const depth) noexcept {
        PpCond lhs = parseUnary(depth);
        while (ok) {
            skipPpHorizontal(src, pos);
            if (pos + 1u < src.size() && src[pos] == '&' && src[pos + 1u] == '&') {
                pos += 2u;
                PpCond const rhs = parseUnary(depth);
                lhs = ppCondAnd(lhs, rhs);
            } else {
                break;
            }
        }
        return lhs;
    }

    PpCond parseUnary(unsigned const depth) noexcept {
        if (depth >= kMaxDepth) {
            ok = false;
            return PpCond::UNKNOWN;
        }
        skipPpHorizontal(src, pos);
        if (pos >= src.size()) {
            ok = false;
            return PpCond::UNKNOWN;
        }
        bool negate = false;
        while (pos < src.size() && src[pos] == '!') {
            if (pos + 1u < src.size() && src[pos + 1u] == '=') {
                ok = false;
                return PpCond::UNKNOWN;
            }
            ++pos;
            negate = !negate;
            skipPpHorizontal(src, pos);
        }
        if (pos >= src.size()) {
            ok = false;
            return PpCond::UNKNOWN;
        }
        PpCond val = PpCond::UNKNOWN;
        if (src[pos] == '(') {
            ++pos;
            val = parseOr(depth + 1u);
            if (!ok) {
                return PpCond::UNKNOWN;
            }
            skipPpHorizontal(src, pos);
            if (pos >= src.size() || src[pos] != ')') {
                ok = false;
                return PpCond::UNKNOWN;
            }
            ++pos;
        } else if (isGlslIdentStart(src[pos])) {
            std::string_view const tok = readIdent(src, pos);
            if (tok != "defined") {
                ok = false;
                return PpCond::UNKNOWN;
            }
            skipPpHorizontal(src, pos);
            bool const hasParen = (pos < src.size() && src[pos] == '(');
            if (hasParen) {
                ++pos;
                skipPpHorizontal(src, pos);
            }
            if (pos >= src.size() || !isGlslIdentStart(src[pos])) {
                ok = false;
                return PpCond::UNKNOWN;
            }
            std::string_view const macroName = readIdent(src, pos);
            if (hasParen) {
                skipPpHorizontal(src, pos);
                if (pos >= src.size() || src[pos] != ')') {
                    ok = false;
                    return PpCond::UNKNOWN;
                }
                ++pos;
            }
            val = evalTrackedMacroDefined(macroName, macros);
        } else if (src[pos] >= '0' && src[pos] <= '9') {
            bool nonZero = false;
            while (pos < src.size() && src[pos] >= '0' && src[pos] <= '9') {
                if (src[pos] != '0') {
                    nonZero = true;
                }
                ++pos;
            }
            if (pos < src.size() && isGlslIdentChar(src[pos])) {
                // Reject hex (`0x...`), suffixes (`1u`), or malformed tokens conservatively.
                ok = false;
                return PpCond::UNKNOWN;
            }
            val = nonZero ? PpCond::KNOWN_TRUE : PpCond::KNOWN_FALSE;
        } else {
            ok = false;
            return PpCond::UNKNOWN;
        }
        return negate ? ppCondNot(val) : val;
    }
};

PpCond evalPpIfExpr(std::string_view const src, size_t& pos, PpMacros const& macros) noexcept {
    PpExprParser parser{ src, pos, macros };
    PpCond const result = parser.parseOr(0u);
    if (!parser.ok) {
        return PpCond::UNKNOWN;
    }
    skipPpHorizontal(src, pos);
    if (!isAtEndOfPpDirective(src, pos)) {
        return PpCond::UNKNOWN;
    }
    return result;
}

// Inspects a legacy GLSL (Desktop GL or Mobile GLES 3.1+) vertex or fragment shader for any
// top-level inter-stage varying declaration with an explicit `layout(... location = ...)`
// qualifier (`out` for VERTEX, `in` for FRAGMENT, or Filament's unpreprocessed `VARYING` macro
// when `#define VARYING out/in` is active). Evaluates known Filament preprocessor guards
// (`VARIANT_HAS_MOT`, `TARGET_MOBILE`, `FILAMENT_VULKAN_SEMANTICS`, including `#undef`) so dead
// conditional branches do not false-positive, and ignores comments, function bodies/params,
// UBO/struct bodies, VS vertex attributes (`in`), FS color outputs (`out`), `inout`, and
// `uniform` declarations.
bool legacyStageHasVaryingLocations(std::string_view const src, ShaderStage const stage) noexcept {
    if (stage != ShaderStage::VERTEX && stage != ShaderStage::FRAGMENT) {
        return false;
    }
    std::string_view const expectedQual = (stage == ShaderStage::VERTEX) ? "out" : "in";
    size_t const n = src.size();
    size_t pos = 0;
    bool atLineStart = true;
    PpMacros macros{};
    constexpr uint32_t kMaxIfDepth = 64u;
    PpIfFrame ifStack[kMaxIfDepth]{};
    uint32_t ifDepth = 0u;
    uint32_t overflowDepth = 0u;
    bool hasLayoutLocation = false;
    bool hasExpectedStorage = false;
    bool expectLayoutParen = false;

    auto isActive = [&]() noexcept -> bool {
        return ifDepth == 0u || ifStack[ifDepth - 1u].currentActive;
    };

    auto pushIfFrame = [&](PpCond const cond) noexcept {
        if (ifDepth == kMaxIfDepth) {
            ++overflowDepth;
            return;
        }
        bool const parentActive = isActive();
        PpIfFrame frame{};
        frame.parentActive = parentActive;
        if (!parentActive) {
            frame.currentActive = false;
            frame.seenKnownTrue = false;
        } else if (cond == PpCond::KNOWN_TRUE) {
            frame.currentActive = true;
            frame.seenKnownTrue = true;
        } else if (cond == PpCond::KNOWN_FALSE) {
            frame.currentActive = false;
            frame.seenKnownTrue = false;
        } else {
            frame.currentActive = true;
            frame.seenKnownTrue = false;
        }
        ifStack[ifDepth++] = frame;
    };

    auto handlePpDirective = [&]() noexcept {
        ++pos;
        skipPpHorizontal(src, pos);
        std::string_view const dir =
                (pos < n && isGlslIdentStart(src[pos])) ? readIdent(src, pos) : "";
        if (dir == "if") {
            PpCond const cond = (overflowDepth == 0u && isActive())
                    ? evalPpIfExpr(src, pos, macros)
                    : PpCond::UNKNOWN;
            pushIfFrame(cond);
        } else if (dir == "ifdef" || dir == "ifndef") {
            PpCond cond = PpCond::UNKNOWN;
            if (overflowDepth == 0u && isActive()) {
                skipPpHorizontal(src, pos);
                if (pos < n && isGlslIdentStart(src[pos])) {
                    std::string_view const name = readIdent(src, pos);
                    skipPpHorizontal(src, pos);
                    if (isAtEndOfPpDirective(src, pos)) {
                        cond = evalTrackedMacroDefined(name, macros);
                        if (dir == "ifndef") {
                            cond = ppCondNot(cond);
                        }
                    }
                }
            }
            pushIfFrame(cond);
        } else if (dir == "elif") {
            if (overflowDepth == 0u && ifDepth > 0u) {
                PpIfFrame& top = ifStack[ifDepth - 1u];
                if (!top.parentActive || top.seenKnownTrue) {
                    top.currentActive = false;
                } else {
                    PpCond const cond = evalPpIfExpr(src, pos, macros);
                    if (cond == PpCond::KNOWN_TRUE) {
                        top.currentActive = true;
                        top.seenKnownTrue = true;
                    } else if (cond == PpCond::KNOWN_FALSE) {
                        top.currentActive = false;
                    } else {
                        top.currentActive = true;
                    }
                }
            }
        } else if (dir == "else") {
            if (overflowDepth == 0u && ifDepth > 0u) {
                PpIfFrame& top = ifStack[ifDepth - 1u];
                if (!top.parentActive || top.seenKnownTrue) {
                    top.currentActive = false;
                } else {
                    top.currentActive = true;
                    top.seenKnownTrue = true;
                }
            }
        } else if (dir == "endif") {
            if (overflowDepth > 0u) {
                --overflowDepth;
            } else if (ifDepth > 0u) {
                --ifDepth;
            }
        } else if (overflowDepth == 0u && isActive()) {
            if (dir == "define") {
                skipPpHorizontal(src, pos);
                std::string_view const macro =
                        (pos < n && isGlslIdentStart(src[pos])) ? readIdent(src, pos) : "";
                if (macro == "VARYING") {
                    if (pos < n && src[pos] == '(') {
                        macros.hasDefineVarying = false;
                    } else {
                        skipPpHorizontal(src, pos);
                        std::string_view const rhs =
                                (pos < n && isGlslIdentStart(src[pos]))
                                        ? readIdent(src, pos)
                                        : "";
                        skipPpHorizontal(src, pos);
                        macros.hasDefineVarying =
                                (rhs == expectedQual) && isAtEndOfPpDirective(src, pos);
                    }
                } else if (macro == "VARIANT_HAS_MOT") {
                    macros.hasDefineVariantHasMot = true;
                } else if (macro == "TARGET_MOBILE") {
                    macros.hasDefineTargetMobile = true;
                } else if (macro == "FILAMENT_VULKAN_SEMANTICS") {
                    macros.hasDefineVulkanSemantics = true;
                }
            } else if (dir == "undef") {
                skipPpHorizontal(src, pos);
                std::string_view const macro =
                        (pos < n && isGlslIdentStart(src[pos])) ? readIdent(src, pos) : "";
                if (macro == "VARYING") {
                    macros.hasDefineVarying = false;
                } else if (macro == "VARIANT_HAS_MOT") {
                    macros.hasDefineVariantHasMot = false;
                } else if (macro == "TARGET_MOBILE") {
                    macros.hasDefineTargetMobile = false;
                } else if (macro == "FILAMENT_VULKAN_SEMANTICS") {
                    macros.hasDefineVulkanSemantics = false;
                }
            }
        }
        skipRestOfPpDirective(src, pos);
        atLineStart = true;
    };

    while (pos < n) {
        skipWsAndComments(src, pos, atLineStart);
        if (pos >= n) {
            break;
        }
        char const c = src[pos];

        if (c == '#' && atLineStart) {
            handlePpDirective();
            continue;
        }

        atLineStart = false;

        if (!isActive()) {
            ++pos;
            continue;
        }

        bool const isLayoutParen = expectLayoutParen && (c == '(');
        expectLayoutParen = false;

        if (c == ';') {
            if (hasLayoutLocation && hasExpectedStorage) {
                return true;
            }
            hasLayoutLocation = false;
            hasExpectedStorage = false;
            ++pos;
            continue;
        }

        if (c == '{') {
            if (hasLayoutLocation && hasExpectedStorage) {
                return true;
            }
            hasLayoutLocation = false;
            hasExpectedStorage = false;
            size_t braceDepth = 1u;
            ++pos;
            while (pos < n && braceDepth > 0u) {
                skipWsAndComments(src, pos, atLineStart);
                if (pos >= n) {
                    break;
                }
                if (src[pos] == '#' && atLineStart) {
                    handlePpDirective();
                    continue;
                }
                atLineStart = false;
                if (!isActive()) {
                    ++pos;
                    continue;
                }
                if (src[pos] == '{') {
                    ++braceDepth;
                } else if (src[pos] == '}') {
                    --braceDepth;
                }
                ++pos;
            }
            atLineStart = false;
            continue;
        }

        if (isLayoutParen) {
            ++pos;
            size_t parenDepth = 1u;
            bool expectLocationEq = false;
            while (pos < n && parenDepth > 0u) {
                skipWsAndComments(src, pos, atLineStart);
                if (pos >= n) {
                    break;
                }
                char const lc = src[pos];
                if (lc == '#' && atLineStart) {
                    handlePpDirective();
                    continue;
                }
                atLineStart = false;
                if (!isActive()) {
                    ++pos;
                    continue;
                }
                if (lc == '(') {
                    expectLocationEq = false;
                    ++parenDepth;
                    ++pos;
                } else if (lc == ')') {
                    expectLocationEq = false;
                    --parenDepth;
                    ++pos;
                } else if (parenDepth == 1u && lc == '=' && expectLocationEq) {
                    hasLayoutLocation = true;
                    expectLocationEq = false;
                    ++pos;
                } else if (parenDepth == 1u && isGlslIdentStart(lc)) {
                    std::string_view const key = readIdent(src, pos);
                    expectLocationEq = (key == "location");
                } else {
                    expectLocationEq = false;
                    ++pos;
                }
            }
            atLineStart = false;
            continue;
        }

        if (c == '(') {
            size_t parenDepth = 1u;
            ++pos;
            while (pos < n && parenDepth > 0u) {
                skipWsAndComments(src, pos, atLineStart);
                if (pos >= n) {
                    break;
                }
                if (src[pos] == '#' && atLineStart) {
                    handlePpDirective();
                    continue;
                }
                atLineStart = false;
                if (!isActive()) {
                    ++pos;
                    continue;
                }
                if (src[pos] == '(') {
                    ++parenDepth;
                } else if (src[pos] == ')') {
                    --parenDepth;
                }
                ++pos;
            }
            atLineStart = false;
            continue;
        }

        if (isGlslIdentStart(c)) {
            std::string_view const ident = readIdent(src, pos);
            if (ident == "layout") {
                expectLayoutParen = true;
            } else if (ident == expectedQual || (macros.hasDefineVarying && ident == "VARYING")) {
                hasExpectedStorage = true;
            }
            continue;
        }

        ++pos;
    }
    return false;
}

} // namespace

bool shouldOmitVaryingLocationsForMixedStage(bool const isDesktopGl, bool const useModernVer,
        Program::ShaderSource const& shadersSource,
        Program::ShaderIrSources const& shadersIr) noexcept {
    constexpr size_t VS = size_t(ShaderStage::VERTEX);
    constexpr size_t FS = size_t(ShaderStage::FRAGMENT);
    bool const hasUirGraphics = bool(shadersIr[VS]) || bool(shadersIr[FS]);
    bool const hasLegacyGraphics = !shadersSource[VS].empty() || !shadersSource[FS].empty();
    if (!hasUirGraphics || !hasLegacyGraphics) {
        return false;
    }
    // ESSL 3.00 (Mobile GLES 3.0) forbids explicit layout(location) on inter-stage varyings.
    if (!isDesktopGl && !useModernVer) {
        return true;
    }
    bool legacyHasVaryingLocations = false;
    if (!shadersSource[VS].empty()) {
        std::string_view const vsSrc{
            reinterpret_cast<char const*>(shadersSource[VS].data()),
            shadersSource[VS].size()
        };
        legacyHasVaryingLocations = legacyStageHasVaryingLocations(vsSrc, ShaderStage::VERTEX);
    }
    if (!legacyHasVaryingLocations && !shadersSource[FS].empty()) {
        std::string_view const fsSrc{
            reinterpret_cast<char const*>(shadersSource[FS].data()),
            shadersSource[FS].size()
        };
        legacyHasVaryingLocations = legacyStageHasVaryingLocations(fsSrc, ShaderStage::FRAGMENT);
    }
    return !legacyHasVaryingLocations;
}
#endif

struct OpenGLBlobCache::Blob {
    GLenum format;
    char data[];
};

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
uint64_t OpenGLBlobCache::computeStaticTargetFlags(OpenGLContext const& gl) noexcept {
    bool const isDesktopGl = (gl.getShaderModel() == ShaderModel::DESKTOP);
    bool const useModernVer = isDesktopGl
            ? gl.isAtLeastGL<4, 3>()
            : gl.isAtLeastGLES<3, 1>();
    bool const emulateDesktopPacking = isDesktopGl &&
            !gl.isAtLeastGL<4, 2>() && !gl.ext.ARB_shading_language_packing;
    bool const useFramebufferFetch = !isDesktopGl && gl.ext.EXT_shader_framebuffer_fetch;
    bool const workaroundPowerVr = gl.bugs.powervr_shader_workarounds;

    uint64_t flags = uint64_t(kUirGlslSchemaVersion) << kUirSchemaVersionShift;
    if (isDesktopGl) {
        flags |= kUirFlagDesktopGl;
    }
    if (useModernVer) {
        flags |= kUirFlagModernVer;
    }
    if (emulateDesktopPacking) {
        flags |= kUirFlagEmulateDesktopPacking;
    }
    if (useFramebufferFetch) {
        flags |= kUirFlagUseFramebufferFetch;
    }
    if (workaroundPowerVr) {
        flags |= kUirFlagWorkaroundPowerVr;
    }
    return flags;
}

bool OpenGLBlobCache::extractPowerVrWorkaround(
        BlobCacheKey::SpecializationConstants const& specConstants) noexcept {
    // Must match ReservedSpecializationConstants::CONFIG_POWER_VR_SHADER_WORKAROUNDS in
    // EngineEnums.h (backend cannot depend on filabridge).
    constexpr size_t CONFIG_POWER_VR_SHADER_WORKAROUNDS = 5;
    if (specConstants.size() > CONFIG_POWER_VR_SHADER_WORKAROUNDS) {
        if (auto const* b = std::get_if<bool>(
                &specConstants[CONFIG_POWER_VR_SHADER_WORKAROUNDS])) {
            return *b;
        }
    }
    return false;
}

bool OpenGLBlobCache::usesMultiview(bool const isMultiview,
        Program::ShaderIrSources const& shadersIr) noexcept {
    if (isMultiview) {
        return true;
    }
    for (Program::StageIrRef const& ir : shadersIr) {
        if (ir && ir.package->valid() && ir.entryIndex < ir.package->entryCount() &&
                (ir.package->entry(ir.entryIndex).featureFlags &
                        filair::FEAT_USES_MULTIVIEW) != 0u) {
            return true;
        }
    }
    return false;
}
#endif

uint8_t OpenGLBlobCache::extractMultiviewViewCount(
        BlobCacheKey::SpecializationConstants const& specConstants) noexcept {
    // Must match ReservedSpecializationConstants::CONFIG_STEREO_EYE_COUNT in
    // EngineEnums.h (backend cannot depend on filabridge).
    constexpr size_t CONFIG_STEREO_EYE_COUNT = 8;
    if (specConstants.size() > CONFIG_STEREO_EYE_COUNT) {
        if (auto const* v = std::get_if<int32_t>(&specConstants[CONFIG_STEREO_EYE_COUNT])) {
            if (*v >= 1 && *v <= 255) {
                return static_cast<uint8_t>(*v);
            }
        }
    }
    return 2u;
}

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
bool OpenGLBlobCache::shouldOmitVaryingLocations(bool const isDesktopGl, bool const useModernVer,
        Program::ShaderSource const& shadersSource,
        Program::ShaderIrSources const& shadersIr) noexcept {
    return shouldOmitVaryingLocationsForMixedStage(
            isDesktopGl, useModernVer, shadersSource, shadersIr);
}
#endif

OpenGLBlobCache::OpenGLBlobCache(OpenGLContext& gl) noexcept
    : mCachingSupported(gl.gets.num_program_binary_formats >= 1)
#if FILAMENT_SUPPORTS_UNIVERSAL_IR && !defined(FILAMENT_SILENCE_NOT_SUPPORTED_BY_ES2)
      , mGlTargetFlags(computeStaticTargetFlags(gl))
#endif
{
}

GLuint OpenGLBlobCache::retrieve(BlobCacheKey* outKey, Platform& platform,
        Program const& program) const noexcept {
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);
    if (!mCachingSupported || !platform.hasRetrieveBlobFunc()) {
        // the key is never updated in that case
        return 0;
    }

    GLuint programId = 0;

#ifndef FILAMENT_SILENCE_NOT_SUPPORTED_BY_ES2
#if FILAMENT_SUPPORTS_UNIVERSAL_IR
    uint64_t effectiveFlags = mGlTargetFlags;
    if (program.hasShaderIr()) {
        auto const& specConstants = program.getSpecializationConstants();
        if (extractPowerVrWorkaround(specConstants)) {
            effectiveFlags |= kUirFlagWorkaroundPowerVr;
        }
        bool const isDesktopGl = (mGlTargetFlags & kUirFlagDesktopGl) != 0u;
        bool const useModernVer = (mGlTargetFlags & kUirFlagModernVer) != 0u;
        if (shouldOmitVaryingLocations(isDesktopGl, useModernVer,
                program.getShadersSource(), program.getShadersIr())) {
            effectiveFlags |= kUirFlagOmitVaryingLocations;
        }
        if (usesMultiview(program.isMultiview(), program.getShadersIr())) {
            uint8_t const numViews = extractMultiviewViewCount(specConstants);
            effectiveFlags |= (uint64_t(numViews) << kUirMultiviewShift);
        }
    }

    BlobCacheKey key = BlobCacheKey::create(program, effectiveFlags);
#else
    BlobCacheKey key{ BlobCacheKey::computeProgramId(program),
            program.getSpecializationConstants() };
#endif

    // FIXME: use a static buffer to avoid systematic allocation
    // always attempt with 64 KiB
    constexpr size_t DEFAULT_BLOB_SIZE = 65536;
    std::unique_ptr<Blob, decltype(&::free)> blob{ (Blob*)malloc(DEFAULT_BLOB_SIZE), &::free };

    size_t const blobSize = platform.retrieveBlob(
            key.data(), key.size(), blob.get(), DEFAULT_BLOB_SIZE);

    if (blobSize > 0) {
        if (blobSize > DEFAULT_BLOB_SIZE) {
            // our buffer was too small, retry with the correct size
            blob.reset((Blob*)malloc(blobSize));
            platform.retrieveBlob(
                    key.data(), key.size(), blob.get(), blobSize);
        }

        GLsizei const programBinarySize = GLsizei(blobSize - sizeof(Blob));

        programId = glCreateProgram();

        { // scope for systrace
            FILAMENT_TRACING_NAME(FILAMENT_TRACING_CATEGORY_FILAMENT, "glProgramBinary");
            glProgramBinary(programId, blob->format, blob->data, programBinarySize);
        }

        // Verify the program retrieved from the blob cache. `glProgramBinary` can succeed but
        // result in an unlinked program, so we must check both `glGetError()` and the
        // `GL_LINK_STATUS`. This can happen if, for instance, the graphics driver has been updated.
        // If loading fails, we return 0 to fall back to a normal compilation and link.
        GLenum glError = glGetError();
        GLint linkStatus = GL_FALSE;
        if (glError == GL_NO_ERROR) {
            glGetProgramiv(programId, GL_LINK_STATUS, &linkStatus);
        }

        if (UTILS_UNLIKELY(glError != GL_NO_ERROR || linkStatus != GL_TRUE)) {
            LOG(WARNING) << "Failed to load program binary, name=" << program.getName().c_str_safe()
                         << ", size=" << blobSize << ", format=" << blob->format
                         << ", glError=" << glError << ", linkStatus=" << linkStatus;
            glDeleteProgram(programId);
            programId = 0;
        }
    }

    if (UTILS_LIKELY(outKey)) {
        using std::swap;
        swap(*outKey, key);
    }
#endif

    return programId;
}

void OpenGLBlobCache::insert(Platform& platform,
        BlobCacheKey const& key, GLuint program) noexcept {
    FILAMENT_TRACING_CALL(FILAMENT_TRACING_CATEGORY_FILAMENT);
    if (!mCachingSupported || !platform.hasInsertBlobFunc()) {
        // the key is never updated in that case
        return;
    }

#ifndef FILAMENT_SILENCE_NOT_SUPPORTED_BY_ES2
    GLenum format;
    GLint programBinarySize = 0;
    { // scope for systrace
        FILAMENT_TRACING_NAME(FILAMENT_TRACING_CATEGORY_FILAMENT, "glGetProgramiv");
        glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &programBinarySize);
    }
    if (programBinarySize) {
        size_t const size = sizeof(Blob) + programBinarySize;
        std::unique_ptr<Blob, decltype(&::free)> blob{ (Blob*)malloc(size), &::free };
        if (UTILS_LIKELY(blob)) {
            { // scope for systrace
                FILAMENT_TRACING_NAME(FILAMENT_TRACING_CATEGORY_FILAMENT, "glGetProgramBinary");
                glGetProgramBinary(program, programBinarySize,
                        &programBinarySize, &format, blob->data);
            }
            GLenum const error = glGetError();
            if (error == GL_NO_ERROR) {
                blob->format = format;
                platform.insertBlob(key.data(), key.size(), blob.get(), size);
            }
        }
    }
#endif
}

} // namespace filament::backend
