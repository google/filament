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

#ifndef TNT_FILAIR_REHYDRATE_H
#define TNT_FILAIR_REHYDRATE_H

#include <filair/Reader.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace filair {

// Minimal NUL-terminated growable byte buffer used for GLSL/MSL output in place of std::string,
// avoiding libc++ std::basic_string code-size overhead when linked into filament.so.
class TextBuffer {
public:
    TextBuffer() noexcept = default;
    ~TextBuffer() noexcept;

    TextBuffer(const TextBuffer&) = delete;
    TextBuffer& operator=(const TextBuffer&) = delete;

    TextBuffer(TextBuffer&& other) noexcept;
    TextBuffer& operator=(TextBuffer&& other) noexcept;

    const char* data() const noexcept { return mData ? mData : ""; }
    const char* c_str() const noexcept { return data(); }
    char* begin() noexcept { return mData; }
    char* end() noexcept { return mData + mSize; }
    const char* begin() const noexcept { return mData; }
    const char* end() const noexcept { return mData + mSize; }
    size_t size() const noexcept { return mSize; }
    size_t capacity() const noexcept { return mCapacity; }
    bool empty() const noexcept { return mSize == 0u; }

    char operator[](size_t i) const noexcept { return mData[i]; }
    char back() const noexcept { return mData[mSize - 1u]; }

    void clear() noexcept;
    void reset() noexcept;
    void reserve(size_t newCapacity);
    void swap(TextBuffer& other) noexcept;

    void push_back(char c);
    void pop_back() noexcept;

    void append(const char* s, size_t len);
    void append(const char* s);
    void append(const TextBuffer& other);

    void assign(const char* s, size_t len);
    void assign(const char* s);

    TextBuffer& operator+=(char c) {
        push_back(c);
        return *this;
    }
    TextBuffer& operator+=(const char* s) {
        append(s);
        return *this;
    }
    TextBuffer& operator+=(const TextBuffer& other) {
        append(other);
        return *this;
    }

private:
    char* mData = nullptr;
    size_t mSize = 0u;
    size_t mCapacity = 0u; // usable bytes excluding the trailing '\0'
};

bool rehydrateSpirv(const UirPackageView& pkg, uint32_t entryIdx,
        const RehydrateOptions& opts, std::vector<uint32_t>& outSpirv);

bool rehydrateGlsl(const UirPackageView& pkg, uint32_t entryIdx,
        const RehydrateOptions& opts, TextBuffer& outGlsl);

bool rehydrateMsl(const UirPackageView& pkg, uint32_t entryIdx,
        const RehydrateOptions& opts, TextBuffer& outMsl);

} // namespace filair

#endif // TNT_FILAIR_REHYDRATE_H
