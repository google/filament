/*
 * Copyright (C) 2024 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKANASYNCHANDLES_H
#define TNT_FILAMENT_BACKEND_VULKANASYNCHANDLES_H

#include "DriverBase.h"

#include "vulkan/memory/Resource.h"
#include "vulkan/utils/StaticVector.h"

#include <backend/DriverEnums.h>
#include <backend/Platform.h>
#include <backend/Program.h>

#include <bluevk/BlueVK.h>

#include <utils/compiler.h>
#include <utils/CString.h>
#include <utils/Mutex.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace filament::backend {

struct VulkanContext;

class VulkanFencePool;
class VulkanQueryManager;

using PushConstantNameArray = utils::FixedCapacityVector<char const*>;
using PushConstantNameByStage = std::array<PushConstantNameArray, Program::SHADER_TYPE_COUNT>;

struct PushConstantDescription {
    explicit PushConstantDescription(backend::Program const& program);

    VkPushConstantRange const* getVkRanges() const noexcept { return mRanges; }
    uint32_t getVkRangeCount() const noexcept { return mRangeCount; }
    void write(VkCommandBuffer cmdbuf, VkPipelineLayout layout, backend::ShaderStage stage,
            uint8_t index, backend::PushConstantVariant const& value);

private:
    static constexpr uint32_t ENTRY_SIZE = sizeof(uint32_t);

    struct ConstantDescription {
        utils::FixedCapacityVector<backend::ConstantType> types;
        uint32_t offset = 0;
    };

    // Describes the constants in each shader stage.
    ConstantDescription mDescriptions[Program::SHADER_TYPE_COUNT];
    VkPushConstantRange mRanges[Program::SHADER_TYPE_COUNT];
    uint32_t mRangeCount;
};

// Encapsulates a VkShaderModule. Note: this is a ThreadSafeResource
// because we may use parallel compilation, in which case ref counts may
// be modified on multiple backend threads. This is simply to avoid
// destroying a VkShaderModule mid-compilation of a pipeline. It is
// still assumed that all calls will originate from the backend.
struct VulkanProgram : public HwProgram, fvkmemory::ThreadSafeResource {
    using BindingList = fvkutils::StaticVector<uint16_t, MAX_SAMPLER_COUNT>;

    VulkanProgram(VulkanContext const& context, VkDevice device, Program const& builder) noexcept;
    ~VulkanProgram();

    utils::CString programString;

    /**
     * Cancels any parallel compilation jobs that have not yet run for this
     * program.
     */
    inline void cancelParallelCompilation() {
        mParallelCompilationCanceled.store(true, std::memory_order_release);
    }

    /**
     * Writes out any queued push constants using the provided VkPipelineLayout.
     *
     * @param layout The layout that is to be used along with these push constants,
     *               in the next draw call.
     */
    void flushPushConstants(VkPipelineLayout layout);

    inline VkShaderModule getVertexShader() const {
        return mInfo->shaders[0];
    }

    inline VkShaderModule getFragmentShader() const { return mInfo->shaders[1]; }

    inline uint32_t getPushConstantRangeCount() const {
        return mInfo->pushConstantDescription.getVkRangeCount();
    }

    inline VkPushConstantRange const* getPushConstantRanges() const {
        return mInfo->pushConstantDescription.getVkRanges();
    }

    /**
     * Returns true if parallel compilation is canceled, false if not. Parallel
     * compilation will be canceled if this program is destroyed before relevant
     * pipelines are created.
     *
     * @return true if parallel compilation should run for this program, false if not
     */
    inline bool isParallelCompilationCanceled() const {
        return mParallelCompilationCanceled.load(std::memory_order_acquire);
    }

    inline void writePushConstant(VkCommandBuffer cmdbuf, VkPipelineLayout layout,
            backend::ShaderStage stage, uint8_t index, backend::PushConstantVariant const& value) {
        // It's possible that we don't have the layout yet. When external samplers are used, bindPipeline()
        // in VulkanDriver returns early, without binding a layout. If that happens, the layout is not
        // set until draw time. Any push constants that are written during that time should be saved for
        // later, and flushed when the layout is set.
        if (layout != VK_NULL_HANDLE) {
            mInfo->pushConstantDescription.write(cmdbuf, layout, stage, index, value);
        } else {
            mQueuedPushConstants.push_back({cmdbuf, stage, index, value});
        }
    }

    // TODO: handle compute shaders.
    // The expected order of shaders - from frontend to backend - is vertex, fragment, compute.
    static constexpr uint8_t const MAX_SHADER_MODULES = 2;

