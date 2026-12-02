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
#include "Workarounds.h"

#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanStagePool.h"

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/platforms/VulkanPlatform.h>

#include <utils/Panic.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <thread>
#include <unordered_set>
#include <vector>

namespace filament::backend {

struct VulkanStagePoolTestPeer {
    static VulkanStagePool& stagePool(VulkanDriver& driver) { return driver.mStagePool; }
    static fvkmemory::ResourceManager& resourceManager(VulkanDriver& driver) {
        return driver.mResourceManager;
    }
    // Calls fn on each readback stage retained by the pool, i.e. the shared stages and the free
    // large stages. Large stages in use are owned by their segment and not visited.
    template<typename Fn>
    static void forEachReadbackStage(VulkanStagePool const& pool, Fn fn) {
        for (auto const& pair : pool.mReadbackStages.mStages) {
            fn(pair.second);
        }
        for (auto const& pair : pool.mReadbackStages.mFreeLargeStages) {
            fn(pair.second);
        }
    }
    static size_t readbackStageCount(VulkanStagePool const& pool) {
        size_t count = 0;
        forEachReadbackStage(pool, [&](VulkanStage*) { ++count; });
        return count;
    }
    static size_t readbackSharedStageCount(VulkanStagePool const& pool) {
        return pool.mReadbackStages.mStages.size();
    }
    static size_t readbackLargeStageCount(VulkanStagePool const& pool) {
        return pool.mReadbackStages.mFreeLargeStages.size();
    }
    static size_t uploadLargeStageCount(VulkanStagePool const& pool) {
        return pool.mUploadStages.mFreeLargeStages.size();
    }
    static uint64_t readbackTotalBytes(VulkanStagePool const& pool) {
        uint64_t total = 0;
        forEachReadbackStage(pool, [&](VulkanStage* stage) { total += stage->capacity(); });
        return total;
    }
    static VkBuffer firstReadbackBuffer(VulkanStagePool const& pool) {
        VkBuffer result = VK_NULL_HANDLE;
        forEachReadbackStage(pool, [&](VulkanStage* stage) {
            if (result == VK_NULL_HANDLE) {
                result = stage->buffer();
            }
        });
        return result;
    }
    static std::unique_ptr<VulkanStagePool> makeStagePool(VulkanDriver& driver,
            std::chrono::steady_clock::duration evictionDuration, uint64_t maxIdleBytes) {
        return std::make_unique<VulkanStagePool>(driver.mAllocator, &driver.mResourceManager,
                &driver.mCommands, driver.mPlatform->getPhysicalDevice(),
                &driver.mContext.getPhysicalDeviceLimits(), evictionDuration, maxIdleBytes);
    }
    static void readPixels(VulkanDriver& driver, Handle<HwRenderTarget> src, uint32_t x, uint32_t y,
            uint32_t width, uint32_t height, PixelBufferDescriptor&& pbd) {
        auto srcTarget = fvkmemory::resource_ptr<VulkanRenderTarget>::cast(
                &driver.mResourceManager, src);
        driver.mReadPixels.run(srcTarget, x, y, width, height, std::move(pbd));
    }
    static bool containsReadbackBuffer(VulkanStagePool const& pool, VkBuffer buffer) {
        bool found = false;
        forEachReadbackStage(pool, [&](VulkanStage* stage) { found |= stage->buffer() == buffer; });
        return found;
    }
    static void refreshReadbackStages(VulkanStagePool& pool) {
        auto const now = std::chrono::steady_clock::now();
        forEachReadbackStage(pool, [&](VulkanStage* stage) { stage->mLastUsedTime = now; });
    }
    static void backdateReadbackStages(VulkanStagePool& pool,
            std::chrono::steady_clock::duration age) {
        forEachReadbackStage(pool, [&](VulkanStage* stage) { stage->mLastUsedTime -= age; });
    }
};

} // namespace filament::backend

namespace test {

using namespace filament;
using namespace filament::backend;

class ReadPixelsVulkanStagePoolTest : public BackendTest {
protected:
    VulkanDriver& vkDriver() { return static_cast<VulkanDriver&>(getDriver()); }
};

TEST_F(ReadPixelsVulkanStagePoolTest, ReclaimIdleStageBeforeGc) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan readback stage pool internals");

