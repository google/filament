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

#ifndef TNT_FILAMENT_BACKEND_VULKANCOMMANDS_H
#define TNT_FILAMENT_BACKEND_VULKANCOMMANDS_H

#include "DriverBase.h"
#include "VulkanAsyncHandles.h"
#include "VulkanConstants.h"
#include "VulkanContext.h"
#include "VulkanFencePool.h"
#include "VulkanSemaphoreManager.h"

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/CommandBufferAgeCounter.h"
#include "vulkan/utils/StaticVector.h"

#include <bluevk/BlueVK.h>

#include <utils/bitset.h>
#include <utils/Condition.h>
#include <utils/CString.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Mutex.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <list>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace filament::backend {

using namespace fvkmemory;

struct VulkanTexture;

class VulkanGroupMarkers {
public:
    using Timestamp = std::chrono::time_point<std::chrono::high_resolution_clock>;

    void push(utils::CString const& marker, Timestamp start = {}) noexcept;
    std::pair<utils::CString, Timestamp> pop() noexcept;
    std::pair<utils::CString, Timestamp> pop_bottom() noexcept;
    std::pair<utils::CString, Timestamp> const& top() const;
    bool empty() const noexcept;

private:
    std::list<std::pair<utils::CString, Timestamp>> mMarkers;
};

// The submission fence has shared ownership semantics because it is potentially wrapped by a
// DriverApi fence object and should not be destroyed until both the DriverApi object is freed and
// we're done waiting on the most recent submission of the given command buffer.
struct VulkanCommandBuffer {
    VulkanCommandBuffer(VulkanContext const& context, VulkanFencePool& fencePool, VkDevice device,
            VkQueue queue, VkCommandPool pool, VulkanSemaphoreManager* semaphoreManager,
            bool isProtected);

    VulkanCommandBuffer(VulkanCommandBuffer const&) = delete;
    VulkanCommandBuffer& operator=(VulkanCommandBuffer const&) = delete;

    template <typename T,
              typename = std::enable_if_t<
                std::is_base_of_v<fvkmemory::Resource, T> ||
                std::is_base_of_v<fvkmemory::ThreadSafeResource, T>>>
    inline void acquire(fvkmemory::resource_ptr<T> resource) {
        mResources.push_back(resource);
    }

    void reset() noexcept;

    inline void insertWait(VkSemaphore sem, VkPipelineStageFlags waitStage) {
        mWaitSemaphores.push_back(sem);
        mWaitSemaphoreStages.push_back(waitStage);
    }

    void pushMarker(char const* marker) noexcept;
    void popMarker() noexcept;
    void insertEvent(char const* marker) noexcept;

    void begin(uint64_t age) noexcept;

    // Transitions `range` into TRANSFER_DST (or emits a transfer-only WAW barrier if an
    // overlapping write is already pending on the same subresource) and defers the post-upload
    // transition back to the subresource's target layout until flushPendingTextureUploads().
    // Caller must have already acquired `texture` on this command buffer.
    void prepareTextureUpload(VulkanTexture* texture, VkImageSubresourceRange const& range,
            VkOffset3D minOffset, VkOffset3D maxOffset);

    // Flushes all deferred post-upload texture layout transitions in a single batched barrier.
    void flushPendingTextureUploads();

    // Discards pending post-upload transition records overlapping `range` for `image` without
    // emitting a layout transition (used when generateMipmaps() immediately consumes TRANSFER_DST).
    void consumePendingTextureUploads(VkImage image, VkImageSubresourceRange const& range);

    fvkmemory::resource_ptr<VulkanSemaphore> submit();

    inline void refreshStatus(VkDevice device) {
        mFenceStatus->refreshStatus(device);
    }

    VkResult getStatus() {
        return mFenceStatus->getStatus();
    }

    std::shared_ptr<VulkanCmdFence> getFenceStatus() const {
        return mFenceStatus;
    }

    VkFence getVkFence() const {
        return mFenceStatus->getVkFence();
    }

    VkCommandBuffer buffer() const {
        return mBuffer;
    }

    uint64_t age() const {
        return mAge;
    }

    bool isProtected() const {
        return mIsProtected;
    }

private:
    using HeldResource = std::variant<fvkmemory::resource_ptr<Resource>,
                                      fvkmemory::resource_ptr<ThreadSafeResource>>;

