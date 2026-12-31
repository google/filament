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


#include "VulkanMemory.h"

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/TaskHandler.h"

#include <private/backend/Driver.h>

#include <bluevk/BlueVK.h>

#include <utils/compiler.h>
#include <utils/Condition.h>
#include <utils/Invocable.h>
#include <utils/Mutex.h>

#include <math/vec4.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace test {
struct MetadataCacheTestPeer;
} // namespace test

namespace filament::backend {

struct VulkanContext;
struct VulkanRenderTarget;
struct VulkanTexture;

class VulkanReadPixels {
public:
    static constexpr uint32_t TIME_BEFORE_EVICTION = 5;

    using CleanUpPbdFunction = std::function<void(PixelBufferDescriptor&&)>;

    // `graphicsQueue` must be the queue the renderer submits to (VulkanCommands'), not merely a
    // queue of the same family: the readback relies on being ordered against the rendering by
    // submission order, which is only defined within a single queue. This is the non-protected
    // queue; we assume protected content is never read back (see `run()`).
    // `cleanUpPbdFunc` is called (from the handler thread) to hand the pixel buffer back to the
    // client once the readback completed - or was abandoned.
    VulkanReadPixels(VkDevice device, VmaAllocator allocator, VulkanContext const& context,
            VkQueue graphicsQueue, uint32_t graphicsQueueFamilyIndex,
            CleanUpPbdFunction&& cleanUpPbdFunc);

    // Must be called from the backend thread.
    void terminate() noexcept;

    // Must be called from the backend thread.
    void run(fvkmemory::resource_ptr<VulkanRenderTarget> srcTarget, uint32_t x, uint32_t y,
            uint32_t width, uint32_t height, PixelBufferDescriptor&& pbd);

    // Must be called from the backend thread.
    void run(fvkmemory::resource_ptr<VulkanTexture> srcTexture, uint8_t level, uint16_t layer,
            uint32_t x, uint32_t y, uint32_t width, uint32_t height, PixelBufferDescriptor&& pbd);

    // Collects requests that the handler thread has retired, returning their staging buffers,
    // command buffers, and fences to the pools and dropping references to source images. Does not
    // advance frame-based eviction so it is safe to call every tick. Must be called from the
    // backend thread.
    void gc();

    // Advances the frame counter and evicts idle pooled staging buffers, command buffers, and
    // fences that have exceeded TIME_BEFORE_EVICTION frames. Must be called from the backend
    // thread (from collectGarbage() / skipFrame()).
    void gcFrame() noexcept;

    // Immediately destroys all idle pooled staging buffers, command buffers, and fences while
    // keeping in-flight requests intact. Must be called from the backend thread.
    void evictAll() noexcept;

    // This method will block until all of the in-flight requests are complete, and collects their
    // resources. Must be called from the backend thread.
    void runUntilComplete();

private:
    friend struct ::test::MetadataCacheTestPeer;

    struct StagingBuffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation allocation = VK_NULL_HANDLE;
        void* mapped = nullptr;
        VkDeviceSize capacity = 0;
        bool hostCached = false;
    };

    struct IdleStagingBuffer {
        StagingBuffer buffer;
        uint64_t lastUsedFrame = 0;
    };

    struct IdleHandle {
        uint64_t handle = 0;
        uint64_t lastUsedFrame = 0;
    };

    struct RetiredFence {
        VkFence fence = VK_NULL_HANDLE;
        bool reusable = true;
    };

    // Everything a single readback owns. This is only ever touched on the backend thread: the
    // Vulkan objects are allocated there and VkCommandPool is externally synchronized, and
    // `srcTexture`'s refcount is not atomic. The handler thread therefore never holds a Request -
    // it hands one back by fence via `retire()`, and `gc()` recycles it.
    struct Request {
        StagingBuffer staging;
        VkFence fence = VK_NULL_HANDLE;
        VkCommandBuffer cmdbuffer = VK_NULL_HANDLE;
        // Nothing else keeps the source image alive while the copy is in flight: `run()`'s argument
        // dies when it returns, and, unlike the command buffers recorded through
        // VulkanCommandBuffer, ours does not acquire() the resources it references. Dropping this
        // reference can destroy the VkImage, so it must not be released before `fence` signals.
        fvkmemory::resource_ptr<VulkanTexture> srcTexture;
    };

    // Whether readPixels has ever been called: until then we have neither a command pool nor a
    // handler thread, and therefore nothing to collect. `mCommandPool` is only ever written from
    // the backend thread (in `run()` and `terminate()`), so this needs no lock.
    bool isActive() const noexcept { return mCommandPool != VK_NULL_HANDLE; }

    StagingBuffer acquireStagingBuffer(VkDeviceSize requiredSize);
    VkCommandBuffer acquireCommandBuffer();
    VkFence acquireFence();
    void destroyStagingBuffer(StagingBuffer const& staging) noexcept;

    // Called from the handler thread once it is done using the resources of the request that owns
    // `fence`. The request itself stays on the backend thread (see `Request`).
    void retire(VkFence fence, bool reusable);

    VkDevice mDevice = VK_NULL_HANDLE;
    VmaAllocator mAllocator = VK_NULL_HANDLE;
    VulkanContext const& mContext;
    VkQueue const mQueue;
    // Only used to create the command pool.
    uint32_t const mGraphicsQueueFamilyIndex;
    CleanUpPbdFunction const mCleanUpPbd;
    VkCommandPool mCommandPool = VK_NULL_HANDLE;
    uint64_t mCurrentFrame = 0;

    // The readbacks that have been submitted but not collected yet. Backend thread only.
    std::vector<Request> mInFlightRequests;

    // Idle pools for readback resources. Backend thread only.
    std::vector<IdleStagingBuffer> mFreeBuffers;
    std::vector<IdleHandle> mFreeCmdBuffers;
    std::vector<IdleHandle> mFreeFences;

    utils::Mutex mRetiredFencesMutex;
    std::vector<RetiredFence> mRetiredFences UTILS_GUARDED_BY(mRetiredFencesMutex);

    // Must be declared last. If `terminate()` was never called, ~TaskHandler() flushes the pending
    // tasks, and those call `retire()` and `mCleanUpPbd`: everything they touch must outlive the
    // handler, and members are destroyed in reverse declaration order.
    std::unique_ptr<fvkutils::TaskHandler> mTaskHandler;
};

}// namespace filament::backend

#endif// TNT_FILAMENT_BACKEND_VULKANREADPIXELS_H
