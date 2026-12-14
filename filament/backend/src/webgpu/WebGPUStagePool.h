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

#ifndef TNT_FILAMENT_BACKEND_WEBGPUSTAGEPOOL_H
#define TNT_FILAMENT_BACKEND_WEBGPUSTAGEPOOL_H

#include <utils/compiler.h>
#include <utils/Mutex.h>

#include <webgpu/webgpu_cpp.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace test {
struct SkipFrameTestPeer;
} // namespace test

namespace filament::backend {

struct WebGPUSubmissionState;

class WebGPUStagePool {
public:
    WebGPUStagePool(wgpu::Device const& device);
    ~WebGPUStagePool();

    wgpu::Buffer acquireBuffer(size_t requiredSize,
            std::shared_ptr<WebGPUSubmissionState> submissionState);
    void recycleBuffer(wgpu::Buffer buffer);
    void gc();
    void evictAll();

private:
    friend struct ::test::SkipFrameTestPeer;
    void reclaimInProgress(bool evict);
    wgpu::Buffer createNewBuffer(size_t bufferSize);
    wgpu::Device mDevice;

    utils::Mutex mMutex;
    std::multimap<uint32_t, wgpu::Buffer> mBuffers UTILS_GUARDED_BY(mMutex);
    // Staging buffers with a pending MapAsync. Kept here rather than captured in the MapAsync
    // callback userdata so Dawn's Instance -> EventManager -> callback -> Buffer -> Device ->
    // Instance cannot form a reference cycle if the pool is destroyed before ProcessEvents() runs.
    std::unordered_map<uint64_t, wgpu::Buffer> mMappingBuffers UTILS_GUARDED_BY(mMutex);
    uint64_t mNextMappingId UTILS_GUARDED_BY(mMutex) = 0;

    std::vector<std::pair<std::shared_ptr<WebGPUSubmissionState>, wgpu::Buffer>> mInProgress;

    // MapAsync callbacks hold a weak reference to this token. Declared last so it is destroyed
    // first, invalidating callbacks that arrive after the pool is destroyed (under Emscripten
    // spontaneously, or on native during EventManager teardown).
    std::shared_ptr<bool> const mLifetimeToken{ std::make_shared<bool>(true) };
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_WEBGPUSTAGEPOOL_H
