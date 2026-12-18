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

import androidx.annotation.NonNull;

import com.google.android.filament.proguard.UsedByNative;

import java.nio.ByteBuffer;

/**
 * A key/value cache the backend can keep compiled data in (for instance OpenGL program binaries,
 * or the Vulkan pipeline cache), so that a later run can reuse it instead of compiling again.
 * Set it with {@link Engine.Builder#blobCache(BlobCache)}.
 *
 * <p>Filament does not read or write files for this cache: the application decides where the
 * data is kept (memory, disk, network...).</p>
 *
 * <p>Both methods are called from Filament's own threads, possibly concurrently, from the time
 * the Engine is built until it is destroyed. They should return quickly and must not call back
 * into Filament. The buffers passed to them wrap native memory that is only valid during the call:
 * copy what you need to keep, and do not keep the buffers themselves.</p>
 *
 * <p>Keys are binary and may contain any byte, including zero.</p>
 */
@UsedByNative("BlobCache.cpp")
public interface BlobCache {
    /**
     * Stores a value for a key, replacing any value it had. Nothing guarantees that the value
     * is kept: a cache may drop it, for instance when it is too large.
     *
     * @param key   the key, from position 0 to its limit; must not be modified
     * @param value the value, from position 0 to its limit; must not be modified
     */
    @UsedByNative("BlobCache.cpp")
    void insert(@NonNull ByteBuffer key, @NonNull ByteBuffer value);

    /**
     * Retrieves the value of a key. If the cache holds a value for the key and its size is at most
     * {@code value.capacity()}, the value is written to {@code value} from position 0; otherwise
     * nothing is written. The backend may call this twice for one key: first to learn the size,
     * then with a buffer large enough.
     *
     * @param key   the key, from position 0 to its limit; must not be modified
     * @param value where to write the value
     * @return the size in bytes of the key's value, or 0 if the cache has none
     */
    @UsedByNative("BlobCache.cpp")
    int retrieve(@NonNull ByteBuffer key, @NonNull ByteBuffer value);
}
