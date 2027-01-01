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
#include "Lifetimes.h"
#include "Skip.h"
#include "Workarounds.h"

#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanStagePool.h"

#include <backend/BufferDescriptor.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/platforms/VulkanPlatform.h>

#include <math/vec2.h>
#include <math/vec4.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

struct StagePoolTestPeer {
    static std::unique_ptr<VulkanStagePool> makeIsolatedPool(VulkanDriver& driver,
            VkPhysicalDeviceLimits const* limits) {
        return std::make_unique<VulkanStagePool>(driver.mAllocator, &driver.mResourceManager,
                &driver.mCommands, driver.mPlatform->getPhysicalDevice(), limits);
    }

    static void drainResources(VulkanDriver& driver) noexcept {
        driver.mResourceManager.drain();
    }

    static size_t stageCount(VulkanStagePool const& pool) noexcept {
        return pool.mStages.size();
    }

    static size_t freeLargeStageCount(VulkanStagePool const& pool) noexcept {
        return pool.mFreeLargeStages.size();
    }

    static size_t freeImageCount(VulkanStagePool const& pool) noexcept {
        return pool.mFreeImages.size();
    }

    static uint64_t currentFrame(VulkanStagePool const& pool) noexcept {
        return pool.mCurrentFrame;
    }

    static VulkanStage const* stageAt(VulkanStagePool const& pool, size_t index) noexcept {
        return pool.mStages[index];
    }

    static VulkanStageImage const* freeImageAt(VulkanStagePool const& pool, size_t index) noexcept {
        return pool.mFreeImages[index];
    }
};

namespace {

constexpr uint32_t kStageSize = 1048576;
constexpr uint32_t kTimeBeforeEviction = 3;

VkPhysicalDeviceLimits makeDeviceLimits(VkDeviceSize nonCoherentAtomSize) {
    VkPhysicalDeviceLimits limits = {};
    limits.nonCoherentAtomSize = nonCoherentAtomSize;
    return limits;
}

class VulkanStagePoolTest : public BackendTest {
protected:
    VulkanDriver& vkDriver() { return static_cast<VulkanDriver&>(getDriver()); }

    void drain() { StagePoolTestPeer::drainResources(vkDriver()); }
};

} // namespace

TEST_F(VulkanStagePoolTest, SegmentFitsSmallestHandleBucket) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanStagePool is a Vulkan backend component");

    // VulkanStage::Segment must not carry a std::function callback; keeping it within the 64-byte
    // HandleAllocatorVK bucket avoids spilling every staged upload into the 160-byte bucket.
    constexpr size_t kExpectedMaxSize =
            sizeof(fvkmemory::Resource) + 2 * sizeof(void*) + 2 * sizeof(uint32_t);
    EXPECT_LE(sizeof(VulkanStage::Segment), kExpectedMaxSize);
    EXPECT_LE(sizeof(VulkanStage::Segment), 64u);
}

