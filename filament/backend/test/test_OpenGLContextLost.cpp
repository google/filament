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
#include "TrianglePrimitive.h"

#include "opengl/GLUtils.h"

#include <private/backend/CommandBufferQueue.h>
#include <private/backend/CommandStream.h>
#include <private/backend/Driver.h>

#include <backend/CallbackHandler.h>
#include <backend/DriverEnums.h>
#include <backend/Platform.h>
#include <backend/Program.h>
#include <backend/platforms/OpenGLPlatform.h>
#if defined(__APPLE__) && !defined(FILAMENT_IOS) && !defined(FILAMENT_SUPPORTS_OSMESA)
#include <backend/platforms/PlatformCocoaGL.h>
#elif defined(__linux__) && defined(FILAMENT_SUPPORTS_EGL_ON_LINUX)
#include <backend/platforms/PlatformEGLHeadless.h>
#elif defined(__linux__) && defined(FILAMENT_SUPPORTS_X11)
#include <backend/platforms/PlatformGLX.h>
#elif defined(FILAMENT_SUPPORTS_OSMESA)
#include <backend/platforms/PlatformOSMesa.h>
#endif

#include <private/utils/FeatureFlagManager.h>

#include <utils/compiler.h>
#include <utils/Condition.h>
#include <utils/CString.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Mutex.h>
#include <utils/ostream.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <string>
#include <string_view>
#include <utility>

#include <stddef.h>
#include <stdint.h>

namespace test {

using namespace filament;
using namespace filament::backend;

namespace {

#if defined(__APPLE__) && !defined(FILAMENT_IOS) && !defined(FILAMENT_SUPPORTS_OSMESA)
using HostOpenGLPlatform = PlatformCocoaGL;
#define FILAMENT_HAS_HOST_OPENGL_PLATFORM 1
#elif defined(__linux__) && defined(FILAMENT_SUPPORTS_EGL_ON_LINUX)
using HostOpenGLPlatform = PlatformEGLHeadless;
#define FILAMENT_HAS_HOST_OPENGL_PLATFORM 1
#elif defined(__linux__) && defined(FILAMENT_SUPPORTS_X11)
using HostOpenGLPlatform = PlatformGLX;
#define FILAMENT_HAS_HOST_OPENGL_PLATFORM 1
#elif defined(FILAMENT_SUPPORTS_OSMESA)
using HostOpenGLPlatform = PlatformOSMesa;
#define FILAMENT_HAS_HOST_OPENGL_PLATFORM 1
#endif

#if defined(FILAMENT_HAS_HOST_OPENGL_PLATFORM)

class ContextLostOpenGLPlatform : public HostOpenGLPlatform {
public:
    explicit ContextLostOpenGLPlatform(bool contextLost) noexcept
            : mContextLost(contextLost) {}

    bool isContextLost() const noexcept override {
        mContextLostCalls.fetch_add(1, std::memory_order_relaxed);
        return mContextLost.load(std::memory_order_relaxed);
    }

    uint32_t getContextLostCallCount() const noexcept {
        return mContextLostCalls.load(std::memory_order_relaxed);
    }

private:
    std::atomic<bool> mContextLost;
    mutable std::atomic<uint32_t> mContextLostCalls{ 0 };
};

class SignalCallbackHandler final : public CallbackHandler {
public:
    void post(void* user, Callback callback) override {
        callback(user);
        utils::LockGuard const lock(mLock);
        mReady = true;
        mCond.notify_one();
    }

