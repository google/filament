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

#include "VulkanBufferProxy.h"

#include "VulkanBufferCache.h"
#include "VulkanCommands.h"
#include "VulkanHandles.h"
#include "VulkanMemory.h"

#include "vulkan/utils/CommandBufferAgeCounter.h"

#include <backend/DriverEnums.h>

#include <utils/compiler.h>
#include <utils/debug.h>

using namespace bluevk;

namespace filament::backend {

namespace {

// How the draws access a buffer.
struct ConsumerScope {
    VkPipelineStageFlags stages;
    VkAccessFlags access;
};

ConsumerScope getConsumerScope(VulkanBufferBinding binding) noexcept {
    constexpr VkPipelineStageFlags SHADER_STAGES =
            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    switch (binding) {
        case VulkanBufferBinding::VERTEX:
            return { VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT };
        case VulkanBufferBinding::INDEX:
            return { VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, VK_ACCESS_INDEX_READ_BIT };
        case VulkanBufferBinding::UNIFORM:
            return { SHADER_STAGES, VK_ACCESS_UNIFORM_READ_BIT };
        case VulkanBufferBinding::SHADER_STORAGE:
            return { SHADER_STAGES, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT };
        case VulkanBufferBinding::UNKNOWN:
            break;
    }
    return { 0, 0 };
}

} // namespace

VulkanBufferProxy::VulkanBufferProxy(VmaAllocator allocator, VulkanStagePool& stagePool,
        VulkanBufferCache& bufferCache, VulkanBufferBinding binding, BufferUsage usage,
        uint32_t numBytes)
        : mAllocator(allocator),
          mStagePool(stagePool),
          mBufferCache(bufferCache),
          mBuffer(mBufferCache.acquire(binding, usage, numBytes)),
          mNumBytes(numBytes),
          mUsage(usage) {}

VulkanCommandBuffer* VulkanBufferProxy::loadFromCpu(VulkanCommands& commands, const void* cpuData,
        uint32_t byteOffset, uint32_t numBytes, bool unsynchronized) {
    // The frontend is what actually enforces this, via always-on preconditions on setBuffer() and
    // friends. This is only a debug-time invariant check on internal callers, catching a bad range
    // before it reaches the memcpy below or the vkCmdCopyBuffer on the staging path.
    // Note that VulkanBufferCache recycles pooled allocations, so `capacity` is the size of the
    // underlying allocation, which may exceed the logical size the frontend asked for; this is an
    // upper bound and cannot be tightened to an exact-size check.
    // Written as two comparisons so that a large byteOffset cannot wrap around.
    UTILS_UNUSED_IN_RELEASE uint32_t const capacity = mBuffer->getGpuBuffer()->numBytes;
    assert_invariant(numBytes <= capacity && byteOffset <= capacity - numBytes);

    auto const& ageCounter = commands.getAgeCounter();

    // Check if we can just memcpy directly to the GPU memory. It is only mapped if that is allowed
    // at all, see VulkanBufferCache::isHostMappable().
    bool isSafeToWrite = false;
    if (mBuffer->isMemcopyable()) {
        if (any(mUsage & BufferUsage::SHARED_WRITE_BIT)) {
            // If the buffer is marked as shared, it is guaranteed to be safe to do a memcpy.
            isSafeToWrite = true;
        } else if (unsynchronized) {
            // This cannot conflict with the draws, but a copy that hasn't executed yet would
            // overwrite the new data.
            isSafeToWrite = !mBuffer->isWriteInFlight(ageCounter);
        } else {
            isSafeToWrite = !mBuffer->isInFlight(ageCounter);
        }
        if (!isSafeToWrite && byteOffset == 0 && numBytes >= mNumBytes) {
            // None of the previous contents are needed.
            orphan();
            isSafeToWrite = mBuffer->isMemcopyable();
        }
    }

    // Proceed with memcpy directly into the buffer. This records no GPU work, so it neither needs
    // a command buffer nor starts one. Nor does any command buffer need to hold mBuffer: the ones
    // that read it already do, and this proxy holds it for any later use.
    if (isSafeToWrite) {
        char* dest = static_cast<char*>(mBuffer->getGpuBuffer()->allocationInfo.pMappedData) +
                     byteOffset;
        memcpy(dest, cpuData, numBytes);
        vmaFlushAllocation(mAllocator, mBuffer->getGpuBuffer()->vmaAllocation, byteOffset,
                numBytes);
        return nullptr;
    }

    // The staging path records a copy, so it needs the recording command buffer, which this may
    // start. Starting one may also release completed ages (see CommandBufferPool::getRecording()),
    // but `isSafeToWrite` is not used past this point.
    VulkanCommandBuffer& cmdbuf = commands.get();

    uint64_t const age = cmdbuf.age();

    // Keep track of the VulkanBuffer usage. See referencedBy().
    bool const isReadIn = mBuffer->isReadIn(age);
    bool const isWrittenIn = mBuffer->isWrittenIn(age);
    if (!isReadIn && !isWrittenIn) {
        cmdbuf.acquire(mBuffer);
    }

    // Note: this should be stored within the command buffer before going out of
    // scope, so that the command buffer can manage its lifecycle.
    fvkmemory::resource_ptr<VulkanStage::Segment> stage = mStagePool.acquireStage(numBytes);
    assert_invariant(stage->memory());
    cmdbuf.acquire(stage);
    memcpy(stage->mapping(), cpuData, numBytes);
    vmaFlushAllocation(mAllocator, stage->memory(), stage->offset(), numBytes);

    // The copy must not overwrite the buffer before the draws that were already recorded have read
    // it, nor execute before an earlier copy into the same range. The latter is not needed for
    // copies into distinct ranges, or distinct buffers, so that they can execute in parallel.
    //
    // For the draws and copies in earlier command buffers, one barrier is enough, before the first
    // copy of this one. But for the draws in this one, `isReadIn` remains true once the barrier has
    // been issued, because those that follow do not call referencedBy() if the buffer is still
    // bound.
    ConsumerScope const consumer = getConsumerScope(getBinding());
    VkPipelineStageFlags srcStage = 0;
    VkAccessFlags srcAccess = 0;
    if (isReadIn || (!isWrittenIn && mBuffer->isReadInFlight(ageCounter))) {
        srcStage |= consumer.stages;
        srcAccess |= consumer.access & VK_ACCESS_SHADER_WRITE_BIT;
    }
    if (mBuffer->overlapsWriteIn(age, byteOffset, numBytes) ||
            (!isWrittenIn && mBuffer->isWriteInFlight(ageCounter))) {
        srcStage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
        srcAccess |= VK_ACCESS_TRANSFER_WRITE_BIT;
    }
    if (srcStage != 0) {
        VkBufferMemoryBarrier const barrier = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = srcAccess,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = getVkBuffer(),
            // All of the previous copies, see VulkanBuffer::markWritten().
            .offset = 0,
            .size = VK_WHOLE_SIZE,
        };
        vkCmdPipelineBarrier(cmdbuf.buffer(), srcStage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                nullptr, 1, &barrier, 0, nullptr);
    }

