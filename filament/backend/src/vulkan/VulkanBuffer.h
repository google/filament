/*
 * Copyright (C) 2018 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKANBUFFER_H
#define TNT_FILAMENT_BACKEND_VULKANBUFFER_H

#include "VulkanConstants.h"
#include "VulkanMemory.h"

#include "memory/Resource.h"

#include "vulkan/utils/CommandBufferAgeCounter.h"

#include <utils/debug.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <utility>

namespace filament::backend {

class VulkanBuffer : public fvkmemory::Resource {
public:
    // Because we need to recycle the unused `VulkanGpuBuffer`, we allow for a callback that the
    // "Pool" can use to acquire the buffer back.
    using OnRecycle = std::function<void(VulkanGpuBuffer const*)>;

    VulkanBuffer(VulkanGpuBuffer const* gpuBuffer, OnRecycle&& onRecycleFn)
        : mGpuBuffer(gpuBuffer),
          mOnRecycleFn(std::move(onRecycleFn)) {}

    ~VulkanBuffer() {
        if (mOnRecycleFn) {
            mOnRecycleFn(mGpuBuffer);
        }
    }

    VulkanGpuBuffer const* getGpuBuffer() const { return mGpuBuffer; }

    // Records that the command buffer of age `age`, which must still be recording, reads from this
    // buffer (i.e. a draw that uses it).
    void markRead(fvkutils::CommandBufferAgeCounter const& ageCounter, uint64_t age) {
        ageCounter.markInFlight(mReadAges, age);
    }

    // Records that the command buffer of age `age`, which must still be recording, copies into
    // [byteOffset, byteOffset + numBytes). If that overlaps an earlier copy of the same command
    // buffer (see overlapsWriteIn()), then the caller must have ordered them with a barrier that
    // covers the whole buffer.
    void markWritten(fvkutils::CommandBufferAgeCounter const& ageCounter, uint64_t age,
            uint32_t byteOffset, uint32_t numBytes) {
        uint32_t const byteEnd = byteOffset + numBytes;
        if (!isWrittenIn(age) || overlapsWriteIn(age, byteOffset, numBytes)) {
            mWriteBegin = byteOffset;
            mWriteEnd = byteEnd;
        } else {
            mWriteBegin = std::min(mWriteBegin, byteOffset);
            mWriteEnd = std::max(mWriteEnd, byteEnd);
        }
        ageCounter.markInFlight(mWriteAges, age);
    }

    bool isReadIn(uint64_t age) const noexcept { return mReadAges.contains(age); }

    bool isWrittenIn(uint64_t age) const noexcept { return mWriteAges.contains(age); }

    // Returns true if the command buffer of age `age` may already have copied into
    // [byteOffset, byteOffset + numBytes) without a barrier since. Only the smallest range that
    // covers the previous copies is tracked, so this can be true for a gap between them.
    bool overlapsWriteIn(uint64_t age, uint32_t byteOffset, uint32_t numBytes) const noexcept {
        return isWrittenIn(age) && byteOffset < mWriteEnd && mWriteBegin < byteOffset + numBytes;
    }

    // Returns true if a command buffer that reads from this buffer is still recording or executing.
    bool isReadInFlight(fvkutils::CommandBufferAgeCounter const& ageCounter) const noexcept {
        return ageCounter.isInFlight(mReadAges);
    }

    // Returns true if a command buffer that copies into this buffer is still recording or
    // executing.
    bool isWriteInFlight(fvkutils::CommandBufferAgeCounter const& ageCounter) const noexcept {
        return ageCounter.isInFlight(mWriteAges);
    }

    // Returns true if a command buffer that reads from, or copies into, this buffer is still
    // recording or executing.
    bool isInFlight(fvkutils::CommandBufferAgeCounter const& ageCounter) const noexcept {
        return isReadInFlight(ageCounter) || isWriteInFlight(ageCounter);
    }

    bool isMemcopyable() const {
        assert_invariant(mGpuBuffer);
        return mGpuBuffer->allocationInfo.pMappedData != nullptr;
    }

private:
    VulkanGpuBuffer const* mGpuBuffer;
    OnRecycle mOnRecycleFn;

    // The ages of the command buffers that read from, and copied into, this buffer. Some of them
    // may have completed since.
    fvkutils::AgeSet mReadAges;
    fvkutils::AgeSet mWriteAges;

    // The range written by the last command buffer that copied into this buffer. See
    // overlapsWriteIn().
    uint32_t mWriteBegin = 0;
    uint32_t mWriteEnd = 0;
};

}// namespace filament::backend

#endif// TNT_FILAMENT_BACKEND_VULKANBUFFER_H