    VulkanDriver& driver = vkDriver();
    VulkanStagePool& pool = VulkanStagePoolTestPeer::stagePool(driver);
    fvkmemory::ResourceManager& rm = VulkanStagePoolTestPeer::resourceManager(driver);

    constexpr size_t kFrameBytes = 640u * 480u * 4u; // > 1 MiB STAGE_SIZE

    VkBuffer firstBuffer = VK_NULL_HANDLE;
    {
        auto seg1 = pool.acquireReadbackStage(kFrameBytes, 4);
        ASSERT_TRUE(seg1);
        firstBuffer = seg1->buffer();
    }

    // ResourceManager::gc() destroys seg1, which returns its large stage to the free list while
    // pool.gc() has not run yet. The next acquire must reuse it instead of allocating a second
    // VkBuffer.
    rm.gc();
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 1u);
    {
        auto seg2 = pool.acquireReadbackStage(kFrameBytes, 4);
        ASSERT_TRUE(seg2);
        EXPECT_EQ(seg2->buffer(), firstBuffer);
        EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 0u);
    }
    rm.gc();
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 1u);
}

TEST_F(ReadPixelsVulkanStagePoolTest, EvictIdleStageAndReadPixelsAgain) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan readback stage pool internals");

    VulkanDriver& driver = vkDriver();
    VulkanStagePool& pool = VulkanStagePoolTestPeer::stagePool(driver);

    DriverApi& api = getDriverApi();
    Handle<HwSwapChain> const swapChain = addCleanup(api.createSwapChainHeadless(64, 64, 0));
    api.makeCurrent(swapChain, swapChain);

    constexpr uint32_t kDim = 64;
    auto const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE
            TEXTURE_USAGE_READ_PIXELS;
    Handle<HwTexture> const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kDim, kDim, 1, usage));
    Handle<HwRenderTarget> const rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR,
            kDim, kDim, 1, 0, {{ texture }}, {}, {}));

    struct CheckState {
        std::atomic<int> completed{ 0 };
        uint8_t expectedR = 0;
    };
    auto const checkState = std::make_shared<CheckState>();

    auto doReadback = [&](uint8_t r) {
        checkState->expectedR = r;
        api.makeCurrent(swapChain, swapChain);
        api.beginFrame(0, 0, 0);
        RenderPassParams params{};
        params.flags.clear = TargetBufferFlags::COLOR;
        params.flags.discardStart = TargetBufferFlags::ALL;
        params.flags.discardEnd = TargetBufferFlags::NONE;
        params.viewport.width = kDim;
        params.viewport.height = kDim;
        params.clearColor = math::double4{ r / 255.0, 0.0, 1.0, 1.0 };
        api.beginRenderPass(rt, params);
        api.endRenderPass();

        size_t const bytes = size_t(kDim) * kDim * 4;
        void* const buf = calloc(1, bytes);
        auto* const holder = new std::shared_ptr<CheckState>(checkState);
        PixelBufferDescriptor pbd(buf, bytes, PixelDataFormat::RGBA, PixelDataType::UBYTE, 1, 0, 0,
                kDim,
                [](void* b, size_t size, void* user) {
                    std::unique_ptr<std::shared_ptr<CheckState>> const h(
                            static_cast<std::shared_ptr<CheckState>*>(user));
                    auto const* px = static_cast<uint8_t const*>(b);
                    EXPECT_NEAR(px[0], (*h)->expectedR, 1);
                    EXPECT_EQ(px[2], 255u);
                    (*h)->completed.fetch_add(1, std::memory_order_relaxed);
                    free(b);
                },
                holder);
        api.readPixels(rt, 0, 0, kDim, kDim, std::move(pbd));
        api.commit(swapChain);
        api.endFrame(0);
        flushAndWait();
    };

    doReadback(255);
    EXPECT_EQ(checkState->completed.load(), 1);
    // Run one extra gc so ResourceManager releases the segment and pool sees it idle. Refresh
    // timestamps right before pool.gc() so slow CI or validation runs cannot trip the 1 s timer.
    VulkanStagePoolTestPeer::resourceManager(driver).gc();
    VulkanStagePoolTestPeer::refreshReadbackStages(pool);
    pool.gc();
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 1u);

    // Backdate the idle stage past the 1 s eviction duration without sleeping.
    VulkanStagePoolTestPeer::backdateReadbackStages(pool, std::chrono::seconds(2));
    pool.gc();
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 0u);

    // A subsequent readPixels must allocate a fresh stage and return accurate pixels.
    doReadback(0);
    EXPECT_EQ(checkState->completed.load(), 2);
    EXPECT_GE(VulkanStagePoolTestPeer::readbackStageCount(pool), 1u);
}

