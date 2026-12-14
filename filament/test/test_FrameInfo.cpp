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
#include <filament/Options.h>
#include <filament/Renderer.h>
#include <filament/SwapChain.h>
#include <filament/View.h>

#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/Platform.h>

#include <utils/CString.h>
#include <utils/ImmutableCString.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace {

using namespace filament;
using namespace filament::backend;
using namespace utils;

using ::testing::_;
using ::testing::Invoke;
using ::testing::NiceMock;
using ::testing::Return;

constexpr uint64_t kMockGpuDurationNs = 5'000'000;
constexpr uint64_t kFrameIntervalNs = 16'666'666;
constexpr char const* kDisableTimerQueriesFlag = "engine.frame_info.disable_timer_queries";
constexpr char const* kDisableGpuCompleteFlag = "engine.frame_info.disable_gpu_complete_metric";

struct TimerQueryTrace {
    std::atomic_size_t createSyncCalls{ 0 };
    std::atomic_size_t createAsyncCalls{ 0 };
    std::atomic_size_t beginCalls{ 0 };
    std::atomic_size_t endCalls{ 0 };
    std::atomic_size_t getValueCalls{ 0 };
    std::atomic_size_t destroyCalls{ 0 };
};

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
        ON_CALL(*this, isFrameTimeSupported()).WillByDefault(Return(true));
        ON_CALL(*this, fenceWait(_, _)).WillByDefault(Return(FenceStatus::CONDITION_SATISFIED));
        ON_CALL(*this, getFenceStatus(_)).WillByDefault(Return(FenceStatus::CONDITION_SATISFIED));
        ON_CALL(*this, getTimerQueryValue(_, _))
                .WillByDefault(Invoke([this](TimerQueryHandle, uint64_t* elapsed) {
                    mTrace->getValueCalls.fetch_add(1, std::memory_order_relaxed);
                    if (elapsed) {
                        *elapsed = kMockGpuDurationNs;
                    }
                    return TimerQueryResult::AVAILABLE;
                }));
    }

    Dispatcher getDispatcher() const noexcept override {
        return ConcreteDispatcher<TimerQueryTrackingDriver>::make();
    }

    TimerQueryHandle createTimerQueryS() noexcept override {
        mTrace->createSyncCalls.fetch_add(1, std::memory_order_relaxed);
        return MockDriver::createTimerQueryS();
    }

    void createTimerQueryR(TimerQueryHandle, ImmutableCString&&) {
        mTrace->createAsyncCalls.fetch_add(1, std::memory_order_relaxed);
    }

    void destroyTimerQuery(TimerQueryHandle) {
        mTrace->destroyCalls.fetch_add(1, std::memory_order_relaxed);
    }

    void beginTimerQuery(TimerQueryHandle) {
        mTrace->beginCalls.fetch_add(1, std::memory_order_relaxed);
    }

    void endTimerQuery(TimerQueryHandle) {
        mTrace->endCalls.fetch_add(1, std::memory_order_relaxed);
    }

private:
    TimerQueryTrace* mTrace;
};

class TimerQueryTrackingPlatform : public Platform {
public:
    explicit TimerQueryTrackingPlatform(TimerQueryTrace* trace)
            : mTrace(trace) {}

    int getOSVersion() const noexcept override { return 0; }

    CString getDeviceInfo(DeviceInfoType, Driver*) const override { return {}; }

    Driver* createDriver(void*, const Platform::DriverConfig&) override {
        return new NiceMock<TimerQueryTrackingDriver>(mTrace);
    }

private:
    TimerQueryTrace* mTrace;
};

void runFrames(Engine* engine, Renderer* renderer, SwapChain* swapChain, int count) {
    for (int i = 0; i < count; ++i) {
        bool const began = renderer->beginFrame(swapChain, uint64_t(i + 1) * kFrameIntervalNs);
        EXPECT_TRUE(began);
        if (began) {
            renderer->endFrame();
        }
        engine->flushAndWait();
        downcast(renderer)->waitForFrameHistory();
    }
}

} // namespace

