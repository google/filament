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

#ifndef GLTFIO_ANDROID_PLATFORMWEBPPROVIDER_H
#define GLTFIO_ANDROID_PLATFORMWEBPPROVIDER_H

#include <jni.h>

namespace filament {
class Engine;
}

namespace filament::gltfio {

class TextureProvider;

/**
 * Creates a decoder for "image/webp" that relies on android.graphics.BitmapFactory.
 *
 * This is used when gltfio is built without libwebp (see FILAMENT_SUPPORTS_WEBP_TEXTURES), which is
 * the default because it keeps the library smaller.
 *
 * Must be called from a thread that is attached to the Java VM. Returns nullptr on failure.
 */
TextureProvider* createPlatformWebpProvider(JNIEnv* env, Engine* engine);

} // namespace filament::gltfio

#endif // GLTFIO_ANDROID_PLATFORMWEBPPROVIDER_H