private:
    struct PipelineInfo {
        explicit PipelineInfo(backend::Program const& program) noexcept
            : pushConstantDescription(program)
            {}

        VkShaderModule shaders[MAX_SHADER_MODULES] = { VK_NULL_HANDLE };
        PushConstantDescription pushConstantDescription;
    };

    struct PushConstantInfo {
        VkCommandBuffer cmdbuf;
        backend::ShaderStage stage;
        uint8_t index;
        backend::PushConstantVariant value;
    };

    PipelineInfo* mInfo;
    VkDevice mDevice = VK_NULL_HANDLE;
    std::atomic<bool> mParallelCompilationCanceled { false };
    std::vector<PushConstantInfo> mQueuedPushConstants;
};

// Wrapper to enable use of shared_ptr for implementing shared ownership of low-level Vulkan fences.
struct VulkanCmdFence {
    explicit VulkanCmdFence(VkFence fence,
                            std::function<void(VkFence)> recycleFn = nullptr,
                            bool serializeQueries = false);
    ~VulkanCmdFence();

    // Creates a VulkanCmdFence with its status set to VK_SUCCESS. It holds
    // a null handle; it is assumed that any user of this object will avoid
    // using the fence handle directly if getStatus() returns VK_SUCCESS, as
    // in that case, it's likely the fence is being reused for other passes,
    // and is not in the expected state anyway.
    static std::shared_ptr<VulkanCmdFence> completed() noexcept;

    // Updates the status to reflect the fact that the underlying fence was
    // used in a submission.
    inline void markSubmitted() {
        setStatus(VK_NOT_READY);
    }

    // Checks the underlying fence to see if the underlying process is complete.
    // Updates the underlying status if the fence has signaled.
    void refreshStatus(VkDevice device);

    inline VkFence getVkFence() {
        return mFence;
    }

    // Checks what the status of the fence is. Note: refreshStatus() should be called
    // prior to getStatus(), either on tick() or directly prior. This method will
    // not proactively check if the fence has signaled since the status was last set.
    VkResult getStatus() {
        std::shared_lock const rl(mLock);
        return mStatus;
    }

    FenceStatus wait(VkDevice device, uint64_t timeout,
        std::chrono::steady_clock::time_point until);

    // vkWaitForFences() on this fence alone, publishing a signal to getStatus(). Unlike wait(),
    // cancel() doesn't end it. The fence must be submitted, and timeout and until must name the
    // same deadline (until is time_point::max() for an unbounded wait).
    VkResult waitForFence(VkDevice device, uint64_t timeout,
            std::chrono::steady_clock::time_point until);

    // vkGetFenceFdKHR() on this fence.
    VkResult exportFd(VkDevice device, VkExternalFenceHandleTypeFlagBits handleType, int* fd);

    void cancel() {
        std::lock_guard const l(mLock);
        mCanceled = true;
        mCond.notify_all();
    }

    void fail(VkResult const error) {
        std::lock_guard const l(mLock);
        mStatus = error;
        mCanceled = true;
        mCond.notify_all();
    }

private:
    // The lifecycle of this object will often be managed by a
    // VulkanFencePool. This allows it to update the recycle function
    // when the pool is being terminated.
    friend class VulkanFencePool;

