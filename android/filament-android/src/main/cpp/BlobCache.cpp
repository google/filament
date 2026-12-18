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

#include "BlobCache.h"

#include <filament/Engine.h>

#include <private/backend/VirtualMachineEnv.h>

#include <jni.h>

#include <memory>
#include <utility>

#include <stddef.h>

namespace filament::android {

namespace {

// Calls a Java BlobCache. Owned by the blob functions of the Builder and of the Platform, so it
// lives until the Builder and every Engine built from it are destroyed.
class JniBlobCache {
public:
    JniBlobCache(JavaVM* vm, jobject cache, jmethodID insert, jmethodID retrieve) noexcept
            : mVm(vm), mCache(cache), mInsert(insert), mRetrieve(retrieve) {
    }

    // Runs on a Java thread: when the Builder is finalized, or when the last Engine built
    // from it is destroyed.
    ~JniBlobCache() noexcept {
        JNIEnv* env = nullptr;
        if (mVm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) {
            env->DeleteGlobalRef(mCache);
        }
    }

    JniBlobCache(JniBlobCache const&) = delete;
    JniBlobCache& operator=(JniBlobCache const&) = delete;

    // Called on Filament's threads, which VirtualMachineEnv attaches to the VM until they exit.
    void insert(void const* key, size_t keySize, void const* value, size_t valueSize) noexcept {
        JNIEnv* const env = VirtualMachineEnv::get().getEnvironment();
        // The Java side must not write to these buffers (see BlobCache.java).
        jobject const keyBuffer = env->NewDirectByteBuffer(const_cast<void*>(key), jlong(keySize));
        jobject const valueBuffer =
                env->NewDirectByteBuffer(const_cast<void*>(value), jlong(valueSize));
        if (keyBuffer && valueBuffer) {
            env->CallVoidMethod(mCache, mInsert, keyBuffer, valueBuffer);
        }
        clearException(env);
        // Filament's threads do not return to Java, which would free local references.
        env->DeleteLocalRef(valueBuffer);
        env->DeleteLocalRef(keyBuffer);
    }

    size_t retrieve(void const* key, size_t keySize, void* value, size_t valueSize) noexcept {
        JNIEnv* const env = VirtualMachineEnv::get().getEnvironment();
        jint size = 0;
        jobject const keyBuffer = env->NewDirectByteBuffer(const_cast<void*>(key), jlong(keySize));
        jobject const valueBuffer = env->NewDirectByteBuffer(value, jlong(valueSize));
        if (keyBuffer && valueBuffer) {
            size = env->CallIntMethod(mCache, mRetrieve, keyBuffer, valueBuffer);
        }
        if (clearException(env)) {
            size = 0;
        }
        env->DeleteLocalRef(valueBuffer);
        env->DeleteLocalRef(keyBuffer);
        return size > 0 ? size_t(size) : 0;
    }

private:
    // An exception thrown by the cache counts as a miss; it is logged and cleared, since it
    // cannot be thrown to anyone from Filament's threads.
    static bool clearException(JNIEnv* env) noexcept {
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
            return true;
        }
        return false;
    }

    JavaVM* const mVm;
    jobject const mCache;
    jmethodID const mInsert;
    jmethodID const mRetrieve;
};

} // anonymous namespace

void setBuilderBlobCache(JNIEnv* env, Engine::Builder& builder, jobject cache) {
    if (!cache) {
        builder.blobFunc(nullptr, nullptr);
        return;
    }
    JavaVM* vm = nullptr;
    if (env->GetJavaVM(&vm) != JNI_OK) {
        return;
    }
    jclass const cacheClass = env->FindClass("com/google/android/filament/BlobCache");
    if (!cacheClass) {
        return; // the NoClassDefFoundError is thrown to the caller
    }
    jmethodID const insert = env->GetMethodID(cacheClass, "insert",
            "(Ljava/nio/ByteBuffer;Ljava/nio/ByteBuffer;)V");
    jmethodID const retrieve = env->GetMethodID(cacheClass, "retrieve",
            "(Ljava/nio/ByteBuffer;Ljava/nio/ByteBuffer;)I");
    env->DeleteLocalRef(cacheClass);
    if (!insert || !retrieve) {
        return; // the NoSuchMethodError is thrown to the caller
    }
    auto const jniCache = std::make_shared<JniBlobCache>(vm, env->NewGlobalRef(cache), insert,
            retrieve);
    builder.blobFunc(
            [jniCache](void const* key, size_t keySize, void const* value, size_t valueSize) {
                jniCache->insert(key, keySize, value, valueSize);
            },
            [jniCache](void const* key, size_t keySize, void* value, size_t valueSize) {
                return jniCache->retrieve(key, keySize, value, valueSize);
            });
}

} // namespace filament::android