TEST_F(VulkanStagePoolTest, AcquireStagePicksTightestRemainingAfterAlignment) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanStagePool is a Vulkan backend component");

    VkPhysicalDeviceLimits const limits = makeDeviceLimits(64);
    auto pool = StagePoolTestPeer::makeIsolatedPool(vkDriver(), &limits);

    // Populate three stages with distinct remaining capacities:
    //   stage0: 1024 KiB - 600 KiB = 424 KiB remaining
    //   stage1: 1024 KiB - 800 KiB = 224 KiB remaining
    //   stage2: 1024 KiB - 500 KiB = 524 KiB remaining
    auto s0 = pool->acquireStage(600 * 1024);
    auto s1 = pool->acquireStage(800 * 1024);
    auto s2 = pool->acquireStage(500 * 1024);
    ASSERT_EQ(StagePoolTestPeer::stageCount(*pool), 3u);

    VulkanStage const* const stage0 = s0->parentStage();
    VulkanStage const* const stage1 = s1->parentStage();
    VulkanStage const* const stage2 = s2->parentStage();
    EXPECT_NE(stage0, stage1);
    EXPECT_NE(stage1, stage2);
    EXPECT_NE(stage0, stage2);

    // Tightest remaining space that fits 100 KiB is stage1 (224 KiB left), not stage0 (first fit).
    auto tight = pool->acquireStage(100 * 1024);
    EXPECT_EQ(tight->parentStage(), stage1);
    EXPECT_EQ(tight->offset(), 800u * 1024u);

    // Advance stage1 by 64 bytes so its offset (921664) is not 256-aligned:
    //   raw remaining = 1048576 - 921664 = 126912
    //   aligned offset (256) = 921856 -> post-alignment remaining = 126720
    auto bump = pool->acquireStage(64);
    EXPECT_EQ(bump->parentStage(), stage1);
    EXPECT_EQ(stage1->currentOffset(), 900u * 1024u + 64u);

    // Request 126784 bytes with 256-byte alignment: raw remaining on stage1 (126912) is enough,
    // but post-alignment remaining (126720) is too small. Must skip stage1 and pick the next
    // tightest stage that fits: stage0 (424 KiB left), not stage2 (524 KiB left).
    auto aligned = pool->acquireStage(126784, 256);
    EXPECT_EQ(aligned->parentStage(), stage0);
    EXPECT_EQ(aligned->offset() % 256u, 0u);
    EXPECT_EQ(StagePoolTestPeer::stageCount(*pool), 3u);

    // Request that fits none of the existing stages allocates a fourth stage.
    auto overflow = pool->acquireStage(600 * 1024);
    EXPECT_EQ(StagePoolTestPeer::stageCount(*pool), 4u);
    EXPECT_EQ(overflow->offset(), 0u);

    s0 = {};
    s1 = {};
    s2 = {};
    tight = {};
    bump = {};
    aligned = {};
    overflow = {};
    drain();
    pool->terminate();
}

TEST_F(VulkanStagePoolTest, ActiveSegmentCountTracksOutOfOrderAndZeroSizeReleases) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanStagePool is a Vulkan backend component");

    VkPhysicalDeviceLimits const limits = makeDeviceLimits(64);
    auto pool = StagePoolTestPeer::makeIsolatedPool(vkDriver(), &limits);

    auto seg0 = pool->acquireStage(128, 0);
    auto seg1 = pool->acquireStage(128, 256);
    auto seg2 = pool->acquireStage(128, 0);
    ASSERT_EQ(StagePoolTestPeer::stageCount(*pool), 1u);

    VulkanStage const* const stage = seg0->parentStage();
    EXPECT_EQ(seg1->parentStage(), stage);
    EXPECT_EQ(seg2->parentStage(), stage);
    EXPECT_EQ(seg0->offset(), 0u);
    EXPECT_EQ(seg1->offset(), 256u);
    EXPECT_EQ(seg2->offset(), 384u);
    EXPECT_EQ(seg1->mapping(), static_cast<char const*>(stage->mapping()) + seg1->offset());
    EXPECT_FALSE(stage->isSafeToReset());

    // Release out of order: middle, then first, then last.
    seg1 = {};
    drain();
    EXPECT_FALSE(stage->isSafeToReset());

    seg0 = {};
    drain();
    EXPECT_FALSE(stage->isSafeToReset());

    seg2 = {};
    drain();
    EXPECT_TRUE(stage->isSafeToReset());

    pool->reclaimCompleted();
    EXPECT_EQ(stage->currentOffset(), 0u);

    // Two zero-byte segments share offset 0 on the same stage. Releasing the first must leave the
    // stage busy while the second is still alive (an offset-keyed map would drop the shared key).
    auto zero0 = pool->acquireStage(0);
    auto zero1 = pool->acquireStage(0);
    EXPECT_EQ(zero0->parentStage(), stage);
    EXPECT_EQ(zero1->parentStage(), stage);
    EXPECT_EQ(zero0->offset(), 0u);
    EXPECT_EQ(zero1->offset(), 0u);
    EXPECT_FALSE(stage->isSafeToReset());

    zero0 = {};
    drain();
    EXPECT_FALSE(stage->isSafeToReset());

    zero1 = {};
    drain();
    EXPECT_TRUE(stage->isSafeToReset());

    pool->terminate();
}