TEST(FrameInfoTest, TimerQueriesEnabledByDefault) {
    TimerQueryTrace trace;
    TimerQueryTrackingPlatform platform(&trace);

    Engine* engine = Engine::Builder()
            .backend(Backend::NOOP)
            .platform(&platform)
            .build();
    ASSERT_NE(nullptr, engine);

    EXPECT_EQ(std::optional<bool>(false), engine->getFeatureFlag(kDisableTimerQueriesFlag));
    EXPECT_FALSE(engine->setFeatureFlag(kDisableTimerQueriesFlag, true));
    EXPECT_EQ(std::optional<bool>(false), engine->getFeatureFlag(kDisableTimerQueriesFlag));

    Renderer* renderer = engine->createRenderer();
    SwapChain* swapChain = engine->createSwapChain(100, 100);
    View* view = engine->createView();

    DynamicResolutionOptions dsr{};
    dsr.minScale = { 0.5f, 0.5f };
    dsr.maxScale = { 1.0f, 1.0f };
    dsr.enabled = true;
    view->setDynamicResolutionOptions(dsr);
    EXPECT_TRUE(view->getDynamicResolutionOptions().enabled);

    runFrames(engine, renderer, swapChain, 5);

    EXPECT_EQ(4u, trace.createSyncCalls.load());
    EXPECT_EQ(4u, trace.createAsyncCalls.load());
    EXPECT_EQ(5u, trace.beginCalls.load());
    EXPECT_EQ(5u, trace.endCalls.load());
    EXPECT_EQ(4u, trace.getValueCalls.load());

    auto const history = renderer->getFrameInfoHistory(renderer->getMaxFrameHistorySize());
    EXPECT_FALSE(history.empty());
    if (!history.empty()) {
        EXPECT_EQ(int64_t(kMockGpuDurationNs), history[0].gpuFrameDuration);
        EXPECT_EQ(int64_t(kMockGpuDurationNs), history[0].denoisedGpuFrameDuration);
    }

    engine->destroy(view);
    engine->destroy(swapChain);
    engine->destroy(renderer);
    Engine::destroy(&engine);

    EXPECT_EQ(4u, trace.destroyCalls.load());
}

