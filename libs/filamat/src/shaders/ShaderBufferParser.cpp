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

#include "ShaderBufferParser.h"

#include <private/filament/BufferInterfaceBlock.h>

#include <backend/DriverEnums.h>

#include <utils/BitmaskEnum.h>
#include <utils/CString.h>
#include <utils/Logger.h>
#include <utils/Slice.h>
#include <utils/debug.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace filamat {

using namespace filament;
using namespace filament::backend;
using namespace utils;

namespace {

bool isGlslIdentStart(char c) noexcept {
    unsigned char const uch = static_cast<unsigned char>(c);
    return std::isalpha(uch) || c == '_';
}

bool isGlslIdentChar(char c) noexcept {
    unsigned char const uch = static_cast<unsigned char>(c);
    return std::isalnum(uch) || c == '_';
}

size_t skipGlslTrivia(std::string_view src, size_t pos) noexcept {
    while (pos < src.size()) {
        char const c = src[pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v') {
            ++pos;
        } else if (c == '/' && pos + 1 < src.size() && src[pos + 1] == '/') {
            pos += 2;
            while (pos < src.size() && src[pos] != '\n') {
                ++pos;
            }
        } else if (c == '/' && pos + 1 < src.size() && src[pos + 1] == '*') {
            pos += 2;
            while (pos + 1 < src.size() && !(src[pos] == '*' && src[pos + 1] == '/')) {
                ++pos;
            }
            pos = (pos + 1 < src.size()) ? (pos + 2) : src.size();
        } else {
            break;
        }
    }
    return pos;
}

void appendNewlinesFromSpan(std::string& out, std::string_view src, size_t begin, size_t end) {
    for (size_t k = begin; k < end && k < src.size(); ++k) {
        if (src[k] == '\n') {
            out.push_back('\n');
        }
    }
}

bool isDeclaredBuffer(
        Slice<const std::string_view> declaredNames, std::string_view name) noexcept {
    for (std::string_view const declared : declaredNames) {
        if (declared == name) {
            return true;
        }
    }
    return false;
}

bool mayContainBufferDeclaration(std::string_view src) noexcept {
    return src.find("buffer") != std::string_view::npos;
}

bool isMemoryQualifierToken(std::string_view tok, uint8_t* outBit) noexcept {
    using Q = BufferInterfaceBlock::Qualifier;
    if (tok == "coherent")  { *outBit = uint8_t(Q::COHERENT);  return true; }
    if (tok == "volatile")  { *outBit = uint8_t(Q::VOLATILE);  return true; }
    if (tok == "restrict")  { *outBit = uint8_t(Q::RESTRICT);  return true; }
    if (tok == "readonly")  { *outBit = uint8_t(Q::READONLY);  return true; }
    if (tok == "writeonly") { *outBit = uint8_t(Q::WRITEONLY); return true; }
    return false;
}

bool isPrecisionQualifierToken(std::string_view tok) noexcept {
    return tok == "lowp" || tok == "mediump" || tok == "highp";
}

enum class MatrixLayoutQualifier : uint8_t {
    NONE = 0,
    COLUMN_MAJOR,
    ROW_MAJOR,
};

// Parses `(...)` immediately following a `layout` token (`src[openParenPos] == '('`), advancing
// `outAfterCloseParen` past the matching `)`. Sets `outHasDisallowed` to true if the qualifier
// list is empty or contains anything other than comma-separated `row_major` / `column_major`
// identifiers. Updates `inOutMatrixLayout` with the last matrix layout qualifier seen.
bool parseBufferLayoutQualifier(std::string_view src, size_t openParenPos,
        size_t& outAfterCloseParen, bool& outHasDisallowed,
        MatrixLayoutQualifier& inOutMatrixLayout) noexcept {
    if (openParenPos >= src.size() || src[openParenPos] != '(') {
        return false;
    }
    size_t p = openParenPos + 1;
    int depth = 1;
    bool expectIdent = true;
    bool sawAnyItem = false;
    bool disallowed = false;
    MatrixLayoutQualifier lastLayout = inOutMatrixLayout;

    while (p < src.size() && depth > 0) {
        p = skipGlslTrivia(src, p);
        if (p >= src.size()) {
            break;
        }
        char const ch = src[p];
        if (ch == '(') {
            ++depth;
            disallowed = true;
            ++p;
            continue;
        }
        if (ch == ')') {
            --depth;
            ++p;
            continue;
        }
        if (depth > 1) {
            disallowed = true;
            ++p;
            continue;
        }
        if (ch == ',') {
            if (expectIdent) {
                disallowed = true;
            }
            expectIdent = true;
            ++p;
            continue;
        }
        if (expectIdent && isGlslIdentStart(ch)) {
            size_t const start = p++;
            while (p < src.size() && isGlslIdentChar(src[p])) {
                ++p;
            }
            std::string_view const ident = src.substr(start, p - start);
            sawAnyItem = true;
            expectIdent = false;
            if (ident == "row_major") {
                lastLayout = MatrixLayoutQualifier::ROW_MAJOR;
            } else if (ident == "column_major") {
                lastLayout = MatrixLayoutQualifier::COLUMN_MAJOR;
            } else {
                disallowed = true;
            }
            continue;
        }
        disallowed = true;
        ++p;
    }

    if (depth != 0) {
        return false;
    }
    if (!sawAnyItem || expectIdent) {
        disallowed = true;
    }
    outAfterCloseParen = p;
    if (disallowed) {
        outHasDisallowed = true;
    } else {
        inOutMatrixLayout = lastLayout;
    }
    return true;
}

struct ParsedBufferHeader {
    std::string_view blockName;
    size_t endPos = 0;
    uint8_t shaderQualifiers = 0;
    bool hasDisallowedLayoutQualifier = false;
    MatrixLayoutQualifier matrixLayout = MatrixLayoutQualifier::NONE;
};

// Attempts to parse `type_qualifier block_name` (where `type_qualifier` is any combination of
// `layout(...)`, memory qualifiers `coherent|volatile|restrict|readonly|writeonly`, and `buffer`
// in any GLSL 4.20+ / ESSL 3.10+ order) when immediately followed (after trivia/comments) by `{`.
std::optional<ParsedBufferHeader> tryParseBufferDeclarationHeader(
        std::string_view src, size_t startPos) noexcept {
    size_t cursor = startPos;
    uint8_t quals = 0;
    bool sawBuffer = false;
    bool hasDisallowedLayout = false;
    MatrixLayoutQualifier matrixLayout = MatrixLayoutQualifier::NONE;

    while (cursor < src.size() && isGlslIdentStart(src[cursor])) {
        size_t const tokStart = cursor;
        ++cursor;
        while (cursor < src.size() && isGlslIdentChar(src[cursor])) {
            ++cursor;
        }
        std::string_view const tok = src.substr(tokStart, cursor - tokStart);

        if (tok == "layout") {
            size_t const p = skipGlslTrivia(src, cursor);
            size_t afterParen = p;
            if (!parseBufferLayoutQualifier(src, p, afterParen, hasDisallowedLayout,
                        matrixLayout)) {
                return std::nullopt;
            }
            cursor = skipGlslTrivia(src, afterParen);
            continue;
        }

        uint8_t qualBit = 0;
        if (isMemoryQualifierToken(tok, &qualBit)) {
            quals |= qualBit;
            cursor = skipGlslTrivia(src, cursor);
            continue;
        }

        if (tok == "buffer") {
            if (sawBuffer) {
                return std::nullopt;
            }
            sawBuffer = true;
            cursor = skipGlslTrivia(src, cursor);
            continue;
        }

        if (!sawBuffer) {
            return std::nullopt;
        }
        size_t const bracePos = skipGlslTrivia(src, cursor);
        if (bracePos >= src.size() || src[bracePos] != '{') {
            return std::nullopt;
        }
        return ParsedBufferHeader{
            .blockName = tok,
            .endPos = cursor,
            .shaderQualifiers = quals,
            .hasDisallowedLayoutQualifier = hasDisallowedLayout,
            .matrixLayout = matrixLayout,
        };
    }

    return std::nullopt;
}

// Lightweight preprocessor conditional tracker so `#if 0 ... #endif`, `#ifdef` / `#ifndef`, and
// `#ifndef HEADER_GUARD_H` / `#define HEADER_GUARD_H` blocks inside included GLSL
// headers do not skew brace-depth tracking or expose inactive buffer blocks.
class PreprocessorTracker {
public:
    explicit PreprocessorTracker(
            MaterialBuilder::PreprocessorDefineList const* defines = nullptr) {
        if (defines) {
            for (auto const& d : *defines) {
                if (!d.name.empty()) {
                    mDefinedMacros.emplace(d.name);
                }
            }
        }
    }

