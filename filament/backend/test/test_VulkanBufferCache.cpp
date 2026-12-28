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

#include "BackendTest.h"
#include "Skip.h"

#include "vulkan/memory/ResourceManager.h"
#include "vulkan/VulkanBufferCache.h"
#include "vulkan/VulkanDriver.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <vector>

namespace test {

using namespace filament::backend;

struct VulkanBufferCacheTestPeer {
    static VulkanBufferCache makeCache(VulkanDriver& driver) {
        return VulkanBufferCache(driver.mContext, driver.mResourceManager, driver.mAllocator);
    }

    static VmaAllocator allocator(VulkanDriver& driver) noexcept {
        return driver.mAllocator;
    }

    static void gcResources(VulkanDriver& driver) noexcept {
        driver.mResourceManager.gc();
    }

    static size_t poolCount(VulkanBufferCache const& cache) noexcept {
        size_t total = 0;
        for (auto const& pool : cache.mGpuBufferPools) {
            for (auto const& [numBytes, bucket] : pool) {
                total += bucket.size();
            }
        }
        return total;
    }
};

namespace {

constexpr uint32_t kDedicatedThreshold = 2u * 1024u * 1024u;
constexpr uint32_t kTimeBeforeEviction = 3;

class VulkanBufferCacheTest : public BackendTest {
protected:
    void SetUp() override {
        SKIP_IF_NOT(Backend::VULKAN, "Tests VulkanBufferCache");
    }

    VulkanDriver& vkDriver() {
        return static_cast<VulkanDriver&>(getDriver());
    }

