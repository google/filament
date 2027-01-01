/*
 * Copyright (C) 2023 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKANREADPIXELS_H
#define TNT_FILAMENT_BACKEND_VULKANREADPIXELS_H

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/TaskHandler.h"

#include <private/backend/Driver.h>

#include <bluevk/BlueVK.h>

#include <utils/compiler.h>
#include <utils/Mutex.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace filament::backend {

struct VulkanCommandBuffer;
struct VulkanContext;
struct VulkanRenderTarget;
struct VulkanTexture;

class VulkanReadPixels {
public:
    using CleanUpPbdFunction = std::function<void(PixelBufferDescriptor&&)>;

    // `cleanUpPbdFunc` is called (from the handler thread) to hand the pixel buffer back to the
    // client once the readback completed - or was abandoned.
    VulkanReadPixels(VkDevice device, VulkanContext const& context,
            CleanUpPbdFunction&& cleanUpPbdFunc);

    // Must be called from the backend thread after all command buffers containing recorded
    // readbacks have been flushed, and before VulkanCommands destroys its fence pools.
    void terminate() noexcept;

    // Must be called from the backend thread. Records the readback copy into `commands` (which
    // must belong to the non-protected graphics pool; protected content is not read back).
    void run(VulkanCommandBuffer& commands, fvkmemory::resource_ptr<VulkanRenderTarget> srcTarget,
            uint32_t x, uint32_t y, uint32_t width, uint32_t height, PixelBufferDescriptor&& pbd);

    // Must be called from the backend thread. Records the readback copy into `commands`.
    void run(VulkanCommandBuffer& commands, fvkmemory::resource_ptr<VulkanTexture> srcTexture,
            uint8_t level, uint16_t layer, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
            PixelBufferDescriptor&& pbd);

    // Releases the staging resources of the requests that the handler thread has retired. Must be
    // called from the backend thread. This is cheap when there is nothing to collect, so it can be
    // called every tick.
    void gc();

    // Blocks until all recorded requests are complete and collects their staging resources. Must be
    // called from the backend thread after flushing `commands` so posted waits cannot hang.
    void runUntilComplete();

private:
    // Per-readback staging resources, created and destroyed exclusively on the backend thread.
    // The source texture's GPU lifetime is held by the VulkanCommandBuffer that recorded the copy,
    // and multiple readbacks may share the same command buffer (and thus VulkanCmdFence), so
    // requests are identified by a monotonic `requestId`.
    struct Request {
        uint64_t requestId = 0;
        VkBuffer stagingBuffer = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
    };

    // Whether readPixels has ever been called (and not yet terminated). `mTaskHandler` is only
    // written from the backend thread, so this needs no lock.
    bool isActive() const noexcept { return mTaskHandler != nullptr; }

    // Called from the handler thread once it is done using the staging resources of `requestId`.
    void retire(uint64_t requestId);

    VkDevice mDevice = VK_NULL_HANDLE;
    VulkanContext const& mContext;
    CleanUpPbdFunction const mCleanUpPbd;
    uint64_t mNextRequestId = 1;

    // The readbacks that have been recorded but not collected yet. Backend thread only.
    std::vector<Request> mInFlightRequests;

    utils::Mutex mRetiredRequestsMutex;
    std::vector<uint64_t> mRetiredRequests UTILS_GUARDED_BY(mRetiredRequestsMutex);

    // Must be declared last. If `terminate()` was never called, ~TaskHandler() flushes the pending
    // tasks, and those call `retire()` and `mCleanUpPbd`: everything they touch must outlive the
    // handler, and members are destroyed in reverse declaration order.
    std::unique_ptr<fvkutils::TaskHandler> mTaskHandler;
};

}// namespace filament::backend

#endif// TNT_FILAMENT_BACKEND_VULKANREADPIXELS_H
