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

#include <functional>
#include <utility>

using namespace bluevk;
using namespace utils;

namespace filament::backend {

namespace {

using Timestamp = VulkanGroupMarkers::Timestamp;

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
      mAge(0) {
    mFenceStatus = mFencePool.acquireFenceStatus();
}

void VulkanCommandBuffer::reset() noexcept {
    mMarkerCount = 0;
    mResources.clear();
    mWaitSemaphores.clear();
    mWaitSemaphoreStages.clear();
    mAge = 0; // 0 is an invalid age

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

VulkanCommandBuffer::SubmitResult VulkanCommandBuffer::submit(bool signalChain,
        bool signalPresent) {
    while (mMarkerCount > 0) {
        popMarker();
    }

    vkEndCommandBuffer(mBuffer);

    SubmitResult submitResult{};
    VkSemaphore signalSemaphores[2] = {};
    uint32_t signalCount = 0;
    if (signalChain) {
        submitResult.chainSemaphore = mSemaphoreManager->acquire();
        signalSemaphores[signalCount++] = submitResult.chainSemaphore->getVkSemaphore();
    }
    if (signalPresent) {
        submitResult.presentSemaphore = mSemaphoreManager->acquire();
        signalSemaphores[signalCount++] = submitResult.presentSemaphore->getVkSemaphore();
    }
    VkSubmitInfo submitInfo{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = mWaitSemaphores.size(),
        .pWaitSemaphores = mWaitSemaphores.data(),
        .pWaitDstStageMask = mWaitSemaphoreStages.data(),
        .commandBufferCount = 1u,
        .pCommandBuffers = &mBuffer,
        .signalSemaphoreCount = signalCount,
        .pSignalSemaphores = signalCount ? signalSemaphores : nullptr,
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
    FVK_LOGI << ") signal=(";
    for (uint32_t s = 0; s < signalCount; ++s) {
        FVK_LOGI << (s > 0 ? ", " : "") << signalSemaphores[s];
    }
    FVK_LOGI << ") fence=" << getVkFence();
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
        static bool sLoggedSubmitError = false;
        if (!sLoggedSubmitError) {
            sLoggedSubmitError = true;
            FVK_LOGE << "vkQueueSubmit failed with error=" << static_cast<int32_t>(result)
                     << "; dropping command buffer.";
        }
        mFenceStatus->fail(result < 0 ? result : VK_ERROR_UNKNOWN);
        return {};
    }
    mFenceStatus->markSubmitted();
    submitResult.submitted = true;
    return submitResult;
}

CommandBufferPool::CommandBufferPool(VulkanContext const& context, VkDevice device, VkQueue queue,
        uint8_t queueFamilyIndex, VulkanSemaphoreManager* semaphoreManager, bool isProtected,
        fvkutils::CommandBufferAgeCounter& ageCounter, std::function<void()> drainAllPools)
    : mDevice(device),
      mRecording(INVALID),
      mFencePool(context, device, CAPACITY),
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
                context, mFencePool, device, queue, mPool, semaphoreManager, isProtected));
    }
}

