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

#ifndef TNT_FILAMENT_BACKEND_PRIVATE_BLOBCACHEKEY_H
#define TNT_FILAMENT_BACKEND_PRIVATE_BLOBCACHEKEY_H

#include <backend/Program.h>

#include <utils/FixedCapacityVector.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace filament::backend {

class BlobCacheKey {
public:
    using SpecializationConstants = utils::FixedCapacityVector<Program::SpecializationConstant>;

    /**
     * Computes an identifier from the final shader sources of `program`. Specialization
     * constants are not included because they are encoded separately in the key.
     */
    static uint64_t computeProgramId(Program const& program) noexcept;

#if FILAMENT_SUPPORTS_UNIVERSAL_IR
    /**
     * Computes an identifier from `program`'s stages (Universal IR and/or legacy shader blobs)
     * and backend `targetFlags`. Delegates to computeProgramId(program) when
     * `!program.hasShaderIr()`.
     */
    static uint64_t computeProgramId(Program const& program, uint64_t targetFlags) noexcept;

    /**
     * Builds a BlobCacheKey for `program` and backend `targetFlags`. For pure-UIR programs with
     * valid spec-constant metadata in [0, 255], filters specialization constants to only those
     * referenced by the program's UIR entries. Falls back safely to all specialization constants
     * for legacy, mixed-stage, or out-of-range programs.
     */
    static BlobCacheKey create(Program const& program, uint64_t targetFlags);
#endif

    BlobCacheKey() noexcept;
    BlobCacheKey(uint64_t id, SpecializationConstants const& specConstants);

    BlobCacheKey(BlobCacheKey const& rhs) = default;
    BlobCacheKey& operator=(BlobCacheKey const& rhs) = default;

    BlobCacheKey(BlobCacheKey&& rhs) noexcept;
    BlobCacheKey& operator=(BlobCacheKey&& rhs) noexcept;

    void const* data() const noexcept {
        return mData.get();
    }

    size_t size() const noexcept {
        return mSize;
    }

    explicit operator bool() const noexcept { return mSize > 0; }

    void swap(BlobCacheKey& other) noexcept {
        using std::swap;
        swap(other.mSize, mSize);
        swap(other.mData, mData);
    }

private:
    struct Key;
    Key* allocateKey(uint64_t id, size_t entryCount);

    friend void swap(BlobCacheKey& lhs, BlobCacheKey& rhs) noexcept {
        lhs.swap(rhs);
    }

    // we use a shared_ptr to play nice with std::function<>, it works because the buffer is const
    std::shared_ptr<Key> mData{};
    size_t mSize{};
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_PRIVATE_BLOBCACHEKEY_H
