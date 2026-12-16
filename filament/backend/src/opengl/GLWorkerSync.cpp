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

#include "GLWorkerSync.h"

#include "gl_headers.h"
#include "GLUtils.h"

#include <utils/compiler.h>
#include <utils/debug.h>

#include <atomic>

namespace filament::backend {

void GLWorkerSync::signal([[maybe_unused]] bool const hasFences) noexcept {
#ifndef FILAMENT_SILENCE_NOT_SUPPORTED_BY_ES2
    if (UTILS_LIKELY(hasFences)) {
        GLsync const sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (UTILS_LIKELY(sync)) {
            // The GL spec requires flushing the fence before another context waits on it.
            glFlush();
            if (GLsync const prev = mPendingSync.exchange(sync, std::memory_order_release)) {
                glDeleteSync(prev);
            }
            CHECK_GL_ERROR()
            return;
        }
        CHECK_GL_ERROR()
    }
#endif
    // ES2 or fence allocation failure falls back to finishing on the worker context.
    glFinish();
    mPendingRebind.store(true, std::memory_order_release);
}

bool GLWorkerSync::wait() noexcept {
    bool needsRebind = false;
#ifndef FILAMENT_SILENCE_NOT_SUPPORTED_BY_ES2
    if (UTILS_UNLIKELY(mPendingSync.load(std::memory_order_relaxed) != nullptr)) {
        if (GLsync const incoming = mPendingSync.exchange(nullptr, std::memory_order_acquire)) {
            deleteLastSync();
            mLastSync = incoming;
        }
    }
    if (UTILS_UNLIKELY(mLastSync && !mWaitedInCurrentContext)) {
        glWaitSync(mLastSync, 0, GL_TIMEOUT_IGNORED);
        mWaitedInCurrentContext = true;
        needsRebind = true;
        CHECK_GL_ERROR()
    }
#endif
    if (UTILS_UNLIKELY(mPendingRebind.load(std::memory_order_relaxed))) {
        mPendingRebind.exchange(false, std::memory_order_acquire);
        needsRebind = true;
    }
    return needsRebind;
}

void GLWorkerSync::onContextChanged() noexcept {
#ifndef FILAMENT_SILENCE_NOT_SUPPORTED_BY_ES2
    mWaitedInCurrentContext = false;
#endif
}

void GLWorkerSync::terminate() noexcept {
#ifndef FILAMENT_SILENCE_NOT_SUPPORTED_BY_ES2
    assert_invariant(mPendingSync.load(std::memory_order_relaxed) == nullptr);
    deleteLastSync();
#endif
    assert_invariant(!mPendingRebind.load(std::memory_order_relaxed));
}

#ifndef FILAMENT_SILENCE_NOT_SUPPORTED_BY_ES2
void GLWorkerSync::deleteLastSync() noexcept {
    if (mLastSync) {
        glDeleteSync(mLastSync);
        mLastSync = nullptr;
    }
    mWaitedInCurrentContext = false;
}
#endif

} // namespace filament::backend