    bool isActive() const noexcept {
        return mFrames.empty() || mFrames.back().branchActive;
    }

    void handleDirective(std::string_view line) {
        size_t pos = 0;
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) {
            ++pos;
        }
        if (pos >= line.size() || line[pos] != '#') {
            return;
        }
        pos = skipWs(line, pos + 1);
        std::string_view const kw = readIdent(line, pos);
        if (kw.empty()) {
            return;
        }
        pos = skipWs(line, pos);
        bool const parentActive = isActive();

        if (kw == "ifdef") {
            std::string_view const ident = readIdent(line, pos);
            bool const cond = parentActive && isMacroDefined(ident);
            mFrames.push_back({ parentActive, cond, cond });
        } else if (kw == "ifndef") {
            std::string_view const ident = readIdent(line, pos);
            bool const cond = parentActive && !isMacroDefined(ident);
            mFrames.push_back({ parentActive, cond, cond });
        } else if (kw == "if") {
            bool const cond = parentActive && evalSimpleExpr(line.substr(pos));
            mFrames.push_back({ parentActive, cond, cond });
        } else if (kw == "elif") {
            if (!mFrames.empty()) {
                auto& f = mFrames.back();
                if (!f.parentActive || f.anyBranchTaken) {
                    f.branchActive = false;
                } else {
                    bool const cond = evalSimpleExpr(line.substr(pos));
                    f.branchActive = cond;
                    f.anyBranchTaken = cond;
                }
            }
        } else if (kw == "else") {
            if (!mFrames.empty()) {
                auto& f = mFrames.back();
                f.branchActive = f.parentActive && !f.anyBranchTaken;
                f.anyBranchTaken = true;
            }
        } else if (kw == "endif") {
            if (!mFrames.empty()) {
                mFrames.pop_back();
            }
        } else if (kw == "define" && parentActive) {
            std::string_view const ident = readIdent(line, pos);
            if (!ident.empty()) {
                mDefinedMacros.emplace(ident);
            }
        } else if (kw == "undef" && parentActive) {
            std::string_view const ident = readIdent(line, pos);
            if (!ident.empty()) {
                mDefinedMacros.erase(ident);
            }
        }
    }

private:
    struct Frame {
        bool parentActive = true;
        bool branchActive = true;
        bool anyBranchTaken = false;
    };

