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

#include "CommandStreamDispatcher.h"
#include "MockDriver.h"

#include "details/Renderer.h"

#include <filament/Engine.h>
#include <filament/FrameHistoryStream.h>
#include <filament/Options.h>
#include <filament/Renderer.h>
#include <filament/SwapChain.h>
#include <filament/View.h>

#include <private/backend/Driver.h>

#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/Platform.h>

#include <utils/CString.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace {

using namespace filament;
using namespace filament::backend;

using ::testing::_;
using ::testing::NiceMock;
using ::testing::Return;

constexpr uint64_t FAKE_GPU_DURATION_NS = 4000000ull;

struct TimerQueryTrace {
    std::atomic_int createCalls{ 0 };
    std::atomic_int destroyCalls{ 0 };
    std::atomic_int beginCalls{ 0 };
    std::atomic_int endCalls{ 0 };
    std::atomic_int getValueCalls{ 0 };
};

// MockDriver subclass that advertises frame-time query support and counts every timer-query
// lifecycle call, so tests verify real gating rather than NoopDriver's default false capability.
class TimerQueryTrackingDriver : public MockDriver {
public:
    explicit TimerQueryTrackingDriver(TimerQueryTrace* trace)
            : mTrace(trace) {
        ON_CALL(*this, getFeatureLevel()).WillByDefault(Return(FeatureLevel::FEATURE_LEVEL_1));
        ON_CALL(*this, isTextureFormatSupported(_)).WillByDefault(Return(true));
        ON_CALL(*this, isRenderTargetFormatSupported(_)).WillByDefault(Return(true));
        ON_CALL(*this, isTextureFormatMipmappable(_)).WillByDefault(Return(true));
        ON_CALL(*this, isTextureFormatFilterable(_)).WillByDefault(Return(true));
        ON_CALL(*this, getMaxTextureSize(_)).WillByDefault(Return(size_t(2048)));
        ON_CALL(*this, getMaxUniformBufferSize()).WillByDefault(Return(size_t(65536)));
        ON_CALL(*this, getUniformBufferOffsetAlignment()).WillByDefault(Return(size_t(256)));
        ON_CALL(*this, getMaxDrawBuffers()).WillByDefault(Return(uint8_t(4)));
        ON_CALL(*this, fenceWait(_, _)).WillByDefault(Return(FenceStatus::CONDITION_SATISFIED));
        ON_CALL(*this, isFrameTimeSupported()).WillByDefault(Return(true));
        ON_CALL(*this, getTimerQueryValue(_, _))
                .WillByDefault([trace = mTrace](TimerQueryHandle, uint64_t* elapsedTime) {
                    trace->getValueCalls.fetch_add(1, std::memory_order_relaxed);
                    if (elapsedTime) {
                        *elapsedTime = FAKE_GPU_DURATION_NS;
                    }
                    return TimerQueryResult::AVAILABLE;
                });
    }

    Dispatcher getDispatcher() const noexcept override {
        return ConcreteDispatcher<TimerQueryTrackingDriver>::make();
    }

    TimerQueryHandle createTimerQueryS() noexcept override {
        mTrace->createCalls.fetch_add(1, std::memory_order_relaxed);
        return MockDriver::createTimerQueryS();
    }

    void beginTimerQuery(TimerQueryHandle) {
        mTrace->beginCalls.fetch_add(1, std::memory_order_relaxed);
    }

    void endTimerQuery(TimerQueryHandle) {
        mTrace->endCalls.fetch_add(1, std::memory_order_relaxed);
    }

    void destroyTimerQuery(TimerQueryHandle) {
        mTrace->destroyCalls.fetch_add(1, std::memory_order_relaxed);
    }

private:
    TimerQueryTrace* mTrace;
};

class TimerQueryTrackingPlatform : public Platform {
public:
    explicit TimerQueryTrackingPlatform(TimerQueryTrace* trace)
            : mTrace(trace) {}

    int getOSVersion() const noexcept override { return 0; }

    utils::CString getDeviceInfo(DeviceInfoType, Driver*) const override { return {}; }

    Driver* createDriver(void*, const Platform::DriverConfig&) override {
        return new NiceMock<TimerQueryTrackingDriver>(mTrace);
    }

private:
    TimerQueryTrace* mTrace;
};

} // namespace

