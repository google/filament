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

#include "PlatformWebpProvider.h"

#include <gltfio/TextureProvider.h>

#include <filament/Engine.h>
#include <filament/Texture.h>

#include <utils/JobSystem.h>

#include <android/bitmap.h>

#include <atomic>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <stdint.h>

using namespace utils;

namespace filament::gltfio {

namespace {

// Gives the current thread a JNIEnv. The JobSystem's threads are native threads, so they may not be
// attached to the VM yet; only a thread that was attached here is detached again.
class ScopedJniEnv {
public:
    explicit ScopedJniEnv(JavaVM* vm) noexcept : mVm(vm) {
        jint const status = vm->GetEnv(reinterpret_cast<void**>(&mEnv), JNI_VERSION_1_6);
        if (status == JNI_EDETACHED) {
            mAttached = vm->AttachCurrentThread(&mEnv, nullptr) == JNI_OK;
            if (!mAttached) {
                mEnv = nullptr;
            }
        }
    }

    ~ScopedJniEnv() {
        if (mAttached) {
            mVm->DetachCurrentThread();
        }
    }

    ScopedJniEnv(ScopedJniEnv const&) = delete;
    ScopedJniEnv& operator=(ScopedJniEnv const&) = delete;

    JNIEnv* get() const noexcept { return mEnv; }

private:
    JavaVM* const mVm;
    JNIEnv* mEnv = nullptr;
    bool mAttached = false;
};

// Frees the local references created in its scope. This matters on threads that stay attached,
// where local references would otherwise pile up until the thread exits.
class ScopedLocalFrame {
public:
    ScopedLocalFrame(JNIEnv* env, jint capacity) noexcept
            : mEnv(env), mPushed(env->PushLocalFrame(capacity) == JNI_OK) {}

    ~ScopedLocalFrame() {
        if (mPushed) {
            mEnv->PopLocalFrame(nullptr);
        }
    }

    ScopedLocalFrame(ScopedLocalFrame const&) = delete;
    ScopedLocalFrame& operator=(ScopedLocalFrame const&) = delete;

    explicit operator bool() const noexcept { return mPushed; }

private:
    JNIEnv* const mEnv;
    bool const mPushed;
};

// Returns true, and clears the exception, if the last JNI call threw (e.g. OutOfMemoryError).
bool clearException(JNIEnv* env) noexcept {
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return true;
    }
    return false;
}

// Keeps a decoded bitmap locked, so that Filament can read its pixels without a copy. This is the
// same idea as AutoBitmap in filament-android's TextureHelper.cpp. Filament can release the pixels
// after the provider is destroyed, so this doesn't refer to the provider or its decoder.
class LockedBitmap {
public:
    // Takes over the bitmap, and recycles it when the LockedBitmap is destroyed. Returns null if
    // the bitmap isn't RGBA8, doesn't have the expected dimensions, or can't be locked.
    static std::unique_ptr<LockedBitmap> make(JavaVM* vm, JNIEnv* env, jobject bitmap,
            jmethodID recycle, uint32_t width, uint32_t height) {
        std::unique_ptr<LockedBitmap> locked(new LockedBitmap(vm, env, bitmap, recycle));
        AndroidBitmapInfo& info = locked->mInfo;
        if (!locked->mBitmap ||
                AndroidBitmap_getInfo(env, locked->mBitmap, &info) !=
                        ANDROID_BITMAP_RESULT_SUCCESS ||
                info.format != ANDROID_BITMAP_FORMAT_RGBA_8888 ||
                info.width != width || info.height != height) {
            return nullptr;
        }
        if (AndroidBitmap_lockPixels(env, locked->mBitmap, &locked->mPixels) !=
                ANDROID_BITMAP_RESULT_SUCCESS) {
            clearException(env);
            locked->mPixels = nullptr;
            return nullptr;
        }
        return locked;
    }

    ~LockedBitmap() {
        ScopedJniEnv const scopedEnv(mVm);
        JNIEnv* const env = scopedEnv.get();
        if (!env || !mBitmap) {
            return;
        }
        if (mPixels) {
            AndroidBitmap_unlockPixels(env, mBitmap);
        }
        // Don't wait for the garbage collector, a model can have many large textures.
        env->CallVoidMethod(mBitmap, mRecycle);
        clearException(env);
        env->DeleteGlobalRef(mBitmap);
    }

