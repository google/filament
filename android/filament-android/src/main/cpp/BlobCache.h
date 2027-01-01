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

#ifndef TNT_FILAMENT_ANDROID_BLOBCACHE_H
#define TNT_FILAMENT_ANDROID_BLOBCACHE_H

#include <filament/Engine.h>

#include <jni.h>

namespace filament::android {

// Sets the blob functions of builder to call the Java com.google.android.filament.BlobCache
// cache, or clears them if cache is null.
void setBuilderBlobCache(JNIEnv* env, Engine::Builder& builder, jobject cache);

} // namespace filament::android

#endif // TNT_FILAMENT_ANDROID_BLOBCACHE_H