TEST_F(VulkanStagePoolTest, ReclaimCompletedGcAndEvictAllPreserveSemantics) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanStagePool is a Vulkan backend component");

    VkPhysicalDeviceLimits const limits = makeDeviceLimits(64);
    auto pool = StagePoolTestPeer::makeIsolatedPool(vkDriver(), &limits);

    auto s0 = pool->acquireStage(600 * 1024);
    auto s1 = pool->acquireStage(600 * 1024);
    auto s2 = pool->acquireStage(600 * 1024);
    ASSERT_EQ(StagePoolTestPeer::stageCount(*pool), 3u);
    VulkanStage const* const inUseStage = s2->parentStage();

    // Release s0 and s1, keeping s2 active.
    s0 = {};
    s1 = {};
    drain();

    // reclaimCompleted() resets empty stages in place without destroying any or advancing
    // mCurrentFrame.
    pool->reclaimCompleted();
    EXPECT_EQ(StagePoolTestPeer::stageCount(*pool), 3u);
    EXPECT_EQ(StagePoolTestPeer::currentFrame(*pool), 0u);
    size_t resetCount = 0;
    for (size_t i = 0; i < StagePoolTestPeer::stageCount(*pool); ++i) {
        VulkanStage const* const stage = StagePoolTestPeer::stageAt(*pool, i);
        if (stage == inUseStage) {
            EXPECT_FALSE(stage->isSafeToReset());
            EXPECT_EQ(stage->currentOffset(), 600u * 1024u);
        } else {
            EXPECT_TRUE(stage->isSafeToReset());
            EXPECT_EQ(stage->currentOffset(), 0u);
            ++resetCount;
        }
    }
    EXPECT_EQ(resetCount, 2u);

    // Dirty the two empty stages again, then release them.
    auto r0 = pool->acquireStage(700 * 1024);
    auto r1 = pool->acquireStage(700 * 1024);
    EXPECT_EQ(StagePoolTestPeer::stageCount(*pool), 3u);
    r0 = {};
    r1 = {};
    drain();

    // gc() returns early during the first TIME_BEFORE_EVICTION frames without resetting or
    // evicting.
    for (uint32_t frame = 1; frame <= kTimeBeforeEviction; ++frame) {
        pool->gc();
        EXPECT_EQ(StagePoolTestPeer::currentFrame(*pool), frame);
        EXPECT_EQ(StagePoolTestPeer::stageCount(*pool), 3u);
        size_t dirtyReleased = 0;
        for (size_t i = 0; i < StagePoolTestPeer::stageCount(*pool); ++i) {
            VulkanStage const* const stage = StagePoolTestPeer::stageAt(*pool, i);
            if (stage != inUseStage) {
                EXPECT_TRUE(stage->isSafeToReset());
                EXPECT_EQ(stage->currentOffset(), 700u * 1024u);
                ++dirtyReleased;
            }
        }
        EXPECT_EQ(dirtyReleased, 2u);
    }

    // On frame TIME_BEFORE_EVICTION + 1, gc() retains MAX_EMPTY_STAGES_TO_RETAIN (1) empty stage
    // (reset to offset 0), destroys the excess empty stage, and keeps the in-use stage intact.
    pool->gc();
    ASSERT_EQ(StagePoolTestPeer::stageCount(*pool), 2u);
    size_t retainedEmpty = 0;
    size_t retainedInUse = 0;
    for (size_t i = 0; i < StagePoolTestPeer::stageCount(*pool); ++i) {
        VulkanStage const* const stage = StagePoolTestPeer::stageAt(*pool, i);
        if (stage == inUseStage) {
            EXPECT_FALSE(stage->isSafeToReset());
            EXPECT_EQ(stage->currentOffset(), 600u * 1024u);
            ++retainedInUse;
        } else {
            EXPECT_TRUE(stage->isSafeToReset());
            EXPECT_EQ(stage->currentOffset(), 0u);
            ++retainedEmpty;
        }
    }
    EXPECT_EQ(retainedEmpty, 1u);
    EXPECT_EQ(retainedInUse, 1u);

    // evictAll() destroys the remaining empty stage while preserving the in-use stage.
    pool->evictAll();
    ASSERT_EQ(StagePoolTestPeer::stageCount(*pool), 1u);
    EXPECT_EQ(StagePoolTestPeer::stageAt(*pool, 0), inUseStage);

    // Once s2 is released, evictAll() destroys the final stage.
    s2 = {};
    drain();
    pool->evictAll();
    EXPECT_EQ(StagePoolTestPeer::stageCount(*pool), 0u);

    pool->terminate();
}