TEST_F(ReadPixelsVulkanStagePoolTest, DedicatedStageNoSubAllocationAndIdleByteCap) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan readback stage pool internals");

    VulkanDriver& driver = vkDriver();
    VulkanStagePool& pool = VulkanStagePoolTestPeer::stagePool(driver);
    fvkmemory::ResourceManager& rm = VulkanStagePoolTestPeer::resourceManager(driver);

    constexpr size_t kLargeBytes = 16u * 1024u * 1024u; // 16 MiB (> STAGE_SIZE)
    constexpr size_t kHalfLargeBytes = 8u * 1024u * 1024u; // 8 MiB (== kLargeBytes / 2)
    constexpr size_t kSmallBytes = 64u * 64u * 4u;      // 16 KiB (<= STAGE_SIZE)
    constexpr size_t kMediumBytes = 640u * 480u * 4u;   // 1.2 MiB (> STAGE_SIZE)
    constexpr size_t kExpectedRemainingUpperBound = 51u * 1024u * 1024u;

    std::unordered_set<VkBuffer> largeBuffers;
    {
        // Five simultaneous 16 MiB requests -> 5 distinct dedicated stages (80 MiB total).
        std::vector<fvkmemory::resource_ptr<VulkanStage::Segment>> largeSegs;
        for (int i = 0; i < 5; ++i) {
            auto seg = pool.acquireReadbackStage(kLargeBytes, 4);
            ASSERT_TRUE(seg);
            largeBuffers.insert(seg->buffer());
            largeSegs.push_back(std::move(seg));
        }
        EXPECT_EQ(largeBuffers.size(), 5u);
    }
    rm.gc();

    // Neither a small request (<= STAGE_SIZE) nor a much smaller dedicated request (1.2 MiB vs
    // 16 MiB) should reuse or sub-allocate into an idle 16 MiB stage.
    VkBuffer smallBuffer = VK_NULL_HANDLE;
    VkBuffer mediumBuffer = VK_NULL_HANDLE;
    {
        auto smallSeg = pool.acquireReadbackStage(kSmallBytes, 4);
        auto medSeg = pool.acquireReadbackStage(kMediumBytes, 4);
        ASSERT_TRUE(smallSeg);
        ASSERT_TRUE(medSeg);
        smallBuffer = smallSeg->buffer();
        mediumBuffer = medSeg->buffer();
        EXPECT_EQ(largeBuffers.count(smallBuffer), 0u);
        EXPECT_EQ(largeBuffers.count(mediumBuffer), 0u);
        EXPECT_LE(smallSeg->parentStage()->capacity(), 1048576u);
    }
    rm.gc();

    // All 7 stages are now idle (~82.2 MiB > 64 MiB). Refresh timestamps so timer eviction cannot
    // race with the byte-cap check on slow CI/validation runs. gc() must destroy the two largest
    // (16 MiB) stages first, leaving 5 stages (3 x 16 MiB + 1.2 MiB + 1 MiB = ~50.2 MiB <= 51 MiB)
    // and retaining both the shared 1 MiB stage and the 1.2 MiB stage.
    VulkanStagePoolTestPeer::refreshReadbackStages(pool);
    pool.gc();
    uint64_t const remainingBytes = VulkanStagePoolTestPeer::readbackTotalBytes(pool);
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 5u);
    EXPECT_LE(remainingBytes, kExpectedRemainingUpperBound);
    EXPECT_TRUE(VulkanStagePoolTestPeer::containsReadbackBuffer(pool, smallBuffer));
    EXPECT_TRUE(VulkanStagePoolTestPeer::containsReadbackBuffer(pool, mediumBuffer));

    // Dedicated stages must also refuse concurrent sub-allocation while in flight: reuse all three
    // remaining idle 16 MiB stages for live 8 MiB requests (leaving 8 MiB trailing capacity in
    // each), then verify that neither a concurrent 8 MiB request nor a small request sub-allocates
    // into any live 16 MiB stage.
    {
        std::vector<fvkmemory::resource_ptr<VulkanStage::Segment>> liveDedicated;
        std::unordered_set<VkBuffer> liveDedicatedBuffers;
        for (int i = 0; i < 3; ++i) {
            auto seg = pool.acquireReadbackStage(kHalfLargeBytes, 4);
            ASSERT_TRUE(seg);
            EXPECT_EQ(seg->parentStage()->capacity(), kLargeBytes);
            EXPECT_TRUE(liveDedicatedBuffers.insert(seg->buffer()).second);
            liveDedicated.push_back(std::move(seg));
        }

        auto concurrentLarge = pool.acquireReadbackStage(kHalfLargeBytes, 4);
        auto concurrentSmall = pool.acquireReadbackStage(kSmallBytes, 4);
        ASSERT_TRUE(concurrentLarge);
        ASSERT_TRUE(concurrentSmall);
        EXPECT_EQ(liveDedicatedBuffers.count(concurrentLarge->buffer()), 0u);
        EXPECT_EQ(concurrentLarge->parentStage()->capacity(), kHalfLargeBytes);
        EXPECT_EQ(liveDedicatedBuffers.count(concurrentSmall->buffer()), 0u);
        EXPECT_LE(concurrentSmall->parentStage()->capacity(), 1048576u);
    }
    rm.gc();
}

