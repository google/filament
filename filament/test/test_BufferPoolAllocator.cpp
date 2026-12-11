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

#include "BufferPoolAllocator.h"

#include <private/filament/UibStructs.h>

#include <utils/memalign.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace filament;

namespace {

bool isAligned(const void* ptr, size_t alignment) noexcept {
    return (reinterpret_cast<uintptr_t>(ptr) % alignment) == 0;
}

struct AllocationStats {
    size_t allocCalls = 0;
    size_t freeCalls = 0;
    size_t liveAllocations = 0;
    std::vector<size_t> alignments;
    std::vector<size_t> allocSizes;

    void clear() {
        allocCalls = 0;
        freeCalls = 0;
        liveAllocations = 0;
        alignments.clear();
        allocSizes.clear();
    }
};

struct RecordingAllocator {
    inline static AllocationStats stats = {};

    void* alloc(size_t const size, size_t const alignment = alignof(std::max_align_t)) noexcept {
        stats.allocCalls++;
        stats.liveAllocations++;
        stats.alignments.push_back(alignment);
        stats.allocSizes.push_back(size);
        return utils::aligned_alloc(size, alignment);
    }

    void free(void* p, size_t) noexcept {
        if (p) {
            stats.freeCalls++;
            stats.liveAllocations--;
            utils::aligned_free(p);
        }
    }
};

template<size_t ALIGNMENT>
void verifyExplicitAlignment() {
    using Pool = BufferPoolAllocator<3, ALIGNMENT>;
    static_assert(Pool::getAlignment() == ALIGNMENT);

    Pool pool;
    constexpr uint32_t SMALL_SIZE = 512;
    std::vector<void*> initial;
    for (size_t i = 0; i < 3; ++i) {
        void* p = pool.get(SMALL_SIZE);
        ASSERT_NE(p, nullptr);
        EXPECT_TRUE(isAligned(p, ALIGNMENT));
        std::memset(p, static_cast<int>(0xA0 + i), SMALL_SIZE);
        initial.push_back(p);
    }

    for (void* p : initial) {
        pool.put(p);
    }

    std::vector<void*> reused;
    for (size_t i = 0; i < 3; ++i) {
        void* p = pool.get(SMALL_SIZE);
        ASSERT_NE(p, nullptr);
        EXPECT_TRUE(isAligned(p, ALIGNMENT));
        EXPECT_NE(std::find(initial.begin(), initial.end(), p), initial.end());
        std::memset(p, static_cast<int>(0xB0 + i), SMALL_SIZE);
        reused.push_back(p);
    }

    for (void* p : reused) {
        pool.put(p);
    }

    constexpr uint32_t LARGE_SIZE = 6000;
    std::vector<void*> grown;
    for (size_t i = 0; i < 2; ++i) {
        void* p = pool.get(LARGE_SIZE);
        ASSERT_NE(p, nullptr);
        EXPECT_TRUE(isAligned(p, ALIGNMENT));
        std::memset(p, static_cast<int>(0xC0 + i), LARGE_SIZE);
        grown.push_back(p);
    }

    for (void* p : grown) {
        pool.put(p);
    }

    void* reusedLarge = pool.get(LARGE_SIZE);
    ASSERT_NE(reusedLarge, nullptr);
    EXPECT_TRUE(isAligned(reusedLarge, ALIGNMENT));
    EXPECT_NE(std::find(grown.begin(), grown.end(), reusedLarge), grown.end());
    std::memset(reusedLarge, 0xD0, LARGE_SIZE);
    pool.put(reusedLarge);
}

} // anonymous namespace

TEST(BufferPoolAllocator, DefaultAlignment) {
    using Pool = BufferPoolAllocator<3>;
    static_assert(Pool::getAlignment() == alignof(std::max_align_t));
    EXPECT_EQ(Pool::getAlignment(), alignof(std::max_align_t));

    Pool pool;
    void* a = pool.get(128);
    ASSERT_NE(a, nullptr);
    EXPECT_TRUE(isAligned(a, alignof(std::max_align_t)));

    void* b = pool.get(256);
    ASSERT_NE(b, nullptr);
    EXPECT_TRUE(isAligned(b, alignof(std::max_align_t)));
    EXPECT_NE(a, b);

    pool.put(a);
    void* c = pool.get(128);
    EXPECT_EQ(c, a);
    EXPECT_TRUE(isAligned(c, alignof(std::max_align_t)));

    pool.put(b);
    pool.put(c);

    pool.reset();
    void* d = pool.get(64);
    ASSERT_NE(d, nullptr);
    EXPECT_TRUE(isAligned(d, alignof(std::max_align_t)));
    pool.put(d);
}

TEST(BufferPoolAllocator, ExplicitOverAlignment) {
    verifyExplicitAlignment<16>();
    verifyExplicitAlignment<32>();
    verifyExplicitAlignment<64>();
}