    static size_t skipWs(std::string_view s, size_t p) noexcept {
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r')) {
            ++p;
        }
        return p;
    }

    static std::string_view readIdent(std::string_view s, size_t& p) noexcept {
        if (p >= s.size() || !isGlslIdentStart(s[p])) {
            return {};
        }
        size_t const start = p++;
        while (p < s.size() && isGlslIdentChar(s[p])) {
            ++p;
        }
        return s.substr(start, p - start);
    }

    bool isMacroDefined(std::string_view ident) const noexcept {
        if (ident.empty()) {
            return false;
        }
        return mDefinedMacros.find(ident) != mDefinedMacros.end();
    }

    bool evalSimpleExpr(std::string_view expr) const noexcept {
        // Strip trailing comments and whitespace.
        size_t p = skipWs(expr, 0);
        size_t end = expr.size();
        for (size_t k = p; k + 1 < expr.size(); ++k) {
            if (expr[k] == '/' && (expr[k + 1] == '/' || expr[k + 1] == '*')) {
                end = k;
                break;
            }
        }
        while (end > p && (expr[end - 1] == ' ' || expr[end - 1] == '\t' ||
                expr[end - 1] == '\r' || expr[end - 1] == '\n')) {
            --end;
        }
        expr = expr.substr(p, end - p);
        if (expr == "0") {
            return false;
        }
        if (expr == "1") {
            return true;
        }
        bool negated = false;
        size_t q = 0;
        while (q < expr.size() && expr[q] == '!') {
            negated = !negated;
            q = skipWs(expr, q + 1);
        }
        std::string_view const kw = readIdent(expr, q);
        if (kw == "defined") {
            q = skipWs(expr, q);
            bool hasParen = false;
            if (q < expr.size() && expr[q] == '(') {
                hasParen = true;
                q = skipWs(expr, q + 1);
            }
            std::string_view const ident = readIdent(expr, q);
            q = skipWs(expr, q);
            if (hasParen && q < expr.size() && expr[q] == ')') {
                q = skipWs(expr, q + 1);
            }
            if (!ident.empty() && q == expr.size()) {
                bool const val = isMacroDefined(ident);
                return negated ? !val : val;
            }
        }
        // Default unknown GLSL preprocessor expressions (e.g. MATERIAL_FEATURE_LEVEL >= 2) to active.
        return true;
    }

    std::unordered_set<std::string_view> mDefinedMacros;
    std::vector<Frame> mFrames;
};

struct ParsedStandaloneBufferLayout {
    size_t endPos = 0;
    bool hasDisallowedLayoutQualifier = false;
    MatrixLayoutQualifier matrixLayout = MatrixLayoutQualifier::NONE;
};

// Detects standalone default SSBO layout qualifier declarations such as `layout(std430) buffer;`
// or `layout(row_major) buffer;` at global scope without falsely matching non-SSBO layout
// declarations such as `layout(location = 1) out float outAlpha;`.
std::optional<ParsedStandaloneBufferLayout> tryParseStandaloneBufferLayoutDeclaration(
        std::string_view src, size_t startPos) noexcept {
    size_t cursor = startPos;
    bool sawBuffer = false;
    bool hasLayout = false;
    bool hasDisallowedLayout = false;
    MatrixLayoutQualifier matrixLayout = MatrixLayoutQualifier::NONE;

    while (cursor < src.size() && isGlslIdentStart(src[cursor])) {
        size_t const tokStart = cursor++;
        while (cursor < src.size() && isGlslIdentChar(src[cursor])) {
            ++cursor;
        }
        std::string_view const tok = src.substr(tokStart, cursor - tokStart);

        if (tok == "layout") {
            size_t const p = skipGlslTrivia(src, cursor);
            size_t afterParen = p;
            if (!parseBufferLayoutQualifier(src, p, afterParen, hasDisallowedLayout,
                        matrixLayout)) {
                return std::nullopt;
            }
            hasLayout = true;
            cursor = skipGlslTrivia(src, afterParen);
            continue;
        }

        uint8_t qualBit = 0;
        if (isMemoryQualifierToken(tok, &qualBit)) {
            cursor = skipGlslTrivia(src, cursor);
            continue;
        }

        if (tok == "buffer") {
            if (sawBuffer) {
                return std::nullopt;
            }
            sawBuffer = true;
            cursor = skipGlslTrivia(src, cursor);
            continue;
        }

        return std::nullopt;
    }

    if (hasLayout && sawBuffer && cursor < src.size() && src[cursor] == ';') {
        return ParsedStandaloneBufferLayout{
            .endPos = cursor + 1,
            .hasDisallowedLayoutQualifier = hasDisallowedLayout,
            .matrixLayout = matrixLayout,
        };
    }
    return std::nullopt;
}

bool isMemberPreTypeQualifierToken(std::string_view tok) noexcept {
    uint8_t unused = 0;
    return isMemoryQualifierToken(tok, &unused) ||
           tok == "precise" || tok == "invariant" ||
           tok == "flat" || tok == "smooth" || tok == "noperspective" ||
           tok == "centroid" || tok == "sample" || tok == "const";
}