TEST_F(ReadPixelsVulkanStagePoolTest, SequentialReadPixelsFinishReusesStageWithoutEndFrame) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan readback stage pool internals");

    VulkanDriver& driver = vkDriver();
    VulkanStagePool& pool = VulkanStagePoolTestPeer::stagePool(driver);
    fvkmemory::ResourceManager& rm = VulkanStagePoolTestPeer::resourceManager(driver);

    // 640x480 RGBA8 = 1.2 MiB (> 1 MiB STAGE_SIZE), so each unrecycled call would allocate a new
    // large VkBuffer.
    constexpr uint32_t kWidth = 640;
    constexpr uint32_t kHeight = 480;
    DriverApi& api = getDriverApi();
    Handle<HwSwapChain> const swapChain = addCleanup(api.createSwapChainHeadless(kWidth, kHeight, 0));
    api.makeCurrent(swapChain, swapChain);

    auto const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE
            TEXTURE_USAGE_READ_PIXELS;
    Handle<HwTexture> const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kWidth, kHeight, 1, usage));
    Handle<HwRenderTarget> const rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR,
            kWidth, kHeight, 1, 0, {{ texture }}, {}, {}));

    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.viewport = { 0, 0, kWidth, kHeight };
    params.clearColor = math::double4{ 0.0, 1.0, 0.0, 1.0 };
    api.beginRenderPass(rt, params);
    api.endRenderPass();

    std::atomic<int> completed{ 0 };
    auto doReadbackAndFinish = [&]() {
        size_t const bytes = size_t(kWidth) * kHeight * 4;
        void* const buf = calloc(1, bytes);
        PixelBufferDescriptor pbd(buf, bytes, PixelDataFormat::RGBA, PixelDataType::UBYTE, 1, 0, 0,
                kWidth,
                [](void* b, size_t, void* user) {
                    auto const* px = static_cast<uint8_t const*>(b);
                    EXPECT_EQ(px[1], 255u);
                    static_cast<std::atomic<int>*>(user)->fetch_add(1, std::memory_order_relaxed);
                    free(b);
                },
                &completed);
        api.readPixels(rt, 0, 0, kWidth, kHeight, std::move(pbd));
        // finish() without endFrame() or ResourceManager::gc().
        flushAndWait();
    };

    doReadbackAndFinish();
    EXPECT_EQ(completed.load(), 1);
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 1u);
    VkBuffer const firstBuffer = VulkanStagePoolTestPeer::firstReadbackBuffer(pool);
    ASSERT_NE(firstBuffer, VK_NULL_HANDLE);

    // Consecutive readPixels() + finish() calls must recycle and reuse the same VkBuffer without
    // requiring endFrame() or ResourceManager::gc().
    for (int i = 0; i < 2; ++i) {
        doReadbackAndFinish();
        EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 1u);
        EXPECT_EQ(VulkanStagePoolTestPeer::firstReadbackBuffer(pool), firstBuffer);
    }
    EXPECT_EQ(completed.load(), 3);

    // Segment::recycle() must be idempotent so subsequent ~Segment() during ResourceManager::gc()
    // does not double-insert the stage.
    {
        auto seg = pool.acquireReadbackStage(size_t(kWidth) * kHeight * 4, 4);
        ASSERT_TRUE(seg);
        EXPECT_EQ(seg->buffer(), firstBuffer);
        EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 0u);
        seg->recycle();
        seg->recycle();
        EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 1u);
    }
    rm.gc();
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 1u);

    // Verify endFrame() -> collectGarbage() calls mReadPixels.gc() before mStagePool.gc() so a
    // readback that retired before endFrame() is already idle in the pool on that same frame.
    size_t const bytes = size_t(kWidth) * kHeight * 4;
    void* const buf = calloc(1, bytes);
    PixelBufferDescriptor pbd(buf, bytes, PixelDataFormat::RGBA, PixelDataType::UBYTE, 1, 0, 0,
            kWidth,
            [](void* b, size_t, void* user) {
                static_cast<std::atomic<int>*>(user)->fetch_add(1, std::memory_order_relaxed);
                free(b);
            },
            &completed);
    api.beginFrame(0, 0, 0);
    api.readPixels(rt, 0, 0, kWidth, kHeight, std::move(pbd));
    api.commit(swapChain);
    executeCommands();
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (completed.load(std::memory_order_relaxed) < 4 &&
            std::chrono::steady_clock::now() < deadline) {
        getDriver().purge();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(completed.load(), 4);
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 0u);
    api.endFrame(0);
    executeCommands();
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 1u);
    EXPECT_EQ(VulkanStagePoolTestPeer::firstReadbackBuffer(pool), firstBuffer);
}

