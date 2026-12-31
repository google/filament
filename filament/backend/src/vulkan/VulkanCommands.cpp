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

#if defined(_MSC_VER)
#pragma warning( push )
#pragma warning( disable : 26812) // Unscoped enums
#endif

#include "VulkanCommands.h"

#include "VulkanConstants.h"
#include "VulkanContext.h"

#include <utils/compiler.h>
#include <utils/CString.h>
#include <utils/debug.h>
#include <utils/Log.h>
#include <utils/Panic.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

using namespace bluevk;
using namespace utils;

namespace filament::backend {

namespace {

using Timestamp = VulkanGroupMarkers::Timestamp;

// The number of times that vkWaitForFences is called before falling back to vkQueueWaitIdle.
constexpr int MAX_WAIT_ATTEMPTS = 3;

// Returns true the first time it is called with a given flag. The flags are shared by all of the
// engines of the process, which run on different threads.
bool shouldLogOnce(std::atomic<bool>& logged) {
    return !logged.exchange(true, std::memory_order_relaxed);
}

inline bool isGroupMarkerEnabled(VulkanContext const& context) {
#if FVK_ENABLED(FVK_DEBUG_PRINT_GROUP_MARKERS)
    return true;
#else
    return context.isDebugUtilsNamesEnabled();
#endif
}

VkCommandBuffer createCommandBuffer(VkDevice device, VkCommandPool pool) {
    VkCommandBuffer cmdbuffer;
    // Create the low-level command buffer.
    VkCommandBufferAllocateInfo const allocateInfo{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    // The buffer allocated here will be implicitly reset when vkBeginCommandBuffer is called.
    // We don't need to deallocate since destroying the pool will free all of the buffers.
    vkAllocateCommandBuffers(device, &allocateInfo, &cmdbuffer);
    return cmdbuffer;
}

} // anonymous namespace

void VulkanGroupMarkers::push(CString const& marker, Timestamp start) noexcept {
    mMarkers.push_back({marker,
        start.time_since_epoch().count() > 0.0
        ? start
        : std::chrono::high_resolution_clock::now()});
}

std::pair<CString, Timestamp> VulkanGroupMarkers::pop() noexcept {
    auto ret = mMarkers.back();
    mMarkers.pop_back();
    return ret;
}

std::pair<CString, Timestamp> VulkanGroupMarkers::pop_bottom() noexcept {
    auto ret = mMarkers.front();
    mMarkers.pop_front();
    return ret;
}

std::pair<CString, Timestamp> const& VulkanGroupMarkers::top() const {
    assert_invariant(!empty());
    return mMarkers.back();
}

bool VulkanGroupMarkers::empty() const noexcept { return mMarkers.empty(); }

VulkanCommandBuffer::VulkanCommandBuffer(VulkanContext const& context,
        VulkanFencePool& fencePool, VkDevice device, VkQueue queue,
        VkCommandPool pool, VulkanSemaphoreManager* semaphoreManager,
        bool isProtected)
    : mContext(context),
      mFencePool(fencePool),
      mMarkerCount(0),
      mIsProtected(isProtected),
      mQueue(queue),
      mSemaphoreManager(semaphoreManager),
      mBuffer(createCommandBuffer(device, pool)),
      mSubmission(semaphoreManager->acquire()),
      mAge(0) {
    mFenceStatus = mFencePool.acquireFenceStatus();
}

void VulkanCommandBuffer::reset() noexcept {
    mMarkerCount = 0;
    mResources.clear();
    mWaitSemaphores.clear();
    mWaitSemaphoreStages.clear();
    mAge = 0; // 0 is an invalid age
    mSubmission = mSemaphoreManager->acquire();

    // Internally we use the VK_INCOMPLETE status to mean "not yet submitted". When this fence
    // gets, gets submitted, its status changes to VK_NOT_READY. Finally, when the GPU actually
    // finishes executing the command buffer, the status changes to VK_SUCCESS.
    // The old fenceStatus may be held by other processes, so we simply create a new one when
    // resetting.
    mFenceStatus = mFencePool.acquireFenceStatus();
}

void VulkanCommandBuffer::pushMarker(char const* marker) noexcept {
    if (mContext.isDebugUtilsEnabled()) {
        VkDebugUtilsLabelEXT labelInfo = {
                .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
                .pLabelName = marker,
                .color = {0, 1, 0, 1},
        };
        vkCmdBeginDebugUtilsLabelEXT(mBuffer, &labelInfo);
    } else if (mContext.isDebugMarkersSupported()) {
        VkDebugMarkerMarkerInfoEXT markerInfo = {
                .sType = VK_STRUCTURE_TYPE_DEBUG_MARKER_MARKER_INFO_EXT,
                .pMarkerName = marker,
                .color = {0.0f, 1.0f, 0.0f, 1.0f},
        };
        vkCmdDebugMarkerBeginEXT(mBuffer, &markerInfo);
    }
    mMarkerCount++;
}

void VulkanCommandBuffer::popMarker() noexcept{
    assert_invariant(mMarkerCount > 0);
    if (mContext.isDebugUtilsEnabled()) {
        vkCmdEndDebugUtilsLabelEXT(mBuffer);
    } else if (mContext.isDebugMarkersSupported()) {
        vkCmdDebugMarkerEndEXT(mBuffer);
    }
    mMarkerCount--;
}

void VulkanCommandBuffer::insertEvent(char const* marker) noexcept {
    if (mContext.isDebugUtilsEnabled()) {
        VkDebugUtilsLabelEXT labelInfo = {
                .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT,
                .pLabelName = marker,
                .color = {1, 1, 0, 1},
        };
        vkCmdInsertDebugUtilsLabelEXT(mBuffer, &labelInfo);
    } else if (mContext.isDebugMarkersSupported()) {
        VkDebugMarkerMarkerInfoEXT markerInfo = {
                .sType = VK_STRUCTURE_TYPE_DEBUG_MARKER_MARKER_INFO_EXT,
                .pMarkerName = marker,
                .color = {0.0f, 1.0f, 0.0f, 1.0f},
        };
        vkCmdDebugMarkerInsertEXT(mBuffer, &markerInfo);
    }
}

void VulkanCommandBuffer::begin(uint64_t age) noexcept {
    mAge = age;
    // Begin writing into the command buffer.
    VkCommandBufferBeginInfo const binfo{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(mBuffer, &binfo);
}

fvkmemory::resource_ptr<VulkanSemaphore> VulkanCommandBuffer::submit() {
    while (mMarkerCount > 0) {
        popMarker();
    }

    vkEndCommandBuffer(mBuffer);

    VkSemaphore submissionSemaphore = mSubmission->getVkSemaphore();
    VkSubmitInfo submitInfo{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = mWaitSemaphores.size(),
        .pWaitSemaphores = mWaitSemaphores.data(),
        .pWaitDstStageMask = mWaitSemaphoreStages.data(),
        .commandBufferCount = 1u,
        .pCommandBuffers = &mBuffer,
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &submissionSemaphore,
    };
    // add submit protection if needed
    VkProtectedSubmitInfo protectedSubmitInfo{
        .sType = VK_STRUCTURE_TYPE_PROTECTED_SUBMIT_INFO,
        .protectedSubmit = VK_TRUE,
    };

    if (mIsProtected) {
        submitInfo.pNext = &protectedSubmitInfo;
    }

#if FVK_ENABLED(FVK_DEBUG_COMMAND_BUFFER)
    FVK_LOGI << "Submitting cmdbuffer=" << mBuffer
             << " wait=(";
    for (size_t s = 0, count = mWaitSemaphores.size(); s < count; ++s) {
        FVK_LOGI << "\tsemaphore=" << mWaitSemaphores[s] << "|stage="
                 << mWaitSemaphoreStages[s]
                 << (s <  mWaitSemaphores.size() - 1 ? "\n" : "");
    }
    FVK_LOGI << ") "
             << " signal=" << submissionSemaphore
             << " fence=" << getVkFence();
#endif

    VkResult const result =
        vkQueueSubmit(mQueue, 1, &submitInfo, getVkFence());

#if FVK_ENABLED(FVK_DEBUG_COMMAND_BUFFER)
    if (result != VK_SUCCESS) {
        FVK_LOGD << "Failed command buffer submission result: " << result;
    }
#endif
    assert_invariant(result == VK_SUCCESS);
    mWaitSemaphores.clear();
    mWaitSemaphoreStages.clear();
    if (UTILS_UNLIKELY(result != VK_SUCCESS)) {
        static std::atomic<bool> sLoggedSubmitError = false;
        if (shouldLogOnce(sLoggedSubmitError)) {
            FVK_LOGE << "vkQueueSubmit failed with error=" << static_cast<int32_t>(result)
                     << "; dropping command buffer.";
        }
        mFenceStatus->fail(result < 0 ? result : VK_ERROR_UNKNOWN);
        return {};
    }
    mFenceStatus->markSubmitted();
    return mSubmission;
}

CommandBufferPool::CommandBufferPool(VulkanContext const& context, VkDevice device, VkQueue queue,
        uint8_t queueFamilyIndex, VulkanSemaphoreManager* semaphoreManager, bool isProtected,
        fvkutils::CommandBufferAgeCounter& ageCounter, std::function<void()> drainAllPools)
    : mDevice(device),
      mQueue(queue),
      mRecording(INVALID),
      mFencePool(VulkanFencePool::create(context, device, CAPACITY)),
      mCounter(ageCounter),
      mDrainAllPools(std::move(drainAllPools)) {
    VkCommandPoolCreateInfo createInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT |
                 VK_COMMAND_POOL_CREATE_TRANSIENT_BIT |
                (isProtected ? VK_COMMAND_POOL_CREATE_PROTECTED_BIT : 0u),
        .queueFamilyIndex = queueFamilyIndex,
    };
    vkCreateCommandPool(device, &createInfo, VKALLOC, &mPool);

    for (size_t i = 0; i < CAPACITY; ++i) {
        mBuffers.emplace_back(std::make_unique<VulkanCommandBuffer>(
                context, *mFencePool, device, queue, mPool, semaphoreManager, isProtected));
    }
}

CommandBufferPool::~CommandBufferPool() {
    wait();
    reclaimCompleted();
    vkDestroyCommandPool(mDevice, mPool, VKALLOC);
    mFencePool->terminate();
}

VulkanCommandBuffer& CommandBufferPool::getRecording() {
    if (isRecording()) {
        return *mBuffers[mRecording];
    }

    auto const findNext = [this]() {
        auto freeBuffers = ~mSubmitted;
        if (auto ind = freeBuffers.firstSetBit(); ind < CAPACITY) {
            return int8_t(ind);
        }
        return INVALID;
    };

    // Waiting for a single command buffer keeps the GPU busy with the others. This normally frees a
    // slot in one iteration, but finding out which command buffer completed can fail. In that case,
    // wait for all of them, which frees every slot without having to find out.
    for (bool waitAll = false; (mRecording = findNext()) == INVALID; waitAll = true) {
        wait(waitAll);
        reclaimCompleted();
    }

    // The age window is shared with the other pool and only advances once the oldest in-flight
    // age is released, so a free slot here does not imply room in the counter. Retire the
    // completed buffers of every pool first; count() hard-fails otherwise.
    if (UTILS_UNLIKELY(!mCounter.hasCapacity())) {
        mDrainAllPools();
    }

    auto& recording = *mBuffers[mRecording];
    recording.begin(mCounter.count());

    if (mGroupMarkers) {
        std::unique_ptr<VulkanGroupMarkers> markers = std::make_unique<VulkanGroupMarkers>();
        while (!mGroupMarkers->empty()) {
            auto [marker, timestamp] = mGroupMarkers->pop_bottom();
            recording.pushMarker(marker.c_str());
            markers->push(marker, timestamp);
        }
        std::swap(mGroupMarkers, markers);
    }

    return recording;
}

void CommandBufferPool::gc() {
    reclaimCompleted();
    mFencePool->gc();
}

void CommandBufferPool::reclaimCompleted() {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("CommandBufferPool::reclaimCompleted");
    ActiveBuffers reclaimed;
    mSubmitted.forEachSetBit([this,&reclaimed] (size_t index) {
        auto& buffer = mBuffers[index];
        VkResult const status = buffer->getStatus();
        // Without either of these, the GPU might still be using the buffer and its resources.
        if (status == VK_SUCCESS || status == VK_ERROR_DEVICE_LOST) {
            reclaimed.set(index, true);
            mCounter.release(buffer->age());
            buffer->reset();
        }
    });
    mSubmitted &= ~reclaimed;
    FVK_SYSTRACE_END();
}

void CommandBufferPool::update() {
    mSubmitted.forEachSetBit([this] (size_t index) {
        auto& buffer = mBuffers[index];
        // Updates the buffer's status, and marks it complete
        // if the fence has signaled.
        buffer->refreshStatus(mDevice);
    });
}

fvkmemory::resource_ptr<VulkanSemaphore> CommandBufferPool::flush() {
    // We're not recording right now.
    if (!isRecording()) {
        return {};
    }
    int8_t const recordingIndex = mRecording;
    mRecording = INVALID;
    auto submitSemaphore = mBuffers[recordingIndex]->submit();
    if (UTILS_LIKELY(submitSemaphore)) {
        mSubmitted.set(recordingIndex, true);
    } else {
        mBuffers[recordingIndex]->reset();
    }
    return submitSemaphore;
}

void CommandBufferPool::wait(bool const waitAll) {
    uint32_t count = 0;
    VkFence fences[CAPACITY];
    ActiveBuffers pending;
    mSubmitted.forEachSetBit([this, &count, &fences, &pending] (size_t index) {
        if (mBuffers[index]->getStatus() == VK_NOT_READY) {
            fences[count++] = mBuffers[index]->getVkFence();
            pending.set(index, true);
        }
    });
    // Without waitAll, a command buffer that is already known to have completed is enough.
    if (count == 0 || (!waitAll && pending != mSubmitted)) {
        return;
    }

    VkResult result;
    int attempts = 0;
    do {
        result = vkWaitForFences(mDevice, count, fences, waitAll ? VK_TRUE : VK_FALSE, UINT64_MAX);
    } while (UTILS_UNLIKELY(result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) &&
            ++attempts < MAX_WAIT_ATTEMPTS);

    if (UTILS_LIKELY(result == VK_SUCCESS && !waitAll)) {
        update();
        return;
    }

    if (UTILS_UNLIKELY(result != VK_SUCCESS)) {
        static std::atomic<bool> sLoggedWaitError = false;
        if (shouldLogOnce(sLoggedWaitError)) {
            FVK_LOGE << "vkWaitForFences failed with error=" << static_cast<int32_t>(result);
        }
        if (result != VK_ERROR_DEVICE_LOST) {
            // The command buffers might still be executing. Enough of them might have completed
            // already, otherwise wait for the whole queue instead.
            update();
            uint32_t stillPending = 0;
            pending.forEachSetBit([this, &stillPending](size_t index) {
                stillPending += mBuffers[index]->getStatus() == VK_NOT_READY ? 1 : 0;
            });
            if (stillPending == 0 || (!waitAll && stillPending < count)) {
                return;
            }
            result = vkQueueWaitIdle(mQueue);
            FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST)
                    << "Unable to wait for the submitted command buffers."
                    << " error=" << static_cast<int32_t>(result);
        }
        assert_invariant(result != VK_ERROR_DEVICE_LOST);
    }

