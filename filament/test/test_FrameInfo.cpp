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

// MockDriver.h must be included before headers that declare filament::Viewport.
#include "MockDriver.h"

#include "../src/FrameInfo.h"

#include "details/Engine.h"
#include "details/SwapChain.h"

#include <filament/Engine.h>
#include <filament/Renderer.h>

#include <private/backend/CommandBufferQueue.h>
#include <private/backend/CommandStream.h>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <optional>

namespace {

using namespace filament;
using namespace filament::backend;
using ::testing::_;
using ::testing::DoAll;
using ::testing::NiceMock;
using ::testing::Return;
using ::testing::SetArgPointee;

auto timestampResult(Renderer::FrameInfo::time_point_ns const displayPresentTime) {
    return DoAll(SetArgPointee<2>(FrameTimestamps{ .displayPresentTime = displayPresentTime }),
            Return(true));
}

class FrameInfoTest : public ::testing::Test {
protected:
    static constexpr uint32_t FRAME_ID = 1;
    static constexpr size_t COMMAND_BUFFER_SIZE = 1024 * 1024;

    void SetUp() override {
        mEngine = Engine::Builder()
                .backend(Backend::NOOP)
                .feature("engine.frame_info.disable_gpu_complete_metric", true)
                .build();
        ASSERT_NE(mEngine, nullptr);
        mSwapChain = downcast(mEngine->createSwapChain(1, 1));
        ASSERT_NE(mSwapChain, nullptr);
        mHistory.emplace(*downcast(mEngine), mCommands);

        ON_CALL(mDriver, isCompositorTimingSupported()).WillByDefault(Return(true));
        mHistory->beginFrame(mSwapChain, mCommands, { .historySize = 1 }, FRAME_ID, {}, {}, {});
        mHistory->endFrame(mCommands);
        mCommandQueue.flush();
        for (auto const& buffer : mCommandQueue.waitForCommands()) {
            mCommands.execute(buffer.begin);
            mCommandQueue.releaseBuffer(buffer);
        }
    }

    void TearDown() override {
        if (mHistory) {
            mHistory->terminate(*downcast(mEngine));
            mHistory.reset();
        }
        if (mEngine) {
            mEngine->destroy(mSwapChain);
            Engine::destroy(&mEngine);
        }
    }

    void updateAndExpect(Renderer::FrameInfo::time_point_ns const expected) {
        mHistory->updateUserHistory(mSwapChain, mCommands);
        auto const history = mHistory->getFrameInfoHistory();
        ASSERT_EQ(history.size(), 1u);
        EXPECT_EQ(history[0].frameId, FRAME_ID);
        EXPECT_EQ(history[0].displayPresent, expected);
    }

    Engine* mEngine = nullptr;
    FSwapChain* mSwapChain = nullptr;
    NiceMock<MockDriver> mDriver;
    CommandBufferQueue mCommandQueue{ COMMAND_BUFFER_SIZE, 3 * COMMAND_BUFFER_SIZE, false };
    CommandStream mCommands{ mDriver, mCommandQueue.getCircularBuffer() };
    std::optional<FrameInfoManager> mHistory;
};

TEST_F(FrameInfoTest, DoesNotQueryAgainAfterInvalidTimestamp) {
    EXPECT_CALL(mDriver, queryFrameTimestamps(mSwapChain->getHwHandle(), FRAME_ID, _))
            .WillOnce(timestampResult(FrameTimestamps::INVALID));

    updateAndExpect(Renderer::FrameInfo::INVALID);
    updateAndExpect(Renderer::FrameInfo::INVALID);
}

TEST_F(FrameInfoTest, KeepsPollingPendingAfterQueryFailures) {
    constexpr Renderer::FrameInfo::time_point_ns PRESENT_TIME = 1000;
    EXPECT_CALL(mDriver, queryFrameTimestamps(mSwapChain->getHwHandle(), FRAME_ID, _))
            .WillOnce(timestampResult(FrameTimestamps::PENDING))
            .WillOnce(Return(false))
            .WillOnce(Return(false))
            .WillOnce(timestampResult(PRESENT_TIME));

    updateAndExpect(Renderer::FrameInfo::PENDING);
    updateAndExpect(Renderer::FrameInfo::PENDING);
    updateAndExpect(Renderer::FrameInfo::PENDING);
    updateAndExpect(PRESENT_TIME);
    updateAndExpect(PRESENT_TIME);
}

} // namespace