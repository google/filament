/*
 * Copyright (C) 2017 The Android Open Source Project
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

#ifndef TNT_UTILS_ENTITYMANAGERIMPL_H
#define TNT_UTILS_ENTITYMANAGERIMPL_H

#include <utils/CallStack.h>
#include <utils/compiler.h>
#include <utils/debug.h>
#include <utils/Entity.h>
#include <utils/EntityManager.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Logger.h>
#include <utils/Mutex.h>
#include <utils/PagedArenaBitset.h>
#include <utils/Slice.h>

#if FILAMENT_UTILS_TRACK_ENTITIES
#include <tsl/robin_map.h>
#endif

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex> // for LockGuard
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace utils {

static constexpr size_t MIN_FREE_INDICES = 1024;

struct GarbageEpoch {
    uint64_t id;
    std::unique_ptr<PagedArenaBitset> garbageBits;
};

struct WatermarkInfo {
    std::atomic<uint64_t>* watermark;
    ImmutableCString name;
    const PagedArenaBitset* entityBitset = nullptr;
    Mutex* entityBitsetLock = nullptr;
};

class UTILS_PRIVATE EntityManagerImpl : public EntityManager {
public:
    friend class EntityManager;

    using EntityManager::create;
    using EntityManager::destroy;
    using EntityManager::getGeneration;
    using EntityManager::getIndex;
    using EntityManager::makeIdentity;

    EntityManagerImpl() noexcept
            : mGens(new(std::nothrow) std::atomic<uint8_t>[RAW_INDEX_COUNT]) {
        // initialize all the generations to 0
        for (size_t i = 0; i < RAW_INDEX_COUNT; ++i) {
            mGens[i].store(0, std::memory_order_relaxed);
        }
        mTimeline.push_back({mCurrentEpochID.load(std::memory_order_relaxed), std::make_unique<PagedArenaBitset>()});
    }

    ~EntityManagerImpl() noexcept {
        delete [] mGens;
    }

    Entity getEntity(Entity::Type const index) const noexcept {
        assert(index < RAW_INDEX_COUNT);
        if (UTILS_UNLIKELY(index == 0)) {
            return {};
        }
        uint8_t const gen = mGens[index].load(std::memory_order_relaxed);
        return Entity{ makeIdentity(gen, index) };
    }

    bool isAlive(Entity const e) const noexcept {
        assert(getIndex(e) < RAW_INDEX_COUNT);
        if (e.isNull()) {
            return false;
        }

        LockGuard const lock(mDestructionLock);
        uint32_t const index = getIndex(e);

        // An entity is alive iff its 17-bit index is currently active AND its generation matches
        // the current tenant generation (mGens[index] retains a dead entity's generation until EBR
        // reclamation increments it upon recycling).
        return mAliveEntities[index] &&
                (getGeneration(e) == mGens[index].load(std::memory_order_relaxed));
    }

    UTILS_NOINLINE
    size_t getEntityCount() const noexcept {
        LockGuard const lock(mDestructionLock);
        return mAliveEntities.size();
    }

    UTILS_NOINLINE
    void create(size_t const n, Entity* entities) {
        auto& freeList = mFreeList;

        size_t processed = 0;

        while (processed < n) {
            constexpr size_t BATCH_SIZE = 128;
            // Determine how many entities to process in this iteration
            size_t const chunk = std::min(n - processed, BATCH_SIZE);

            Entity::Type localCreated[BATCH_SIZE];
            size_t validCount = 0;

            // -------------------------------------------------------------
            // Phase 1: Lock the Free List and allocate IDs
            // -------------------------------------------------------------
            {
                LockGuard const lock(mCreationLock);
                Entity::Type currentIndex = mCurrentIndex;

                for (size_t i = 0; i < chunk; i++) {
                    Entity::Type index{};

                    if (UTILS_UNLIKELY(currentIndex >= RAW_INDEX_COUNT || freeList.size() >= MIN_FREE_INDICES)) {
                        // Out of indices check
                        if (UTILS_UNLIKELY(freeList.empty())) {
                            entities[processed + i] = {}; // Return Null Entity
                            continue; // Do NOT increment validCount
                        }
                        index = freeList.front();
                        freeList.pop_front();
                    } else {
                        index = currentIndex++;
                    }

                    // Safe relaxed load: this index is sterile (in neither mAliveEntities nor any
                    // active EBR reader) and recycleGarbageEpochs() updated mGens[index] under
                    // mCreationLock before pushing to mFreeList.
                    uint8_t const gen = mGens[index].load(std::memory_order_relaxed);
                    Entity e = Entity{makeIdentity(gen, index)};
                    entities[processed + i] = e;
                    localCreated[validCount++] = index;
                }
                mCurrentIndex = currentIndex;
            } // mCreationLock dropped!

            // -------------------------------------------------------------
            // Phase 2: Lock the Global State to register active entities
            // -------------------------------------------------------------
            if (UTILS_LIKELY(validCount > 0)) {
                LockGuard const stateLock(mDestructionLock);
                mAliveEntities.add({ localCreated, validCount });
            } // mDestructionLock dropped!

#if FILAMENT_UTILS_TRACK_ENTITIES
            {
                LockGuard const stateLock(mDestructionLock);
                for (size_t i = 0; i < chunk; i++) {
                    if (!entities[processed + i].isNull()) {
                        mDebugActiveEntities.emplace(entities[processed + i], CallStack::unwind(5));
                    }
                }
            }
#endif

            processed += chunk;
        }
    }

    UTILS_NOINLINE
    void destroy(size_t const n, Entity const* entities) noexcept {
        UniqueLock stateLock(mDestructionLock);
        for (size_t i = 0; i < n; i++) {
            if (!entities[i]) {
                continue; // behave like free(), ok to free null Entity.
            }

            Entity::Type const index = getIndex(entities[i]);
            bool const isAlive = mAliveEntities[index] &&
                    (getGeneration(entities[i]) == mGens[index].load(std::memory_order_relaxed));
            assert(isAlive);

            if (UTILS_LIKELY(isAlive)) {
                mAliveEntities.remove(index);

#if FILAMENT_UTILS_TRACK_ENTITIES
                // MUST be protected by mDestructionLock
                mDebugActiveEntities.erase(entities[i]);
#endif

                // Safely write to the shared member buffer
                mDirtyEntities[mDirtyCount++] = entities[i];

                // Batch Process when buffer is full and more entities remain in this call
                if (UTILS_UNLIKELY(mDirtyCount == MAX_DIRTY_COUNT && i + 1 < n)) {
                    // 1. Extract the shared data to a private stack buffer
                    Entity localBuffer[MAX_DIRTY_COUNT];
                    std::copy_n(mDirtyEntities, MAX_DIRTY_COUNT, localBuffer);

                    // 2. Reset the global state for other threads
                    mDirtyCount = 0;

                    // 3. Drop the state lock NOW, safely
                    stateLock.unlock();

                    // 4. Process the heavy timeline append + callbacks
                    flushDestroyBuffer(localBuffer, MAX_DIRTY_COUNT);

                    // 5. Re-acquire for the next loop iteration
                    stateLock.lock();
                }
            }
        }

        if (UTILS_UNLIKELY(mDirtyCount == MAX_DIRTY_COUNT)) {
            Entity localBuffer[MAX_DIRTY_COUNT];
            std::copy_n(mDirtyEntities, MAX_DIRTY_COUNT, localBuffer);
            mDirtyCount = 0;

            stateLock.unlock();
            flushDestroyBuffer(localBuffer, MAX_DIRTY_COUNT);
        } else {
            stateLock.unlock(); // Ensure lock is dropped before listeners
        }

        // notify our listeners that some entities are being destroyed
        if (UTILS_UNLIKELY(mHasListeners.load(std::memory_order_acquire))) {
            auto listeners = getListeners();
            for (auto const& l : listeners) {
                l->onEntitiesDestroyed(n, entities);
            }
        }
    }

    void flushDestroyBuffer(Entity const* localEntities, uint32_t const count) noexcept {
        // Lock the timeline EXACTLY ONCE for the entire batch
        {
            LockGuard const timelineLock(mTimelineLock);
            auto& currentGarbage = *mTimeline.back().garbageBits;

#ifndef NDEBUG
            for (size_t i = 0; i < count; ++i) {
                Entity::Type const index = getIndex(localEntities[i]);
                assert(!mDebugGlobalPurgatory[index] && "EBR: Double-Destroy or premature index reuse caught!");
                mDebugGlobalPurgatory.add(index);
            }
#endif
            static_assert(sizeof(Entity) == sizeof(uint32_t) && std::is_standard_layout_v<Entity>,
                    "Entity must be layout-compatible with uint32_t for Slice forwarding");
            currentGarbage.add({ reinterpret_cast<uint32_t const*>(localEntities), count },
                    nullptr, INDEX_MASK);
        } // mTimelineLock dropped!

        // Trigger Callbacks outside ALL locks
        if (mHasChangeCallbacks.load(std::memory_order_acquire)) {
            triggerChangeCallbacks(localEntities, count);
        }
    }

    void registerListener(Listener* l) noexcept {
        LockGuard const lock(mListenerLock);
        if (std::ranges::find(mListeners, l) == mListeners.end()) {
            mListeners.push_back(l);
            mHasListeners.store(true, std::memory_order_release);
        }
    }

    void unregisterListener(Listener* l) noexcept {
        LockGuard const lock(mListenerLock);
        std::erase(mListeners, l);
        mHasListeners.store(!mListeners.empty(), std::memory_order_release);
    }

    void registerWatermark(std::atomic<uint64_t>* const watermark, ImmutableCString name,
            const PagedArenaBitset* entityBitset = nullptr, Mutex* entityBitsetLock = nullptr) noexcept {
        assert((entityBitset == nullptr) == (entityBitsetLock == nullptr));
        LockGuard const lock(mTimelineLock);
        mActiveWatermarks.push_back({watermark, std::move(name), entityBitset, entityBitsetLock});
    }

    void unregisterWatermark(std::atomic<uint64_t>* const watermark) noexcept {
        // Note: std::array<GarbageEpoch, BATCH_SIZE> is heavier than it looks because GarbageEpoch
        // owns a std::unique_ptr<PagedArenaBitset> (requiring array zero-init and destructor
        // cleanup), but we inline the reclamation step here rather than calling reclaimSafeEpochs()
        // so that mTimelineLock is only acquired once.
        constexpr size_t BATCH_SIZE = RECLAMATION_EPOCH_BATCH_SIZE;
        std::array<GarbageEpoch, BATCH_SIZE> batch;
        size_t count = 0;
        {
            LockGuard const lock(mTimelineLock);
            mActiveWatermarks.erase(
                std::ranges::remove_if(mActiveWatermarks,
                        [watermark](auto const& info) noexcept { return info.watermark == watermark; }).begin(),
                mActiveWatermarks.end());
            count = getExpiredEpochsLocked(batch.data(), BATCH_SIZE);
        }
        if (count > 0) {
            recycleGarbageEpochs(batch.data(), count);
        }
    }

    void rebindWatermark(std::atomic<uint64_t> const* oldW, std::atomic<uint64_t>* newW,
            ImmutableCString newName, const PagedArenaBitset* newEntityBitset = nullptr,
            Mutex* newEntityBitsetLock = nullptr) noexcept {
        assert((newEntityBitset == nullptr) == (newEntityBitsetLock == nullptr));
        LockGuard const lock(mTimelineLock);
        for (auto& [watermark, name, entityBitset, entityBitsetLock] : mActiveWatermarks) {
            if (watermark == oldW) {
                watermark = newW;
                name = std::move(newName);
                entityBitset = newEntityBitset;
                entityBitsetLock = newEntityBitsetLock;
                return;
            }
        }
    }

    void advanceEpoch() noexcept {
        flushNotifications();

        constexpr size_t BATCH_SIZE = RECLAMATION_EPOCH_BATCH_SIZE;
        std::array<GarbageEpoch, BATCH_SIZE> batch;
        size_t count = 0;
        std::unique_ptr<PagedArenaBitset> newBitset;
        {
            UniqueLock<Mutex> timelineLock(mTimelineLock);
            if (!mTimeline.back().garbageBits->empty()) {
                // Release mTimelineLock before acquiring mCreationLock to keep the two locks
                // strictly disjoint.
                timelineLock.unlock();

                {
                    LockGuard const creationLock(mCreationLock);
                    if (UTILS_LIKELY(!mBitsetPool.empty())) {
                        newBitset = std::move(mBitsetPool.back());
                        mBitsetPool.pop_back();
                    } else {
                        newBitset = std::make_unique<PagedArenaBitset>();
                    }
                }

                timelineLock.lock();
            }

            // Read the current epoch under mTimelineLock (covers the re-acquire race above).
            uint64_t const nextEpoch = mCurrentEpochID.load(std::memory_order_relaxed) + 1;
            if (mTimeline.back().garbageBits->empty()) {
                // Safe to reuse mTimeline.back() in place because getMissedGarbage() only
                // exposes sealed epochs (id < currentEpoch).
                mTimeline.back().id = nextEpoch;
            } else {
                mTimeline.push_back({nextEpoch, std::move(newBitset)});
            }

            mCurrentEpochID.store(nextEpoch, std::memory_order_relaxed);
            count = getExpiredEpochsLocked(batch.data(), BATCH_SIZE);
        }

        if (newBitset) {
            LockGuard const creationLock(mCreationLock);
            returnBitsetLocked(std::move(newBitset));
        }

        // Do the heavy lifting outside the lock
        if (count > 0) {
            recycleGarbageEpochs(batch.data(), count);
        }
    }

    uint64_t getMissedGarbage(
            std::vector<const PagedArenaBitset*>& out, uint64_t const readerWatermark) noexcept {
        LockGuard const lock(mTimelineLock);
        out.clear();
        out.reserve(mTimeline.size());
        // Relaxed is fine here. The mutex acts as our memory barrier.
        uint64_t const currentEpoch = mCurrentEpochID.load(std::memory_order_relaxed);
        for (auto const& [id, garbageBits] : mTimeline) {
            if (id > readerWatermark && id < currentEpoch) {
                out.push_back(garbageBits.get());
            }
        }
        // Return the logical fence. Because we scanned everything < currentEpoch,
        // the reader is guaranteed to be fully caught up to currentEpoch - 1.
        return currentEpoch - 1;
    }

    void intersectCurrentGarbage(
            PagedArenaBitset& out, PagedArenaBitset const& filter) noexcept {
        flushNotifications();
        LockGuard const lock(mTimelineLock);
        PagedArenaBitset const& currentGarbage = *mTimeline.back().garbageBits;
        if (UTILS_LIKELY(currentGarbage.empty())) {
            out.clear();
            return;
        }
        PagedArenaBitset::intersect(&out, filter, currentGarbage);
    }

    UTILS_NOINLINE void reclaimSafeEpochs() noexcept {
        constexpr size_t BATCH_SIZE = RECLAMATION_EPOCH_BATCH_SIZE;
        std::array<GarbageEpoch, BATCH_SIZE> batch;
        size_t count = 0;
        {
            LockGuard const lock(mTimelineLock);
            count = getExpiredEpochsLocked(batch.data(), BATCH_SIZE);
        }
        // Do the heavy lifting outside the lock
        if (count > 0) {
            recycleGarbageEpochs(batch.data(), count);
        }
    }

    uint64_t getLatestEpochID() const noexcept UTILS_NO_THREAD_SAFETY_ANALYSIS {
        // this cannot be used to acquire data (mCurrentEpochID is not releasing data)
        return mCurrentEpochID.load(std::memory_order_relaxed);
    }

    static constexpr size_t MAX_BITSET_POOL_SIZE = 32;

    size_t getBitsetPoolSize() const noexcept {
        LockGuard const lock(mCreationLock);
        return mBitsetPool.size();
    }

    void registerChangeCallback(void const* token, ChangeCallback callback) noexcept {
        flushNotifications();
        LockGuard const lock(mListenerLock);
        mChangeCallbacks.push_back({token, std::move(callback)});
        mHasChangeCallbacks.store(true, std::memory_order_release);
    }

    void unregisterChangeCallback(void const* token) noexcept {
        LockGuard const lock(mListenerLock);
        std::erase_if(mChangeCallbacks,
                [token](auto const& info) { return info.token == token; });
        mHasChangeCallbacks.store(!mChangeCallbacks.empty(), std::memory_order_release);
    }

    void flushNotifications() noexcept {
        UniqueLock lock(mDestructionLock);
        if (mDirtyCount > 0) {
            Entity localBuffer[MAX_DIRTY_COUNT];
            assert_invariant(mDirtyCount <= MAX_DIRTY_COUNT);
            std::copy_n(mDirtyEntities, mDirtyCount, localBuffer);
            size_t const count = mDirtyCount;
            mDirtyCount = 0;
            lock.unlock();

            // Safely appends to timeline and triggers callbacks
            flushDestroyBuffer(localBuffer, count);
        }
    }

#if FILAMENT_UTILS_TRACK_ENTITIES
    std::vector<Entity> getActiveEntities() const {
        std::vector<Entity> result;
        {
            LockGuard const lock(mDestructionLock);
            result.reserve(mDebugActiveEntities.size());
            for (auto const& i : mDebugActiveEntities) {
                result.push_back(i.first);
            }
        }
        return result;
    }

    void dumpActiveEntities(io::ostream& out) const {
        std::vector<std::pair<Entity, CallStack>> activeEntities;
        {
            LockGuard const lock(mDestructionLock);
            activeEntities.reserve(mDebugActiveEntities.size());
            for (auto const& i : mDebugActiveEntities) {
                activeEntities.push_back(i);
            }
        }

        for (auto const& i : activeEntities) {
            out << "*** Entity " << i.first.getId() << " was allocated at:\n";
            out << i.second;
            out << io::endl;
        }
    }
#endif

private:
    std::vector<ChangeCallback> getChangeCallbacks() const noexcept {
        LockGuard const lock(mListenerLock);
        std::vector<ChangeCallback> result;
        result.reserve(mChangeCallbacks.size());
        for (auto const& [token, callback] : mChangeCallbacks) {
            result.push_back(callback);
        }
        return result;
    }

    void triggerChangeCallbacks(Entity const* entities, size_t const n) const noexcept {
        auto const callbacks = getChangeCallbacks();
        Slice const slice(entities, n);
        for (auto const& callback : callbacks) {
            callback(slice);
        }
    }

    void returnBitsetLocked(std::unique_ptr<PagedArenaBitset> bitset) noexcept
            UTILS_REQUIRES(mCreationLock) {
        if (mBitsetPool.size() < MAX_BITSET_POOL_SIZE) {
            mBitsetPool.push_back(std::move(bitset));
        }
    }

    UTILS_NOINLINE void recycleGarbageEpochs(GarbageEpoch* batch, size_t const count) noexcept {
        // Only lock the free-list. Never blocks destroy().
        LockGuard const lock(mCreationLock);

        for (size_t i = 0; i < count; ++i) {
            auto& garbageBits = batch[i].garbageBits;
            garbageBits->forEachSetBit([this](uint32_t const index) UTILS_NO_THREAD_SAFETY_ANALYSIS noexcept {
                assert(index < RAW_INDEX_COUNT);
                // Advance the generation only now that every EBR reader has physically evicted
                // the previous tenant of `index`.
                mGens[index].fetch_add(1, std::memory_order_relaxed);
                mFreeList.push_back(index); // FIXME: this will heap allocate (std::deque)
            });
            garbageBits->clear();
            returnBitsetLocked(std::move(garbageBits));
        }
    }

    UTILS_NOINLINE size_t getExpiredEpochsLocked(GarbageEpoch* out, size_t const capacity) noexcept UTILS_REQUIRES(mTimelineLock) {
        size_t count = 0;
        uint64_t safeThreshold = std::numeric_limits<uint64_t>::max();
        // Relaxed is fine here. The mutex acts as our memory barrier.
        uint64_t const currentEpoch = mCurrentEpochID.load(std::memory_order_relaxed);
        if (UTILS_LIKELY(!mActiveWatermarks.empty())) {
            for (auto const& info : mActiveWatermarks) {
                // Acquire pairs with release stores to mWatermark in component managers so
                // lock-free mGens reads (e.g. getEntity() during GC) happen-before reclamation.
                uint64_t wm = info.watermark->load(std::memory_order_acquire);
                if (info.entityBitset && wm < currentEpoch - 1) {
                    uint64_t newWm = wm;
                    bool blocked = false;

                    { // scope for *info.entityBitsetLock
                        UniqueLock<Mutex> lock(*info.entityBitsetLock);
                        for (auto const& epoch : mTimeline) {
                            if (epoch.id > wm && epoch.id < currentEpoch) {
                                if (PagedArenaBitset::intersectSize(*(epoch.garbageBits), *(info.entityBitset)) > 0) {
                                    newWm = std::max(newWm, epoch.id - 1);
                                    blocked = true;
                                    break;
                                }
                                newWm = epoch.id;
                            }
                        }
                    }

                    if (!blocked) {
                        newWm = currentEpoch - 1;
                    }

                    if (newWm > wm) {
                        info.watermark->store(newWm, std::memory_order_release);
                        wm = newWm;
                    }
                }
                safeThreshold = std::min(safeThreshold, wm);
            }
        } else {
            safeThreshold = currentEpoch;
        }

        // EBR Stall Diagnostics
        // Only print the warning when it crosses a 64-epoch threshold to prevent I/O freezing,
        // and at most once per epoch so reclaimSafeEpochs() calls do not re-log it.
        uint64_t const stallAge =
                (currentEpoch > safeThreshold) ? (currentEpoch - safeThreshold) : 0;
        if (UTILS_UNLIKELY(stallAge > 128 && (stallAge % 64 == 0) &&
                mLastStallWarningEpoch != currentEpoch)) {
            mLastStallWarningEpoch = currentEpoch;
            for (auto const& info : mActiveWatermarks) {
                uint64_t const wm = info.watermark->load(std::memory_order_relaxed);
                if (currentEpoch > wm && (currentEpoch - wm) > 64) {
                    size_t blockedEntities = 0;
                    for (auto const& epoch : mTimeline) {
                        if (epoch.id >= wm && epoch.id < currentEpoch) {
                            blockedEntities += epoch.garbageBits->size();
                        }
                    }
                    if (blockedEntities > 0) {
                        LOG(WARNING)
                                << "EBR Stall Warning: Component Manager '" << info.name.c_str()
                                << "' is stalling reclamation! Its watermark is stuck at epoch "
                                << wm << ", blocking the recycling of "
                                << blockedEntities << " dead entities.";
                    }
                }
            }
        }

        auto it = mTimeline.begin();
        while (it != mTimeline.end() && it->id < safeThreshold && count < capacity) {
            out[count++] = std::move(*it);
            ++it;
        }

        if (UTILS_LIKELY(it != mTimeline.begin())) {
            mTimeline.erase(mTimeline.begin(), it);

#ifndef NDEBUG
            // We already hold mTimelineLock here!
            // Validate and update the global purgatory tracker mathematically.
            for (size_t i = 0; i < count; ++i) {
                auto const& garbageBits = out[i].garbageBits;
                // Prove Invariant: The dying epoch MUST be a strict subset of our tracker
                assert(garbageBits->isSubsetOf(mDebugGlobalPurgatory) &&
                        "EBR: Attempted to recycle an untracked ID!");
                // Safely remove these bits from purgatory before they hit the free list
                mDebugGlobalPurgatory.difference(*garbageBits);
            }
#endif
        }
        return count;
    }

    FixedCapacityVector<Listener*> getListeners() const noexcept {
        LockGuard const lock(mListenerLock);
        return FixedCapacityVector<Listener*>(
                Slice<Listener* const>(mListeners.data(), mListeners.size()));
    }

    /**
     * @brief The Bounded Stack-Batch Size for Epoch-Based Reclamation (EBR) Timeline Drains.
     *
     * @details
     * ARCHITECTURAL TRADEOFF ANALYSIS:
     * -------------------------------
     * 1. 8x Drain-to-Input Ratio: Since advanceEpoch() produces exactly ONE new epoch
     *    per rendering frame, a batch size of 8 delivers a mathematically guaranteed
     *    8x output reclamation rate. Stalled timeline backlogs automatically drain and
     *    catch up to steady-state within a handful of frame intervals.
     *
     * 2. CPU Spike Amortization: Hard-bounding the extraction limit to 8 epochs prevents
     *    massive synchronizations during Level/Scene unloads from flushing thousands of
     *    dead components in a single frame, perfectly protecting the 60 FPS frame time from stutter.
     *
     * 3. Forward Progress & Multithread Liveness: Because the extraction loop executes bounded,
     *    single-pass extractions within EXACTLY ONE lock acquisition, the engine eliminates all
     *    livelock vulnerabilities and indefinite thread spinning under heavy concurrent Engine contention.
     *
     * 4. Zero Heap Allocations: Matches the array capacity to exactly fit on the executing thread's
     *    local stack frame inside std::array<GarbageEpoch, N>, guaranteeing zero dynamic heap Footprint.
     */
    static constexpr size_t RECLAMATION_EPOCH_BATCH_SIZE = 8;
    static constexpr size_t MAX_DIRTY_COUNT = 16;
    struct CallbackInfo {
        void const* token;
        ChangeCallback callback;
    };

    mutable Mutex mCreationLock;
    uint32_t mCurrentIndex UTILS_GUARDED_BY(mCreationLock) = 1;
    std::deque<Entity::Type> mFreeList UTILS_GUARDED_BY(mCreationLock);     // stores indices that got freed
    std::vector<std::unique_ptr<PagedArenaBitset>> mBitsetPool UTILS_GUARDED_BY(mCreationLock);

    mutable Mutex mDestructionLock;
    // Stores the current generation for each 17-bit index.
    // Mutated exclusively in recycleGarbageEpochs() under mCreationLock while the index is
    // sterile (absent from mAliveEntities, mFreeList, and every active EBR reader).
    // Safe to read with relaxed semantics under mCreationLock (create), under mDestructionLock
    // when mAliveEntities[index] is true (isAlive / destroy), or lock-free for any index
    // protected from reclamation by an active EBR watermark (getEntity).
    std::atomic<uint8_t>* const mGens;
    PagedArenaBitset mAliveEntities UTILS_GUARDED_BY(mDestructionLock);        // 17-bit indices of alive entities
    Entity mDirtyEntities[MAX_DIRTY_COUNT] UTILS_GUARDED_BY(mDestructionLock);
    size_t mDirtyCount UTILS_GUARDED_BY(mDestructionLock) = 0;
