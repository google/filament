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

#include "vulkan/memory/ResourceManager.h"

#include "vulkan/VulkanHandles.h"

#include <utils/Logger.h>
#include <utils/Panic.h>

namespace filament::backend::fvkmemory {

namespace {
#if FVK_ENABLED(FVK_DEBUG_RESOURCE_LEAK)
uint32_t COUNTER[(size_t) ResourceType::UNDEFINED_TYPE] = {};
#endif
}

ResourceManager::ResourceManager(size_t arenaSize, bool disableUseAfterFreeCheck, bool disablePoolHandleTags)
    : mHandleAllocatorImpl("Handles", arenaSize, disableUseAfterFreeCheck, disablePoolHandleTags) {}

void ResourceManager::gc() noexcept {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("ResourceManager::gc");
    auto destroyAll = [this](GcList const& list) {
        for (auto const& [type, id]: list) {
            destroyWithType(type, id);
        }
    };

    GcList gcs;
    std::swap(gcs, mGcList);
    destroyAll(gcs);

    // This comes second because the resources above can hold the last reference to a thread-safe
    // resource (e.g. a texture and its stream). The destructors run without the lock, so that they
    // never block a thread that is releasing a resource.
    GcList threadSafeGcs;
    {
        utils::LockGuard const lock(mThreadSafeGcListMutex);
        std::swap(threadSafeGcs, mThreadSafeGcList);
    }
    destroyAll(threadSafeGcs);
    FVK_SYSTRACE_END();
}

void ResourceManager::drain() noexcept {
    // Only this thread adds to mGcList, and ownership between resources has no cycles, so this
    // ends after at most as many passes as the longest ownership chain. mThreadSafeGcList is
    // deliberately not part of the condition: thread-safe resources do not own other resources, so
    // whatever is in there after a pass was released by another thread and can wait.
    do {
        gc();
    } while (!mGcList.empty());
}

void ResourceManager::terminate() noexcept {
    drain();
}

void ResourceManager::destroyWithType(ResourceType type, HandleId id) {
    switch (type) {
        case ResourceType::BUFFER_OBJECT:
            destruct<VulkanBufferObject>(Handle<VulkanBufferObject>(id));
            break;
        case ResourceType::INDEX_BUFFER:
            destruct<VulkanIndexBuffer>(Handle<VulkanIndexBuffer>(id));
            break;
        case ResourceType::PROGRAM:
            destruct<VulkanProgram>(Handle<VulkanProgram>(id));
            break;
        case ResourceType::RENDER_TARGET:
            destruct<VulkanRenderTarget>(Handle<VulkanRenderTarget>(id));
            break;
        case ResourceType::SWAP_CHAIN:
            destruct<VulkanSwapChain>(Handle<VulkanSwapChain>(id));
            break;
        case ResourceType::STAGE_SEGMENT:
            destruct<VulkanStage::Segment>(Handle<VulkanStage::Segment>(id));
            break;
        case ResourceType::STAGE_IMAGE:
            destruct<VulkanStageImage::Resource>(Handle<VulkanStageImage::Resource>(id));
            break;
        case ResourceType::RENDER_PRIMITIVE:
            destruct<VulkanRenderPrimitive>(Handle<VulkanRenderPrimitive>(id));
            break;
        case ResourceType::TEXTURE:
            destruct<VulkanTexture>(Handle<VulkanTexture>(id));
            break;
        case ResourceType::TEXTURE_STATE:
            destruct<VulkanTextureState>(Handle<VulkanTextureState>(id));
            break;
        case ResourceType::TIMER_QUERY:
            destruct<VulkanTimerQuery>(Handle<VulkanTimerQuery>(id));
            break;
        case ResourceType::VERTEX_BUFFER:
            destruct<VulkanVertexBuffer>(Handle<VulkanVertexBuffer>(id));
            break;
        case ResourceType::VERTEX_BUFFER_INFO:
            destruct<VulkanVertexBufferInfo>(Handle<VulkanVertexBufferInfo>(id));
            break;
        case ResourceType::DESCRIPTOR_SET_LAYOUT:
            destruct<VulkanDescriptorSetLayout>(Handle<VulkanDescriptorSetLayout>(id));
            break;
        case ResourceType::DESCRIPTOR_SET:
            destruct<VulkanDescriptorSet>(Handle<VulkanDescriptorSet>(id));
            break;
        case ResourceType::FENCE:
            destruct<VulkanFence>(Handle<VulkanFence>(id));
            break;
        case ResourceType::VULKAN_BUFFER:
            destruct<VulkanBuffer>(Handle<VulkanBuffer>(id));
            break;
        case ResourceType::SYNC:
            destruct<VulkanSync>(Handle<VulkanSync>(id));
            break;
        case ResourceType::MEMORY_MAPPED_BUFFER:
            destruct<VulkanMemoryMappedBuffer>(Handle<VulkanMemoryMappedBuffer>(id));
            break;
        case ResourceType::SEMAPHORE:
            destruct<VulkanSemaphore>(Handle<VulkanSemaphore>(id));
            break;
        case ResourceType::STREAM:
            destruct<VulkanStream>(Handle<VulkanStream>(id));
            break;
        case ResourceType::FRAMEBUFFER:
            destruct<VulkanFramebuffer>(Handle<VulkanFramebuffer>(id));
            break;
        case ResourceType::RENDER_PASS:
            destruct<VulkanRenderPass>(Handle<VulkanRenderPass>(id));
            break;
        case ResourceType::UNDEFINED_TYPE:
            break;
    }
#if FVK_ENABLED(FVK_DEBUG_RESOURCE_LEAK)
    COUNTER[(size_t) type]--;
#endif
}

void ResourceManager::traceConstruction(ResourceType type, HandleId id) {
#if FVK_ENABLED(FVK_DEBUG_RESOURCE_LEAK)
    assert_invariant(type != ResourceType::UNDEFINED_TYPE);
    COUNTER[(size_t) type]++;
#endif
}

void ResourceManager::print() const noexcept {
#if FVK_ENABLED(FVK_DEBUG_RESOURCE_LEAK)
    LOG(ERROR) << "-------------------";
    for (size_t i = 0; i < (size_t) ResourceType::UNDEFINED_TYPE; ++i) {
        LOG(ERROR) << "    " << getTypeStr((ResourceType) i) << "=" << COUNTER[i];
    }
    LOG(ERROR) << "+++++++++++++++++++";
#endif
}

}
