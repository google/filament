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

#include "vulkan/memory/BackendPool.h"

#include <utils/debug.h>
#include <utils/Panic.h>
#include <utils/ThreadUtils.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace filament::backend::fvkmemory {

BackendPool::~BackendPool() noexcept {
    if (mLiveCount > 0) {
        PANIC_LOG("Not all backend resources have been freed. Probably leaking memory.");
    }
    for (Bucket const& bucket: mBuckets) {
        for (char* const slab: bucket.slabs) {
            std::free(slab);
        }
    }
}

BackendPool::HandleId BackendPool::allocate(size_t size) {
    assert_invariant(isBackendThread());
    assert_invariant(size <= MAX_SIZE);

    uint32_t const bucketIndex = size <= SLOT_SIZES[0] ? 0 : 1;
    Bucket& bucket = mBuckets[bucketIndex];
    if (bucket.firstFree == NO_FREE_SLOT) {
        addSlab(bucketIndex);
    }
    uint32_t const slotIndex = bucket.firstFree;
    std::memcpy(&bucket.firstFree, getSlot(bucketIndex, slotIndex), sizeof(bucket.firstFree));
    mLiveCount++;
    return slotIndex * BUCKET_COUNT + bucketIndex;
}

void* BackendPool::get(HandleId id) const noexcept {
    assert_invariant(isBackendThread());
    return getSlot(id % BUCKET_COUNT, id / BUCKET_COUNT);
}

void BackendPool::free(HandleId id) noexcept {
    assert_invariant(isBackendThread());
    assert_invariant(mLiveCount > 0);
    pushFreeSlot(id % BUCKET_COUNT, id / BUCKET_COUNT);
    mLiveCount--;
}

void* BackendPool::getSlot(uint32_t bucketIndex, uint32_t slotIndex) const noexcept {
    Bucket const& bucket = mBuckets[bucketIndex];
    assert_invariant(slotIndex / SLOTS_PER_SLAB < bucket.slabs.size());
    return bucket.slabs[slotIndex / SLOTS_PER_SLAB] +
            (slotIndex % SLOTS_PER_SLAB) * SLOT_SIZES[bucketIndex];
}

void BackendPool::pushFreeSlot(uint32_t bucketIndex, uint32_t slotIndex) noexcept {
    // There is no object in a free slot, so access its bytes instead of an uint32_t.
    Bucket& bucket = mBuckets[bucketIndex];
    std::memcpy(getSlot(bucketIndex, slotIndex), &bucket.firstFree, sizeof(bucket.firstFree));
    bucket.firstFree = slotIndex;
}

void BackendPool::addSlab(uint32_t bucketIndex) {
    static_assert(SLOT_SIZES[0] % alignof(std::max_align_t) == 0 &&
                  SLOT_SIZES[1] % alignof(std::max_align_t) == 0);

    Bucket& bucket = mBuckets[bucketIndex];
    char* const slab = static_cast<char*>(std::malloc(SLOT_SIZES[bucketIndex] * SLOTS_PER_SLAB));
    FILAMENT_CHECK_POSTCONDITION(slab) << "Out of memory for Vulkan backend resources.";

    uint32_t const firstSlot = uint32_t(bucket.slabs.size()) * SLOTS_PER_SLAB;
    bucket.slabs.push_back(slab);

    // Link the new slots from the last one to the first one, so that they are handed out in order.
    for (uint32_t i = firstSlot + SLOTS_PER_SLAB; i-- > firstSlot;) {
        pushFreeSlot(bucketIndex, i);
    }
}

#ifndef NDEBUG
bool BackendPool::isBackendThread() const noexcept {
    if (mBackendThreadId == std::thread::id{}) {
        mBackendThreadId = utils::ThreadUtils::getThreadId();
    }
    return utils::ThreadUtils::isThisThread(mBackendThreadId);
}
#endif

} // namespace filament::backend::fvkmemory