    struct PendingTextureUpload {
        VulkanTexture* texture = nullptr;
        VkImage image = VK_NULL_HANDLE;
        VkImageAspectFlags aspectMask = 0;
        uint32_t baseMipLevel = 0;
        uint32_t levelCount = 1;
        uint32_t baseArrayLayer = 0;
        uint32_t layerCount = 1;
        VulkanLayout targetLayout = VulkanLayout::UNDEFINED;
    };

    struct PendingUploadBox {
        VkImage image = VK_NULL_HANDLE;
        uint32_t mipLevel = 0;
        uint32_t layer = 0;
        VkOffset3D min = {};
        VkOffset3D max = {};
    };

    VulkanContext const& mContext;
    VulkanFencePool& mFencePool;
    uint8_t mMarkerCount;
    bool const mIsProtected;
    VkQueue mQueue;
    VulkanSemaphoreManager* mSemaphoreManager;
    fvkutils::StaticVector<VkSemaphore, 2> mWaitSemaphores;
    fvkutils::StaticVector<VkPipelineStageFlags, 2> mWaitSemaphoreStages;
    VkCommandBuffer mBuffer;
    fvkmemory::resource_ptr<VulkanSemaphore> mSubmission;
    std::shared_ptr<VulkanCmdFence> mFenceStatus;
    std::vector<HeldResource> mResources;
    std::vector<PendingTextureUpload> mPendingTextureUploads;
    std::vector<PendingUploadBox> mPendingUploadBoxes;
    uint64_t mAge;
};

struct CommandBufferPool {
    using ActiveBuffers = utils::bitset64;
    static constexpr int8_t INVALID = -1;

    // `ageCounter` is shared with the other pool (see VulkanCommands) and must outlive this pool.
    // `drainAllPools` must wait for and reclaim the completed command buffers of every pool that
    // shares `ageCounter`; it is invoked when the counter has no room for a new age.
    CommandBufferPool(VulkanContext const& context, VkDevice device, VkQueue queue,
            uint8_t queueFamilyIndex, VulkanSemaphoreManager* semaphoreManager, bool isProtected,
            fvkutils::CommandBufferAgeCounter& ageCounter, std::function<void()> drainAllPools);
    ~CommandBufferPool();

    VulkanCommandBuffer& getRecording();

    void gc();
    void update();
    fvkmemory::resource_ptr<VulkanSemaphore> flush();
    void wait();
    void waitFor(VkSemaphore previousAction, VkPipelineStageFlags waitStage);

    utils::CString topMarker() const;
    void pushMarker(char const* marker, VulkanGroupMarkers::Timestamp timestamp);
    std::pair<utils::CString, VulkanGroupMarkers::Timestamp> popMarker();
    void insertEvent(char const* marker);

    inline bool isRecording() const { return mRecording != INVALID; }

    void flushPendingTextureUploads();

private:
    static constexpr int CAPACITY = FVK_MAX_COMMAND_BUFFERS;
    // int8 only goes up to 127, therefore capacity must be less than that.
    static_assert(CAPACITY < 128);

    // The number of bits in ActiveBuffers describe the usage of the buffers in the pool, so must be
    // larger than the size of the pool.
    static_assert(sizeof(ActiveBuffers) * 8 >= CAPACITY);

    using BufferList = utils::FixedCapacityVector<std::unique_ptr<VulkanCommandBuffer>>;
    VkDevice mDevice;
    VkCommandPool mPool;
    ActiveBuffers mSubmitted;
    std::vector<std::unique_ptr<VulkanCommandBuffer>> mBuffers;
    int8_t mRecording;
    VulkanFencePool mFencePool;
    fvkutils::CommandBufferAgeCounter& mCounter;
    std::function<void()> mDrainAllPools;

    std::unique_ptr<VulkanGroupMarkers> mGroupMarkers;
};