TEST(FrameInfoTest, TimerQueriesEnabledByDefaultWhenSupported) {
    TimerQueryTrace trace;
    TimerQueryTrackingPlatform platform(&trace);

    Engine* engine = Engine::Builder()
            .backend(Backend::NOOP)
            .platform(&platform)
            .build();
    ASSERT_NE(engine, nullptr);

    EXPECT_EQ(engine->getFeatureFlag("engine.frame_info.disable_timer_queries"),
            std::optional<bool>(false));

    View* view = engine->createView();
    View::DynamicResolutionOptions drOptions{};
    drOptions.minScale = { 0.5f, 0.5f };
    drOptions.maxScale = { 1.0f, 1.0f };
    drOptions.enabled = true;
    view->setDynamicResolutionOptions(drOptions);
    EXPECT_TRUE(view->getDynamicResolutionOptions().enabled);

    SwapChain* swapChain = engine->createSwapChain(100, 100);
    Renderer* renderer = engine->createRenderer();
    FrameHistoryStream history(renderer);

    for (int i = 0; i < 6; ++i) {
        if (renderer->beginFrame(swapChain, (i + 1) * 16666666ull)) {
            renderer->endFrame();
        }
        engine->flushAndWait();
        downcast(renderer)->waitForFrameHistory();
    }

    size_t validCount = 0;
    size_t denoisedCount = 0;
    for (auto const& frame : history.getNewFrames()) {
        if (frame) {
            EXPECT_EQ(frame->gpuFrameDuration, FAKE_GPU_DURATION_NS);
            if (frame->denoisedGpuFrameDuration == FAKE_GPU_DURATION_NS) {
                ++denoisedCount;
            }
            ++validCount;
        }
    }
    EXPECT_GT(validCount, 0u);
    EXPECT_GT(denoisedCount, 0u);

    engine->destroy(view);
    engine->destroy(swapChain);
    engine->destroy(renderer);
    Engine::destroy(&engine);

    EXPECT_GT(trace.createCalls.load(std::memory_order_acquire), 0);
    EXPECT_EQ(trace.destroyCalls.load(std::memory_order_acquire),
            trace.createCalls.load(std::memory_order_acquire));
    EXPECT_GT(trace.beginCalls.load(std::memory_order_acquire), 0);
    EXPECT_GT(trace.endCalls.load(std::memory_order_acquire), 0);
    EXPECT_GT(trace.getValueCalls.load(std::memory_order_acquire), 0);
}

TEST(FrameInfoTest, DisableTimerQueriesFlagSkipsQueriesAndDynamicResolution) {
    TimerQueryTrace trace;
    TimerQueryTrackingPlatform platform(&trace);

    Engine* engine = Engine::Builder()
            .backend(Backend::NOOP)
            .platform(&platform)
            .feature("engine.frame_info.disable_timer_queries", true)
            .build();
    ASSERT_NE(engine, nullptr);

    EXPECT_EQ(engine->getFeatureFlag("engine.frame_info.disable_timer_queries"),
            std::optional<bool>(true));
    // Constant feature flag cannot be mutated after Engine creation.
    EXPECT_FALSE(engine->setFeatureFlag("engine.frame_info.disable_timer_queries", false));
    EXPECT_EQ(engine->getFeatureFlag("engine.frame_info.disable_timer_queries"),
            std::optional<bool>(true));

    View* view = engine->createView();

    // Variable dynamic resolution relies on GPU frame times and must be disabled.
    View::DynamicResolutionOptions drOptions{};
    drOptions.minScale = { 0.5f, 0.5f };
    drOptions.maxScale = { 1.0f, 1.0f };
    drOptions.enabled = true;
    view->setDynamicResolutionOptions(drOptions);
    EXPECT_FALSE(view->getDynamicResolutionOptions().enabled);

    // Fixed scaling (minScale == maxScale) does not need GPU frame times and stays enabled.
    View::DynamicResolutionOptions fixedScaleOptions{};
    fixedScaleOptions.minScale = { 0.75f, 0.75f };
    fixedScaleOptions.maxScale = { 0.75f, 0.75f };
    fixedScaleOptions.enabled = true;
    view->setDynamicResolutionOptions(fixedScaleOptions);
    EXPECT_TRUE(view->getDynamicResolutionOptions().enabled);

    SwapChain* swapChain = engine->createSwapChain(100, 100);
    Renderer* renderer = engine->createRenderer();
    FrameHistoryStream history(renderer);

    for (int i = 0; i < 3; ++i) {
        if (renderer->beginFrame(swapChain, (i + 1) * 16666666ull)) {
            renderer->endFrame();
        }
        engine->flushAndWait();
        downcast(renderer)->waitForFrameHistory();
    }

    size_t validCount = 0;
    for (auto const& frame : history.getNewFrames()) {
        if (frame) {
            EXPECT_EQ(frame->gpuFrameDuration, 0);
            EXPECT_EQ(frame->denoisedGpuFrameDuration, 0);
            ++validCount;
        }
    }
    EXPECT_EQ(validCount, 2u);

    engine->destroy(view);
    engine->destroy(swapChain);
    engine->destroy(renderer);
    Engine::destroy(&engine);

    EXPECT_EQ(trace.createCalls.load(std::memory_order_acquire), 0);
    EXPECT_EQ(trace.destroyCalls.load(std::memory_order_acquire), 0);
    EXPECT_EQ(trace.beginCalls.load(std::memory_order_acquire), 0);
    EXPECT_EQ(trace.endCalls.load(std::memory_order_acquire), 0);
    EXPECT_EQ(trace.getValueCalls.load(std::memory_order_acquire), 0);
}
