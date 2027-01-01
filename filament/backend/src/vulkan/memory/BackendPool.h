/*
 * Copyright (C) 2027 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKAN_MEMORY_BACKENDPOOL_H
#define TNT_FILAMENT_BACKEND_VULKAN_MEMORY_BACKENDPOOL_H

#include <backend/Handle.h>

#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

namespace filament::backend::fvkmemory {

// Allocates the storage of the resources that never leave the backend thread. Unlike
// HandleAllocator, it takes no lock, and it grows on demand instead of sharing the fixed-size arena
// of the handles that are given out to the frontend.
//
// Slots come in two sizes and are carved out of slabs of SLOTS_PER_SLAB slots. A slab never moves,
// so the address of a slot is stable, and slabs are only freed when the pool is destroyed.
class BackendPool {
public:
    using HandleId = HandleBase::HandleId;

    // The largest object that the pool can hold.
    static constexpr size_t MAX_SIZE = 160;

    BackendPool() noexcept = default;
    ~BackendPool() noexcept;

    BackendPool(BackendPool const&) = delete;
    BackendPool& operator=(BackendPool const&) = delete;

    // Returns the id of an uninitialized slot of at least `size` bytes, which is aligned to
    // alignof(std::max_align_t). The ids are only meaningful to this pool, and they may have the
    // same value as the ids of a HandleAllocator.
    HandleId allocate(size_t size);

    // Returns the address of a slot returned by allocate().
    void* get(HandleId id) const noexcept;

    // Returns a slot to the pool. The object that it contains must have been destroyed.
    void free(HandleId id) noexcept;

    // Returns the number of slots that are currently allocated.
    size_t getLiveCount() const noexcept { return mLiveCount; }

private:
    static constexpr uint32_t BUCKET_COUNT = 2;
    static constexpr uint32_t SLOTS_PER_SLAB = 64;
    static constexpr size_t SLOT_SIZES[BUCKET_COUNT] = { 64, MAX_SIZE };
    static constexpr uint32_t NO_FREE_SLOT = UINT32_MAX;

    struct Bucket {
        std::vector<char*> slabs;
        // Index of the first free slot. Each free slot contains the index of the next one.
        uint32_t firstFree = NO_FREE_SLOT;
    };

    void* getSlot(uint32_t bucketIndex, uint32_t slotIndex) const noexcept;
    void addSlab(uint32_t bucketIndex);
    void pushFreeSlot(uint32_t bucketIndex, uint32_t slotIndex) noexcept;

    Bucket mBuckets[BUCKET_COUNT];
    size_t mLiveCount = 0;

#ifndef NDEBUG
    // Returns whether this is called from the thread that first used the pool.
    bool isBackendThread() const noexcept;
    mutable std::thread::id mBackendThreadId;
#endif
};

} // namespace filament::backend::fvkmemory

#endif // TNT_FILAMENT_BACKEND_VULKAN_MEMORY_BACKENDPOOL_H
