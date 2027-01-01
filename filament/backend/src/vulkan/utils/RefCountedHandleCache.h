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

#ifndef TNT_FILAMENT_BACKEND_VULKAN_UTILS_REFCOUNTEDHANDLECACHE_H
#define TNT_FILAMENT_BACKEND_VULKAN_UTILS_REFCOUNTEDHANDLECACHE_H

#include "vulkan/utils/CommandBufferAgeCounter.h"

#include <utils/compiler.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace filament::backend::fvkutils {

template<typename Handle>
inline uint64_t toHandleKey(Handle handle) noexcept {
    if constexpr (std::is_pointer_v<Handle>) {
        return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle));
    } else {
        return static_cast<uint64_t>(handle);
    }
}

template<typename Handle>
inline Handle fromHandleKey(uint64_t key) noexcept {
    if constexpr (std::is_pointer_v<Handle>) {
        return reinterpret_cast<Handle>(static_cast<uintptr_t>(key));
    } else {
        return static_cast<Handle>(key);
    }
}

// Type-erased reference-count and command-buffer-age table for Vulkan non-dispatchable handles.
//
// All four metadata caches share this single non-templated implementation backed by a compact
// open-addressed table keyed on the 64-bit Vulkan handle value. Multiple distinct cache keys that
// a driver interns onto the same non-dispatchable handle share one refcount and age set and retire
// together only once total refs reach 0 and no referencing command buffer remains in flight.
class HandleRefTable {
public:
    HandleRefTable() noexcept;
    ~HandleRefTable() noexcept;

    HandleRefTable(HandleRefTable const&) = delete;
    HandleRefTable& operator=(HandleRefTable const&) = delete;

    void registerHandle(uint64_t handle);
    void touch(uint64_t handle) noexcept;
    void acquire(uint64_t handle) noexcept;
    void release(uint64_t handle) noexcept;

    inline bool isLastMarked(uint64_t handle, uint64_t age) const noexcept {
        return handle != 0 && handle == mLastMarkedHandle && age == mLastMarkedAge;
    }

    inline bool markInFlight(uint64_t handle, CommandBufferAgeCounter const& ageCounter,
            uint64_t age) noexcept {
        if (UTILS_UNLIKELY(handle == 0)) {
            return false;
        }
        if (UTILS_LIKELY(handle == mLastMarkedHandle && age == mLastMarkedAge)) {
            return false;
        }
        return markInFlightSlow(handle, ageCounter, age);
    }

    bool markInFlightSlow(uint64_t handle, CommandBufferAgeCounter const& ageCounter,
            uint64_t age) noexcept;

    // Advances the frame counter (for gc) and collects all handles with refCount == 0 that are
    // past `timeBeforeEviction` (when `checkFrameAge` is true) and not in flight, erasing them
    // from the table and appending their 64-bit handle keys to `outEvicted`.
    void collectEvictable(uint32_t timeBeforeEviction, bool checkFrameAge,
            CommandBufferAgeCounter const* ageCounter,
            std::vector<uint64_t>& outEvicted) noexcept;

    void clear() noexcept;
    size_t size() const noexcept { return mCount; }

    static bool contains(std::vector<uint64_t> const& handles, uint64_t handle) noexcept;

private:
    struct Slot {
        uint64_t handle = 0; // 0 (VK_NULL_HANDLE) marks an empty slot.
        uint32_t refCount = 0;
        uint64_t lastUsedFrame = 0;
        AgeSet ages;
    };
    static_assert(std::is_trivially_copyable_v<Slot>);

    Slot* findSlot(uint64_t handle) noexcept;
    void grow();
    void eraseAt(size_t index) noexcept;

    void resetLastMarked() noexcept {
        mLastMarkedHandle = 0;
        mLastMarkedAge = 0;
    }

    uint64_t mCurrentFrame = 0;
    uint64_t mLastMarkedHandle = 0;
    uint64_t mLastMarkedAge = 0;
    Slot* mSlots = nullptr;
    size_t mCapacity = 0;
    size_t mCount = 0;
};

} // namespace filament::backend::fvkutils

#endif // TNT_FILAMENT_BACKEND_VULKAN_UTILS_REFCOUNTEDHANDLECACHE_H