bool isPrecisionBearingGlslType(std::string_view t) noexcept {
    return t == "float" || t == "int"   || t == "uint"  ||
           t == "vec2"  || t == "vec3"  || t == "vec4"  ||
           t == "ivec2" || t == "ivec3" || t == "ivec4" ||
           t == "uvec2" || t == "uvec3" || t == "uvec4" ||
           t == "mat2"  || t == "mat3"  || t == "mat4"  ||
           t == "mat2x2" || t == "mat2x3" || t == "mat2x4" ||
           t == "mat3x2" || t == "mat3x3" || t == "mat3x4" ||
           t == "mat4x2" || t == "mat4x3" || t == "mat4x4";
}

bool isNonPrecisionBuiltinGlslType(std::string_view t) noexcept {
    return t == "bool"   ||
           t == "bvec2"  || t == "bvec3"  || t == "bvec4" ||
           t == "double" || t == "dvec2"  || t == "dvec3" || t == "dvec4" ||
           t == "dmat2"  || t == "dmat3"  || t == "dmat4" ||
           t == "dmat2x2" || t == "dmat2x3" || t == "dmat2x4" ||
           t == "dmat3x2" || t == "dmat3x3" || t == "dmat3x4" ||
           t == "dmat4x2" || t == "dmat4x3" || t == "dmat4x4";
}

struct ParsedStructBlockInfo {
    std::string normalizedBody;
    std::string missingPrecision;
    std::vector<std::string_view> referencedStructs;
};

using StageStructMap = std::unordered_map<std::string_view, ParsedStructBlockInfo>;

void validateBlockMemberTokens(std::vector<std::string_view> const& tokens,
        size_t start, size_t end, StageStructMap& stageStructs,
        std::string& outMissingPrecision,
        std::vector<std::string_view>& outReferencedStructs) {
    size_t k = start;
    while (k < end) {
        if (tokens[k] == ";") {
            ++k;
            continue;
        }

        bool hasPrecision = false;
        while (k < end) {
            if (tokens[k] == "layout" && k + 1 < end && tokens[k + 1] == "(") {
                int parenDepth = 1;
                k += 2;
                while (k < end && parenDepth > 0) {
                    if (tokens[k] == "(") {
                        ++parenDepth;
                    } else if (tokens[k] == ")") {
                        --parenDepth;
                    }
                    ++k;
                }
            } else if (isPrecisionQualifierToken(tokens[k])) {
                hasPrecision = true;
                ++k;
            } else if (isMemberPreTypeQualifierToken(tokens[k])) {
                ++k;
            } else {
                break;
            }
        }
        if (k >= end) {
            break;
        }

        if (tokens[k] == "struct") {
            ++k;
            std::string_view inlineName;
            if (k < end && isGlslIdentStart(tokens[k][0])) {
                inlineName = tokens[k++];
            }
            if (k < end && tokens[k] == "{") {
                size_t const innerStart = k + 1;
                int depth = 1;
                ++k;
                while (k < end && depth > 0) {
                    if (tokens[k] == "{") {
                        ++depth;
                    } else if (tokens[k] == "}") {
                        --depth;
                    }
                    ++k;
                }
                size_t const innerEnd = (depth == 0) ? (k - 1) : k;
                std::string innerMissing;
                std::vector<std::string_view> innerRefs;
                validateBlockMemberTokens(tokens, innerStart, innerEnd, stageStructs,
                        innerMissing, innerRefs);
                if (!inlineName.empty()) {
                    std::string innerNorm;
                    bool prevWord = false;
                    for (size_t m = innerStart; m < innerEnd; ++m) {
                        bool const isWord = isGlslIdentStart(tokens[m][0]) ||
                                std::isdigit(static_cast<unsigned char>(tokens[m][0]));
                        if (prevWord && isWord) {
                            innerNorm.push_back(' ');
                        }
                        innerNorm.append(tokens[m]);
                        prevWord = isWord;
                    }
                    stageStructs[inlineName] = ParsedStructBlockInfo{
                        .normalizedBody = std::move(innerNorm),
                        .missingPrecision = innerMissing,
                        .referencedStructs = innerRefs,
                    };
                }
                if (outMissingPrecision.empty() && !innerMissing.empty()) {
                    outMissingPrecision = inlineName.empty()
                            ? innerMissing
                            : (std::string(inlineName) + "." + innerMissing);
                }
                outReferencedStructs.insert(outReferencedStructs.end(),
                        innerRefs.begin(), innerRefs.end());
            }
        } else if (isGlslIdentStart(tokens[k][0])) {
            std::string_view const typeName = tokens[k++];
            size_t peek = k;
            while (peek < end && tokens[peek] == "[") {
                int bracketDepth = 1;
                ++peek;
                while (peek < end && bracketDepth > 0) {
                    if (tokens[peek] == "[") {
                        ++bracketDepth;
                    } else if (tokens[peek] == "]") {
                        --bracketDepth;
                    }
                    ++peek;
                }
            }
            std::string_view const declName =
                    (peek < end && isGlslIdentStart(tokens[peek][0]))
                            ? tokens[peek]
                            : std::string_view{};

            if (isPrecisionBearingGlslType(typeName)) {
                if (!hasPrecision && outMissingPrecision.empty()) {
                    outMissingPrecision = declName.empty()
                            ? std::string(typeName)
                            : (std::string(typeName) + " " + std::string(declName));
                }
            } else if (!isNonPrecisionBuiltinGlslType(typeName)) {
                outReferencedStructs.push_back(typeName);
            }
        }

        // Advance past the terminating ';' of this member declaration.
        int nestedBraces = 0;
        while (k < end) {
            if (tokens[k] == "{") {
                ++nestedBraces;
            } else if (tokens[k] == "}" && nestedBraces > 0) {
                --nestedBraces;
            } else if (tokens[k] == ";" && nestedBraces == 0) {
                ++k;
                break;
            }
            ++k;
        }
    }
}

