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

#include "RefCountedHandleCache.h"

#include <utils/debug.h>
#include <utils/Panic.h>

#include <cstdlib>
#include <cstring>

namespace filament::backend::fvkutils {

namespace {

inline size_t hashHandle(uint64_t h) noexcept {
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebULL;
    h ^= h >> 31;
    return static_cast<size_t>(h);
}

} // anonymous namespace

HandleRefTable::HandleRefTable() noexcept = default;

HandleRefTable::~HandleRefTable() noexcept {
    std::free(mSlots);
}

HandleRefTable::Slot* HandleRefTable::findSlot(uint64_t handle) noexcept {
    if (UTILS_UNLIKELY(mCapacity == 0 || handle == 0)) {
        return nullptr;
    }
    size_t const mask = mCapacity - 1;
    size_t index = hashHandle(handle) & mask;
    while (true) {
        Slot& slot = mSlots[index];
        if (slot.handle == handle) {
            return &slot;
        }
        if (slot.handle == 0) {
            return nullptr;
        }
        index = (index + 1) & mask;
    }
}

void HandleRefTable::grow() {
    size_t const newCap = mCapacity == 0 ? 16 : mCapacity * 2;
    auto* newSlots = static_cast<Slot*>(std::calloc(newCap, sizeof(Slot)));
    FILAMENT_CHECK_POSTCONDITION(newSlots != nullptr) << "HandleRefTable: out of memory";
    size_t const mask = newCap - 1;
    for (size_t i = 0; i < mCapacity; ++i) {
        if (mSlots[i].handle != 0) {
            size_t idx = hashHandle(mSlots[i].handle) & mask;
            while (newSlots[idx].handle != 0) {
                idx = (idx + 1) & mask;
            }
            newSlots[idx] = mSlots[i];
        }
    }
    std::free(mSlots);
    mSlots = newSlots;
    mCapacity = newCap;
}

void HandleRefTable::eraseAt(size_t index) noexcept {
    size_t const mask = mCapacity - 1;
    size_t empty = index;
    size_t cur = (empty + 1) & mask;
    while (mSlots[cur].handle != 0) {
        size_t const ideal = hashHandle(mSlots[cur].handle) & mask;
        // Shift `cur` back into `empty` if `empty` lies on the probe path [ideal, cur) mod cap.
        if (((cur - ideal) & mask) >= ((cur - empty) & mask)) {
            mSlots[empty] = mSlots[cur];
            empty = cur;
        }
        cur = (cur + 1) & mask;
    }
    mSlots[empty] = Slot{};
    --mCount;
}

void HandleRefTable::registerHandle(uint64_t handle) {
    if (UTILS_UNLIKELY(handle == 0)) {
        return;
    }
    if (mLastMarkedHandle == handle) {
        resetLastMarked();
    }
    if (Slot* existing = findSlot(handle)) {
        existing->lastUsedFrame = mCurrentFrame;
        return;
    }
    // Keep load factor <= 0.625 so probe chains stay short.
    if (mCount * 8 >= mCapacity * 5) {
        grow();
    }
    size_t const mask = mCapacity - 1;
    size_t index = hashHandle(handle) & mask;
    while (mSlots[index].handle != 0) {
        index = (index + 1) & mask;
    }
    mSlots[index] = Slot{
        .handle = handle,
        .refCount = 0,
        .lastUsedFrame = mCurrentFrame,
        .ages = {},
    };
    ++mCount;
}

void HandleRefTable::touch(uint64_t handle) noexcept {
    if (UTILS_UNLIKELY(handle == 0)) {
        return;
    }
    Slot* slot = findSlot(handle);
    assert_invariant(slot != nullptr);
    if (UTILS_LIKELY(slot != nullptr)) {
        slot->lastUsedFrame = mCurrentFrame;
    }
}

void HandleRefTable::acquire(uint64_t handle) noexcept {
    if (UTILS_UNLIKELY(handle == 0)) {
        return;
    }
    if (Slot* slot = findSlot(handle)) {
        ++slot->refCount;
        slot->lastUsedFrame = mCurrentFrame;
    }
}

void HandleRefTable::release(uint64_t handle) noexcept {
    if (UTILS_UNLIKELY(handle == 0)) {
        return;
    }
    if (Slot* slot = findSlot(handle)) {
        assert_invariant(slot->refCount > 0);
        if (slot->refCount > 0) {
            --slot->refCount;
        }
        slot->lastUsedFrame = mCurrentFrame;
    }
}

bool HandleRefTable::markInFlightSlow(uint64_t handle, CommandBufferAgeCounter const& ageCounter,
        uint64_t age) noexcept {
    Slot* slot = findSlot(handle);
    if (UTILS_UNLIKELY(slot == nullptr)) {
        return false;
    }
    ageCounter.markInFlight(slot->ages, age);
    slot->lastUsedFrame = mCurrentFrame;
    mLastMarkedHandle = handle;
    mLastMarkedAge = age;
    return true;
}

void HandleRefTable::collectEvictable(uint32_t timeBeforeEviction, bool checkFrameAge,
        CommandBufferAgeCounter const* ageCounter,
        std::vector<uint64_t>& outEvicted) noexcept {
    resetLastMarked();
    uint64_t evictionTime = 0;
    if (checkFrameAge) {
        if (++mCurrentFrame <= timeBeforeEviction) {
            return;
        }
        evictionTime = mCurrentFrame - timeBeforeEviction;
    }
    if (mCount == 0) {
        return;
    }
    // Scan from the end or re-check index `i` after backward-shift erase so a shifted-in slot is
    // never skipped.
    size_t i = 0;
    while (i < mCapacity) {
        Slot const& slot = mSlots[i];
        if (slot.handle == 0) {
            ++i;
            continue;
        }
        bool const frameExpired = !checkFrameAge || slot.lastUsedFrame < evictionTime;
        bool const inFlight = ageCounter && ageCounter->isInFlight(slot.ages);
        if (slot.refCount == 0 && frameExpired && !inFlight) {
            outEvicted.push_back(slot.handle);
            eraseAt(i);
            // Re-inspect slot `i` because eraseAt() may have shifted a later entry into `i`.
        } else {
            ++i;
        }
    }
}

void HandleRefTable::clear() noexcept {
    resetLastMarked();
    if (mSlots && mCount > 0) {
        std::memset(mSlots, 0, mCapacity * sizeof(Slot));
        mCount = 0;
    }
}

bool HandleRefTable::contains(std::vector<uint64_t> const& handles, uint64_t handle) noexcept {
    for (uint64_t const h: handles) {
        if (h == handle) {
            return true;
        }
    }
    return false;
}

} // namespace filament::backend::fvkutils