TEST_F(VulkanStagePoolTest, LargeStageRecyclesViaReturnPoolAndEvictsInGc) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanStagePool is a Vulkan backend component");

    VkPhysicalDeviceLimits const limits = makeDeviceLimits(64);
    auto pool = StagePoolTestPeer::makeIsolatedPool(vkDriver(), &limits);

    // Advance past the initial early-return frames so mCurrentFrame is non-zero when the large
    // stage is recycled; recording frame 0 instead of mCurrentFrame would evict it on the next gc.
    for (uint32_t i = 0; i <= kTimeBeforeEviction; ++i) {
        pool->gc();
    }

    constexpr uint32_t kLargeBytes = kStageSize + 4096;
    auto large1 = pool->acquireStage(kLargeBytes);
    ASSERT_TRUE(large1);
    EXPECT_EQ(StagePoolTestPeer::stageCount(*pool), 0u);
    EXPECT_EQ(StagePoolTestPeer::freeLargeStageCount(*pool), 0u);
    EXPECT_EQ(large1->offset(), 0u);
    EXPECT_EQ(large1->capacity(), kLargeBytes);
    VulkanStage const* const largeStagePtr = large1->parentStage();

    // Destroying the segment returns the large stage to mFreeLargeStages with lastUsed = current.
    large1 = {};
    drain();
    EXPECT_EQ(StagePoolTestPeer::freeLargeStageCount(*pool), 1u);

    // One gc() must not evict a just-released stage (catches recording 0 instead of mCurrentFrame).
    pool->gc();
    EXPECT_EQ(StagePoolTestPeer::freeLargeStageCount(*pool), 1u);

    // Re-acquiring the same size reuses the recycled VulkanStage.
    auto large2 = pool->acquireStage(kLargeBytes);
    EXPECT_EQ(large2->parentStage(), largeStagePtr);
    EXPECT_EQ(StagePoolTestPeer::freeLargeStageCount(*pool), 0u);

    large2 = {};
    drain();
    EXPECT_EQ(StagePoolTestPeer::freeLargeStageCount(*pool), 1u);

    // Advance past TIME_BEFORE_EVICTION so gc() evicts the idle large stage.
    for (uint32_t i = 0; i < kTimeBeforeEviction; ++i) {
        pool->gc();
        EXPECT_EQ(StagePoolTestPeer::freeLargeStageCount(*pool), 1u);
    }
    pool->gc();
    EXPECT_EQ(StagePoolTestPeer::freeLargeStageCount(*pool), 0u);

    pool->terminate();
}

TEST_F(VulkanStagePoolTest, FreeImagesReuseAndInPlaceGcCompaction) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanStagePool is a Vulkan backend component");

    VkPhysicalDeviceLimits const limits = makeDeviceLimits(64);
    auto pool = StagePoolTestPeer::makeIsolatedPool(vkDriver(), &limits);

    // Advance past the initial early-return frames so mCurrentFrame tracks aging directly.
    for (uint32_t i = 0; i < kTimeBeforeEviction; ++i) {
        pool->gc();
    }

    // Acquire two images with the same width but different heights on frame 3.
    auto imgShort = pool->acquireImage(PixelDataFormat::RGBA, PixelDataType::UBYTE, 8, 8);
    auto imgTall = pool->acquireImage(PixelDataFormat::RGBA, PixelDataType::UBYTE, 8, 16);
    VkImage const shortVkImage = imgShort->image();
    VkImage const tallVkImage = imgTall->image();
    EXPECT_NE(shortVkImage, tallVkImage);

    // Complete layout-transition commands before any later eviction can destroy the VkImages.
    flushAndWait();

    // Release imgShort before imgTall so imgTall sits at the back of mFreeImages and is visited
    // first by reverse scan when requesting 8x8.
    imgShort = {};
    drain();
    imgTall = {};
    drain();
    ASSERT_EQ(StagePoolTestPeer::freeImageCount(*pool), 2u);

    // Advance two frames, then re-acquire and release imgShort so its mLastAccessed is refreshed.
    pool->gc(); // frame 4
    pool->gc(); // frame 5
    ASSERT_EQ(StagePoolTestPeer::freeImageCount(*pool), 2u);

    imgShort = pool->acquireImage(PixelDataFormat::RGBA, PixelDataType::UBYTE, 8, 8);
    EXPECT_EQ(imgShort->image(), shortVkImage);
    EXPECT_EQ(StagePoolTestPeer::freeImageCount(*pool), 1u);
    imgShort = {};
    drain();
    EXPECT_EQ(StagePoolTestPeer::freeImageCount(*pool), 2u);

    // Frame 6: evictionTime = 3 -> neither (lastUsed 3 vs 5) is < 3.
    pool->gc();
    EXPECT_EQ(StagePoolTestPeer::freeImageCount(*pool), 2u);

    // Frame 7: evictionTime = 4 -> imgTall (lastUsed 3) is evicted; imgShort (lastUsed 5) stays.
    pool->gc();
    EXPECT_EQ(StagePoolTestPeer::freeImageCount(*pool), 1u);
    if (StagePoolTestPeer::freeImageCount(*pool) == 1u) {
        EXPECT_EQ(StagePoolTestPeer::freeImageAt(*pool, 0)->image(), shortVkImage);
    }

    // evictAll() destroys the remaining free image immediately.
    pool->evictAll();
    EXPECT_EQ(StagePoolTestPeer::freeImageCount(*pool), 0u);

    pool->terminate();
}