void resolveReferencedStructs(std::vector<std::string_view> const& rootRefs,
        StageStructMap const& stageStructs,
        std::string& inOutNormalizedSignature,
        std::string& inOutMissingPrecision) {
    std::unordered_set<std::string_view> visited;

    auto dfs = [&](auto& self, std::string_view structName, std::string const& prefix) -> void {
        if (!visited.insert(structName).second) {
            return;
        }
        auto const it = stageStructs.find(structName);
        if (it == stageStructs.end()) {
            return;
        }
        ParsedStructBlockInfo const& info = it->second;
        inOutNormalizedSignature.append("\nstruct ");
        inOutNormalizedSignature.append(structName);
        inOutNormalizedSignature.push_back('{');
        inOutNormalizedSignature.append(info.normalizedBody);
        inOutNormalizedSignature.push_back('}');

        std::string const nextPrefix = prefix.empty()
                ? std::string(structName)
                : (prefix + "." + std::string(structName));
        if (inOutMissingPrecision.empty() && !info.missingPrecision.empty()) {
            inOutMissingPrecision = nextPrefix + "." + info.missingPrecision;
        }
        for (std::string_view const childRef : info.referencedStructs) {
            self(self, childRef, nextPrefix);
        }
    };

    for (std::string_view const ref : rootRefs) {
        dfs(dfs, ref, {});
    }
}

// Scans the `{ ... }` body of a storage buffer or struct block starting at `openBracePos`
// (`src[openBracePos] == '{'`), advancing `outAfterCloseBracePos` right past the matching closing
// `}` while keeping `pp` updated on preprocessor directives, detecting member-level `layout(...)`
// qualifiers, collecting active tokens, and building a whitespace/comment/directive-normalized
// token representation for cross-stage equivalence validation.
template <typename PP>
bool scanStructuredBlockBody(std::string_view src, size_t openBracePos, PP& pp,
        std::vector<std::string_view>* outTokens,
        std::string* outNormalizedBody, size_t& outAfterCloseBracePos,
        bool& outHasMemberLayout) {
    outHasMemberLayout = false;
    int blockDepth = 1;
    size_t j = openBracePos + 1;
    bool atLineStart = false;
    bool prevWasWordOrNum = false;

    while (j < src.size() && blockDepth > 0) {
        char const ch = src[j];

        if (ch == '/' && j + 1 < src.size() && src[j + 1] == '/') {
            j += 2;
            while (j < src.size() && src[j] != '\n') {
                ++j;
            }
            continue;
        }
        if (ch == '/' && j + 1 < src.size() && src[j + 1] == '*') {
            j += 2;
            while (j + 1 < src.size() && !(src[j] == '*' && src[j + 1] == '/')) {
                ++j;
            }
            j = (j + 1 < src.size()) ? (j + 2) : src.size();
            continue;
        }
        if (ch == '"') {
            size_t const start = j++;
            while (j < src.size() && src[j] != '"') {
                if (src[j] == '\\' && j + 1 < src.size()) {
                    ++j;
                }
                ++j;
            }
            if (j < src.size()) {
                ++j;
            }
            if (pp.isActive()) {
                std::string_view const lit = src.substr(start, j - start);
                if (outTokens) {
                    outTokens->push_back(lit);
                }
                if (outNormalizedBody) {
                    outNormalizedBody->append(lit);
                    prevWasWordOrNum = false;
                }
            }
            atLineStart = false;
            continue;
        }
        if (ch == '#' && atLineStart) {
            size_t const start = j;
            while (j < src.size()) {
                if (src[j] == '\\' && j + 1 < src.size() && src[j + 1] == '\n') {
                    j += 2;
                    continue;
                }
                if (src[j] == '\n') {
                    break;
                }
                ++j;
            }
            pp.handleDirective(src.substr(start, j - start));
            atLineStart = false;
            continue;
        }
        if (ch == '\n') {
            atLineStart = true;
            ++j;
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\f' || ch == '\v') {
            ++j;
            continue;
        }
        atLineStart = false;

        if (!pp.isActive()) {
            ++j;
            continue;
        }

        if (ch == '{') {
            ++blockDepth;
            if (outTokens) {
                outTokens->push_back(src.substr(j, 1));
            }
            if (outNormalizedBody) {
                outNormalizedBody->push_back('{');
                prevWasWordOrNum = false;
            }
            ++j;
            continue;
        }
        if (ch == '}') {
            --blockDepth;
            if (blockDepth > 0) {
                if (outTokens) {
                    outTokens->push_back(src.substr(j, 1));
                }
                if (outNormalizedBody) {
                    outNormalizedBody->push_back('}');
                    prevWasWordOrNum = false;
                }
            }
            ++j;
            continue;
        }

        unsigned char const uch = static_cast<unsigned char>(ch);
        if (isGlslIdentStart(ch) || std::isdigit(uch)) {
            size_t const tokStart = j++;
            while (j < src.size() &&
                    (isGlslIdentChar(src[j]) ||
                            (std::isdigit(uch) && src[j] == '.'))) {
                ++j;
            }
            std::string_view const tok = src.substr(tokStart, j - tokStart);
            if (tok == "layout") {
                size_t const parenPos = skipGlslTrivia(src, j);
                if (parenPos < src.size() && src[parenPos] == '(') {
                    MatrixLayoutQualifier unusedLayout = MatrixLayoutQualifier::NONE;
                    size_t afterParen = parenPos;
                    if (!parseBufferLayoutQualifier(src, parenPos, afterParen,
                                outHasMemberLayout, unusedLayout)) {
                        outHasMemberLayout = true;
                    }
                }
            }
            if (outTokens) {
                outTokens->push_back(tok);
            }
            if (outNormalizedBody) {
                if (prevWasWordOrNum) {
                    outNormalizedBody->push_back(' ');
                }
                outNormalizedBody->append(tok);
                prevWasWordOrNum = true;
            }
            continue;
        }

        if (outTokens) {
            outTokens->push_back(src.substr(j, 1));
        }
        if (outNormalizedBody) {
            outNormalizedBody->push_back(ch);
            prevWasWordOrNum = false;
        }
        ++j;
    }

    outAfterCloseBracePos = j;
    return blockDepth == 0;
}

} // anonymous namespace

