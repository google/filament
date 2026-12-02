/*
 * Copyright (C) 2017 The Android Open Source Project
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

#ifndef TNT_FILAMAT_FLATENNER_H
#define TNT_FILAMAT_FLATENNER_H

#include <utils/debug.h>
#include <utils/Log.h>
#include <utils/ostream.h>

#include <map>
#include <string_view>
#include <utility>
#include <vector>

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

using namespace utils;

namespace {
constexpr uint8_t FAKE_DRY_RUNNER_START_ADDR = 0x1;
} // anonymous

namespace filamat {

class Flattener {
public:
    explicit Flattener(uint8_t* dst) : mCursor(dst), mStart(dst){}

    // DryRunner is used to compute the size of the flattened output but not actually carry out
    // flattening. If we set mStart = nullptr and mEnd=nullptr, we would hit an error about
    // offsetting on null when ubsan is enabled. Instead we point mStart to a fake address, and
    // mCursor is offset from that.
    static Flattener getDryRunner() {
        return Flattener((uint8_t*) FAKE_DRY_RUNNER_START_ADDR);
    }

    bool isDryRunner() {
        return mStart == (uint8_t*) FAKE_DRY_RUNNER_START_ADDR;
    }

    uint8_t* getStartPtr() {
        return mStart;
    }
    size_t getBytesWritten() {
        return mCursor - mStart;
    }

    void writeBool(bool b) {
        if (!isDryRunner()) {
            mCursor[0] = static_cast<uint8_t>(b);
        }
        mCursor += 1;
    }

    void writeUint8(uint8_t i) {
        if (!isDryRunner()) {
            mCursor[0] = i;
        }
        mCursor += 1;
    }

    void writeUint16(uint16_t i) {
        if (!isDryRunner()) {
            mCursor[0] = static_cast<uint8_t>( i        & 0xff);
            mCursor[1] = static_cast<uint8_t>((i >> 8)  & 0xff);
        }
        mCursor += 2;
    }

    void writeUint32(uint32_t i) {
        if (!isDryRunner()) {
            mCursor[0] = static_cast<uint8_t>( i        & 0xff);
            mCursor[1] = static_cast<uint8_t>((i >> 8)  & 0xff);
            mCursor[2] = static_cast<uint8_t>((i >> 16) & 0xff);
            mCursor[3] = static_cast<uint8_t>( i >> 24);
        }
        mCursor += 4;
    }

    void writeUint64(uint64_t i) {
        if (!isDryRunner()) {
            mCursor[0] = static_cast<uint8_t>( i        & 0xff);
            mCursor[1] = static_cast<uint8_t>((i >> 8)  & 0xff);
            mCursor[2] = static_cast<uint8_t>((i >> 16) & 0xff);
            mCursor[3] = static_cast<uint8_t>((i >> 24) & 0xff);
            mCursor[4] = static_cast<uint8_t>((i >> 32) & 0xff);
            mCursor[5] = static_cast<uint8_t>((i >> 40) & 0xff);
            mCursor[6] = static_cast<uint8_t>((i >> 48) & 0xff);
            mCursor[7] = static_cast<uint8_t>((i >> 56) & 0xff);
        }
        mCursor += 8;
    }

    void writeString(const char* str) {
        size_t const len = strlen(str);
        if (!isDryRunner()) {
            strcpy(reinterpret_cast<char*>(mCursor), str);
        }
        mCursor += len + 1;
    }

    void writeString(std::string_view str) {
        size_t const len = str.length();
        if (!isDryRunner()) {
            memcpy(reinterpret_cast<char*>(mCursor), str.data(), len);
            mCursor[len] = 0;
        }
        mCursor += len + 1;
    }

    void writeBlob(const char* blob, size_t nbytes) {
        writeUint64(nbytes);
        if (!isDryRunner()) {
            memcpy(reinterpret_cast<char*>(mCursor), blob, nbytes);
        }
        mCursor += nbytes;
    }

    void writeRaw(const char* raw, size_t nbytes) {
        if (!isDryRunner() && nbytes > 0) {
            memcpy(reinterpret_cast<char*>(mCursor), raw, nbytes);
        }
        mCursor += nbytes;
    }

    void writeSizePlaceholder() {
        mSizePlaceholders.push_back(mCursor);
        if (!isDryRunner()) {
            mCursor[0] = 0;
            mCursor[1] = 0;
            mCursor[2] = 0;
            mCursor[3] = 0;
        }
        mCursor += 4;
    }

    // This writes 0 to (alignment - 1) (inclusive) zeroes, and the subsequent write is guaranteed
    // to be on an `alignment`-byte boundary relative to mStart. `alignment` must be a power of
    // two. Note that the reader must perform a similar calculation to figure out how many bytes
    // to skip.
    void writeAlignmentPadding(size_t alignment = 8) {
        assert_invariant(alignment != 0 && (alignment & (alignment - 1)) == 0);
        assert_invariant(mCursor >= mStart);
        const size_t offset = static_cast<size_t>(mCursor - mStart);
        const size_t padSize = (alignment - (offset % alignment)) % alignment;
        for (size_t i = 0; i < padSize; i++) {
            writeUint8(0);
        }
        assert_invariant(0u == (static_cast<size_t>(mCursor - mStart) % alignment));
    }

    uint32_t writeSize() {
        assert(!mSizePlaceholders.empty());

        uint8_t* dst = mSizePlaceholders.back();
        mSizePlaceholders.pop_back();
        // -4 to account for the 4 bytes we are about to write.
        uint32_t const size = static_cast<uint32_t>(mCursor - dst - 4);
        if (!isDryRunner()) {
            dst[0] = static_cast<uint8_t>( size        & 0xff);
            dst[1] = static_cast<uint8_t>((size >>  8) & 0xff);
            dst[2] = static_cast<uint8_t>((size >> 16) & 0xff);
            dst[3] = static_cast<uint8_t>((size >> 24));
        }
        return size;
    }

    void writeOffsetPlaceholder(size_t index) {
        mOffsetPlaceholders.insert(std::pair<size_t, uint8_t*>(index, mCursor));
        if (!isDryRunner()) {
            mCursor[0] = 0x0;
            mCursor[1] = 0x0;
            mCursor[2] = 0x0;
            mCursor[3] = 0x0;
        }
        mCursor += 4;
    }

    void writeOffsets(uint32_t forIndex) {
        if (isDryRunner()) {
            return;
        }

        for(auto pair : mOffsetPlaceholders) {
            size_t const index = pair.first;
            if (index != forIndex) {
                continue;
            }
            uint8_t* dst = pair.second;
            size_t const offset = mCursor - mOffsetsBase;
            if (offset > UINT32_MAX) {
                slog.e << "Unable to write offset greater than UINT32_MAX." << io::endl;
                exit(0);
            }
            dst[0] = static_cast<uint8_t>( offset & 0xff);
            dst[1] = static_cast<uint8_t>((offset >> 8) & 0xff);
            dst[2] = static_cast<uint8_t>((offset >> 16) & 0xff);
            dst[3] = static_cast<uint8_t>((offset >> 24));
        }
    }

    void writeValuePlaceholder() {
        mValuePlaceholders.push_back(mCursor);
        if (!isDryRunner()) {
            mCursor[0] = 0;
            mCursor[1] = 0;
            mCursor[2] = 0;
            mCursor[3] = 0;
        }
        mCursor += 4;
    }

    void writeValue(size_t v) {
        assert(!mValuePlaceholders.empty());

        if (v > UINT32_MAX) {
            slog.e << "Unable to write value greater than UINT32_MAX." << io::endl;
            exit(0);
        }

        uint8_t* dst = mValuePlaceholders.back();
        mValuePlaceholders.pop_back();
        if (!isDryRunner()) {
            dst[0] = static_cast<uint8_t>( v        & 0xff);
            dst[1] = static_cast<uint8_t>((v >>  8) & 0xff);
            dst[2] = static_cast<uint8_t>((v >> 16) & 0xff);
            dst[3] = static_cast<uint8_t>((v >> 24));
        }
    }

    void resetOffsets() {
        mOffsetPlaceholders.clear();
    }

    void markOffsetBase() {
        mOffsetsBase = mCursor;
    }

private:
    uint8_t* mCursor;
    uint8_t* mStart;
    std::vector<uint8_t*> mSizePlaceholders;
    std::multimap<size_t, uint8_t*> mOffsetPlaceholders;
    std::vector<uint8_t*> mValuePlaceholders;
    uint8_t* mOffsetsBase = nullptr;
};

} // namespace filamat
#endif // TNT_FILAMAT_FLATENNER_H