    LockedBitmap(LockedBitmap const&) = delete;
    LockedBitmap& operator=(LockedBitmap const&) = delete;

    // The bitmap is destroyed when Filament is done with the pixels.
    static Texture::PixelBufferDescriptor toPixelBufferDescriptor(
            std::unique_ptr<LockedBitmap> bitmap) {
        AndroidBitmapInfo const& info = bitmap->mInfo;
        void const* const pixels = bitmap->mPixels;
        return { pixels, size_t(info.height) * info.stride,
                Texture::Format::RGBA, Texture::Type::UBYTE, 1, 0, 0, info.stride / 4,
                [](void*, size_t, void* user) { delete static_cast<LockedBitmap*>(user); },
                bitmap.release() };
    }

private:
    LockedBitmap(JavaVM* vm, JNIEnv* env, jobject bitmap, jmethodID recycle) noexcept
            : mVm(vm), mBitmap(env->NewGlobalRef(bitmap)), mRecycle(recycle) {}

    JavaVM* const mVm;
    jobject const mBitmap;
    jmethodID const mRecycle;
    AndroidBitmapInfo mInfo{};
    void* mPixels = nullptr;
};

// The few parts of android.graphics that are needed to decode an image. Immutable once initialized,
// so it can be used from any thread.
class BitmapDecoder {
public:
    bool init(JNIEnv* env) {
        ScopedLocalFrame const frame(env, 4);
        if (!frame || env->GetJavaVM(&mVm) != JNI_OK) {
            clearException(env);
            return false;
        }
        jclass const factory = env->FindClass("android/graphics/BitmapFactory");
        jclass const options = env->FindClass("android/graphics/BitmapFactory$Options");
        jclass const bitmap = env->FindClass("android/graphics/Bitmap");
        if (clearException(env)) {
            return false;
        }
        mDecodeByteArray = env->GetStaticMethodID(factory, "decodeByteArray",
                "([BIILandroid/graphics/BitmapFactory$Options;)Landroid/graphics/Bitmap;");
        mOptionsConstructor = env->GetMethodID(options, "<init>", "()V");
        mInJustDecodeBounds = env->GetFieldID(options, "inJustDecodeBounds", "Z");
        mInPremultiplied = env->GetFieldID(options, "inPremultiplied", "Z");
        mOutWidth = env->GetFieldID(options, "outWidth", "I");
        mOutHeight = env->GetFieldID(options, "outHeight", "I");
        mRecycle = env->GetMethodID(bitmap, "recycle", "()V");
        if (clearException(env)) {
            return false;
        }
        mFactoryClass = static_cast<jclass>(env->NewGlobalRef(factory));
        mOptionsClass = static_cast<jclass>(env->NewGlobalRef(options));
        return mFactoryClass && mOptionsClass;
    }

    void terminate(JNIEnv* env) noexcept {
        env->DeleteGlobalRef(mFactoryClass);
        env->DeleteGlobalRef(mOptionsClass);
        mFactoryClass = nullptr;
        mOptionsClass = nullptr;
    }

    JavaVM* getJavaVM() const noexcept { return mVm; }

    // Reads the dimensions of an image without decoding its pixels.
    bool getSize(JNIEnv* env, uint8_t const* data, size_t byteCount,
            uint32_t* outWidth, uint32_t* outHeight) const {
        ScopedLocalFrame const frame(env, 4);
        jobject const options =
                frame ? env->NewObject(mOptionsClass, mOptionsConstructor) : nullptr;
        if (!options) {
            clearException(env);
            return false;
        }
        env->SetBooleanField(options, mInJustDecodeBounds, JNI_TRUE);
        decode(env, data, byteCount, options);
        jint const width = env->GetIntField(options, mOutWidth);
        jint const height = env->GetIntField(options, mOutHeight);
        if (width <= 0 || height <= 0) {
            return false;
        }
        *outWidth = uint32_t(width);
        *outHeight = uint32_t(height);
        return true;
    }

