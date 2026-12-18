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

package com.google.android.filament;

import java.util.concurrent.atomic.AtomicLong;

/**
 * A reference to a surface's {@code ANativeWindow}, returned by
 * {@link Engine#destroySwapChainKeepingWindow}.
 *
 * <p>{@link #close} releases it, once the driver no longer uses the window (see
 * {@link Engine#destroySwapChainKeepingWindow}). Closing it again does nothing. A reference that
 * is never closed keeps the window, its buffers and file descriptors alive.</p>
 */
public final class NativeWindowReference implements AutoCloseable {
    private final AtomicLong mNativeWindow;

    NativeWindowReference(long nativeWindow) {
        mNativeWindow = new AtomicLong(nativeWindow);
    }

    /**
     * Releases the window reference. Does nothing if it was already released.
     */
    @Override
    public void close() {
        long nativeWindow = mNativeWindow.getAndSet(0);
        if (nativeWindow != 0) {
            Engine.releaseNativeWindow(nativeWindow);
        }
    }
}