TEST_F(ReadPixelsVulkanStagePoolTest, SharedStageRefreshesLastUsedTimeOnRelease) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan readback stage pool internals");

    VulkanDriver& driver = vkDriver();
    VulkanStagePool& pool = VulkanStagePoolTestPeer::stagePool(driver);
    fvkmemory::ResourceManager& rm = VulkanStagePoolTestPeer::resourceManager(driver);

    constexpr size_t kSmallBytes = 64u * 64u * 4u;
    {
        auto seg = pool.acquireReadbackStage(kSmallBytes, 4);
        ASSERT_TRUE(seg);
        EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 1u);
        // Simulate a shared stage staying busy past the 1 s eviction timeout without gc().
        VulkanStagePoolTestPeer::backdateReadbackStages(pool, std::chrono::seconds(2));
        seg->recycle();
    }
    rm.gc();

    // Release updated mLastUsedTime when mSegments became empty, so an immediate gc() must retain
    // the newly idle shared stage.
    pool.gc();
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 1u);
}

TEST_F(ReadPixelsVulkanStagePoolTest, ZeroEvictionDurationAnd64BitIdleBudget) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan readback stage pool internals");

    VulkanDriver& driver = vkDriver();
    fvkmemory::ResourceManager& rm = VulkanStagePoolTestPeer::resourceManager(driver);

    constexpr size_t kSmallBytes = 64u * 64u * 4u;
    constexpr size_t kLargeBytes = 640u * 480u * 4u;

    // Zero eviction duration must evict idle readback stages immediately, even on the same tick.
    {
        auto zeroPool = VulkanStagePoolTestPeer::makeStagePool(driver,
                std::chrono::milliseconds(0), 64ull * 1024u * 1024u);
        {
            auto smallSeg = zeroPool->acquireReadbackStage(kSmallBytes, 4);
            auto largeSeg = zeroPool->acquireReadbackStage(kLargeBytes, 4);
            ASSERT_TRUE(smallSeg);
            ASSERT_TRUE(largeSeg);
            smallSeg->recycle();
            largeSeg->recycle();
        }
        EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(*zeroPool), 2u);
        zeroPool->gc();
        EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(*zeroPool), 0u);
        rm.gc();
        zeroPool->terminate();
    }

    // A 4 GiB idle budget (2^32, which truncates to 0 if narrowed to 32-bit size_t) must retain
    // idle readback stages.
    {
        auto largeBudgetPool = VulkanStagePoolTestPeer::makeStagePool(driver,
                std::chrono::seconds(10), uint64_t(1) << 32);
        {
            auto largeSeg = largeBudgetPool->acquireReadbackStage(kLargeBytes, 4);
            ASSERT_TRUE(largeSeg);
            largeSeg->recycle();
        }
        largeBudgetPool->gc();
        EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(*largeBudgetPool), 1u);
        rm.gc();
        largeBudgetPool->terminate();
    }
}