    // Decodes an image to an RGBA8 bitmap. Returns null if the image can't be decoded, or if its
    // dimensions aren't the expected ones.
    std::unique_ptr<LockedBitmap> getBitmap(JNIEnv* env, uint8_t const* data, size_t byteCount,
            uint32_t width, uint32_t height) const {
        ScopedLocalFrame const frame(env, 4);
        jobject const options =
                frame ? env->NewObject(mOptionsClass, mOptionsConstructor) : nullptr;
        if (!options) {
            clearException(env);
            return nullptr;
        }
        // glTF textures aren't premultiplied, and their alpha channel isn't always opacity.
        env->SetBooleanField(options, mInPremultiplied, JNI_FALSE);
        jobject const bitmap = decode(env, data, byteCount, options);
        if (!bitmap) {
            return nullptr;
        }
        return LockedBitmap::make(mVm, env, bitmap, mRecycle, width, height);
    }

private:
    jobject decode(JNIEnv* env, uint8_t const* data, size_t byteCount, jobject options) const {
        jbyteArray const bytes = env->NewByteArray(jsize(byteCount));
        if (!bytes) {
            clearException(env);
            return nullptr;
        }
        env->SetByteArrayRegion(bytes, 0, jsize(byteCount), reinterpret_cast<jbyte const*>(data));
        jobject const bitmap = env->CallStaticObjectMethod(mFactoryClass, mDecodeByteArray,
                bytes, jint(0), jint(byteCount), options);
        return clearException(env) ? nullptr : bitmap;
    }

    JavaVM* mVm = nullptr;
    jclass mFactoryClass = nullptr;
    jclass mOptionsClass = nullptr;
    jmethodID mDecodeByteArray = nullptr;
    jmethodID mOptionsConstructor = nullptr;
    jmethodID mRecycle = nullptr;
    jfieldID mInJustDecodeBounds = nullptr;
    jfieldID mInPremultiplied = nullptr;
    jfieldID mOutWidth = nullptr;
    jfieldID mOutHeight = nullptr;
};

// Creates textures on the calling thread and decodes them with the JobSystem, like the other
// providers in gltfio.
class PlatformWebpProvider final : public TextureProvider {
public:
    PlatformWebpProvider(Engine* engine, BitmapDecoder const& decoder)
            : mEngine(engine),
              mDecoder(decoder),
              mDecoderRootJob(engine->getJobSystem().createJob()) {
    }

    ~PlatformWebpProvider() override {
        cancelDecoding();
        mEngine->getJobSystem().release(mDecoderRootJob);
        ScopedJniEnv const env(mDecoder.getJavaVM());
        if (env.get()) {
            mDecoder.terminate(env.get());
        }
    }

    Texture* pushTexture(uint8_t const* data, size_t byteCount,
            char const* mimeType, TextureFlags flags) override;
    Texture* popTexture() override;
    void updateQueue() override;
    void waitForCompletion() override;
    void cancelDecoding() override;

    char const* getPushMessage() const override {
        return mRecentPushMessage.empty() ? nullptr : mRecentPushMessage.c_str();
    }

    char const* getPopMessage() const override {
        return mRecentPopMessage.empty() ? nullptr : mRecentPopMessage.c_str();
    }

    size_t getPushedCount() const override { return mPushedCount; }
    size_t getPoppedCount() const override { return mPoppedCount; }
    size_t getDecodedCount() const override { return mDecodedCount; }

private:
    enum class TextureState {
        DECODING, // Texture has been pushed, mipmap levels are not yet complete.
        READY,    // Mipmap levels are available but texture has not been popped yet.
        POPPED,   // Client has popped the texture from the queue.
    };

    struct TextureInfo {
        Texture* texture = nullptr;
        // Accessed only on the foreground thread.
        TextureState state = TextureState::DECODING;
        bool complete = false;
        JobSystem::Job* decoderJob = nullptr;
        std::vector<uint8_t> source;
        // Written by the job, and read on the foreground thread once "decoded" is true. Null means
        // that decoding failed.
        std::unique_ptr<LockedBitmap> bitmap;
        std::atomic_bool decoded{ false };
    };