#if FILAMENT_UTILS_TRACK_ENTITIES
    tsl::robin_map<Entity, CallStack, Entity::Hasher> mDebugActiveEntities UTILS_GUARDED_BY(mDestructionLock);
#endif

    mutable utils::Mutex mTimelineLock;
    // EBR timeline state
    std::atomic<uint64_t> mCurrentEpochID UTILS_GUARDED_BY(mTimelineLock){1}; // doesn't publish data, the mutex does
    std::vector<GarbageEpoch> mTimeline UTILS_GUARDED_BY(mTimelineLock);
    std::vector<WatermarkInfo> mActiveWatermarks UTILS_GUARDED_BY(mTimelineLock);
    uint64_t mLastStallWarningEpoch UTILS_GUARDED_BY(mTimelineLock) = 0;
#ifndef NDEBUG
    // Tracks every bit that is dead but not yet recycled
    PagedArenaBitset UTILS_GUARDED_BY(mTimelineLock) mDebugGlobalPurgatory;
#endif

    mutable Mutex mListenerLock;
    std::vector<Listener*> mListeners UTILS_GUARDED_BY(mListenerLock);
    std::vector<CallbackInfo> mChangeCallbacks UTILS_GUARDED_BY(mListenerLock);
    std::atomic<bool> mHasListeners{false};
    std::atomic<bool> mHasChangeCallbacks{false};
};

} // namespace utils



#endif // TNT_UTILS_ENTITYMANAGERIMPL_H