TEST(FrameInfoTest, DisableTimerQueriesSkipsAllTimerQueryCalls) {
    TimerQueryTrace trace;
    TimerQueryTrackingPlatform platform(&trace);

    Engine* engine = Engine::Builder()
            .backend(Backend::NOOP)
            .platform(&platform)
            .feature(kDisableTimerQueriesFlag, true)
            .build();
    ASSERT_NE(nullptr, engine);

    EXPECT_EQ(std::optional<bool>(true), engine->getFeatureFlag(kDisableTimerQueriesFlag));
    EXPECT_FALSE(engine->setFeatureFlag(kDisableTimerQueriesFlag, false));
    EXPECT_EQ(std::optional<bool>(true), engine->getFeatureFlag(kDisableTimerQueriesFlag));

    Renderer* renderer = engine->createRenderer();
    SwapChain* swapChain = engine->createSwapChain(100, 100);
    View* view = engine->createView();

    DynamicResolutionOptions dynamicScale{};
    dynamicScale.minScale = { 0.5f, 0.5f };
    dynamicScale.maxScale = { 1.0f, 1.0f };
    dynamicScale.enabled = true;
    view->setDynamicResolutionOptions(dynamicScale);
    EXPECT_FALSE(view->getDynamicResolutionOptions().enabled);

    DynamicResolutionOptions staticScale{};
    staticScale.minScale = { 0.75f, 0.75f };
    staticScale.maxScale = { 0.75f, 0.75f };
    staticScale.enabled = true;
    view->setDynamicResolutionOptions(staticScale);
    EXPECT_TRUE(view->getDynamicResolutionOptions().enabled);

    runFrames(engine, renderer, swapChain, 5);

    EXPECT_EQ(0u, trace.createSyncCalls.load());
    EXPECT_EQ(0u, trace.createAsyncCalls.load());
    EXPECT_EQ(0u, trace.beginCalls.load());
    EXPECT_EQ(0u, trace.endCalls.load());
    EXPECT_EQ(0u, trace.getValueCalls.load());

    auto const history = renderer->getFrameInfoHistory(renderer->getMaxFrameHistorySize());
    EXPECT_EQ(4u, history.size());
    for (size_t i = 0; i < history.size(); ++i) {
        auto const& fi = history[i];
        uint32_t const frameIndex = uint32_t(history.size() - i);
        EXPECT_EQ(frameIndex + 1u, fi.frameId);
        EXPECT_EQ(int64_t(uint64_t(frameIndex) * kFrameIntervalNs), fi.vsync);
        EXPECT_EQ(0, fi.gpuFrameDuration);
        EXPECT_EQ(0, fi.denoisedGpuFrameDuration);
        EXPECT_GT(fi.beginFrame, 0);
        EXPECT_GE(fi.endFrame, fi.beginFrame);
        EXPECT_GT(fi.backendBeginFrame, 0);
        EXPECT_GE(fi.backendEndFrame, fi.backendBeginFrame);
        EXPECT_GT(fi.gpuFrameComplete, 0);
    }

    engine->destroy(view);
    engine->destroy(swapChain);
    engine->destroy(renderer);
    Engine::destroy(&engine);

    EXPECT_EQ(0u, trace.destroyCalls.load());
}

TEST(FrameInfoTest, DisableTimerQueriesAndGpuCompleteMetric) {
    TimerQueryTrace trace;
    TimerQueryTrackingPlatform platform(&trace);

    Engine* engine = Engine::Builder()
            .backend(Backend::NOOP)
            .platform(&platform)
            .feature(kDisableTimerQueriesFlag, true)
            .feature(kDisableGpuCompleteFlag, true)
            .build();
    ASSERT_NE(nullptr, engine);

    Renderer* renderer = engine->createRenderer();
    SwapChain* swapChain = engine->createSwapChain(100, 100);

    runFrames(engine, renderer, swapChain, 5);

    EXPECT_EQ(0u, trace.createSyncCalls.load());
    EXPECT_EQ(0u, trace.createAsyncCalls.load());
    EXPECT_EQ(0u, trace.beginCalls.load());
    EXPECT_EQ(0u, trace.endCalls.load());
    EXPECT_EQ(0u, trace.getValueCalls.load());

    auto const history = renderer->getFrameInfoHistory(renderer->getMaxFrameHistorySize());
    EXPECT_EQ(4u, history.size());
    for (size_t i = 0; i < history.size(); ++i) {
        auto const& fi = history[i];
        uint32_t const frameIndex = uint32_t(history.size() - i);
        EXPECT_EQ(frameIndex + 1u, fi.frameId);
        EXPECT_EQ(int64_t(uint64_t(frameIndex) * kFrameIntervalNs), fi.vsync);
        EXPECT_EQ(0, fi.gpuFrameDuration);
        EXPECT_EQ(0, fi.denoisedGpuFrameDuration);
        EXPECT_EQ(0, fi.gpuFrameComplete);
        EXPECT_GT(fi.beginFrame, 0);
        EXPECT_GE(fi.endFrame, fi.beginFrame);
        EXPECT_GT(fi.backendBeginFrame, 0);
        EXPECT_GE(fi.backendEndFrame, fi.backendBeginFrame);
    }

    engine->destroy(swapChain);
    engine->destroy(renderer);
    Engine::destroy(&engine);

    EXPECT_EQ(0u, trace.destroyCalls.load());
}
