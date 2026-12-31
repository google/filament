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
    VkCommandBuffer cmdbuffer = VK_NULL_HANDLE;
    // Create the low-level command buffer.
    VkCommandBufferAllocateInfo const allocateInfo{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    // The buffer allocated here will be implicitly reset when vkBeginCommandBuffer is called.
    // We don't need to deallocate since destroying the pool will free all of the buffers.
    VkResult const result = vkAllocateCommandBuffers(device, &allocateInfo, &cmdbuffer);
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
            << "Unable to allocate command buffer." << " error=" << static_cast<int32_t>(result);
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
      mAge(0) {}

void VulkanCommandBuffer::reset() noexcept {
    mMarkerCount = 0;
    mResources.clear();
    mWaitSemaphores.clear();
    mWaitSemaphoreStages.clear();
    mAge = 0; // 0 is an invalid age
    mSubmission = {};
    mFenceStatus.reset();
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

    // Internally we use the VK_INCOMPLETE status to mean "not yet submitted". When this fence
    // gets submitted, its status changes to VK_NOT_READY. Finally, when the GPU actually
    // finishes executing the command buffer, the status changes to VK_SUCCESS.
    // The previous fence status may still be held by others, so a new one is used every time.
    mFenceStatus = mFencePool.acquireFenceStatus();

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

    mSubmission = mSemaphoreManager->acquire();
    VkSemaphore submissionSemaphore = mSubmission->getVkSemaphore();
    VkSubmitInfo submitInfo{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = static_cast<uint32_t>(mWaitSemaphores.size()),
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
    return mSubmission;
}

CommandBufferPool::CommandBufferPool(VulkanContext const& context, VkDevice device, VkQueue queue,
        uint8_t queueFamilyIndex, VulkanSemaphoreManager* semaphoreManager, bool isProtected,
        fvkutils::CommandBufferAgeCounter& ageCounter, std::function<void()> drainAllPools)
    : mContext(context),
      mDevice(device),
      mQueue(queue),
      mSemaphoreManager(semaphoreManager),
      mIsProtected(isProtected),
      mRecording(INVALID),
      mFencePool(context, device, MIN_FENCE_COUNT),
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
    mBuffers.reserve(CAPACITY);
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

    // The lowest free index is always used, so the list only ever grows by one.
    size_t const index = mRecording;
    assert_invariant(index <= mBuffers.size());
    if (index == mBuffers.size()) {
        mBuffers.push_back(std::make_unique<VulkanCommandBuffer>(mContext, mFencePool, mDevice,
                mQueue, mPool, mSemaphoreManager, mIsProtected));
    }
    mHoldsMemory.set(index);
    if (index >= STEADY_STATE_COMMAND_BUFFERS) {
        mBurstIdleFrames = 0;
    }

    auto& recording = *mBuffers[index];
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
    mFencePool.removeExpiredStatuses();
    FVK_SYSTRACE_END();
}

void CommandBufferPool::trim() {
    mFencePool.gc();
    if (mBurstIdleFrames < FVK_MAX_SYNC_OBJECT_AGE) {
        mBurstIdleFrames++;
        return;
    }
    releaseIdleMemory(STEADY_STATE_COMMAND_BUFFERS);
}

void CommandBufferPool::evictAll() {
    mFencePool.evictAll();
    releaseIdleMemory(0);
}

void CommandBufferPool::releaseIdleMemory(int first) {
    ActiveBuffers idle = mHoldsMemory;
    idle &= ~mSubmitted;
    if (isRecording()) {
        idle.unset(mRecording);
    }
    bool released = false;
    idle.forEachSetBit([this, first, &released](size_t index) {
        if (index >= size_t(first)) {
            // This only returns the memory to the pool.
            vkResetCommandBuffer(mBuffers[index]->buffer(),
                    VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT);
            mHoldsMemory.unset(index);
            released = true;
        }
    });
    if (released) {
        vkTrimCommandPool(mDevice, mPool, 0);
    }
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
        mCounter.release(mBuffers[recordingIndex]->age());
        mBuffers[recordingIndex]->reset();
    }
    return submitSemaphore;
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
    if (hasInjectedDependencies()) {
        flushWithDependencies();
    }
    mPool.reset();
    mProtectedPool.reset();
    mInjectedDependencies.clear();
    mRetainedSemaphores.clear();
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

bool VulkanCommands::flushWithDependencies() {
    if (mPool && hasInjectedDependencies() && !mPool->isRecording() &&
            !(mProtectedPool && mProtectedPool->isRecording())) {
        mPool->getRecording();
    }
    return flush();
}

bool VulkanCommands::flush() {
    // It's possible to call flush and wait at "terminate", in which case, we'll just return.
    if (!mPool && !mProtectedPool) {
        return false;
    }

    bool hasSubmitted = false;
    bool hasFailed = false;

    std::shared_ptr<VulkanCmdFence> flushedFenceStatus;

    // Note that we've ordered it so that the non-protected commands are followed by the protected
    // commands.  This assumes that the protected commands will be that one doing the rendering into
    // the protected memory (i.e. protected render target).
    for (auto pool: {mPool.get(), mProtectedPool.get()}) {
        if (!pool || !pool->isRecording()) {
            continue;
        }
        for (Dependency const& dependency : mInjectedDependencies) {
            pool->waitFor(dependency.semaphore, dependency.waitStage);
        }
        for (auto const& semaphore : mRetainedSemaphores) {
            pool->getRecording().acquire(semaphore);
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
            mInjectedDependencies.clear();
            mRetainedSemaphores.clear();
            mLastSubmit = dependency;
            hasSubmitted = true;
        } else {
            hasFailed = true;
        }
        mLastFenceStatus = flushedFenceStatus;
    }

    // Keep the previous outcome if there was nothing to submit.
    if (hasSubmitted || hasFailed) {
        mLastFlushFailed = hasFailed;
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

void VulkanCommands::trim() {
    if (!mPool) {
        return;
    }
    mPool->trim();
    if (mProtectedPool) {
        mProtectedPool->trim();
    }
}

void VulkanCommands::evictAll() {
    if (!mPool) {
        return;
    }
    mPool->evictAll();
    if (mProtectedPool) {
        mProtectedPool->evictAll();
    }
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