TEST_F(ReadPixelsVulkanStagePoolTest, ReadPixelsStagingSizeOverflowRejected) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan readPixels staging size overflow check");

    VulkanDriver& driver = vkDriver();
    DriverApi& api = getDriverApi();

    constexpr uint32_t kDim = 4;
    auto const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE
            TEXTURE_USAGE_READ_PIXELS;
    Handle<HwTexture> const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kDim, kDim, 1, usage));
    Handle<HwRenderTarget> const rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR,
            kDim, kDim, 1, 0, {{ texture }}, {}, {}));
    executeCommands();

    // 0x80000000 * 0x80000000 * 4 (RGBA8) wraps to 0 in 64-bit unsigned arithmetic.
    uint8_t dummy[4]{};
    auto callOverflow = [&]() {
        PixelBufferDescriptor pbd(dummy, sizeof(dummy), PixelDataFormat::RGBA,
                PixelDataType::UBYTE, [](void*, size_t, void*) {}, nullptr);
        VulkanStagePoolTestPeer::readPixels(driver, rt, 0, 0, 0x80000000u, 0x80000000u,
                std::move(pbd));
    };
#ifdef __EXCEPTIONS
    EXPECT_THROW(callOverflow(), utils::PreconditionPanic);
#elif defined(GTEST_HAS_DEATH_TEST) && GTEST_HAS_DEATH_TEST
    EXPECT_DEATH(callOverflow(), "exceeds maximum");
#endif
}

TEST_F(ReadPixelsVulkanStagePoolTest, SharedStageResetsBeforeGc) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan readback stage pool internals");

    VulkanDriver& driver = vkDriver();
    VulkanStagePool& pool = VulkanStagePoolTestPeer::stagePool(driver);
    fvkmemory::ResourceManager& rm = VulkanStagePoolTestPeer::resourceManager(driver);

    // 700 KiB fits in a single 1 MiB shared stage (> STAGE_SIZE / 2), so a second 700 KiB request
    // cannot fit in the remaining capacity unless the released shared stage is reset before gc().
    constexpr size_t kSharedBytes = 700u * 1024u;
    VkBuffer sharedBuffer = VK_NULL_HANDLE;
    {
        auto seg1 = pool.acquireReadbackStage(kSharedBytes, 4);
        ASSERT_TRUE(seg1);
        sharedBuffer = seg1->buffer();
        EXPECT_EQ(seg1->offset(), 0u);
        EXPECT_EQ(VulkanStagePoolTestPeer::readbackSharedStageCount(pool), 1u);
        seg1->recycle();
    }
    // Do NOT call pool.gc() or rm.gc(): acquire() must detect isSafeToReset(), reset offset to 0,
    // and reuse the same shared stage.
    {
        auto seg2 = pool.acquireReadbackStage(kSharedBytes, 4);
        ASSERT_TRUE(seg2);
        EXPECT_EQ(seg2->buffer(), sharedBuffer);
        EXPECT_EQ(seg2->offset(), 0u);
        EXPECT_EQ(VulkanStagePoolTestPeer::readbackSharedStageCount(pool), 1u);
        seg2->recycle();
    }

    // End-to-end via api.readPixels() without endFrame() or rm.gc(): 448x448 RGBA8 = 802,816 B
    // (> 512 KiB and <= 1 MiB STAGE_SIZE), so consecutive readbacks must reset and reuse the same
    // shared stage.
    constexpr uint32_t kDim = 448;
    DriverApi& api = getDriverApi();
    Handle<HwSwapChain> const swapChain = addCleanup(api.createSwapChainHeadless(kDim, kDim, 0));
    api.makeCurrent(swapChain, swapChain);

    auto const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE
            TEXTURE_USAGE_READ_PIXELS;
    Handle<HwTexture> const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kDim, kDim, 1, usage));
    Handle<HwRenderTarget> const rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR,
            kDim, kDim, 1, 0, {{ texture }}, {}, {}));

    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.viewport = { 0, 0, kDim, kDim };
    params.clearColor = math::double4{ 1.0, 0.0, 0.0, 1.0 };
    api.beginRenderPass(rt, params);
    api.endRenderPass();

    std::atomic<int> completed{ 0 };
    for (int i = 0; i < 3; ++i) {
        size_t const bytes = size_t(kDim) * kDim * 4;
        void* const buf = calloc(1, bytes);
        PixelBufferDescriptor pbd(buf, bytes, PixelDataFormat::RGBA, PixelDataType::UBYTE, 1, 0, 0,
                kDim,
                [](void* b, size_t, void* user) {
                    auto const* px = static_cast<uint8_t const*>(b);
                    EXPECT_EQ(px[0], 255u);
                    EXPECT_EQ(px[1], 0u);
                    static_cast<std::atomic<int>*>(user)->fetch_add(1, std::memory_order_relaxed);
                    free(b);
                },
                &completed);
        api.readPixels(rt, 0, 0, kDim, kDim, std::move(pbd));
        flushAndWait();
        EXPECT_EQ(VulkanStagePoolTestPeer::readbackSharedStageCount(pool), 1u);
        EXPECT_EQ(VulkanStagePoolTestPeer::readbackLargeStageCount(pool), 0u);
        EXPECT_TRUE(VulkanStagePoolTestPeer::containsReadbackBuffer(pool, sharedBuffer));
    }
    EXPECT_EQ(completed.load(), 3);
    rm.gc();
}