TEST_F(VulkanStagePoolTest, FreeImagesSameSizeEvictsSurplusUnderSteadyReuse) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanStagePool is a Vulkan backend component");

    VkPhysicalDeviceLimits const limits = makeDeviceLimits(64);
    auto pool = StagePoolTestPeer::makeIsolatedPool(vkDriver(), &limits);

    for (uint32_t i = 0; i < kTimeBeforeEviction; ++i) {
        pool->gc();
    }

    // Create two images of identical format and dimensions in a burst, then release both.
    auto imgA = pool->acquireImage(PixelDataFormat::RGBA, PixelDataType::UBYTE, 8, 8);
    auto imgB = pool->acquireImage(PixelDataFormat::RGBA, PixelDataType::UBYTE, 8, 8);
    ASSERT_NE(imgA->image(), imgB->image());

    flushAndWait();
    imgA = {};
    imgB = {};
    drain();
    ASSERT_EQ(StagePoolTestPeer::freeImageCount(*pool), 2u);

    // Steady-state single upload per frame must reuse the most recently released image instead of
    // rotating between both, allowing the surplus image to age out and be evicted by gc().
    VkImage hotImage = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < kTimeBeforeEviction + 2; ++i) {
        pool->gc();
        auto reused = pool->acquireImage(PixelDataFormat::RGBA, PixelDataType::UBYTE, 8, 8);
        if (hotImage == VK_NULL_HANDLE) {
            hotImage = reused->image();
        } else {
            EXPECT_EQ(reused->image(), hotImage);
        }
        reused = {};
        drain();
    }
    pool->gc();

    EXPECT_EQ(StagePoolTestPeer::freeImageCount(*pool), 1u);
    if (StagePoolTestPeer::freeImageCount(*pool) == 1u) {
        EXPECT_EQ(StagePoolTestPeer::freeImageAt(*pool, 0)->image(), hotImage);
    }

    pool->evictAll();
    pool->terminate();
}

