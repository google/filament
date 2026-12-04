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

#include "SpirvFixup.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace filamat {

namespace {

constexpr std::string_view CLIP_DISTANCE_SYMBOL = "filament_gl_ClipDistance";
constexpr std::string_view BUILTIN_DECORATE =
        "OpDecorate %filament_gl_ClipDistance BuiltIn ClipDistance";
constexpr std::string_view CLIP_DISTANCE_CAPABILITY = "OpCapability ClipDistance";

bool isHorizontalSpace(char const c) noexcept {
    return c == ' ' || c == '\t';
}

std::string_view nextToken(std::string_view& sv) noexcept {
    while (!sv.empty() && isHorizontalSpace(sv.front())) {
        sv.remove_prefix(1);
    }
    if (sv.empty() || sv.front() == ';') {
        sv = {};
        return {};
    }
    size_t len = 0;
    while (len < sv.size() && !isHorizontalSpace(sv[len]) && sv[len] != ';') {
        ++len;
    }
    std::string_view const token = sv.substr(0, len);
    sv.remove_prefix(len);
    return token;
}

struct LineSpan {
    size_t lineStart = 0;
    size_t codeStart = 0;
    size_t contentEnd = 0;
    size_t lineEnd = 0;
    size_t nextStart = 0;
    bool hasCrLf = false;
};

LineSpan readLine(std::string_view const text, size_t const pos) noexcept {
    size_t const nl = text.find('\n', pos);
    size_t const lineEnd = (nl == std::string_view::npos) ? text.size() : nl;
    bool const hasCr = (lineEnd > pos) && (text[lineEnd - 1] == '\r');
    size_t const contentEnd = hasCr ? (lineEnd - 1) : lineEnd;
    size_t codeStart = pos;
    while (codeStart < contentEnd && isHorizontalSpace(text[codeStart])) {
        ++codeStart;
    }
    size_t const nextStart = (nl == std::string_view::npos) ? text.size() : (nl + 1);
    return { pos, codeStart, contentEnd, lineEnd, nextStart,
            (nl != std::string_view::npos) && hasCr };
}

bool isClipDistanceLocationDecorate(std::string_view code) noexcept {
    if (nextToken(code) != "OpDecorate") {
        return false;
    }
    if (nextToken(code) != "%filament_gl_ClipDistance") {
        return false;
    }
    return nextToken(code) == "Location";
}

} // anonymous namespace

bool fixupClipDistance(std::string& spirvDisassembly) {
    // Fast-path: 0-byte invariance and zero allocations for non-stereo shaders.
    if (spirvDisassembly.find(CLIP_DISTANCE_SYMBOL) == std::string::npos) {
        return false;
    }

    // Pass 1: Locate the real `OpDecorate %filament_gl_ClipDistance Location ...` instruction,
    // ignoring comments and unrelated decorations/symbols.
    bool foundDecorate = false;
    LineSpan decorateLine{};
    std::string_view view(spirvDisassembly);
    for (size_t pos = 0; pos < view.size(); ) {
        LineSpan const line = readLine(view, pos);
        std::string_view const code = view.substr(line.codeStart, line.contentEnd - line.codeStart);
        if (!code.empty() && isClipDistanceLocationDecorate(code)) {
            foundDecorate = true;
            decorateLine = line;
            break;
        }
        pos = line.nextStart;
    }
    if (!foundDecorate) {
        return false;
    }

    // Replace the Location decoration in-place, preserving leading indentation and line ending.
    spirvDisassembly.replace(decorateLine.codeStart,
            decorateLine.contentEnd - decorateLine.codeStart, BUILTIN_DECORATE);

    // Pass 2: Check for an existing `OpCapability ClipDistance` and locate the exact insertion
    // point in the SPIR-V Capabilities section (after the first real `OpCapability` line, or
    // immediately before the first real instruction when no `OpCapability` is present).
    bool hasClipDistanceCapability = false;
    bool hasFirstCapability = false;
    LineSpan firstCapability{};
    bool hasFirstInstruction = false;
    LineSpan firstInstruction{};

    view = std::string_view(spirvDisassembly);
    for (size_t pos = 0; pos < view.size(); ) {
        LineSpan const line = readLine(view, pos);
        std::string_view code = view.substr(line.codeStart, line.contentEnd - line.codeStart);
        std::string_view const op = nextToken(code);
        if (!op.empty()) {
            if (!hasFirstInstruction) {
                hasFirstInstruction = true;
                firstInstruction = line;
            }
            if (op == "OpCapability") {
                std::string_view const cap = nextToken(code);
                if (!cap.empty()) {
                    if (!hasFirstCapability) {
                        hasFirstCapability = true;
                        firstCapability = line;
                    }
                    if (cap == "ClipDistance" && nextToken(code).empty()) {
                        hasClipDistanceCapability = true;
                        break;
                    }
                }
            }
        }
        pos = line.nextStart;
    }

    if (!hasClipDistanceCapability) {
        if (hasFirstCapability) {
            std::string const indent = spirvDisassembly.substr(
                    firstCapability.lineStart,
                    firstCapability.codeStart - firstCapability.lineStart);
            if (firstCapability.lineEnd < spirvDisassembly.size()) {
                std::string_view const eol = firstCapability.hasCrLf ? "\r\n" : "\n";
                std::string insertion;
                insertion.reserve(indent.size() + CLIP_DISTANCE_CAPABILITY.size() + eol.size());
                insertion.append(indent);
                insertion.append(CLIP_DISTANCE_CAPABILITY);
                insertion.append(eol);
                spirvDisassembly.insert(firstCapability.nextStart, insertion);
            } else {
                // Edge case: `OpCapability` is the final line with no trailing newline.
                std::string insertion;
                insertion.reserve(1 + indent.size() + CLIP_DISTANCE_CAPABILITY.size());
                insertion.push_back('\n');
                insertion.append(indent);
                insertion.append(CLIP_DISTANCE_CAPABILITY);
                spirvDisassembly.insert(firstCapability.contentEnd, insertion);
            }
        } else if (hasFirstInstruction) {
            std::string const indent = spirvDisassembly.substr(
                    firstInstruction.lineStart,
                    firstInstruction.codeStart - firstInstruction.lineStart);
            std::string_view const eol = firstInstruction.hasCrLf ? "\r\n" : "\n";
            std::string insertion;
            insertion.reserve(indent.size() + CLIP_DISTANCE_CAPABILITY.size() + eol.size());
            insertion.append(indent);
            insertion.append(CLIP_DISTANCE_CAPABILITY);
            insertion.append(eol);
            spirvDisassembly.insert(firstInstruction.lineStart, insertion);
        }
    }

    return true;
}

} // namespace filamat
