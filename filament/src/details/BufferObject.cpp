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

#include "details/BufferObject.h"

#include "FilamentAPI-impl.h"

#include "details/Engine.h"

#include <filament/BufferObject.h>

#include <backend/DriverEnums.h>

#include <utils/CString.h>
#include <utils/Panic.h>
#include <utils/StaticString.h>

#include <utility>

#include <stddef.h>
#include <stdint.h>

namespace filament {

struct BufferObject::BuilderDetails {
    BindingType mBindingType = BindingType::VERTEX;
    uint32_t mByteCount = 0;
};

using BuilderType = BufferObject;
BuilderType::Builder::Builder() noexcept = default;
BuilderType::Builder::~Builder() noexcept = default;
BuilderType::Builder::Builder(Builder const& rhs) noexcept = default;
BuilderType::Builder::Builder(Builder&& rhs) noexcept = default;
BuilderType::Builder& BuilderType::Builder::operator=(Builder const& rhs) noexcept = default;
BuilderType::Builder& BuilderType::Builder::operator=(Builder&& rhs) noexcept = default;

BufferObject::Builder& BufferObject::Builder::size(uint32_t const byteCount) noexcept {
    mImpl->mByteCount = byteCount;
    return *this;
}

BufferObject::Builder& BufferObject::Builder::bindingType(BindingType const bindingType) noexcept {
    mImpl->mBindingType = bindingType;
    return *this;
}

BufferObject::Builder& BufferObject::Builder::name(const char* name, size_t const len) noexcept {
    return BuilderNameMixin::name(name, len);
}

BufferObject::Builder& BufferObject::Builder::name(utils::StaticString const& name) noexcept {
    return BuilderNameMixin::name(name);
}

BufferObject::Builder& BufferObject::Builder::name(utils::ImmutableCString const& name) noexcept {
    return BuilderNameMixin::name(name);
}

BufferObject* BufferObject::Builder::build(Engine& engine) const {
    return downcast(engine).createBufferObject(*this);
}

// ------------------------------------------------------------------------------------------------

FBufferObject::FBufferObject(FEngine& engine, const Builder& builder)
        : mByteCount(builder->mByteCount), mBindingType(builder->mBindingType) {
    FEngine::DriverApi& driver = engine.getDriverApi();
    mHandle = driver.createBufferObject(builder->mByteCount, builder->mBindingType,
            backend::BufferUsage::STATIC, utils::ImmutableCString{ builder.getName() });
}

void FBufferObject::terminate(FEngine& engine) {
    FEngine::DriverApi& driver = engine.getDriverApi();
    driver.destroyBufferObject(mHandle);
}

void FBufferObject::setBuffer(FEngine& engine, BufferDescriptor&& buffer, uint32_t const byteOffset) {

    FILAMENT_CHECK_PRECONDITION((byteOffset & 0x3) == 0)
            << "byteOffset must be a multiple of 4";
    FILAMENT_CHECK_PRECONDITION(buffer.buffer != nullptr)
            << "buffer data cannot be null";

    // Written as two comparisons rather than `byteOffset + buffer.size <= mByteCount` so that a
    // large buffer.size cannot wrap the sum around and defeat the check.
    FILAMENT_CHECK_PRECONDITION(
            buffer.size <= mByteCount && byteOffset <= mByteCount - buffer.size)
            << "buffer overflow (offset=" << byteOffset
            << ", size=" << buffer.size << ", capacity=" << mByteCount << ")";

    engine.getDriverApi().updateBufferObject(mHandle, std::move(buffer), byteOffset);
}

void FBufferObject::readBuffer(FEngine& engine, BufferDescriptor&& buffer,
        uint32_t const byteOffset) {
    FILAMENT_CHECK_PRECONDITION((byteOffset & 0x3) == 0)
            << "byteOffset must be a multiple of 4";
    FILAMENT_CHECK_PRECONDITION(buffer.buffer != nullptr || buffer.size == 0)
            << "buffer data cannot be null";
    FILAMENT_CHECK_PRECONDITION(
            byteOffset <= mByteCount && buffer.size <= mByteCount - byteOffset)
            << "readBuffer range is outside the buffer.";

    engine.getDriverApi().readBufferSubData(mHandle, byteOffset, buffer.size, std::move(buffer));
}

} // namespace filament