TEST_F(ReadPixelsVulkanStagePoolTest, EvictAllDestroysIdleReadbackAndLargeStages) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan readback stage pool internals");

    VulkanDriver& driver = vkDriver();
    VulkanStagePool& pool = VulkanStagePoolTestPeer::stagePool(driver);
    fvkmemory::ResourceManager& rm = VulkanStagePoolTestPeer::resourceManager(driver);

    constexpr size_t kSharedBytes = 700u * 1024u;       // <= 1 MiB STAGE_SIZE
    constexpr size_t kLargeBytes = 640u * 480u * 4u;    // > 1 MiB STAGE_SIZE

    // Create two shared readback stages: one stays in flight, one becomes idle.
    auto inFlightShared = pool.acquireReadbackStage(kSharedBytes, 4);
    auto idleShared = pool.acquireReadbackStage(kSharedBytes, 4);
    ASSERT_TRUE(inFlightShared);
    ASSERT_TRUE(idleShared);
    VkBuffer const inFlightSharedBuf = inFlightShared->buffer();
    VkBuffer const idleSharedBuf = idleShared->buffer();
    ASSERT_NE(inFlightSharedBuf, idleSharedBuf);
    idleShared->recycle();
    idleShared = {};

    // Create two large readback stages: one stays in flight, one becomes idle.
    auto inFlightLarge = pool.acquireReadbackStage(kLargeBytes, 4);
    auto idleLarge = pool.acquireReadbackStage(kLargeBytes, 4);
    ASSERT_TRUE(inFlightLarge);
    ASSERT_TRUE(idleLarge);
    VkBuffer const inFlightLargeBuf = inFlightLarge->buffer();
    VkBuffer const idleLargeBuf = idleLarge->buffer();
    ASSERT_NE(inFlightLargeBuf, idleLargeBuf);
    idleLarge->recycle();
    idleLarge = {};

    // Create an idle large upload stage as well to verify upload large stages are evicted too.
    {
        auto idleUploadLarge = pool.acquireStage(kLargeBytes, 4);
        ASSERT_TRUE(idleUploadLarge);
        idleUploadLarge->recycle();
    }

    EXPECT_EQ(VulkanStagePoolTestPeer::readbackSharedStageCount(pool), 2u);
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackLargeStageCount(pool), 1u);
    EXPECT_EQ(VulkanStagePoolTestPeer::uploadLargeStageCount(pool), 1u);

    // evictAll() must destroy all idle readback/upload shared & large stages while preserving
    // stages with live in-flight segments.
    pool.evictAll();
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackSharedStageCount(pool), 1u);
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackLargeStageCount(pool), 0u);
    EXPECT_EQ(VulkanStagePoolTestPeer::uploadLargeStageCount(pool), 0u);
    EXPECT_TRUE(VulkanStagePoolTestPeer::containsReadbackBuffer(pool, inFlightSharedBuf));
    EXPECT_FALSE(VulkanStagePoolTestPeer::containsReadbackBuffer(pool, idleSharedBuf));
    EXPECT_FALSE(VulkanStagePoolTestPeer::containsReadbackBuffer(pool, idleLargeBuf));

    // Releasing the in-flight segments afterwards must return them cleanly, and a subsequent
    // evictAll() must destroy them.
    inFlightShared->recycle();
    inFlightShared = {};
    inFlightLarge->recycle();
    inFlightLarge = {};
    rm.gc();
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackSharedStageCount(pool), 1u);
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackLargeStageCount(pool), 1u);
    EXPECT_TRUE(VulkanStagePoolTestPeer::containsReadbackBuffer(pool, inFlightLargeBuf));

    pool.evictAll();
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 0u);
}