// Manages a set of command buffers and semaphores, exposing an API that is significantly simpler
// than the raw Vulkan API.
//
// The manager's API primarily consists of get() and flush(). The "get" method acquires a fresh
// command buffer in the recording state, while the "flush" method releases a command buffer and
// changes its state from recording to executing. Some of the operational details are listed below.
//
// - Manages a dependency chain of submitted command buffers using VkSemaphore.
//    - This creates a guarantee of in-order execution.
//    - Semaphores are recycled to prevent create / destroy churn.
//
// - Allows 1 user to inject a "dependency" semaphore that stalls the next flush.
//    - This is used for asynchronous acquisition of a swap chain image, since the GPU
//      might require a valid swap chain image when it starts executing the command buffer.
//
// - Allows 1 user to listen to the most recent flush event using a "finished" VkSemaphore.
//    - This is used to trigger presentation of the swap chain image.
//
// - Allows off-thread queries of command buffer status.
//    - Exposes an "updateFences" method that transfers current fence status into atomics.
//    - Users can examine these atomic variables (see VulkanCmdFence) to determine status.
//    - We do this because vkGetFenceStatus must be called from the rendering thread.
//
class VulkanCommands {
public:
    VulkanCommands(VkDevice device, VkQueue queue, uint32_t queueFamilyIndex,
            VkQueue protectedQueue, uint32_t protectedQueueFamilyIndex,
            VulkanContext const& context, VulkanSemaphoreManager* semaphoreManager);

    void terminate();

    // Creates a "current" command buffer if none exists, otherwise returns the current one.
    VulkanCommandBuffer& get();

    // Creates a "current" protected capable command buffer if none exists, otherwise
    // returns the current one.
    VulkanCommandBuffer& getProtected();

    // Returns the age counter shared by the regular and protected command buffers. Ages are
    // unique across both pools.
    fvkutils::CommandBufferAgeCounter const& getAgeCounter() const {
        return mAgeCounter;
    }

    // Submits the current command buffer if it exists, then sets "current" to null.
    // If there are no outstanding commands then nothing happens and this returns false.
    bool flush();

    // Flushes any deferred post-upload texture transitions on active recording command buffers
    // without starting a new command buffer.
    void flushPendingTextureUploads();

    // Returns the "rendering finished" semaphore for the most recent flush and removes
    // it from the existing dependency chain. This is especially useful for setting up
    // vkQueuePresentKHR.
    fvkmemory::resource_ptr<VulkanSemaphore> acquireFinishedSignal() {
        fvkmemory::resource_ptr<VulkanSemaphore> sem = mLastSubmit;
        mLastSubmit = {};
        return sem;
    }

    std::shared_ptr<VulkanCmdFence> getMostRecentFenceStatus() {
        return mLastFenceStatus;
    }

    // Takes a semaphore that signals when the next flush can occur. Only one injected
    // semaphore is allowed per flush. Useful after calling vkAcquireNextImageKHR.
    // waitStage
    void injectDependency(VkSemaphore next, VkPipelineStageFlags waitStage) {
        mInjectedDependency = next;
        mInjectedDependencyWaitStage = waitStage;
    }

    // Destroys all command buffers that are no longer in use.
    void gc();

    // Waits for all outstanding command buffers to finish.
    void wait();

    // Updates the atomic "status" variable in every extant fence.
    void updateFences();

    void pushGroupMarker(char const* str, VulkanGroupMarkers::Timestamp timestamp = {});
    void popGroupMarker();
    void insertEventMarker(char const* string, uint32_t len);
    utils::CString getTopGroupMarker() const;

private:
    // Waits for and reclaims the completed command buffers of both pools. Used by a pool when the
    // shared age counter has no room for a new age (see CommandBufferAgeCounter).
    void drainAllPools();

    VkDevice const mDevice;
    VkQueue const mProtectedQueue;
    // For defered initialization if/when we need protected content
    uint32_t const mProtectedQueueFamilyIndex;
    VulkanContext const& mContext;
    VulkanSemaphoreManager* mSemaphoreManager;

    // Shared by both pools, so it must be declared (constructed) before and destroyed after them.
    fvkutils::CommandBufferAgeCounter mAgeCounter;

    std::unique_ptr<CommandBufferPool> mPool;
    std::unique_ptr<CommandBufferPool> mProtectedPool;

    VkSemaphore mInjectedDependency = VK_NULL_HANDLE;
    fvkmemory::resource_ptr<VulkanSemaphore> mLastSubmit;

    // Start out with a completed fence, because if no commands have
    // been queued or submited, then by definition, all pending work
    // is complete.
    std::shared_ptr<VulkanCmdFence> mLastFenceStatus =
            VulkanCmdFence::completed();

    VkPipelineStageFlags mInjectedDependencyWaitStage = 0;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANCOMMANDS_H