    VkBufferCopy region = {
        .srcOffset = stage->offset(),
        .dstOffset = byteOffset,
        .size = numBytes,
    };
    vkCmdCopyBuffer(cmdbuf.buffer(), stage->buffer(), getVkBuffer(), 1, &region);

    // The copy executes when `commands` executes. Until then, a later loadFromCpu() must not
    // memcpy into this buffer, or this pending copy would overwrite the newer data.
    mBuffer->markWritten(ageCounter, age, byteOffset, numBytes);

    // Ensure that the copy finishes before the next draw call.
    cmdbuf.addPendingTransferBarrier(consumer.stages, consumer.access);

    return &cmdbuf;
}

void VulkanBufferProxy::reset(VulkanCommands const& commands) {
    // Without direct writes, the updates are ordered by barriers, so there is nothing to gain.
    if (mBuffer->isMemcopyable() && mBuffer->isInFlight(commands.getAgeCounter())) {
        orphan();
    }
}

void VulkanBufferProxy::orphan() {
    // A buffer only returns to the cache once no command buffer holds it, so this one is idle.
    mBuffer = mBufferCache.acquire(getBinding(), mUsage, mNumBytes);
    mGeneration = mBufferCache.nextGeneration();
}

VkBuffer VulkanBufferProxy::getVkBuffer() const noexcept {
    return mBuffer->getGpuBuffer()->vkbuffer;
}

VulkanBufferBinding VulkanBufferProxy::getBinding() const noexcept {
    return mBuffer->getGpuBuffer()->binding;
}

void VulkanBufferProxy::referencedBy(VulkanCommandBuffer& commands,
        fvkutils::CommandBufferAgeCounter const& ageCounter) {
    // This is called on every draw that reads the buffer, and each acquire() appends to the command
    // buffer's resource list, so only acquire once per command buffer. An age is only recorded in
    // mBuffer right after it was acquired into that command buffer (here or in loadFromCpu()), so a
    // known age means the buffer is already held.
    uint64_t const age = commands.age();
    if (mBuffer->isReadIn(age)) {
        return;
    }
    if (!mBuffer->isWrittenIn(age)) {
        commands.acquire(mBuffer);
    }
    mBuffer->markRead(ageCounter, age);
}

} // namespace filament::backend
