/*
 * Copyright (C) 2021 The Android Open Source Project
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

#include "details/SkinningBuffer.h"

#include "FilamentAPI-impl.h"

#include "components/RenderableManager.h"

#include "details/Engine.h"

#include <utils/CString.h>
#include <utils/StaticString.h>

#include <math/half.h>
#include <math/mat4.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace filament {

using namespace backend;
using namespace math;

struct SkinningBuffer::BuilderDetails {
    uint32_t mBoneCount = 0;
    bool mInitialize = false;
};

using BuilderType = SkinningBuffer;
BuilderType::Builder::Builder() noexcept = default;
BuilderType::Builder::~Builder() noexcept = default;
BuilderType::Builder::Builder(Builder const& rhs) noexcept = default;
BuilderType::Builder::Builder(Builder&& rhs) noexcept = default;
BuilderType::Builder& BuilderType::Builder::operator=(Builder const& rhs) noexcept = default;
BuilderType::Builder& BuilderType::Builder::operator=(Builder&& rhs) noexcept = default;


SkinningBuffer::Builder& SkinningBuffer::Builder::boneCount(uint32_t const boneCount) noexcept {
    mImpl->mBoneCount = boneCount;
    return *this;
}

SkinningBuffer::Builder& SkinningBuffer::Builder::initialize(bool const initialize) noexcept {
    mImpl->mInitialize = initialize;
    return *this;
}

SkinningBuffer::Builder& SkinningBuffer::Builder::name(const char* name, size_t const len) noexcept {
    return BuilderNameMixin::name(name, len);
}

SkinningBuffer::Builder& SkinningBuffer::Builder::name(utils::StaticString const& name) noexcept {
    return BuilderNameMixin::name(name);
}

SkinningBuffer::Builder& SkinningBuffer::Builder::name(utils::ImmutableCString const& name) noexcept {
    return BuilderNameMixin::name(name);
}

SkinningBuffer* SkinningBuffer::Builder::build(Engine& engine) const {
    return downcast(engine).createSkinningBuffer(*this);
}

// ------------------------------------------------------------------------------------------------

FSkinningBuffer::FSkinningBuffer(FEngine& engine, const Builder& builder)
        : mBoneCount(builder->mBoneCount) {
    FEngine::DriverApi& driver = engine.getDriverApi();

    // According to the OpenGL ES 3.2 specification in 7.6.3 Uniform
    // Buffer Object Bindings:
    //
    //     the uniform block must be populated with a buffer object with a size no smaller
    //     than the minimum required size of the uniform block (the value of
    //     UNIFORM_BLOCK_DATA_SIZE).

    // TODO: We should also tag the texture created inside createIndicesAndWeightsHandle.
    mHandle = driver.createBufferObject(
            getPhysicalBoneCount(mBoneCount) * sizeof(PerRenderableBoneUib::BoneData),
            BufferObjectBinding::UNIFORM,
            BufferUsage::DYNAMIC,
            utils::ImmutableCString{ builder.getName() });

    if (builder->mInitialize) {
        // initialize the bones to identity (before rounding up)
        auto* out = driver.allocatePod<PerRenderableBoneUib::BoneData>(mBoneCount);
        std::uninitialized_fill_n(out, mBoneCount, makeBone({}));
        driver.updateBufferObject(mHandle, {
            out, mBoneCount * sizeof(PerRenderableBoneUib::BoneData) }, 0);
    }
}

void FSkinningBuffer::terminate(FEngine& engine) {
    FEngine::DriverApi& driver = engine.getDriverApi();
    driver.destroyBufferObject(mHandle);
}

void FSkinningBuffer::setBones(FEngine& engine,
        RenderableManager::Bone const* transforms, size_t const count, size_t const offset) {
    FILAMENT_CHECK_PRECONDITION(count <= mBoneCount && offset <= mBoneCount - count)
            << "SkinningBuffer (size=" << (unsigned)mBoneCount
            << ") overflow (boneCount=" << (unsigned)count << ", offset=" << (unsigned)offset
            << ")";
    FILAMENT_CHECK_PRECONDITION(count == 0 || transforms != nullptr)
            << "transforms cannot be null";

    if (count == 0) {
        return;
    }

    // Overwriting all logical bones from offset 0; physical UBO padding past mBoneCount is unused.
    // Full-buffer uploads already orphan via updateBufferObject().
    bool const unsynchronizedUpdate = (offset == 0 && count == mBoneCount &&
            mBoneCount < getPhysicalBoneCount(mBoneCount));
    setBones(engine, mHandle, transforms, count, offset, unsynchronizedUpdate);
}

void FSkinningBuffer::setBones(FEngine& engine,
        mat4f const* transforms, size_t const count, size_t const offset) {
    FILAMENT_CHECK_PRECONDITION(count <= mBoneCount && offset <= mBoneCount - count)
            << "SkinningBuffer (size=" << (unsigned)mBoneCount
            << ") overflow (boneCount=" << (unsigned)count << ", offset=" << (unsigned)offset
            << ")";
    FILAMENT_CHECK_PRECONDITION(count == 0 || transforms != nullptr)
            << "transforms cannot be null";

    if (count == 0) {
        return;
    }

    // Overwriting all logical bones from offset 0; physical UBO padding past mBoneCount is unused.
    // Full-buffer uploads already orphan via updateBufferObject().
    bool const unsynchronizedUpdate = (offset == 0 && count == mBoneCount &&
            mBoneCount < getPhysicalBoneCount(mBoneCount));
    setBones(engine, mHandle, transforms, count, offset, unsynchronizedUpdate);
}

UTILS_UNUSED
static uint32_t packHalf2x16(half2 v) noexcept {
    uint32_t lo = getBits(v[0]);
    uint32_t hi = getBits(v[1]);
    return (hi << 16) | lo;
}

void FSkinningBuffer::setBones(FEngine& engine, Handle<HwBufferObject> handle,
        RenderableManager::Bone const* transforms, size_t const boneCount, size_t const offset,
        bool const unsynchronizedUpdate) noexcept {
    FILAMENT_CHECK_PRECONDITION(boneCount == 0 || transforms != nullptr)
            << "transforms cannot be null";

    if (boneCount == 0) {
        return;
    }

    auto& driverApi = engine.getDriverApi();
    auto* UTILS_RESTRICT out = driverApi.allocatePod<PerRenderableBoneUib::BoneData>(boneCount);
    for (size_t i = 0, c = boneCount; i < c; ++i) {
        // the transform is stored in row-major, last row is not stored.
        mat4f transform(transforms[i].unitQuaternion);
        transform[3] = float4{ transforms[i].translation, 1.0f };
        out[i] = makeBone(transform);
    }
    if (unsynchronizedUpdate) {
        assert_invariant(offset == 0);
        driverApi.resetBufferObject(handle);
        driverApi.updateBufferObjectUnsynchronized(handle, {
                out, boneCount * sizeof(PerRenderableBoneUib::BoneData) }, 0);
    } else {
        driverApi.updateBufferObject(handle, {
                        out, boneCount * sizeof(PerRenderableBoneUib::BoneData) },
                offset * sizeof(PerRenderableBoneUib::BoneData));
    }
}

PerRenderableBoneUib::BoneData FSkinningBuffer::makeBone(mat4f transform) noexcept {
    const mat3f cofactors = cof(transform.upperLeft());
    transform = transpose(transform); // row-major conversion
    return {
            .transform = {
                    transform[0],
                    transform[1],
                    transform[2]
            },
            .cof0 = cofactors[0],
            .cof1x = cofactors[1].x
    };
}

void FSkinningBuffer::setBones(FEngine& engine, Handle<HwBufferObject> handle,
        mat4f const* transforms, size_t const boneCount, size_t const offset,
        bool const unsynchronizedUpdate) noexcept {
    FILAMENT_CHECK_PRECONDITION(boneCount == 0 || transforms != nullptr)
            << "transforms cannot be null";

    if (boneCount == 0) {
        return;
    }

    auto& driverApi = engine.getDriverApi();
    auto* UTILS_RESTRICT out = driverApi.allocatePod<PerRenderableBoneUib::BoneData>(boneCount);
    for (size_t i = 0, c = boneCount; i < c; ++i) {
        // the transform is stored in row-major, last row is not stored.
        out[i] = makeBone(transforms[i]);
    }
    if (unsynchronizedUpdate) {
        assert_invariant(offset == 0);
        driverApi.resetBufferObject(handle);
        driverApi.updateBufferObjectUnsynchronized(handle, {
                out, boneCount * sizeof(PerRenderableBoneUib::BoneData) }, 0);
    } else {
        driverApi.updateBufferObject(handle, {
                        out, boneCount * sizeof(PerRenderableBoneUib::BoneData) },
                offset * sizeof(PerRenderableBoneUib::BoneData));
    }
}

// This value is limited by ES3.0, ES3.0 only guarantees 2048.
// When you change this value, you must change MAX_SKINNING_BUFFER_WIDTH at surface_getters.vs
constexpr size_t MAX_SKINNING_BUFFER_WIDTH = 2048;

static inline size_t getSkinningBufferWidth(size_t const pairCount) noexcept {
    return std::clamp(pairCount, size_t(1), MAX_SKINNING_BUFFER_WIDTH);
}

static inline size_t getSkinningBufferHeight(size_t const pairCount) noexcept {
    return std::max(size_t(1),
            (pairCount + MAX_SKINNING_BUFFER_WIDTH - 1) / MAX_SKINNING_BUFFER_WIDTH);
}

inline size_t getSkinningBufferSize(size_t const pairCount) noexcept {
    const size_t stride = getSkinningBufferWidth(pairCount);
    const size_t height = getSkinningBufferHeight(pairCount);
    return Texture::PixelBufferDescriptor::computeDataSize(
            Texture::PixelBufferDescriptor::PixelDataFormat::RG,
            Texture::PixelBufferDescriptor::PixelDataType::FLOAT,
            stride, height, 1);
}

UTILS_NOINLINE
void updateDataAt(DriverApi& driver,
        Handle<HwTexture> handle, PixelDataFormat const format, PixelDataType const type,
        const utils::FixedCapacityVector<float2>& pairs,
        size_t const count) {

    size_t const elementSize = sizeof(float2);
    size_t const size = getSkinningBufferSize(count);
    auto* out = (float2*)malloc(size);
    memcpy(out, pairs.begin(), count * elementSize);
    if (size > count * elementSize) {
        memset(out + count, 0, size - count * elementSize);
    }

    size_t const textureWidth = getSkinningBufferWidth(count);
    size_t const lineCount = count / textureWidth;
    size_t const lastLineCount = count % textureWidth;

    // 'out' buffer is going to be used up to 2 times, so for simplicity we use a shared_buffer
    // to manage its lifetime. One side effect of this is that the callbacks below will allocate
    // a small object on the heap. (inspired by MorphTargetBuffered)
    std::shared_ptr<void> const allocation((void*)out, free);

    if (lineCount) {
        // update the full-width lines if any
        driver.update3DImage(handle, 0, 0, 0, 0,
                textureWidth, lineCount, 1,
                PixelBufferDescriptor::make(
                        out, textureWidth * lineCount * elementSize,
                        format, type, [allocation](void const*, size_t) {}
                ));
        out += lineCount * textureWidth;
    }

    if (lastLineCount) {
        // update the last partial line if any
        driver.update3DImage(handle, 0, 0, lineCount, 0,
                lastLineCount, 1, 1,
                PixelBufferDescriptor::make(
                        out, lastLineCount * elementSize,
                        format, type, [allocation](void const*, size_t) {}
                ));
    }
}

TextureHandle FSkinningBuffer::createIndicesAndWeightsHandle(
        FEngine& engine, size_t const count) {
    FEngine::DriverApi& driver = engine.getDriverApi();
    // create a texture for skinning pairs data (bone index and weight)
    return driver.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RG32F, 1,
            getSkinningBufferWidth(count),
            getSkinningBufferHeight(count), 1,
            TextureUsage::DEFAULT);
}

void FSkinningBuffer::setIndicesAndWeightsData(FEngine& engine,
        Handle<HwTexture> textureHandle,
        const utils::FixedCapacityVector<float2>& pairs, size_t const count) {

    FEngine::DriverApi& driver = engine.getDriverApi();
    updateDataAt(driver, textureHandle,
            Texture::Format::RG, Texture::Type::FLOAT,
            pairs, count);
}

} // namespace filament

