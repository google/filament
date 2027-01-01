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

#ifndef TNT_FILAMENT_BACKEND_VULKAN_MEMORY_RESOURCEMANAGER_H
#define TNT_FILAMENT_BACKEND_VULKAN_MEMORY_RESOURCEMANAGER_H

#include "vulkan/memory/BackendPool.h"
#include "vulkan/memory/Resource.h"
#include "vulkan/VulkanAsyncHandles.h"

#include <private/backend/HandleAllocator.h>

#include <utils/ImmutableCString.h>
#include <utils/Panic.h>

#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

namespace test {
struct SkipFrameTestPeer;
} // namespace test

namespace filament::backend::fvkmemory {

class ResourceManager {
public:
    ResourceManager(size_t arenaSize, bool disableUseAfterFreeCheck, bool disablePoolHandleTags);

    template<typename D>
    inline Handle<D> allocHandle() noexcept {
        if constexpr (is_backend_only<D>::value) {
            static_assert(sizeof(D) <= BackendPool::MAX_SIZE);
            static_assert(alignof(D) <= alignof(std::max_align_t));
            return Handle<D>{ mBackendPool.allocate(sizeof(D)) };
        } else {
            return mHandleAllocatorImpl.allocate<D>();
        }
    }

    inline void associateHandle(HandleBase::HandleId id, utils::ImmutableCString&& tag) noexcept {
        mHandleAllocatorImpl.associateTagToHandle(id, std::move(tag));
    }

    void gc() noexcept;
    void drain() noexcept;
    void print() const noexcept;
    void terminate() noexcept;

private:
    friend struct ::test::SkipFrameTestPeer;
    using AllocatorImpl = HandleAllocatorVK;

    template<typename D>
    using requires_thread_safety = std::is_base_of<ThreadSafeResource, D>;

    template<typename D>
    using is_backend_only = std::is_base_of<BackendOnlyResource, D>;

    // Backend-only resources are always designated by their own type, since they have no frontend
    // counterpart, and they don't need an atomic reference count.
    template<typename D, typename B>
    static constexpr bool is_valid_backend_only =
            std::is_same_v<D, B> && !requires_thread_safety<D>::value;

    template<typename D, typename B, typename... ARGS>
    inline D* construct(Handle<B> const& handle, ARGS&&... args) noexcept {
        constexpr bool THREAD_SAFETY = requires_thread_safety<D>::value;
        D* obj = nullptr;
        if constexpr (is_backend_only<D>::value) {
            static_assert(is_valid_backend_only<D, B>);
            obj = new (mBackendPool.get(handle.getId())) D(std::forward<ARGS>(args)...);
        } else {
            obj = mHandleAllocatorImpl.construct<D, B>(handle, std::forward<ARGS>(args)...);
        }
        if constexpr (THREAD_SAFETY) {
            ((ThreadSafeResource*) obj)->template init<D>(handle.getId(), this);
        } else {
            ((Resource*) obj)->template init<D>(handle.getId(), this);
        }
        traceConstruction(getTypeEnum<D>(), handle.getId());
        return obj;
    }

    template<typename Dp, typename B>
    inline typename std::enable_if_t<
            std::is_pointer_v<Dp> && std::is_base_of_v<B, typename std::remove_pointer_t<Dp>>, Dp>
    handle_cast(Handle<B> const& handle) noexcept {
        if constexpr (is_backend_only<std::remove_pointer_t<Dp>>::value) {
            static_assert(is_valid_backend_only<std::remove_pointer_t<Dp>, B>);
            return static_cast<Dp>(mBackendPool.get(handle.getId()));
        } else {
            return mHandleAllocatorImpl.handle_cast<Dp, B>(handle);
        }
    }

    template<typename D, typename B>
    inline void destruct(Handle<B> handle) noexcept {
        D* obj = handle_cast<D*>(handle);
        if constexpr (is_backend_only<D>::value) {
            static_assert(is_valid_backend_only<D, B>);
            obj->~D();
            mBackendPool.free(handle.getId());
        } else {
            mHandleAllocatorImpl.deallocate(handle, obj);
        }
    }

    // This will post the destruction to a list that will be processed when gc is called from the
    // backend thread.
    inline void destructLaterWithType(ResourceType type, HandleId id) {
        if (isThreadSafeType(type)) {
            std::unique_lock<utils::Mutex> lock(mThreadSafeGcListMutex);
            mThreadSafeGcList.push_back({type, id});
        } else {
            mGcList.push_back({type, id});
        }
    }

    void destroyWithType(ResourceType type, HandleId id);

    void traceConstruction(ResourceType type, HandleId id);

    AllocatorImpl mHandleAllocatorImpl;
    BackendPool mBackendPool;

    using GcList = std::vector<std::pair<ResourceType, HandleId>>;
    utils::Mutex mThreadSafeGcListMutex;
    GcList mThreadSafeGcList;
    GcList mGcList;

    template<typename D>
    friend struct resource_ptr;

    friend struct Resource;
    friend struct ThreadSafeResource;
};

} // namespace filament::backend::fvkmemory

#endif // TNT_FILAMENT_BACKEND_VULKAN_MEMORY_RESOURCEMANAGER_H
