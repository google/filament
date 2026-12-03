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

#include "WebGPUStagePool.h"

#include "WebGPUConstants.h"
#include "WebGPUQueueManager.h"

#include <backend/DriverEnums.h>

#include <utils/compiler.h>
#include <utils/Mutex.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace filament::backend {

WebGPUStagePool::WebGPUStagePool(wgpu::Device const& device) : mDevice(device) {}

WebGPUStagePool::~WebGPUStagePool() = default;

wgpu::Buffer WebGPUStagePool::acquireBuffer(size_t requiredSize,
        std::shared_ptr<WebGPUSubmissionState> submissionState) {
    wgpu::Buffer buffer;
    {
        utils::LockGuard const lock(mMutex);
        auto iter = mBuffers.lower_bound(requiredSize);
        if (iter != mBuffers.end()) {
            buffer = iter->second;
            mBuffers.erase(iter);
        }
    }
    if (!buffer.Get()) {
        buffer = createNewBuffer(requiredSize);
    }
    mInProgress.push_back({submissionState, buffer});
    return buffer;
}

void WebGPUStagePool::recycleBuffer(wgpu::Buffer buffer) {
    uint64_t mappingId;
    {
        utils::LockGuard const lock(mMutex);
        mappingId = ++mNextMappingId;
        mMappingBuffers.emplace(mappingId, buffer);
    }

    // Owned by the MapAsync callback. It must not hold a strong reference to any Dawn object
    // (e.g. the wgpu::Buffer): Dawn's Instance keeps this callback alive until the event is
    // processed, so such a reference would form a cycle (Instance -> EventManager -> callback ->
    // Buffer -> Device -> Instance) and leak the Instance if ProcessEvents() never runs again.
    struct UserData final {
        // Key of the buffer in mMappingBuffers, which owns the buffer while the map is pending.
        // If the entry is gone when the callback runs, the buffer was evicted (e.g. by
        // evictAll()) and must not be returned to the pool.
        uint64_t mappingId;
        // The pool that issued the MapAsync. Only dereferenced while poolLifetime is locked.
        WebGPUStagePool* webGPUStagePool;
        // Expires when the pool is destroyed, so a callback delivered afterward (spontaneously
        // under Emscripten, or natively during Instance/EventManager teardown) does not touch a
        // destroyed pool.
        std::weak_ptr<bool> poolLifetime;
    };
    auto userData = std::make_unique<UserData>(UserData{
        .mappingId = mappingId,
        .webGPUStagePool = this,
        .poolLifetime = mLifetimeToken,
    });
    buffer.MapAsync(wgpu::MapMode::Write, 0, buffer.GetSize(),
            FILAMENT_WEBGPU_MAP_ASYNC_CALLBACK_MODE,
            [data = std::move(userData)](wgpu::MapAsyncStatus status, wgpu::StringView message) {
                auto const lifetime = data->poolLifetime.lock();
                auto* const pool = data->webGPUStagePool;
                if (!pool || !lifetime) {
                    return;
                }
                wgpu::Buffer mappedBuffer;
                {
                    utils::LockGuard const lock(pool->mMutex);
                    auto const iter = pool->mMappingBuffers.find(data->mappingId);
                    if (iter == pool->mMappingBuffers.end()) {
                        // Evicted while MapAsync was pending (e.g., via evictAll()).
                        return;
                    }
                    mappedBuffer = std::move(iter->second);
                    pool->mMappingBuffers.erase(iter);
                    if (UTILS_LIKELY(status == wgpu::MapAsyncStatus::Success)) {
                        pool->mBuffers.insert({ mappedBuffer.GetSize(), std::move(mappedBuffer) });
                        return;
                    }
                }
                FWGPU_LOGE << "Failed to MapAsync when recycling staging buffer: "
                           << std::string_view(message);
            });
}

void WebGPUStagePool::reclaimInProgress(bool const evict) {
    // We found that MapAsync would sometimes lead to GetMappedRange returning nullptr if the
    // command using that staging buffer has not finished executing, so here we only reclaim those
    // buffers that are not still being used by any command.
    std::vector<std::pair<std::shared_ptr<WebGPUSubmissionState>, wgpu::Buffer>> stillInProgress;
    for (auto& [st, buffer]: mInProgress) {
        if (st->getStatus() == FenceStatus::CONDITION_SATISFIED) {
            if (evict) {
                buffer.Destroy();
            } else {
                recycleBuffer(std::move(buffer));
            }
        } else {
            stillInProgress.push_back({st, buffer});
        }
    }
    std::swap(mInProgress, stillInProgress);
}

void WebGPUStagePool::gc() {
    reclaimInProgress(false);
}

void WebGPUStagePool::evictAll() {
    reclaimInProgress(true);

    // Move buffers out before calling Destroy(): under AllowSpontaneous, Destroy() can invoke a
    // pending MapAsync callback synchronously, which acquires mMutex.
    std::multimap<uint32_t, wgpu::Buffer> buffersToDestroy;
    std::unordered_map<uint64_t, wgpu::Buffer> mappingBuffersToDestroy;
    {
        utils::LockGuard const lock(mMutex);
        buffersToDestroy.swap(mBuffers);
        mappingBuffersToDestroy.swap(mMappingBuffers);
    }
    for (auto& [size, buffer] : buffersToDestroy) {
        buffer.Destroy();
    }
    for (auto& [id, buffer] : mappingBuffersToDestroy) {
        buffer.Destroy();
    }
}

wgpu::Buffer WebGPUStagePool::createNewBuffer(size_t bufferSize) {
    wgpu::BufferDescriptor descriptor{
        .label = "Filament WebGPU Staging Buffer",
        .usage = wgpu::BufferUsage::MapWrite | wgpu::BufferUsage::CopySrc,
        .size = bufferSize,
        .mappedAtCreation = true };
    return mDevice.CreateBuffer(&descriptor);
}

} // namespace filament::backend
