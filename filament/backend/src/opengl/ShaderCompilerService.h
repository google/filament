/*
 * Copyright (C) 2023 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_OPENGL_SHADERCOMPILERSERVICE_H
#define TNT_FILAMENT_BACKEND_OPENGL_SHADERCOMPILERSERVICE_H

#include "BlobCacheKey.h"
#include "CallbackManager.h"
#include "CompilerThreadPool.h"
#include "OpenGLBlobCache.h"

#include <backend/CallbackHandler.h>
#include <backend/DriverEnums.h>
#include <backend/Program.h>

#include <utils/CString.h>
#include <utils/FixedCapacityVector.h>
#include <utils/JobSystem.h>

#include <array>
#include <functional>
#include <list>
#include <memory>
#include <tuple>
#include <utility>
#include <vector>

#include <stdint.h>

namespace filament::backend {

class OpenGLDriver;
class OpenGLContext;
class OpenGLPlatform;
class Program;
class CallbackHandler;

/*
 * A class handling shader compilation that supports asynchronous compilation.
 */
class ShaderCompilerService {
    struct OpenGLProgramToken;

public:
    using program_token_t = std::shared_ptr<OpenGLProgramToken>;
    using shaders_t = std::array<GLuint, Program::SHADER_TYPE_COUNT>;

    explicit ShaderCompilerService(OpenGLDriver& driver);

    ShaderCompilerService(ShaderCompilerService const& rhs) = delete;
    ShaderCompilerService(ShaderCompilerService&& rhs) = delete;
    ShaderCompilerService& operator=(ShaderCompilerService const& rhs) = delete;
    ShaderCompilerService& operator=(ShaderCompilerService&& rhs) = delete;

    ~ShaderCompilerService() noexcept;

    bool isParallelShaderCompileSupported() const noexcept;

    void init() noexcept;
    void terminate() noexcept;

    // creates a program (compile + link) asynchronously if supported
    program_token_t createProgram(utils::CString const& name, Program&& program);

    // Return the GL program, blocks if necessary. The Token is destroyed and becomes invalid.
    GLuint getProgram(program_token_t& token);

    // Must be called at least once per frame.
    void tick();

    // Destroys a valid token and all associated resources. Used to "cancel" a program compilation.
    // This function is not called if `initialize(token)` is already invoked.
    static void terminate(program_token_t& token);

    // stores a user data pointer in the token
    static void setUserData(const program_token_t& token, void* user) noexcept;

    // retrieves the user data pointer stored in the token
    static void* getUserData(const program_token_t& token) noexcept;

    // Issue one callback handle.
    CallbackManager::Handle issueCallbackHandle() const noexcept;

    // Return a callback handle to the callback manager.
    void submitCallbackHandle(CallbackManager::Handle handle) noexcept;

    // call the callback when all active programs are ready
    void notifyWhenAllProgramsAreReady(
            CallbackHandler* handler, CallbackHandler::Callback callback, void* user);

#if defined(TNT_DEV)
    static uint64_t getGlslRehydrationCountForTesting() noexcept;
    static void resetGlslRehydrationCountForTesting() noexcept;

    struct CompileShadersTestResult {
        bool rehydrationFailed = false;
        shaders_t shadersAfterCompile{};
        bool linked = false;
        BlobCacheKey blobCacheKey;
        Program::ShaderSource shaderSourceCode;
    };
    static CompileShadersTestResult compileShadersForTesting(
            OpenGLDriver& driver, Program&& program, bool runLinkAndCache = false);
#endif

private:
    struct Job {
        template<typename FUNC>
        Job(FUNC&& fn) : fn(std::forward<FUNC>(fn)) {} // NOLINT(*-explicit-constructor)
        Job(std::function<bool(Job const& job)> fn,
                CallbackHandler* handler, void* user, CallbackHandler::Callback callback)
                : fn(std::move(fn)), handler(handler), user(user), callback(callback) {
        }
        std::function<bool(Job const& job)> fn;
        CallbackHandler* handler = nullptr;
        void* user = nullptr;
        CallbackHandler::Callback callback{};
    };

