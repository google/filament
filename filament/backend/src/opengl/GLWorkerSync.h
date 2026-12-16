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

#ifndef TNT_FILAMENT_BACKEND_OPENGL_GLWORKERSYNC_H
#define TNT_FILAMENT_BACKEND_OPENGL_GLWORKERSYNC_H

#include "gl_headers.h"

#include <atomic>

namespace filament::backend {

/*
 * Makes GL commands issued by the async worker on its shared context visible to the backend
 * context.
 *
 * One worker thread calls signal() and one backend thread calls the other methods, each with its
 * own context current. The worker context runs its commands in order, so the latest fence covers
 * every earlier worker command and only that fence is kept.
 */
class GLWorkerSync {
public:
    GLWorkerSync() noexcept = default;
    GLWorkerSync(GLWorkerSync const&) = delete;
    GLWorkerSync& operator=(GLWorkerSync const&) = delete;

    // Worker thread only, after the job's GL commands. Publishes a fence for wait() and deletes
    // an older one the backend has not taken. Without fences it finishes the worker context.
    void signal(bool hasFences) noexcept;

    // Backend thread only. Makes the current context wait on the GPU for the latest signal().
    // Returns true when the caller must re-bind shared objects (GL 4.5 5.3 / GLES 3.0 D.3).
    // Does no GL work when nothing new was signaled.
    bool wait() noexcept;

    // Backend thread only. The next wait() waits again because the new context has not.
    void onContextChanged() noexcept;

    // Backend thread only, after the worker stopped and the last wait(), with a context current.
    void terminate() noexcept;

private:
#ifndef FILAMENT_SILENCE_NOT_SUPPORTED_BY_ES2
    void deleteLastSync() noexcept;

    // Written by the worker, taken by the backend.
    std::atomic<GLsync> mPendingSync{ nullptr };
    // Backend only. Kept so a new current context can wait on it too.
    GLsync mLastSync = nullptr;
    bool mWaitedInCurrentContext = false;
#endif
    // Set by the glFinish() fallback, which completes the work but still needs a re-bind.
    std::atomic<bool> mPendingRebind{ false };
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_OPENGL_GLWORKERSYNC_H