    void releaseAndGc(fvkmemory::resource_ptr<VulkanBuffer>& buffer) {
        buffer = {};
        VulkanBufferCacheTestPeer::gcResources(vkDriver());
    }
};

} // namespace

TEST_F(VulkanBufferCacheTest, AcquireCapsCapacitySlack) {
    VulkanBufferCache cache = VulkanBufferCacheTestPeer::makeCache(vkDriver());

    constexpr uint32_t kLargeBytes = 4u * 1024u * 1024u;
    constexpr uint32_t kSmallBytes = 1024u;

    auto large = cache.acquire(VulkanBufferBinding::VERTEX, kLargeBytes);
    VulkanGpuBuffer const* const largeGpu = large->getGpuBuffer();
    releaseAndGc(large);
    EXPECT_EQ(VulkanBufferCacheTestPeer::poolCount(cache), 1u);

    auto small = cache.acquire(VulkanBufferBinding::VERTEX, kSmallBytes);
    EXPECT_NE(small->getGpuBuffer(), largeGpu);
    EXPECT_EQ(small->getGpuBuffer()->numBytes, kSmallBytes);
    EXPECT_EQ(VulkanBufferCacheTestPeer::poolCount(cache), 1u);

    releaseAndGc(small);
    EXPECT_EQ(VulkanBufferCacheTestPeer::poolCount(cache), 2u);

    // First kTimeBeforeEviction calls return early before any eviction occurs.
    for (uint32_t i = 0; i < kTimeBeforeEviction; ++i) {
        cache.gc();
        EXPECT_EQ(VulkanBufferCacheTestPeer::poolCount(cache), 2u);
    }

    // Next gc() advances past the 3-frame eviction window and evicts both idle buffers.
    cache.gc();
    EXPECT_EQ(VulkanBufferCacheTestPeer::poolCount(cache), 0u);

    cache.terminate();
}

TEST_F(VulkanBufferCacheTest, AcquireReusesWithin2xSlack) {
    VulkanBufferCache cache = VulkanBufferCacheTestPeer::makeCache(vkDriver());

    auto buf = cache.acquire(VulkanBufferBinding::UNIFORM, 1024u);
    VulkanGpuBuffer const* const gpu = buf->getGpuBuffer();
    releaseAndGc(buf);

    // 1024 <= 2 * 600, so the pooled buffer should be reused.
    auto withinSlack = cache.acquire(VulkanBufferBinding::UNIFORM, 600u);
    EXPECT_EQ(withinSlack->getGpuBuffer(), gpu);
    releaseAndGc(withinSlack);

    // Exact 2x boundary: 1024 <= 2 * 512 is eligible for reuse.
    auto exactBoundary = cache.acquire(VulkanBufferBinding::UNIFORM, 512u);
    EXPECT_EQ(exactBoundary->getGpuBuffer(), gpu);
    releaseAndGc(exactBoundary);

    // Just beyond 2x: 1024 > 2 * 511 must not be reused.
    auto overBoundary = cache.acquire(VulkanBufferBinding::UNIFORM, 511u);
    EXPECT_NE(overBoundary->getGpuBuffer(), gpu);
    EXPECT_EQ(overBoundary->getGpuBuffer()->numBytes, 511u);
    releaseAndGc(overBoundary);

    cache.terminate();
}

TEST_F(VulkanBufferCacheTest, AcquirePrefersMostRecentlyReleasedAndEvictsSurplus) {
    VulkanBufferCache cache = VulkanBufferCacheTestPeer::makeCache(vkDriver());

    // Advance past the initial early-return frames so subsequent gc() calls actively evict.
    for (uint32_t i = 0; i <= kTimeBeforeEviction; ++i) {
        cache.gc();
    }

    constexpr size_t kBurstCount = 5;
    constexpr uint32_t kBufferBytes = 1024u;
    std::vector<fvkmemory::resource_ptr<VulkanBuffer>> burst;
    burst.reserve(kBurstCount);
    for (size_t i = 0; i < kBurstCount; ++i) {
        burst.push_back(cache.acquire(VulkanBufferBinding::UNIFORM, kBufferBytes));
    }

    VulkanGpuBuffer const* const lastReleased = burst.back()->getGpuBuffer();
    for (auto& buf : burst) {
        releaseAndGc(buf);
    }
    EXPECT_EQ(VulkanBufferCacheTestPeer::poolCount(cache), kBurstCount);

    // Steady churn of one buffer per frame must keep reusing the most recently released entry so
    // the 4 surplus buffers age out and get evicted after kTimeBeforeEviction frames.
    for (int frame = 0; frame < 6; ++frame) {
        auto buf = cache.acquire(VulkanBufferBinding::UNIFORM, kBufferBytes);
        EXPECT_EQ(buf->getGpuBuffer(), lastReleased);
        releaseAndGc(buf);
        cache.gc();
    }
    EXPECT_EQ(VulkanBufferCacheTestPeer::poolCount(cache), 1u);

    cache.terminate();
}

TEST_F(VulkanBufferCacheTest, AcquireBreaksSameFrameTieTowardSmallerCapacity) {
    VulkanBufferCache cache = VulkanBufferCacheTestPeer::makeCache(vkDriver());

    auto larger = cache.acquire(VulkanBufferBinding::VERTEX, 1536u);
    auto smaller = cache.acquire(VulkanBufferBinding::VERTEX, 1024u);
    VulkanGpuBuffer const* const smallerGpu = smaller->getGpuBuffer();

    // Release larger first, then smaller in the same frame.
    releaseAndGc(larger);
    releaseAndGc(smaller);
    auto picked1 = cache.acquire(VulkanBufferBinding::VERTEX, 1024u);
    EXPECT_EQ(picked1->getGpuBuffer(), smallerGpu);
    releaseAndGc(picked1);

    cache.evictAll();

    // Release smaller first, then larger in the same frame: smaller capacity must still win.
    larger = cache.acquire(VulkanBufferBinding::VERTEX, 1536u);
    smaller = cache.acquire(VulkanBufferBinding::VERTEX, 1024u);
    VulkanGpuBuffer const* const smallerGpu2 = smaller->getGpuBuffer();
    releaseAndGc(smaller);
    releaseAndGc(larger);
    auto picked2 = cache.acquire(VulkanBufferBinding::VERTEX, 1024u);
    EXPECT_EQ(picked2->getGpuBuffer(), smallerGpu2);
    releaseAndGc(picked2);

    cache.terminate();
}

TEST_F(VulkanBufferCacheTest, AcquirePrefersMoreRecentFrameOverSmallerCapacity) {
    VulkanBufferCache cache = VulkanBufferCacheTestPeer::makeCache(vkDriver());

    auto smaller = cache.acquire(VulkanBufferBinding::VERTEX, 1024u);
    auto larger = cache.acquire(VulkanBufferBinding::VERTEX, 1536u);
    VulkanGpuBuffer const* const largerGpu = larger->getGpuBuffer();

    // Release smaller on frame 0, then larger on frame 1 (both within 2x of 1024).
    releaseAndGc(smaller);
    cache.gc();
    releaseAndGc(larger);

    auto picked = cache.acquire(VulkanBufferBinding::VERTEX, 1024u);
    EXPECT_EQ(picked->getGpuBuffer(), largerGpu);
    releaseAndGc(picked);

    cache.terminate();
}

TEST_F(VulkanBufferCacheTest, LargeBufferUsesDedicatedMemory) {
    VulkanBufferCache cache = VulkanBufferCacheTestPeer::makeCache(vkDriver());
    VmaAllocator const allocator = VulkanBufferCacheTestPeer::allocator(vkDriver());

    VmaTotalStatistics statsBefore{};
    vmaCalculateStatistics(allocator, &statsBefore);

    auto small = cache.acquire(VulkanBufferBinding::VERTEX, 1024u);

    VmaTotalStatistics statsAfterSmall{};
    vmaCalculateStatistics(allocator, &statsAfterSmall);

    auto large = cache.acquire(VulkanBufferBinding::VERTEX, kDedicatedThreshold);
    VulkanGpuBuffer const* const largeGpu = large->getGpuBuffer();
    VmaAllocationInfo2 largeInfo{};
    vmaGetAllocationInfo2(allocator, largeGpu->vmaAllocation, &largeInfo);
    EXPECT_EQ(largeInfo.dedicatedMemory, VK_TRUE);

    VmaTotalStatistics statsAfterLarge{};
    vmaCalculateStatistics(allocator, &statsAfterLarge);
    EXPECT_EQ(statsAfterLarge.total.statistics.blockCount,
            statsAfterSmall.total.statistics.blockCount + 1u);

    // Confirm mapped dedicated allocations remain writable and flushable (UMA staging bypass).
    if (largeGpu->allocationInfo.pMappedData != nullptr) {
        static constexpr uint8_t kPattern = 0x5A;
        std::memset(largeGpu->allocationInfo.pMappedData, kPattern, 256u);
        EXPECT_EQ(vmaFlushAllocation(allocator, largeGpu->vmaAllocation, 0, 256u), VK_SUCCESS);
        EXPECT_EQ(static_cast<uint8_t const*>(largeGpu->allocationInfo.pMappedData)[0], kPattern);
    }

    // Evicting the large buffer must immediately release its dedicated block even while the
    // small buffer remains alive.
    releaseAndGc(large);
    cache.evictAll();

    VmaTotalStatistics statsAfterLargeEvict{};
    vmaCalculateStatistics(allocator, &statsAfterLargeEvict);
    EXPECT_EQ(statsAfterLargeEvict.total.statistics.blockCount,
            statsAfterSmall.total.statistics.blockCount);

    releaseAndGc(small);
    cache.evictAll();

    VmaTotalStatistics statsAfter{};
    vmaCalculateStatistics(allocator, &statsAfter);
    EXPECT_EQ(statsAfter.total.statistics.allocationCount,
            statsBefore.total.statistics.allocationCount);

    cache.terminate();
}

} // namespace test