CommandBufferPool::~CommandBufferPool() {
    wait();
    gc();
    vkDestroyCommandPool(mDevice, mPool, VKALLOC);
    mFencePool.terminate();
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

    while ((mRecording = findNext()) == INVALID) {
        wait();
        gc();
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
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("CommandBufferPool::gc");
    ActiveBuffers reclaimed;
    mSubmitted.forEachSetBit([this,&reclaimed] (size_t index) {
        auto& buffer = mBuffers[index];
        VkResult const status = buffer->getStatus();
        if (status == VK_SUCCESS || status < 0) {
            reclaimed.set(index, true);
            mCounter.release(buffer->age());
            buffer->reset();
        }
    });
    mSubmitted &= ~reclaimed;
    mFencePool.gc();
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

VulkanCommandBuffer::SubmitResult CommandBufferPool::flush(bool signalChain,
        bool signalPresent) {
    // We're not recording right now.
    if (!isRecording()) {
        return {};
    }
    int8_t const recordingIndex = mRecording;
    mRecording = INVALID;
    VulkanCommandBuffer::SubmitResult result =
            mBuffers[recordingIndex]->submit(signalChain, signalPresent);
    if (UTILS_LIKELY(result.submitted)) {
        mSubmitted.set(recordingIndex, true);
    } else {
        mCounter.release(mBuffers[recordingIndex]->age());
        mBuffers[recordingIndex]->reset();
    }
    return result;
}

void CommandBufferPool::wait() {
    uint8_t count = 0;
    VkFence fences[CAPACITY];
    mSubmitted.forEachSetBit([this, &count, &fences] (size_t index) {
        fences[count++] = mBuffers[index]->getVkFence();
    });
    if (count) {
        VkResult const result = vkWaitForFences(mDevice, count, fences, VK_TRUE, UINT64_MAX);
        assert_invariant(result == VK_SUCCESS);
        if (UTILS_UNLIKELY(result != VK_SUCCESS)) {
            static bool sLoggedWaitError = false;
            if (!sLoggedWaitError) {
                sLoggedWaitError = true;
                FVK_LOGE << "vkWaitForFences failed with error=" << static_cast<int32_t>(result);
            }
            VkResult const err = result < 0 ? result : VK_ERROR_UNKNOWN;
            mSubmitted.forEachSetBit([this, err](size_t index) {
                mBuffers[index]->getFenceStatus()->fail(err);
            });
            return;
        }
    }
    update();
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
    gc();
}

void VulkanCommands::terminate() {
    mPool.reset();
    mProtectedPool.reset();
    mLastSubmit = {};
    mPresentSemaphore = {};
    mLastSubmitProtected = false;
    mLastFenceStatus = {};
    mInjectedDependency = VK_NULL_HANDLE;
    mInjectedDependencyWaitStage = 0;
    mInjectedDependencyIsProtected = false;
}

VulkanCommandBuffer& VulkanCommands::get() {
    auto& ret = mPool->getRecording();
    return ret;
}

VulkanCommandBuffer& VulkanCommands::getProtected() {
    assert_invariant(mProtectedQueue != VK_NULL_HANDLE);

    if (!mProtectedPool) {
        // Earlier submissions on mPool did not signal a semaphore while mProtectedPool was absent;
        // wait once for any in-flight regular work before the first protected submission can race
        // with it on a separate queue.
        if (mPool) {
            mPool->wait();
        }
        mProtectedPool = std::make_unique<CommandBufferPool>(mContext, mDevice, mProtectedQueue,
                mProtectedQueueFamilyIndex, mSemaphoreManager, true, mAgeCounter,
                [this] { drainAllPools(); });
    }
    auto& ret = mProtectedPool->getRecording();
    return ret;
}

std::shared_ptr<VulkanCmdFence> VulkanCommands::getActiveOrMostRecentFenceStatus() const {
    if (mProtectedPool && mProtectedPool->isRecording()) {
        return mProtectedPool->getRecordingFenceStatus();
    }
    if (mPool && mPool->isRecording()) {
        return mPool->getRecordingFenceStatus();
    }
    return mLastFenceStatus ? mLastFenceStatus : VulkanCmdFence::completed();
}

bool VulkanCommands::flush(bool needPresentSemaphore, bool presentIsProtected) {
    if (needPresentSemaphore) {
        assert_invariant(!mPresentSemaphore);
        mPresentSemaphore = {};
    }
    // It's possible to call flush and wait at "terminate", in which case, we'll just return.
    if (!mPool && !mProtectedPool) {
        return false;
    }

    constexpr VkPipelineStageFlags kCrossQueueWaitStages =
            VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;

    // When only the regular queue is active, no chaining semaphore is needed. Once a protected
    // pool exists, every submission signals a dedicated chaining semaphore (separate from any
    // presentation semaphore) so the next flush on the other queue still synchronizes even after
    // acquireFinishedSignal() consumes the present semaphore. Same-queue flushes drain it at
    // BOTTOM_OF_PIPE_BIT without stalling earlier stages.
    bool const signalChain = mProtectedPool != nullptr;
    bool hasSubmitted = false;
    bool allEarlierSucceeded = true;

    std::shared_ptr<VulkanCmdFence> flushedFenceStatus;

    // Note that we've ordered it so that the non-protected commands are followed by the protected
    // commands.  This assumes that the protected commands will be the ones doing the rendering into
    // the protected memory (i.e. protected render target).
    CommandBufferPool* const pools[2] = { mPool.get(), mProtectedPool.get() };
    for (size_t i = 0; i < 2; ++i) {
        CommandBufferPool* const pool = pools[i];
        bool const poolIsProtected = (i == 1);
        if (!pool || !pool->isRecording()) {
            continue;
        }
        bool waitedOnInjected = false;
        if (mInjectedDependency != VK_NULL_HANDLE &&
                mInjectedDependencyIsProtected == poolIsProtected) {
            pool->waitFor(mInjectedDependency, mInjectedDependencyWaitStage);
            waitedOnInjected = true;
        }
        if (mLastSubmit) {
            // Across queues, wait at all stages that may consume resources written by the previous
            // queue (vertex/index/UBO transfers, shader reads, and subsequent transfers). On the
            // same queue, submission order already guarantees ordering via pipeline barriers, so
            // drain the binary semaphore at BOTTOM_OF_PIPE_BIT without stalling earlier stages.
            VkPipelineStageFlags const waitStage = (poolIsProtected != mLastSubmitProtected)
                    ? kCrossQueueWaitStages
                    : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
            pool->getRecording().acquire(mLastSubmit);
            pool->waitFor(mLastSubmit->getVkSemaphore(), waitStage);
        }
        bool const signalPresent = needPresentSemaphore && allEarlierSucceeded &&
                (poolIsProtected == presentIsProtected);
        flushedFenceStatus = pool->getRecordingFenceStatus();
        VulkanCommandBuffer::SubmitResult result = pool->flush(signalChain, signalPresent);
        if (UTILS_LIKELY(result.submitted)) {
            if (waitedOnInjected) {
                mInjectedDependency = VK_NULL_HANDLE;
                mInjectedDependencyWaitStage = 0;
                mInjectedDependencyIsProtected = false;
            }
            mLastSubmit = std::move(result.chainSemaphore);
            mLastSubmitProtected = poolIsProtected;
            if (signalPresent) {
                mPresentSemaphore = std::move(result.presentSemaphore);
            }
            hasSubmitted = true;
        } else {
            allEarlierSucceeded = false;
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
    // Like flush() and wait(), this can be reached (e.g. from finish()) after terminate().
    if (!mPool) {
        return;
    }

    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("commands::gc");

    // Pool gc() only reclaims buffers whose cached fence status is VK_SUCCESS, which is otherwise
    // refreshed only in tick(). Refresh it here so that ages of buffers that completed since then
    // are released now, rather than leaving the staging buffer bypass to treat them as busy.
    updateFences();

    mPool->gc();
    if (mProtectedPool) {
        mProtectedPool->gc();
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