    // The outcome is the same for every fence, so there is no need to query them one by one.
    pending.forEachSetBit([this, result](size_t index) {
        if (UTILS_LIKELY(result == VK_SUCCESS)) {
            mBuffers[index]->markCompleted();
        } else {
            mBuffers[index]->getFenceStatus()->fail(result);
        }
    });
}

void CommandBufferPool::waitFor(VkSemaphore previousAction, VkPipelineStageFlags waitStage) {
    if (!isRecording()) {
        return;
    }
    auto& recording = mBuffers[mRecording];
    recording->insertWait(previousAction, waitStage);
}

CString CommandBufferPool::topMarker() const {
    if (!mGroupMarkers || mGroupMarkers->empty()) {
        return "";
    }
    return std::get<0>(mGroupMarkers->top());
}

void CommandBufferPool::pushMarker(char const* marker, VulkanGroupMarkers::Timestamp timestamp) {
    if (!mGroupMarkers) {
        mGroupMarkers = std::make_unique<VulkanGroupMarkers>();
    }
    mGroupMarkers->push(CString{ marker }, timestamp);
    getRecording().pushMarker(marker);
}

std::pair<CString, VulkanGroupMarkers::Timestamp> CommandBufferPool::popMarker() {
    assert_invariant(mGroupMarkers && !mGroupMarkers->empty());
    auto ret = mGroupMarkers->pop();

    // Note that if we're popping a marker while not recording, we would just pop the conceptual
    // stack of marker (i.e. mGroupMarkers) and not carry out the pop on the command buffer.
    if (isRecording()) {
        getRecording().popMarker();
    }
    return ret;
}

void CommandBufferPool::insertEvent(char const* marker) { getRecording().insertEvent(marker); }

VulkanCommands::VulkanCommands(VkDevice device, VkQueue queue, uint32_t queueFamilyIndex,
        VkQueue protectedQueue, uint32_t protectedQueueFamilyIndex, VulkanContext const& context,
        VulkanSemaphoreManager* semaphoreManager)
    : mDevice(device),
      mProtectedQueue(protectedQueue),
      mProtectedQueueFamilyIndex(protectedQueueFamilyIndex),
      mContext(context),
      mSemaphoreManager(semaphoreManager),
      mPool(std::make_unique<CommandBufferPool>(context, device, queue, queueFamilyIndex,
              semaphoreManager, false, mAgeCounter, [this] { drainAllPools(); })) {}

void VulkanCommands::drainAllPools() {
    // Waiting on every submitted fence and reclaiming the buffers releases every submitted age,
    // which leaves at most one recording buffer per pool in the counter's window.
    wait();
    reclaimCompleted();
}

void VulkanCommands::terminate() {
    mPool.reset();
    mProtectedPool.reset();
    mLastSubmit = {};
    mLastFenceStatus = {};
}

VulkanCommandBuffer& VulkanCommands::get() {
    auto& ret = mPool->getRecording();
    return ret;
}

VulkanCommandBuffer& VulkanCommands::getProtected() {
    assert_invariant(mProtectedQueue != VK_NULL_HANDLE);

    if (!mProtectedPool) {
        mProtectedPool = std::make_unique<CommandBufferPool>(mContext, mDevice, mProtectedQueue,
                mProtectedQueueFamilyIndex, mSemaphoreManager, true, mAgeCounter,
                [this] { drainAllPools(); });
    }
    auto& ret = mProtectedPool->getRecording();
    return ret;
}

bool VulkanCommands::flush() {
    // It's possible to call flush and wait at "terminate", in which case, we'll just return.
    if (!mPool && !mProtectedPool) {
        return false;
    }

    VkSemaphore injectedDependency = mInjectedDependency;
    bool hasSubmitted = false;

    std::shared_ptr<VulkanCmdFence> flushedFenceStatus;

    // Note that we've ordered it so that the non-protected commands are followed by the protected
    // commands.  This assumes that the protected commands will be that one doing the rendering into
    // the protected memory (i.e. protected render target).
    for (auto pool: {mPool.get(), mProtectedPool.get()}) {
        if (!pool || !pool->isRecording()) {
            continue;
        }
        if (injectedDependency != VK_NULL_HANDLE) {
            pool->waitFor(injectedDependency, mInjectedDependencyWaitStage);
        }
        if (mLastSubmit) {
            // Note that the stage we're waiting on is the fragment shader stage.  This assumes
            // that the subsequent command buffer will only depend on
            //    1) fragment output of the previous command buffer
            //    2) reading/writing of buffers (i.e. UBO) of the previous command buffer
            // Restricting the wait stages will allow for vertex work to proceed (more overlapping
            // vertex/fragment work).
            pool->getRecording().acquire(mLastSubmit);
            pool->waitFor(mLastSubmit->getVkSemaphore(),
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
        }
        flushedFenceStatus = pool->getRecording().getFenceStatus();
        auto dependency = pool->flush();
        if (UTILS_LIKELY(dependency)) {
            injectedDependency = VK_NULL_HANDLE;
            mInjectedDependency = VK_NULL_HANDLE;
            mLastSubmit = dependency;
            hasSubmitted = true;
        }
        mLastFenceStatus = flushedFenceStatus;
    }

    return hasSubmitted;
}

void VulkanCommands::wait() {
    // It's possible to call flush and wait at "terminate", in which case, we'll just return.
    if (!mPool && !mProtectedPool) {
        return;
    }

    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("commands::wait");

    mPool->wait();
    if (mProtectedPool) {
        mProtectedPool->wait();
    }
    FVK_SYSTRACE_END();
}

void VulkanCommands::gc() {
    if (!mPool) {
        return;
    }

    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("commands::gc");

    // See reclaimCompleted().
    updateFences();

    mPool->gc();
    if (mProtectedPool) {
        mProtectedPool->gc();
    }
    FVK_SYSTRACE_END();
}

void VulkanCommands::reclaimCompleted() {
    // Like flush() and wait(), this can be reached (e.g. from finish()) after terminate().
    if (!mPool) {
        return;
    }

    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("commands::reclaimCompleted");

    // The pools only reclaim buffers whose cached fence status is VK_SUCCESS, which is otherwise
    // refreshed only in tick(). Refresh it here so that ages of buffers that completed since then
    // are released now, rather than leaving the staging buffer bypass to treat them as busy. This
    // only queries the fences that were still pending the last time.
    updateFences();

    mPool->reclaimCompleted();
    if (mProtectedPool) {
        mProtectedPool->reclaimCompleted();
    }
    FVK_SYSTRACE_END();
}

void VulkanCommands::updateFences() {
    mPool->update();
    if (mProtectedPool) {
        mProtectedPool->update();
    }
}

void VulkanCommands::pushGroupMarker(char const* str, VulkanGroupMarkers::Timestamp timestamp) {
    if (UTILS_LIKELY(!isGroupMarkerEnabled(mContext))) {
        return;
    }
    mPool->pushMarker(str, timestamp);
    if (mProtectedPool) {
        mProtectedPool->pushMarker(str, timestamp);
    }
#if FVK_ENABLED(FVK_DEBUG_PRINT_GROUP_MARKERS)
    FVK_LOGD << "----> " << str;
#endif
}

void VulkanCommands::popGroupMarker() {
    if (UTILS_LIKELY(!isGroupMarkerEnabled(mContext))) {
        return;
    }

#if FVK_ENABLED(FVK_DEBUG_PRINT_GROUP_MARKERS)
    auto ret = mPool->popMarker();
    auto const& marker = ret.first;
    auto const& startTime = ret.second;
    auto const endTime = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> diff = endTime - startTime;
    FVK_LOGD << "<---- " << marker << " elapsed: " << (diff.count() * 1000) << " ms";
#else
    mPool->popMarker();
#endif // FVK_DEBUG_PRINT_GROUP_MARKERS

    if (mProtectedPool) {
        mProtectedPool->popMarker();
    }
}

void VulkanCommands::insertEventMarker(char const* str, uint32_t len) {
    if (UTILS_LIKELY(!isGroupMarkerEnabled(mContext))) {
        return;
    }
    mPool->insertEvent(str);
    if (mProtectedPool) {
        mProtectedPool->insertEvent(str);
    }
}

CString VulkanCommands::getTopGroupMarker() const {
    if (mProtectedPool) {
        return mProtectedPool->topMarker();
    }
    return mPool->topMarker();
}

} // namespace filament::backend

#if defined(_MSC_VER)
#pragma warning( pop )
#endif