std::optional<std::string> rewriteShaderBufferDeclarations(
        std::string_view src, Slice<const std::string_view> declaredBufferNames,
        MaterialBuilder::PreprocessorDefineList const* defines) {
    if (!mayContainBufferDeclaration(src)) {
        return std::nullopt;
    }

    std::string out;
    out.reserve(src.size() + 128);
    bool atLineStart = true;
    int braceDepth = 0;
    bool changed = false;
    PreprocessorTracker pp(defines);

    size_t i = 0;
    while (i < src.size()) {
        char const c = src[i];

        // Copy line comments verbatim.
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') {
            size_t const start = i;
            i += 2;
            while (i < src.size() && src[i] != '\n') {
                ++i;
            }
            out.append(src.substr(start, i - start));
            continue;
        }

        // Copy block comments verbatim.
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '*') {
            size_t const start = i;
            i += 2;
            while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) {
                ++i;
            }
            i = (i + 1 < src.size()) ? (i + 2) : src.size();
            out.append(src.substr(start, i - start));
            continue;
        }

        // Copy string literals verbatim (e.g. in `#line` paths).
        if (c == '"') {
            size_t const start = i++;
            while (i < src.size() && src[i] != '"') {
                if (src[i] == '\\' && i + 1 < src.size()) {
                    ++i;
                }
                ++i;
            }
            if (i < src.size()) {
                ++i;
            }
            out.append(src.substr(start, i - start));
            atLineStart = false;
            continue;
        }

        // Track and copy preprocessor directives verbatim.
        if (c == '#' && atLineStart) {
            size_t const start = i;
            while (i < src.size()) {
                if (src[i] == '\\' && i + 1 < src.size() && src[i + 1] == '\n') {
                    i += 2;
                    continue;
                }
                if (src[i] == '\n') {
                    break;
                }
                ++i;
            }
            std::string_view const directive = src.substr(start, i - start);
            pp.handleDirective(directive);
            out.append(directive);
            atLineStart = false;
            continue;
        }

        if (c == '\n') {
            out.push_back('\n');
            atLineStart = true;
            ++i;
            continue;
        }
        if (c != ' ' && c != '\t' && c != '\r' && c != '\f' && c != '\v') {
            atLineStart = false;
        }

        if (!pp.isActive()) {
            out.push_back(c);
            ++i;
            continue;
        }

        if (c == '{') {
            ++braceDepth;
            out.push_back(c);
            ++i;
            continue;
        }
        if (c == '}') {
            if (braceDepth > 0) {
                --braceDepth;
            }
            out.push_back(c);
            ++i;
            continue;
        }

        if (isGlslIdentStart(c)) {
            if (braceDepth == 0) {
                if (auto const parsed = tryParseBufferDeclarationHeader(src, i);
                        parsed.has_value()) {
                    bool const isDeclared =
                            isDeclaredBuffer(declaredBufferNames, parsed->blockName);
                    if (parsed->hasDisallowedLayoutQualifier) {
                        out.append("\n#error \"Only 'row_major' and 'column_major' layout(...) "
                                   "qualifiers are allowed on storage buffer '");
                        out.append(parsed->blockName);
                        out.append("'; Filament automatically assigns descriptor bindings and "
                                   "std430 layout.\"\n");
                        out.append(src.substr(i, parsed->endPos - i));
                    } else if (!isDeclared) {
                        out.append("\n#error \"Storage buffer '");
                        out.append(parsed->blockName);
                        out.append("' is not registered on this material.\"\n");
                        out.append(src.substr(i, parsed->endPos - i));
                    } else {
                        if (parsed->matrixLayout == MatrixLayoutQualifier::ROW_MAJOR) {
                            out.append("layout(row_major) ");
                        } else if (parsed->matrixLayout == MatrixLayoutQualifier::COLUMN_MAJOR) {
                            out.append("layout(column_major) ");
                        }
                        out.append("FILAMENT_BUFFER_LAYOUT_");
                        out.append(parsed->blockName);
                        out.append(" buffer ");
                        out.append(parsed->blockName);
                        out.append("_ssbo");
                        appendNewlinesFromSpan(out, src, i, parsed->endPos);
                    }
                    i = parsed->endPos;
                    changed = true;
                    continue;
                }
                if (auto const standalone = tryParseStandaloneBufferLayoutDeclaration(src, i);
                        standalone.has_value() && standalone->hasDisallowedLayoutQualifier) {
                    out.append("\n#error \"Only 'row_major' and 'column_major' layout(...) "
                               "qualifiers are allowed on storage buffers; Filament automatically "
                               "assigns descriptor bindings and std430 layout.\"\n");
                    changed = true;
                }
            }

            size_t const identStart = i++;
            while (i < src.size() && isGlslIdentChar(src[i])) {
                ++i;
            }
            out.append(src.substr(identStart, i - identStart));
            continue;
        }

        out.push_back(c);
        ++i;
    }

    if (!changed) {
        return std::nullopt;
    }
    return out;
}