TEST_F(ReadPixelsVulkanStagePoolTest, ZeroDimensionReadPixels) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan readPixels zero-dimension handling");

    VulkanDriver& driver = vkDriver();
    VulkanStagePool& pool = VulkanStagePoolTestPeer::stagePool(driver);
    DriverApi& api = getDriverApi();

    constexpr uint32_t kDim = 64;
    Handle<HwSwapChain> const swapChain = addCleanup(api.createSwapChainHeadless(kDim, kDim, 0));
    api.makeCurrent(swapChain, swapChain);

    auto const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE
            TEXTURE_USAGE_READ_PIXELS;
    Handle<HwTexture> const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kDim, kDim, 1, usage));
    Handle<HwRenderTarget> const rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR,
            kDim, kDim, 1, 0, {{ texture }}, {}, {}));

    std::atomic<int> callbacks{ 0 };
    struct Rect {
        uint32_t w;
        uint32_t h;
    };
    Rect const zeroRects[] = { { 0, kDim }, { kDim, 0 }, { 0, 0 } };
    for (Rect const r : zeroRects) {
        void* const buf = calloc(1, 16);
        PixelBufferDescriptor pbd(buf, 16, PixelDataFormat::RGBA, PixelDataType::UBYTE, 1, 0, 0,
                1,
                [](void* b, size_t, void* user) {
                    static_cast<std::atomic<int>*>(user)->fetch_add(1, std::memory_order_relaxed);
                    free(b);
                },
                &callbacks);
        api.readPixels(rt, 0, 0, r.w, r.h, std::move(pbd));
    }
    flushAndWait();

    // Every zero-dimension readPixels must invoke its callback without allocating a readback stage.
    EXPECT_EQ(callbacks.load(), 3);
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 0u);

    // Subsequent non-zero readPixels must still work normally.
    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.viewport = { 0, 0, kDim, kDim };
    params.clearColor = math::double4{ 0.0, 0.0, 1.0, 1.0 };
    api.beginRenderPass(rt, params);
    api.endRenderPass();

    size_t const bytes = size_t(kDim) * kDim * 4;
    void* const buf = calloc(1, bytes);
    PixelBufferDescriptor pbd(buf, bytes, PixelDataFormat::RGBA, PixelDataType::UBYTE, 1, 0, 0,
            kDim,
            [](void* b, size_t, void* user) {
                auto const* px = static_cast<uint8_t const*>(b);
                EXPECT_EQ(px[2], 255u);
                static_cast<std::atomic<int>*>(user)->fetch_add(1, std::memory_order_relaxed);
                free(b);
            },
            &callbacks);
    api.readPixels(rt, 0, 0, kDim, kDim, std::move(pbd));
    flushAndWait();
    EXPECT_EQ(callbacks.load(), 4);
    EXPECT_EQ(VulkanStagePoolTestPeer::readbackStageCount(pool), 1u);
}

} // namespace test