TEST(BufferPoolAllocator, PerRenderableDataAlignment) {
    RecordingAllocator::stats.clear();

    {
        using Pool = BufferPoolAllocator<3, alignof(PerRenderableData), RecordingAllocator>;
        Pool pool;
        EXPECT_EQ(pool.getAlignment(), alignof(PerRenderableData));

        constexpr uint32_t INITIAL_COUNT = 16;
        constexpr uint32_t INITIAL_BYTES = INITIAL_COUNT * sizeof(PerRenderableData);
        auto* first = static_cast<PerRenderableData*>(pool.get(INITIAL_BYTES));
        ASSERT_NE(first, nullptr);
        EXPECT_TRUE(isAligned(first, alignof(PerRenderableData)));
        EXPECT_EQ(RecordingAllocator::stats.allocCalls, 1u);

        std::vector<PerRenderableData*> concurrent = { first };
        for (size_t i = 0; i < 3; ++i) {
            auto* p = static_cast<PerRenderableData*>(pool.get(INITIAL_BYTES));
            ASSERT_NE(p, nullptr);
            EXPECT_TRUE(isAligned(p, alignof(PerRenderableData)));
            concurrent.push_back(p);
        }
        EXPECT_EQ(RecordingAllocator::stats.allocCalls, 4u);
        EXPECT_EQ(RecordingAllocator::stats.liveAllocations, 4u);

        for (PerRenderableData* p : concurrent) {
            pool.put(p);
        }
        EXPECT_EQ(RecordingAllocator::stats.liveAllocations, 3u);
        EXPECT_EQ(RecordingAllocator::stats.freeCalls, 1u);

        const size_t allocsBeforeReuse = RecordingAllocator::stats.allocCalls;
        auto* reused = static_cast<PerRenderableData*>(pool.get(INITIAL_BYTES));
        ASSERT_NE(reused, nullptr);
        EXPECT_TRUE(isAligned(reused, alignof(PerRenderableData)));
        EXPECT_EQ(RecordingAllocator::stats.allocCalls, allocsBeforeReuse);
        pool.put(reused);
        EXPECT_EQ(RecordingAllocator::stats.liveAllocations, 3u);

        constexpr uint32_t LARGE_COUNT = (4096 / sizeof(PerRenderableData)) + 16;
        constexpr uint32_t LARGE_BYTES = LARGE_COUNT * sizeof(PerRenderableData);
        auto* grown = static_cast<PerRenderableData*>(pool.get(LARGE_BYTES));
        ASSERT_NE(grown, nullptr);
        EXPECT_TRUE(isAligned(grown, alignof(PerRenderableData)));
        EXPECT_EQ(RecordingAllocator::stats.freeCalls, 4u);
        EXPECT_EQ(RecordingAllocator::stats.liveAllocations, 1u);
        pool.put(grown);
        EXPECT_EQ(RecordingAllocator::stats.liveAllocations, 1u);

        ASSERT_FALSE(RecordingAllocator::stats.alignments.empty());
        for (size_t alignment : RecordingAllocator::stats.alignments) {
            EXPECT_EQ(alignment, alignof(PerRenderableData));
        }
    }

    EXPECT_EQ(RecordingAllocator::stats.liveAllocations, 0u);
    EXPECT_EQ(RecordingAllocator::stats.allocCalls, RecordingAllocator::stats.freeCalls);
}

TEST(BufferPoolAllocator, PoolCapacityAndGrowth) {
    RecordingAllocator::stats.clear();

    {
        using Pool = BufferPoolAllocator<3, 16, RecordingAllocator>;
        Pool pool;

        constexpr uint32_t SMALL_SIZE = 512;
        std::vector<void*> buffers;
        for (size_t i = 0; i < 5; ++i) {
            void* p = pool.get(SMALL_SIZE);
            ASSERT_NE(p, nullptr);
            EXPECT_TRUE(isAligned(p, 16));
            buffers.push_back(p);
        }
        EXPECT_EQ(RecordingAllocator::stats.allocCalls, 5u);
        EXPECT_EQ(RecordingAllocator::stats.liveAllocations, 5u);

        // Keep one small buffer checked out while returning the rest; 3 stay cached, 1 is freed.
        void* outstandingSmall = buffers.back();
        buffers.pop_back();
        for (void* p : buffers) {
            pool.put(p);
        }
        EXPECT_EQ(RecordingAllocator::stats.freeCalls, 1u);
        EXPECT_EQ(RecordingAllocator::stats.liveAllocations, 4u);

        // Growing past current buffer size frees the 3 cached small buffers.
        constexpr uint32_t LARGE_SIZE = 6000;
        void* large = pool.get(LARGE_SIZE);
        ASSERT_NE(large, nullptr);
        EXPECT_TRUE(isAligned(large, 16));
        EXPECT_EQ(RecordingAllocator::stats.freeCalls, 4u);
        EXPECT_EQ(RecordingAllocator::stats.liveAllocations, 2u);

        // Returning the older, smaller buffer after growth frees it immediately.
        pool.put(outstandingSmall);
        EXPECT_EQ(RecordingAllocator::stats.freeCalls, 5u);
        EXPECT_EQ(RecordingAllocator::stats.liveAllocations, 1u);

        pool.put(large);
        EXPECT_EQ(RecordingAllocator::stats.liveAllocations, 1u);
    }

    EXPECT_EQ(RecordingAllocator::stats.liveAllocations, 0u);
    EXPECT_EQ(RecordingAllocator::stats.allocCalls, RecordingAllocator::stats.freeCalls);
}