    void wait() {
        utils::UniqueLock lock(mLock);
        while (!mReady) {
            mCond.wait(lock);
        }
    }

private:
    utils::Mutex mLock;
    utils::Condition mCond;
    bool mReady UTILS_GUARDED_BY(mLock) = false;
};

Program makeBrokenProgram() {
    static constexpr char kBrokenVs[] =
            "#version 410 core\n"
            "void main() { syntax error here; }\n";
    static constexpr char kBrokenFs[] =
            "#version 410 core\n"
            "void main() { syntax error here; }\n";

    utils::FixedCapacityVector<Program::PushConstant> vertexConstants(1);
    vertexConstants[0] = { utils::CString("uScale"), ConstantType::FLOAT };

    Program program;
    program.diagnostics(utils::CString("broken_context_lost_test"),
            [](utils::CString const& name, utils::io::ostream& out) -> utils::io::ostream& {
                return out << name.c_str_safe();
            });
    program.shader(ShaderStage::VERTEX, kBrokenVs, sizeof(kBrokenVs));
    program.shader(ShaderStage::FRAGMENT, kBrokenFs, sizeof(kBrokenFs));
    program.pushConstants(ShaderStage::VERTEX, std::move(vertexConstants));
    return program;
}

void executeCommands(CommandBufferQueue& queue, CommandStream& api) {
    queue.flush();
    auto buffers = queue.waitForCommands();
    for (auto& item : buffers) {
        if (item.begin) {
            api.execute(item.begin);
            queue.releaseBuffer(item);
        }
    }
}

void runBrokenProgramDraw(bool contextLost, bool disableParallelShaderCompile) {
    utils::FeatureFlagManager featureFlags;
    featureFlags.features.backend.disable_parallel_shader_compile = disableParallelShaderCompile;

    Platform::DriverConfig driverConfig;
    driverConfig.featureFlagManager = &featureFlags;
    driverConfig.asynchronousMode = Platform::AsynchronousMode::NONE;

    ContextLostOpenGLPlatform platform(contextLost);
    Driver* const driver = static_cast<Platform&>(platform).createDriver(nullptr, driverConfig);
    ASSERT_NE(driver, nullptr);

    constexpr size_t kMinCommandBufferSize = 1 * 1024 * 1024;
    constexpr size_t kCommandBufferSize = 3 * kMinCommandBufferSize;
    CommandBufferQueue queue(kMinCommandBufferSize, kCommandBufferSize, false);
    CommandStream api(*driver, queue.getCircularBuffer());

    {
        auto swapChain = api.createSwapChainHeadless(64, 64, 0);
        auto renderTarget = api.createDefaultRenderTarget();
        auto program = api.createProgram(makeBrokenProgram());

        // In thread-pool mode, wait for worker compilation to start so bindPipeline() does not
        // steal the job onto the main thread.
        if (UTILS_HAS_THREADING && !disableParallelShaderCompile &&
                static_cast<OpenGLPlatform const&>(platform).isExtraContextSupported()) {
            SignalCallbackHandler handler;
            api.compilePrograms(CompilerPriorityQueue::HIGH, &handler, [](void*) {}, nullptr);
            executeCommands(queue, api);
            handler.wait();
        }

        TrianglePrimitive triangle(api);

        PipelineState state;
        state.program = program;
        state.rasterState.colorWrite = true;
        state.rasterState.depthWrite = false;
        state.primitiveType = PrimitiveType::TRIANGLES;
        state.vertexBufferInfo = triangle.getVertexBufferInfo();

        RenderPassParams params{};
        params.flags.clear = TargetBufferFlags::COLOR;
        params.viewport = { 0, 0, 64, 64 };

        api.makeCurrent(swapChain, swapChain);
        api.beginFrame(0, 0, 0);
        api.beginRenderPass(renderTarget, params);

        // Bind twice to cover initial link failure and rebinding an invalid program.
        for (int i = 0; i < 2; i++) {
            api.bindPipeline(state);
            api.setPushConstant(ShaderStage::VERTEX, 0, 1.0f);
            api.bindRenderPrimitive(triangle.getRenderPrimitive());
            api.draw2(0, 3, 1);
            api.drawArrays(0, 3, 1);
        }

        api.endRenderPass();
        api.commit(swapChain);
        api.endFrame(0);
        api.destroyProgram(program);
        api.destroyRenderTarget(renderTarget);
        api.destroySwapChain(swapChain);
    }

    api.finish();
    executeCommands(queue, api);
    driver->purge();
    driver->terminate();
    delete driver;

    EXPECT_GT(platform.getContextLostCallCount(), 0u);
}

#endif // defined(FILAMENT_HAS_HOST_OPENGL_PLATFORM)

} // namespace

TEST(OpenGLContextLostTest, GetGLErrorStringContextLost) {
    EXPECT_EQ(GLUtils::getGLErrorString(GL_CONTEXT_LOST), "GL_CONTEXT_LOST");
}

TEST(OpenGLContextLostTest, DrainGlErrorsForContextLost) {
    {
        int calls = 0;
        GLenum const err = GLUtils::drainGlErrorsForContextLost([&]() noexcept -> GLenum {
            calls++;
            return GL_NO_ERROR;
        });
        EXPECT_EQ(err, GL_NO_ERROR);
        EXPECT_EQ(calls, 1);
    }

    {
        std::array<GLenum, 2> const queue = { GL_INVALID_OPERATION, GL_NO_ERROR };
        size_t index = 0;
        GLenum const err = GLUtils::drainGlErrorsForContextLost([&]() noexcept -> GLenum {
            return queue[index++];
        });
        EXPECT_EQ(err, GL_INVALID_OPERATION);
        EXPECT_EQ(index, 2u);
    }

    {
        // ANGLE returns errors in ascending enum order, so GL_CONTEXT_LOST can follow other errors.
        std::array<GLenum, 4> const queue = {
                GL_INVALID_VALUE, GL_INVALID_OPERATION, GL_CONTEXT_LOST, GL_NO_ERROR };
        size_t index = 0;
        GLenum const err = GLUtils::drainGlErrorsForContextLost([&]() noexcept -> GLenum {
            return queue[index++];
        });
        EXPECT_EQ(err, GL_CONTEXT_LOST);
        EXPECT_EQ(index, 3u);
    }

    {
        int calls = 0;
        GLenum const err = GLUtils::drainGlErrorsForContextLost([&]() noexcept -> GLenum {
            calls++;
            return GL_CONTEXT_LOST;
        });
        EXPECT_EQ(err, GL_CONTEXT_LOST);
        EXPECT_EQ(calls, 1);
    }

    {
        int calls = 0;
        GLenum const err = GLUtils::drainGlErrorsForContextLost([&]() noexcept -> GLenum {
            calls++;
            return GL_INVALID_OPERATION;
        });
        EXPECT_EQ(err, GL_INVALID_OPERATION);
        EXPECT_EQ(calls, 16);
    }
}

#if defined(FILAMENT_HAS_HOST_OPENGL_PLATFORM)

TEST(OpenGLContextLostTest, ContextLostSkipsPanicAndDrawsSafely) {
    if (BackendTest::sBackend != Backend::OPENGL) {
        GTEST_SKIP() << "This test requires the OpenGL backend.";
    }

    runBrokenProgramDraw(/*contextLost=*/true, /*disableParallelShaderCompile=*/true);
    runBrokenProgramDraw(/*contextLost=*/true, /*disableParallelShaderCompile=*/false);
}

#if defined(GTEST_HAS_DEATH_TEST) && GTEST_HAS_DEATH_TEST && !FILAMENT_ENABLE_MATDBG
TEST(OpenGLContextLostDeathTest, BrokenShaderWithoutContextLossStillPanics) {
    if (BackendTest::sBackend != Backend::OPENGL) {
        GTEST_SKIP() << "This test requires the OpenGL backend.";
    }

    // Re-exec the test binary instead of forking after OpenGL driver threads exist.
    std::string const previousStyle = GTEST_FLAG_GET(death_test_style);
    GTEST_FLAG_SET(death_test_style, "threadsafe");

    EXPECT_DEATH(
            runBrokenProgramDraw(/*contextLost=*/false, /*disableParallelShaderCompile=*/true),
            "failed to link or compile");

    GTEST_FLAG_SET(death_test_style, previousStyle);
}
#endif

#endif // defined(FILAMENT_HAS_HOST_OPENGL_PLATFORM)

} // namespace test