    Engine* const mEngine;
    BitmapDecoder mDecoder;
    JobSystem::Job* mDecoderRootJob;
    std::vector<std::unique_ptr<TextureInfo>> mTextures;
    size_t mPushedCount = 0;
    size_t mPoppedCount = 0;
    size_t mDecodedCount = 0;
    std::string mRecentPushMessage;
    std::string mRecentPopMessage;
};

Texture* PlatformWebpProvider::pushTexture(uint8_t const* data, size_t byteCount,
        char const*, TextureFlags flags) {
    uint32_t width = 0;
    uint32_t height = 0;
    ScopedJniEnv const env(mDecoder.getJavaVM());
    if (!env.get() || !mDecoder.getSize(env.get(), data, byteCount, &width, &height)) {
        mRecentPushMessage = "Unable to parse webp texture";
        return nullptr;
    }

    using InternalFormat = Texture::InternalFormat;

    Texture* texture = Texture::Builder()
            .width(width)
            .height(height)
            .levels(0xff)
            .format(any(flags & TextureFlags::sRGB) ? InternalFormat::SRGB8_A8
                                                    : InternalFormat::RGBA8)
            .usage(Texture::Usage::DEFAULT | Texture::Usage::GEN_MIPMAPPABLE)
            .build(*mEngine);

    if (texture == nullptr) {
        mRecentPushMessage = "Unable to build Texture object for webp image.";
        return nullptr;
    }

    mRecentPushMessage.clear();
    TextureInfo* info = mTextures.emplace_back(std::make_unique<TextureInfo>()).get();
    ++mPushedCount;

    info->texture = texture;
    info->source.assign(data, data + byteCount);

    JobSystem& js = mEngine->getJobSystem();
    info->decoderJob = jobs::createJob(js, mDecoderRootJob, [this, info, width, height] {
        ScopedJniEnv const env(mDecoder.getJavaVM());
        if (env.get()) {
            info->bitmap = mDecoder.getBitmap(env.get(), info->source.data(), info->source.size(),
                    width, height);
        }
        info->source.clear();
        info->source.shrink_to_fit();
        info->decoded.store(true, std::memory_order_release);
    });
    js.runAndRetain(info->decoderJob);
    return texture;
}

Texture* PlatformWebpProvider::popTexture() {
    // Popped textures are removed from the vector in updateQueue(). Textures can become ready in a
    // different order than they were pushed.
    for (auto& info : mTextures) {
        if (info->state == TextureState::READY) {
            info->state = TextureState::POPPED;
            ++mPoppedCount;
            if (info->complete) {
                mRecentPopMessage.clear();
            } else {
                mRecentPopMessage = "Texture is incomplete";
            }
            return info->texture;
        }
    }
    return nullptr;
}

void PlatformWebpProvider::updateQueue() {
    JobSystem& js = mEngine->getJobSystem();
    for (auto& info : mTextures) {
        if (info->state != TextureState::DECODING ||
                !info->decoded.load(std::memory_order_acquire)) {
            continue;
        }
        if (info->decoderJob) {
            js.waitAndRelease(info->decoderJob);
        }
        if (info->bitmap) {
            Texture* const texture = info->texture;
            texture->setImage(*mEngine, 0,
                    LockedBitmap::toPixelBufferDescriptor(std::move(info->bitmap)));
            texture->generateMipmaps(*mEngine);
            info->complete = true;
        }
        info->state = TextureState::READY;
        ++mDecodedCount;
    }

    // Remove the popped textures at the front. A popped texture in the middle is removed later.
    auto last = mTextures.begin();
    while (last != mTextures.end() && (*last)->state == TextureState::POPPED) {
        ++last;
    }
    mTextures.erase(mTextures.begin(), last);
}

void PlatformWebpProvider::waitForCompletion() {
    JobSystem& js = mEngine->getJobSystem();
    for (auto& info : mTextures) {
        if (info->decoderJob) {
            js.waitAndRelease(info->decoderJob);
        }
    }
}

void PlatformWebpProvider::cancelDecoding() {
    // The JobSystem can't cancel jobs that are already queued, so let them finish and drop the
    // results.
    waitForCompletion();
    for (auto& info : mTextures) {
        if (info->state == TextureState::DECODING) {
            info->bitmap.reset();
            info->state = TextureState::POPPED;
        }
    }
}

} // anonymous namespace

TextureProvider* createPlatformWebpProvider(JNIEnv* env, Engine* engine) {
    BitmapDecoder decoder;
    if (!decoder.init(env)) {
        return nullptr;
    }
    return new PlatformWebpProvider(engine, decoder);
}

} // namespace filament::gltfio
