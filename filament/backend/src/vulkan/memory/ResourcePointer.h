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

#ifndef TNT_FILAMENT_BACKEND_VULKAN_MEMORY_RESOURCEPOINTER_H
#define TNT_FILAMENT_BACKEND_VULKAN_MEMORY_RESOURCEPOINTER_H

#include "vulkan/memory/Resource.h"
#include "vulkan/memory/ResourceManager.h"

#include <backend/Handle.h>

#include <utils/compiler.h>

#include <utility>

namespace filament::backend {
class VulkanDriver;

namespace fvkmemory {

// This is a ref-counting, reference holder class (similar to std::shared_ptr) that serves as the
// primary interface between the vk backend (VulkanDriver) and the handle allocator. All objects
// that are allocated from the handle allocator are expected to be contained within a
template<typename D>
struct resource_ptr {

private:
    template<typename B>
    using enabled_resource_ptr =
            resource_ptr<typename std::enable_if<std::is_base_of<B, D>::value, D>::type>;
public:
    template<typename B, typename... ARGS>
    static enabled_resource_ptr<B> make(ResourceManager* resManager, Handle<B> const& handle,
            ARGS&&... args) noexcept {
        D* ptr = resManager->construct<D, B>(handle, std::forward<ARGS>(args)...);
        return {ptr};
    }

    // This will alloc a handle and then construct the object.
    template<typename... ARGS>
    static resource_ptr<D> construct(ResourceManager* resManager, ARGS&&... args) noexcept {
        auto handle = resManager->allocHandle<D>();
        D* ptr = resManager->construct<D, D>(handle, std::forward<ARGS>(args)...);
        return {ptr};
    }

    template<typename B>
    static enabled_resource_ptr<B> cast(ResourceManager* resManager,
            Handle<B> const& handle) noexcept {
        return {peek(resManager, handle)};
    }

    // Same as cast(), use-after-free checks included, but returns a pointer that does not hold a
    // reference. This is meant for short-lived lookups on the backend thread: the pointer must not
    // outlive the current driver command, and this must not be used from synchronous driver calls.
    template<typename B, typename = typename std::enable_if<std::is_base_of<B, D>::value>::type>
    static D* peek(ResourceManager* resManager, Handle<B> const& handle) noexcept {
        D* ptr = resManager->handle_cast<D*, B>(handle);
        checkNotDestroyed(ptr);
        return ptr;
    }

    template<typename B>
    static enabled_resource_ptr<B> cast(B* ptr) noexcept {
        return {ptr};
    }

    // Equivalent to `*this = cast(resManager, handle)`, except that the reference count is left
    // untouched if this already points to the resource designated by `handle`. The reference we
    // hold prevents the handle from being recycled, so comparing the ids is enough.
    template<typename B, typename = typename std::enable_if<std::is_base_of<B, D>::value>::type>
    void rebind(ResourceManager* resManager, Handle<B> const& handle) noexcept {
        if (mRef && mRef->id == handle.getId() && mRef->resManager == resManager) {
            checkNotDestroyed(mRef);
            return;
        }
        *this = cast(resManager, handle);
    }

    ~resource_ptr() {
        if (mRef) {
            mRef->dec();
        }
    }

    inline resource_ptr() = default;

    // move constructor operator
    inline resource_ptr(resource_ptr<D>&& rhs) noexcept {
        (*this) = std::move(rhs);
    }

    inline resource_ptr(resource_ptr<D> const& rhs) {
        (*this) = rhs;
    }

    template<typename E>
    using is_supported_t =
            typename std::enable_if<std::is_base_of<D, E>::value>::type;
    template<typename E, typename = is_supported_t<E>>
    inline resource_ptr(resource_ptr<E> const& rhs) {
        (*this) = rhs;
    }

    // converting move constructor, this transfers the reference
    template<typename E, typename = is_supported_t<E>>
    inline resource_ptr(resource_ptr<E>&& rhs) noexcept
        : mRef(std::exchange(rhs.mRef, nullptr)) {}

    // move operator
    inline resource_ptr<D>& operator=(resource_ptr<D> && rhs) noexcept {
        std::swap(mRef, rhs.mRef);
        return *this;
    }

    // converting move operator. The temporary releases the reference we currently hold, which is
    // also needed when both sides reference the same object.
    template<typename E, typename = is_supported_t<E>>
    inline resource_ptr<D>& operator=(resource_ptr<E>&& rhs) noexcept {
        resource_ptr<D> tmp(std::move(rhs));
        std::swap(mRef, tmp.mRef);
        return *this;
    }

    inline resource_ptr<D>& operator=(resource_ptr<D> const& rhs) {
        if (mRef == rhs.mRef) {
            return *this;
        }
        if (mRef) {
            mRef->dec();
        }
        mRef = rhs.mRef;
        if (mRef) {
            mRef->inc();
        }
        return *this;
    }

    template<typename E, typename = is_supported_t<E>>
    inline resource_ptr<D>& operator=(resource_ptr<E> const& rhs) {
        if (mRef == rhs.mRef) {
            return *this;
        }
        if (mRef) {
            mRef->dec();
        }
        mRef = rhs.mRef;
        if (mRef) {
            mRef->inc();
        }
        return *this;
    }

    inline bool operator==(resource_ptr<D> const& other) const {
        return id() == other.id() && type() == other.type();
    }

    inline bool operator!=(resource_ptr<D> const& other) const {
        return !((*this) == other);
    }

    inline explicit operator bool() const {
        return bool(mRef);
    }

    inline D* operator->() {
        return get();
    }

    inline D const* operator->() const {
        return get();
    }

    inline HandleId id() const {
        if (mRef) {
            return mRef->id;
        }
        return HandleBase::nullid;
    }

    inline D* get() const {
        assert_invariant(mRef);
        return mRef;
    }

private:
    // inc() and dec() For tracking ref-count with respect to create/destroy backend APIs. They can
    // only be used from VulkanDriver.
    inline void dec() {
        assert_invariant(mRef);
        assert_invariant(!mRef->isHandleConsideredDestroyed());
        mRef->setHandleConsiderDestroyed();
        mRef->dec();
    }

    inline void inc() {
        assert_invariant(mRef);
        mRef->inc();
    }

    inline ResourceType type() const {
        if (mRef) {
            return mRef->restype;
        }
        return ResourceType::UNDEFINED_TYPE;
    }

    static void checkNotDestroyed(D const* ptr) {
        FILAMENT_CHECK_PRECONDITION(!ptr->isHandleConsideredDestroyed())
                << "Handle id=" << ptr->id << " (" << getTypeStr(ptr->restype)
                << ") is being used after it has been freed";
    }

    resource_ptr(D* ref)
        : mRef(ref) {
        if (mRef) {
            mRef->inc();
        }
    }

    D* mRef = nullptr;

    // Allow generic structures to hold resources of different types.  For example,
    //    std::vector<fvkmemory::Resource> resources;
    template<typename E>
    friend struct resource_ptr;

    // This enables access to resource_ptr's private inc() and dec() methods.
    friend class filament::backend::VulkanDriver;
};

} // namespace fvkmemory

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKAN_MEMORY_RESOURCEPOINTER_H