bool extractShaderBuffers(std::string_view src,
        ShaderStageFlags const stage,
        MaterialBuilder::PreprocessorDefineList const& defines,
        std::vector<ShaderBufferDeclaration>& inOutBuffers) noexcept {
    if (!mayContainBufferDeclaration(src)) {
        return true;
    }

    bool atLineStart = true;
    int braceDepth = 0;
    PreprocessorTracker pp(&defines);
    StageStructMap stageStructs;
    MatrixLayoutQualifier defaultBufferMatrixLayout = MatrixLayoutQualifier::NONE;

    size_t i = 0;
    while (i < src.size()) {
        char const c = src[i];

        if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') {
            i += 2;
            while (i < src.size() && src[i] != '\n') {
                ++i;
            }
            continue;
        }
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < src.size() && !(src[i] == '*' && src[i + 1] == '/')) {
                ++i;
            }
            i = (i + 1 < src.size()) ? (i + 2) : src.size();
            continue;
        }
        if (c == '"') {
            ++i;
            while (i < src.size() && src[i] != '"') {
                if (src[i] == '\\' && i + 1 < src.size()) {
                    ++i;
                }
                ++i;
            }
            if (i < src.size()) {
                ++i;
            }
            atLineStart = false;
            continue;
        }
        if (c == '#' && atLineStart) {
            size_t const start = i;
            while (i < src.size()) {
                if (src[i] == '\\' && i + 1 < src.size() && src[i + 1] == '\n') {
                    i += 2;
                    continue;
                }
                if (src[i] == '\n') {
                    break;
                }
                ++i;
            }
            pp.handleDirective(src.substr(start, i - start));
            atLineStart = false;
            continue;
        }
        if (c == '\n') {
            atLineStart = true;
            ++i;
            continue;
        }
        if (c != ' ' && c != '\t' && c != '\r' && c != '\f' && c != '\v') {
            atLineStart = false;
        }
        if (!pp.isActive()) {
            ++i;
            continue;
        }
        if (c == '{') {
            ++braceDepth;
            ++i;
            continue;
        }
        if (c == '}') {
            if (braceDepth > 0) {
                --braceDepth;
            }
            ++i;
            continue;
        }

        if (isGlslIdentStart(c)) {
            if (braceDepth == 0) {
                if (auto const parsed = tryParseBufferDeclarationHeader(src, i);
                        parsed.has_value()) {
                    if (parsed->hasDisallowedLayoutQualifier) {
                        LOG(ERROR) << "Error: only 'row_major' and 'column_major' layout(...) "
                                      "qualifiers are allowed on storage buffer \""
                                   << parsed->blockName
                                   << "\"; Filament automatically assigns descriptor bindings and "
                                      "std430 layout.";
                        return false;
                    }
                    using Q = BufferInterfaceBlock::Qualifier;
                    if ((parsed->shaderQualifiers & uint8_t(Q::READONLY)) &&
                            (parsed->shaderQualifiers & uint8_t(Q::WRITEONLY))) {
                        LOG(ERROR) << "Error: storage buffer \"" << parsed->blockName
                                   << "\" cannot be both 'readonly' and 'writeonly'.";
                        return false;
                    }

                    size_t const openBracePos = skipGlslTrivia(src, parsed->endPos);
                    std::vector<std::string_view> blockTokens;
                    std::string normalizedBody;
                    size_t afterCloseBracePos = openBracePos;
                    bool hasDisallowedMemberLayout = false;
                    if (openBracePos >= src.size() || src[openBracePos] != '{' ||
                            !scanStructuredBlockBody(src, openBracePos, pp, &blockTokens,
                                    &normalizedBody, afterCloseBracePos,
                                    hasDisallowedMemberLayout)) {
                        LOG(ERROR) << "Error: unterminated storage buffer block \""
                                   << parsed->blockName << "\".";
                        return false;
                    }
                    if (hasDisallowedMemberLayout) {
                        LOG(ERROR) << "Error: only 'row_major' and 'column_major' layout(...) "
                                      "qualifiers are allowed inside storage buffer \""
                                   << parsed->blockName
                                   << "\"; Filament automatically assigns descriptor bindings and "
                                      "std430 layout.";
                        return false;
                    }
                    MatrixLayoutQualifier const effectiveBlockMatrixLayout =
                            (parsed->matrixLayout != MatrixLayoutQualifier::NONE)
                                    ? parsed->matrixLayout
                                    : defaultBufferMatrixLayout;
                    if (effectiveBlockMatrixLayout == MatrixLayoutQualifier::ROW_MAJOR) {
                        normalizedBody.insert(0, "layout(row_major) ");
                    }

                    std::string missingPrecision;
                    std::vector<std::string_view> referencedStructs;
                    validateBlockMemberTokens(blockTokens, 0, blockTokens.size(), stageStructs,
                            missingPrecision, referencedStructs);
                    resolveReferencedStructs(referencedStructs, stageStructs,
                            normalizedBody, missingPrecision);

                    ShaderBufferDeclaration* existingBuf = nullptr;
                    for (auto& existing : inOutBuffers) {
                        if (std::string_view{ existing.name.data(), existing.name.size() } ==
                                parsed->blockName) {
                            existingBuf = &existing;
                            break;
                        }
                    }

                    if (existingBuf == nullptr) {
                        LOG(ERROR) << "Error: storage buffer \"" << parsed->blockName
                                   << "\" in shader code is not declared in material 'buffers'.";
                        return false;
                    }
                    if (!any(existingBuf->stages & stage)) {
                        LOG(ERROR) << "Error: storage buffer \"" << parsed->blockName
                                   << "\" is defined in a shader stage that is not listed in its "
                                      "declared 'stages'.";
                        return false;
                    }
                    if (any(existingBuf->foundStages & stage)) {
                        LOG(ERROR) << "Error: duplicate storage buffer name \""
                                   << parsed->blockName << "\" in the same shader stage.";
                        return false;
                    }

                    if (existingBuf->foundStages != ShaderStageFlags::NONE) {
                        if (existingBuf->qualifiers != parsed->shaderQualifiers) {
                            LOG(ERROR) << "Error: storage buffer \"" << parsed->blockName
                                       << "\" has mismatched memory qualifiers across shader "
                                          "stages.";
                            return false;
                        }
                        if (existingBuf->normalizedBody != normalizedBody) {
                            LOG(ERROR) << "Error: storage buffer \"" << parsed->blockName
                                       << "\" has mismatched definitions across shader stages.";
                            return false;
                        }
                        existingBuf->foundStages |= stage;
                        constexpr ShaderStageFlags kVertAndFrag =
                                ShaderStageFlags::VERTEX | ShaderStageFlags::FRAGMENT;
                        if ((existingBuf->foundStages & kVertAndFrag) == kVertAndFrag) {
                            std::string const& missing = !existingBuf->missingPrecision.empty()
                                    ? existingBuf->missingPrecision
                                    : missingPrecision;
                            if (!missing.empty()) {
                                LOG(ERROR) << "Error: storage buffer \"" << parsed->blockName
                                           << "\" is shared between vertex and fragment stages and "
                                              "must explicitly specify precision qualifiers "
                                              "('lowp', 'mediump', or 'highp') on all "
                                              "numeric/vector/matrix members (missing on '"
                                           << missing << "').";
                                return false;
                            }
                        }
                    } else {
                        existingBuf->foundStages = stage;
                        existingBuf->qualifiers = parsed->shaderQualifiers;
                        existingBuf->normalizedBody = std::move(normalizedBody);
                        existingBuf->missingPrecision = std::move(missingPrecision);
                    }

                    i = afterCloseBracePos;
                    atLineStart = false;
                    continue;
                }
                if (auto const standalone = tryParseStandaloneBufferLayoutDeclaration(src, i);
                        standalone.has_value()) {
                    if (standalone->hasDisallowedLayoutQualifier) {
                        LOG(ERROR) << "Error: only 'row_major' and 'column_major' layout(...) "
                                      "qualifiers are allowed on storage buffers; Filament "
                                      "automatically assigns descriptor bindings and std430 "
                                      "layout.";
                        return false;
                    }
                    if (standalone->matrixLayout != MatrixLayoutQualifier::NONE) {
                        defaultBufferMatrixLayout = standalone->matrixLayout;
                    }
                    i = standalone->endPos;
                    atLineStart = false;
                    continue;
                }

                // Track top-level `struct <Name> { ... }` definitions so shared buffers that
                // contain user-defined structs validate nested precision qualifiers and cross-stage
                // struct equivalence as well.
                size_t tokEnd = i + 1;
                while (tokEnd < src.size() && isGlslIdentChar(src[tokEnd])) {
                    ++tokEnd;
                }
                if (src.substr(i, tokEnd - i) == "struct") {
                    size_t const nameStart = skipGlslTrivia(src, tokEnd);
                    if (nameStart < src.size() && isGlslIdentStart(src[nameStart])) {
                        size_t nameEnd = nameStart + 1;
                        while (nameEnd < src.size() && isGlslIdentChar(src[nameEnd])) {
                            ++nameEnd;
                        }
                        std::string_view const structName =
                                src.substr(nameStart, nameEnd - nameStart);
                        size_t const openBracePos = skipGlslTrivia(src, nameEnd);
                        if (openBracePos < src.size() && src[openBracePos] == '{') {
                            std::vector<std::string_view> structTokens;
                            std::string structNorm;
                            size_t afterStructClose = openBracePos;
                            bool unusedHasLayout = false;
                            if (scanStructuredBlockBody(src, openBracePos, pp, &structTokens,
                                        &structNorm, afterStructClose, unusedHasLayout)) {
                                std::string structMissing;
                                std::vector<std::string_view> structRefs;
                                validateBlockMemberTokens(structTokens, 0, structTokens.size(),
                                        stageStructs, structMissing, structRefs);
                                stageStructs[structName] = ParsedStructBlockInfo{
                                    .normalizedBody = std::move(structNorm),
                                    .missingPrecision = std::move(structMissing),
                                    .referencedStructs = std::move(structRefs),
                                };
                                i = afterStructClose;
                                atLineStart = false;
                                continue;
                            }
                        }
                    }
                }
            }
            ++i;
            while (i < src.size() && isGlslIdentChar(src[i])) {
                ++i;
            }
            continue;
        }

        ++i;
    }

    return true;
}

} // namespace filamat