TEST_F(VulkanStagePoolTest, MixedAlignedSmallAndLargeUploadsRenderCorrectly) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests VulkanStagePool end-to-end uploads");

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    // Upload a large (> 1 MiB) RGBA8 texture (640 x 512 x 4 = 1,310,720 bytes) and a small
    // aligned RGB/RGBA texture plus multiple small uniform buffer updates in the same frame,
    // then sample the large texture and verify the rendered pixels match the uploaded color.
    constexpr uint32_t kLargeW = 640;
    constexpr uint32_t kLargeH = 512;
    constexpr size_t kLargeSize = size_t(kLargeW) * kLargeH * 4;
    static_assert(kLargeSize > kStageSize);

    auto largeTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, kLargeW, kLargeH, 1, TextureUsage::BLIT_SRC | TextureUsage::DEFAULT));
    auto smallTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, 4, 4, 1, TextureUsage::BLIT_SRC | TextureUsage::DEFAULT));

    auto* largePixels = static_cast<uint8_t*>(std::malloc(kLargeSize));
    ASSERT_NE(largePixels, nullptr);
    for (size_t i = 0; i < kLargeSize; i += 4) {
        largePixels[i + 0] = 0x20;
        largePixels[i + 1] = 0xC0;
        largePixels[i + 2] = 0x40;
        largePixels[i + 3] = 0xFF;
    }
    PixelBufferDescriptor largeDesc(largePixels, kLargeSize, PixelDataFormat::RGBA,
            PixelDataType::UBYTE, [](void* buf, size_t, void*) { std::free(buf); }, nullptr);

    auto* smallPixels = static_cast<uint8_t*>(std::malloc(4 * 4 * 4));
    ASSERT_NE(smallPixels, nullptr);
    std::memset(smallPixels, 0xFF, 4 * 4 * 4);
    PixelBufferDescriptor smallDesc(smallPixels, 4 * 4 * 4, PixelDataFormat::RGBA,
            PixelDataType::UBYTE, [](void* buf, size_t, void*) { std::free(buf); }, nullptr);

    // Issue several small buffer uploads alongside the small and large texture uploads.
    auto ubo = addCleanup(api.createBufferObject(
            sizeof(float4), BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    for (int i = 0; i < 4; ++i) {
        auto* buf = static_cast<float4*>(std::malloc(sizeof(float4)));
        ASSERT_NE(buf, nullptr);
        *buf = float4(0.0f, 0.0f, 0.0f, 1.0f);
        api.updateBufferObject(ubo,
                BufferDescriptor(buf, sizeof(float4),
                        [](void* p, size_t, void*) { std::free(p); }),
                0);
    }
    api.update3DImage(smallTex, 0, 0, 0, 0, 4, 4, 1, std::move(smallDesc));
    api.update3DImage(largeTex, 0, 0, 0, 0, kLargeW, kLargeH, 1, std::move(largeDesc));

    // Read back both smallTex and a region from largeTex via blit into readable color targets.
    constexpr uint32_t kReadSize = 8;
    auto dstTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kReadSize, kReadSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_DST TEXTURE_USAGE_READ_PIXELS));
    auto smallDstTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, 4, 4, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_DST TEXTURE_USAGE_READ_PIXELS));
    auto dstRt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, kReadSize, kReadSize,
            1, 1, {{ dstTex }}, {}, {}));
    auto smallDstRt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, 4, 4, 1, 1,
            {{ smallDstTex }}, {}, {}));

    std::vector<uint8_t> readback(kReadSize * kReadSize * 4, 0);
    std::vector<uint8_t> smallReadback(4 * 4 * 4, 0);
    bool readDone = false;
    bool smallReadDone = false;
    {
        RenderFrame frame(api);
        api.blit(dstTex, 0, 0, uint2{ 0, 0 }, largeTex, 0, 0, uint2{ 0, 0 },
                uint2{ kReadSize, kReadSize });
        api.blit(smallDstTex, 0, 0, uint2{ 0, 0 }, smallTex, 0, 0, uint2{ 0, 0 }, uint2{ 4, 4 });
        PixelBufferDescriptor pbd(readback.data(), readback.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &readDone);
        PixelBufferDescriptor smallPbd(smallReadback.data(), smallReadback.size(),
                PixelDataFormat::RGBA, PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; },
                &smallReadDone);
        api.readPixels(dstRt, 0, 0, kReadSize, kReadSize, std::move(pbd));
        api.readPixels(smallDstRt, 0, 0, 4, 4, std::move(smallPbd));
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    ASSERT_TRUE(smallReadDone);
    for (size_t i = 0; i < readback.size(); i += 4) {
        EXPECT_EQ(readback[i + 0], 0x20u);
        EXPECT_EQ(readback[i + 1], 0xC0u);
        EXPECT_EQ(readback[i + 2], 0x40u);
        EXPECT_EQ(readback[i + 3], 0xFFu);
    }
    for (size_t i = 0; i < smallReadback.size(); i += 4) {
        EXPECT_EQ(smallReadback[i + 0], 0xFFu);
        EXPECT_EQ(smallReadback[i + 1], 0xFFu);
        EXPECT_EQ(smallReadback[i + 2], 0xFFu);
        EXPECT_EQ(smallReadback[i + 3], 0xFFu);
    }
}

} // namespace test