    // Updates the status of the fence, notifying all listeners of
    // mCond.
    void setStatus(VkResult const value) {
        std::lock_guard const l(mLock);
        mStatus = value;
        mCond.notify_all();
    }

    // Used by the fence pool when it terminates, essentially
    // used to transfer ownership of the VkFence from the fence pool
    // to this VulkanCmdFence.
    void swapRecycleFn(std::function<void(VkFence)> recycleFn);

    VkResult queryFence(VkDevice device);

    std::shared_mutex mLock; // NOLINT(*-include-cleaner)
    std::condition_variable_any mCond;
    bool mCanceled = false;
    // Internally we use the VK_INCOMPLETE status to mean "not yet submitted". When this fence
    // gets submitted, its status changes to VK_NOT_READY. Finally, when the GPU actually
    // finishes executing the command buffer, the status changes to VK_SUCCESS.
    VkResult mStatus{ VK_INCOMPLETE };
    VkFence const mFence;

    std::function<void(VkFence)> mRecycleFn;

    // Set when the driver is not safe against two threads querying this fence at once (see
    // VulkanContext::isFenceQuerySerializationNeeded). Only the holder of mQueryLock then calls
    // into the driver with mFence: a poll that finds it held reports the fence unsignaled, since
    // the holder will see it signal, a wait queues for it until its deadline, and an export
    // queues for it without one (the driver's export consumes the sync fd a query releases).
    bool const mSerializeQueries;
    std::timed_mutex mQueryLock;
};

struct VulkanFence : public HwFence, fvkmemory::ThreadSafeResource {
    VulkanFence() {}

    void setFence(std::shared_ptr<VulkanCmdFence> fence) {
        sharedFence = std::move(fence);
    }

    std::pair<std::shared_ptr<VulkanCmdFence>, bool> getStatus() const {
        return { sharedFence, canceled };
    }

    void cancel() const {
        if (sharedFence) {
            sharedFence->cancel();
        }
        canceled = true;
    }

private:
    mutable bool canceled = false;
    std::shared_ptr<VulkanCmdFence> sharedFence;
};

struct VulkanSync : fvkmemory::ThreadSafeResource, public HwSync {
    struct CallbackData {
        CallbackHandler* handler;
        Platform::SyncCallback cb;
        Platform::Sync* sync;
        void* userData;
    };

    VulkanSync() {}
    utils::Mutex lock;
    std::vector<std::unique_ptr<CallbackData>> conversionCallbacks;
};

// A pair of timestamp queries in VulkanQueryManager's VkQueryPool, at indices 2 * index and
// 2 * index + 1, together with the fences of the command buffers that wrote to them. The two
// fences differ when the start and stop timestamps were recorded in different command buffers,
// and stopping is null if the pair was never ended.
struct VulkanQueryPair {
    static constexpr uint32_t INVALID = UINT32_MAX;

    uint32_t index = INVALID;
    std::shared_ptr<VulkanCmdFence> starting;
    std::shared_ptr<VulkanCmdFence> stopping;
};

struct VulkanTimerQuery : public HwTimerQuery, fvkmemory::ThreadSafeResource {
    VulkanTimerQuery() = default;

private:
    // All of the state is owned and managed by VulkanQueryManager.
    friend class VulkanQueryManager;

    // Guards the state shared between the backend thread, which binds query pairs, and the
    // thread calling getTimerQueryValue, which reads them.
    utils::Mutex mMutex;
    // The query pair bound by the most recent beginTimerQuery. Its index is INVALID if the timer
    // has never been begun or if its last begin failed.
    VulkanQueryPair mPair UTILS_GUARDED_BY(mMutex);
    // True if the last beginTimerQuery failed because no query pair was free.
    bool mFailed UTILS_GUARDED_BY(mMutex) = false;

    // True between a beginTimerQuery and its matching endTimerQuery. Backend thread only.
    bool mActive = false;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANHASYNCANDLES_H
