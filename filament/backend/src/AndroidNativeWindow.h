/*
 * Copyright (C) 2025 The Android Open Source Project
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

#ifndef FILAMENT_BACKEND_ANDROIDNATIVEWINDOW_H
#define FILAMENT_BACKEND_ANDROIDNATIVEWINDOW_H

#include <backend/Platform.h>

#include <utils/tribool.h>

#include <android/native_window.h>

#include <cstdint>
#include <utility>


namespace filament::backend {

struct NativeWindow {
    // this class can't be instantiated. It's used by casting ANativeWindow* to it.
    NativeWindow() noexcept = delete;
    ~NativeWindow() noexcept = delete;

    // is valid query enum value
    enum {
        QUEUES_TO_WINDOW_COMPOSER = 4,
        DEFAULT_WIDTH           = 6,
        DEFAULT_HEIGHT          = 7,
        IS_VALID                = 17,
        FRAME_TIMESTAMPS_SUPPORTS_PRESENT = 18,
        GET_NEXT_FRAME_ID       = 24,
        ENABLE_FRAME_TIMESTAMPS = 25,
        GET_COMPOSITOR_TIMING   = 26,
        GET_FRAME_TIMESTAMPS    = 27,
    };

#if defined(__LP64__)
    uint64_t pad[18];
#else
    uint32_t pad[21];
#endif
    int (*query)(ANativeWindow const*, int, int*);
    int (*perform)(ANativeWindow*, int, ...);

    static bool queuesToWindowComposer(ANativeWindow* anw) noexcept;

    // return whether the ANativeWindow is valid
    static std::pair<int, bool> isValid(ANativeWindow* anw) noexcept;

    // Gets the size of the window, which is what the Vulkan surface capabilities report. This
    // doesn't do any IPC. Returns false on failure.
    static bool getDefaultSize(ANativeWindow* anw, uint32_t* width, uint32_t* height) noexcept;

    static int getNextFrameId(ANativeWindow* anw, uint64_t* frameId);
    static int enableFrameTimestamps(ANativeWindow* anw, bool enable);
    static int frameTimestampsSupportsPresent(ANativeWindow* anw, bool* outSupportsPresent);
    static int getCompositorTiming(ANativeWindow* anw,
            int64_t* compositeDeadline, int64_t* compositeInterval,
            int64_t* compositeToPresent);
    static int getFrameTimestamps(ANativeWindow* anw,
            uint64_t frameId,
            int64_t* outRequestedPresentTime, int64_t* outAcquireTime,
            int64_t* outLatchTime, int64_t* outFirstRefreshStartTime,
            int64_t* outLastRefreshStartTime, int64_t* outGpuCompositionDoneTime,
            int64_t* outDisplayPresentTime, int64_t* outDequeueReadyTime,
            int64_t* outReleaseTime);

    static utils::tribool isFrameRateChangeSupported(ANativeWindow* anw) noexcept;

    static int setFrameRate(ANativeWindow* anw, float frameRate,
            Platform::FrameRateCompatibility compatibility,
            Platform::ChangeFrameRateStrategy strategy) noexcept;
    static bool isProducerThrottlingSupported() noexcept;

    static int32_t setProducerThrottlingEnabled(ANativeWindow* anw,
            bool enabled) noexcept;
};

} // namespace filament::backend


#endif //FILAMENT_BACKEND_ANDROIDNATIVEWINDOW_H