    enum class Mode {
        UNDEFINED,      // init() has not been called yet.
        SYNCHRONOUS,    // synchronous shader compilation
        THREAD_POOL,    // asynchronous shader compilation using a thread-pool (most common)
        ASYNCHRONOUS    // asynchronous shader compilation using KHR_parallel_shader_compile
    };

    OpenGLDriver& mDriver;
    OpenGLBlobCache mBlobCache;
    CallbackManager mCallbackManager;
    CompilerThreadPool mCompilerThreadPool;

    uint32_t mShaderCompilerThreadCount = 0u;
    Mode mMode = Mode::UNDEFINED; // valid after init() is called
    bool mPriorityOverrideEnabled = true;

    bool const mParallelShaderCompileDisabled;
    bool const mAmortizedShaderCompileDisabled;

    using ContainerType = std::tuple<CompilerPriorityQueue, program_token_t, Job>;
    std::vector<ContainerType> mRunAtNextTickOps;

    std::list<program_token_t> mCanceledTokens;
    // These members are only ever accessed on the main thread and are completely unused when mMode
    // is not SYNCHRONOUS.
    uint32_t mNumProgramsCreatedSynchronouslyThisTick = 0u;
    uint32_t mNumTicksUntilNextSynchronousProgram = 0u;
    using PendingSynchronousProgram = std::tuple<program_token_t, Program>;
    std::vector<PendingSynchronousProgram> mPendingSynchronousPrograms;

    GLuint initialize(program_token_t& token);
    void ensureTokenIsReady(program_token_t const& token);

    // Methods for THREAD_POOL mode.
    void handleCanceledTokensForThreadPool();

    // Methods for SYNCHRONOUS and ASYNCHRONOUS modes.
    void runAtNextTick(CompilerPriorityQueue priority, program_token_t const& token,
            Job job);
    void executeTickOps();
    bool cancelTickOp(program_token_t const& token) noexcept;

    bool shouldCompileSynchronousProgramThisTick() const noexcept;
    void compilePendingSynchronousPrograms();
    void compilePendingSynchronousProgramNow(program_token_t const& token);
    void cancelPendingSynchronousProgram(program_token_t const& token) noexcept;

    void compileProgram(program_token_t const& token, Program&& program);

    // Compile shaders with the given `shadersSource` or `shadersIr`. `gl.shaders` is populated
    // with compiled shader IDs after this method (unless UIR rehydration fails, in which case
    // `rehydrationFailed` is set). Compilation errors can be checked via `checkCompileStatus`.
    static void compileShaders(OpenGLContext& context, Program::ShaderSource shadersSource,
            Program::ShaderIrSources shadersIr,
            utils::FixedCapacityVector<Program::SpecializationConstant> const&
                    specializationConstants,
            bool multiview, program_token_t const& token);

    // Check if the shader compilation is completed. You may want to call this when the extension
    // `KHR_parallel_shader_compile` is enabled.
    static bool isCompileCompleted(program_token_t const& token) noexcept;

    // Check compilation status of the shaders and log errors on failure.
    static void checkCompileStatus(program_token_t const& token);

    // Create a program by linking the compiled shaders. `gl.program` is always populated with a
    // valid program ID after this method. But this doesn't necessarily mean the program is
    // successfully linked. Errors can be checked by calling `checkLinkStatusAndCleanupShaders`
    // later.
    static void linkProgram(OpenGLContext const& context, program_token_t const& token);

    // Check if the program link is completed. You may want to call this when the extension
    // `KHR_parallel_shader_compile` is enabled.
    static bool isLinkCompleted(program_token_t const& token) noexcept;

    // Check link status of the program and log errors on failure. Return the result of the link.
    // Also cleanup shaders regardless of the result.
    static bool checkLinkStatusAndCleanupShaders(program_token_t const& token) noexcept;

    // Try retrieving the program from the cache. Return `true` if it's loaded from the cache.
    static bool tryRetrievingProgram(OpenGLBlobCache& cache, OpenGLPlatform& platform,
            Program const& program, program_token_t const& token) noexcept;

    // Try caching the program if we haven't done it yet. Cache it only when the program is valid.
    static void tryCachingProgram(OpenGLBlobCache& cache, OpenGLPlatform& platform,
            program_token_t const& token) noexcept;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_OPENGL_SHADERCOMPILERSERVICE_H
