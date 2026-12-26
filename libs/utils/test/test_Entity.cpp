/*
 * Copyright (C) 2015 The Android Open Source Project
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

#include "../src/EntityManagerImpl.h"

#include <utils/NameComponentManager.h>

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <thread>

using namespace utils;
template<typename T>
class TestManagerBase : public SingleInstanceComponentManager<T> {
public:
    explicit TestManagerBase(EntityManager& em) noexcept
            : SingleInstanceComponentManager<T>(em, "TestManager", false) {}

    PagedArenaBitset const& getEntities() const noexcept { return this->mEntities; }
    PagedArenaBitset const& getPendingDestruction() const noexcept {
        return this->mPendingDestruction;
    }

    using SingleInstanceComponentManager<T>::gc;

    void removeComponents(Entity const* entities, size_t const count) noexcept {
        for (size_t i = 0; i < count; ++i) {
            SingleInstanceComponentManager<T>::removeComponent(entities[i]);
        }
    }
};

TEST(EntityTest, Simple) {

    EntityManagerImpl em;
    Entity entities[16];


    // check that uninitialized Entities behave properly.
    // they're all the "null" Entity and they're not alive.
    for (auto const& e: entities) {
        EXPECT_TRUE(e.isNull());
        EXPECT_FALSE(em.isAlive(e));
    }

    em.create(16, entities);

    // after creation, check that all Entities are NOT the null entity
    // and are not alive.
    for (auto const& e: entities) {
        EXPECT_FALSE(e.isNull());
        EXPECT_TRUE(em.isAlive(e));
    }

    for (size_t i = 0; i < 16; i++) {
        auto& e = entities[i];
        EXPECT_EQ(EntityManagerImpl::makeIdentity(0, i + 1), e.getId());
    }


    // after destruction, check that the destroyed entities are still NOT the null Entity
    // but are now dead (not alive).
    em.destroy(8, entities);
    for (size_t i = 0; i < 8; i++) {
        auto& e = entities[i];
        EXPECT_FALSE(e.isNull());
        EXPECT_FALSE(em.isAlive(e));
    }

    // and make sure the ones that were not deleted, didn't change state
    for (size_t i = 8; i < 16; i++) {
        auto& e = entities[i];
        EXPECT_FALSE(e.isNull());
        EXPECT_TRUE(em.isAlive(e));
    }

    // make sure that allocating more entities doesn't reuse old indices
    Entity more[8];
    em.create(8, more);
    for (size_t i = 0; i < 8; i++) {
        auto& e = entities[i];
        // make sure the new ones are valid/alive
        EXPECT_FALSE(more[i].isNull());
        EXPECT_TRUE(em.isAlive(more[i]));
        // make sure they're different from the ones we already have
        // (we do that by checking they're all bigger than the last entity we created)
        EXPECT_GT(more[i].getId(), entities[15].getId());
    }
    em.destroy(8, more);
}

TEST(EntityTest, Free) {
    EntityManagerImpl em;
    Entity entities[1024];
    em.create(1024, entities);
    em.destroy(1024, entities);
    em.advanceEpoch();

    // now we have 1024 entities in the free list, we're going to start reusing them
    // using a new generation

    Entity e = em.create();
    // generation=1, index=1
    EXPECT_EQ(EntityManagerImpl::makeIdentity(1, 1), e.getId());
}

TEST(EntityTest, Lots) {
    EntityManagerImpl em;
    std::unique_ptr<Entity[]> entities(new Entity[EntityManager::getMaxEntityCount()]);
    size_t n = EntityManager::getMaxEntityCount();
    em.create(n, entities.get());

    // we can't allocate a new one at this point
    Entity e = em.create();
    EXPECT_TRUE(e.isNull());

    // see that we can free and allocate
    em.destroy(entities[0]);
    em.advanceEpoch();
    e = em.create();
    EXPECT_FALSE(e.isNull());
    EXPECT_TRUE(em.isAlive(e));
    EXPECT_NE(e.getId(), entities[0].getId());
    entities[0] = e;

    // and that we're stuck again
    e = em.create();
    EXPECT_TRUE(e.isNull());

    // and free everything
    em.destroy(n, entities.get());
    em.advanceEpoch();
    for (size_t i = 0; i < EntityManager::getMaxEntityCount(); i++) {
        EXPECT_FALSE(em.isAlive(entities[i]));
    }

    // at this point, we should be getting indices from the free-list exclusively
}


TEST(EntityTest, NameComponent) {

    EntityManagerImpl em;
    NameComponentManager cm(em);

    Entity entities[8];
    em.create(8, entities);

    cm.addComponent(entities[0]);
    EXPECT_TRUE(cm.hasComponent(entities[0]));

    cm.addComponent(entities[1]);
    EXPECT_TRUE(cm.hasComponent(entities[0]));
    EXPECT_TRUE(cm.hasComponent(entities[1]));


    auto i0 = cm.getInstance(entities[0]);
    EXPECT_EQ(1, i0.asValue());

    auto i1 = cm.getInstance(entities[1]);
    EXPECT_EQ(2, i1.asValue());

    auto i2 = cm.getInstance(entities[2]);
    EXPECT_EQ(0, i2.asValue());

    cm.setName(i0, "i0");
    EXPECT_STREQ("i0", cm.getName(i0));

    cm.setName(i1, "i1");
    EXPECT_STREQ("i0", cm.getName(i0));
    EXPECT_STREQ("i1", cm.getName(i1));

    cm.removeComponent(entities[0]);

    i0 = cm.getInstance(entities[0]);
    EXPECT_EQ(0, i0.asValue());
    i1 = cm.getInstance(entities[1]);
    EXPECT_EQ(1, i1.asValue());
    i2 = cm.getInstance(entities[2]);
    EXPECT_EQ(0, i2.asValue());

    EXPECT_STREQ("i1", cm.getName(i1));

    em.destroy(8, entities);
    em.advanceEpoch();

    cm.gc();
    EXPECT_FALSE(cm.hasComponent(entities[1]));
}

TEST(EntityTest, Callback) {
    EntityManagerImpl em;
    Entity entities[20];
    em.create(20, entities);

    std::vector<Entity> notifiedEntities;
    auto callback = [&](Slice<const Entity> slice) {
        for (auto e: slice) {
            notifiedEntities.push_back(e);
        }
    };

    em.registerChangeCallback(&em, std::move(callback));

    // Test small batch (<= 16)
    em.destroy(10, entities);
    em.flushNotifications();
    EXPECT_EQ(notifiedEntities.size(), 10);
    for (int i = 0; i < 10; ++i) {
        EXPECT_EQ(notifiedEntities[i], entities[i]);
    }

    notifiedEntities.clear();

    // Test large batch (> 16)
    Entity largeBatch[17];
    em.create(17, largeBatch);
    em.destroy(17, largeBatch);
    em.flushNotifications();
    EXPECT_EQ(notifiedEntities.size(), 17);
    for (int i = 0; i < 17; ++i) {
        EXPECT_EQ(notifiedEntities[i], largeBatch[i]);
    }

    em.unregisterChangeCallback(&em);

    // Cleanup remaining
    em.destroy(10, entities + 10);
}

TEST(EntityTest, EpochBasedReclamation) {
    auto& em = static_cast<EntityManagerImpl&>(EntityManager::get());

    struct DummyComponent {
        float x;
    };

    struct TestComponentManager : public SingleInstanceComponentManager<DummyComponent> {
        explicit TestComponentManager(EntityManager& em) noexcept
                : SingleInstanceComponentManager<DummyComponent>(em, "TestComponentManager") {}
        using SingleInstanceComponentManager::gc;
    };

    TestComponentManager cm(em);

    constexpr size_t NUM_ENTITIES = 1024;
    std::vector<Entity> entities(NUM_ENTITIES);
    em.create(NUM_ENTITIES, entities.data());

    for (auto e: entities) {
        cm.addComponent(e);
    }

    em.advanceEpoch();

    for (auto e: entities) {
        em.destroy(e);
    }

    em.advanceEpoch();

    cm.gc(&cm, &TestComponentManager::removeComponent);

    for (auto e: entities) {
        EXPECT_FALSE(cm.hasComponent(e));
    }

    cm.suspend();

    em.reclaimSafeEpochs();

    Entity reused = em.create();
    EXPECT_EQ(EntityManagerImpl::getIndex(reused), 1);

    // Cleanup
    em.destroy(reused);
}

TEST(EntityTest, EntityManager_DoubleDestroyIsSafelyIgnored) {
    EntityManagerImpl em;
    Entity A = em.create();

    em.destroy(A);
    EXPECT_FALSE(em.isAlive(A));

#if !defined(NDEBUG) && defined(GTEST_HAS_DEATH_TEST)
    // Under Debug, the second destroy triggers an assertion failure (death test)
    EXPECT_DEATH(em.destroy(A), ".*");
#else
    // Under Release, the second destroy is silently and safely ignored
    em.destroy(A);
    em.advanceEpoch();
    em.reclaimSafeEpochs();

    // Allocate again: expects a fresh Index 2 (Generation 0) due to MIN_FREE_INDICES threshold
    Entity B = em.create();
    EXPECT_EQ(EntityManagerImpl::getIndex(B), 2);
    EXPECT_EQ(EntityManagerImpl::getGeneration(B), 0);
    em.destroy(B);
#endif
}

TEST(EntityTest, EntityManager_EBR_DelaysRecyclingUntilSafe) {
    EntityManagerImpl em;
    std::atomic<uint64_t> w1{ 1 };
    em.registerWatermark(&w1, "DummyWatermark");

    constexpr size_t NUM = 1024;
    std::vector<Entity> A(NUM);
    em.create(NUM, A.data());

    for (size_t i = 0; i < NUM; ++i) {
        EXPECT_EQ(EntityManagerImpl::getIndex(A[i]), i + 1);
    }

    em.destroy(NUM, A.data());
    em.flushNotifications();
    em.advanceEpoch(); // Current epoch becomes 2, A is sealed in epoch 1

    em.reclaimSafeEpochs(); // Reclaim safe epochs. w1 is still 1, so epoch 1 is NOT safe!

    std::vector<Entity> B(NUM);
    em.create(NUM, B.data());
    // None of the new ones should be index 1, because it's held hostage!
    for (size_t i = 0; i < NUM; ++i) {
        EXPECT_NE(EntityManagerImpl::getIndex(B[i]), 1);
    }

    w1.store(2, std::memory_order_release); // Update watermark past epoch 1
    em.reclaimSafeEpochs();                 // Reclaim safe epochs. w1 is now 2, so epoch 1 is safe!

    std::vector<Entity> C(NUM);
    em.create(NUM, C.data());
    // Now index 1 should be reused with bumped generation 1!
    EXPECT_EQ(EntityManagerImpl::getIndex(C[0]), 1);
    EXPECT_EQ(EntityManagerImpl::getGeneration(C[0]), 1);

    em.unregisterWatermark(&w1);
    em.destroy(NUM, B.data());
    em.destroy(NUM, C.data());
}

TEST(EntityTest, EntityManager_ConcurrentCreateAndDestroy) {
    EntityManagerImpl em;
    constexpr size_t NUM_ENTITIES = 5000;
    std::vector<Entity> preallocated(NUM_ENTITIES);
    em.create(NUM_ENTITIES, preallocated.data());

    std::atomic<bool> active{ true };

    std::thread t1([&em, &active]() {
        std::vector<Entity> localCreated(NUM_ENTITIES);
        while (active.load(std::memory_order_relaxed)) {
            em.create(NUM_ENTITIES, localCreated.data());
            for (auto e: localCreated) {
                if (e) {
                    em.destroy(e);
                }
            }
        }
    });

    std::thread t2([&em, &preallocated, &active]() {
        while (active.load(std::memory_order_relaxed)) {
            for (size_t i = 0; i < NUM_ENTITIES; i += 10) {
                Entity localBatch[10];
                for (size_t j = 0; j < 10; ++j) {
                    localBatch[j] = preallocated[i + j];
                }
                // destroy them concurrently
                em.destroy(10, localBatch);
                // recreate them immediately to keep the slots populated
                em.create(10, &preallocated[i]);
            }
        }
    });

    std::thread t3([&em, &active]() {
        for (size_t i = 0; i < 100; ++i) {
            em.advanceEpoch();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        active.store(false, std::memory_order_relaxed);
    });

    t1.join();
    t2.join();
    t3.join();

    // Final cleanup to unblock EBR
    em.advanceEpoch();
    em.reclaimSafeEpochs();

    // Verify we can still successfully allocate
    Entity finalCheck = em.create();
    EXPECT_TRUE(finalCheck);
    em.destroy(finalCheck);
}

TEST(EntityTest, EntityManager_EBR_ConcurrentTimelineStress) {
    EntityManagerImpl em;
    std::atomic<bool> active{ true };
    std::atomic<size_t> batchesCreated{ 0 };
    std::atomic<size_t> epochsAdvanced{ 0 };
    std::atomic<size_t> reclaimsRun{ 0 };
    std::atomic<size_t> watermarkCycles{ 0 };

    // Thread 1: Generates garbage rapidly
    std::thread t1([&em, &active, &batchesCreated]() {
        std::vector<Entity> ents(128);
        while (active.load(std::memory_order_relaxed)) {
            em.create(128, ents.data());
            for (Entity const e : ents) {
                EXPECT_TRUE(em.isAlive(e));
            }
            em.destroy(128, ents.data());
            batchesCreated.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::yield();
        }
    });

    // Thread 2: Advances the timeline (Allocates from bitset pool)
    std::thread t2([&em, &active, &epochsAdvanced]() {
        while (active.load(std::memory_order_relaxed)) {
            em.advanceEpoch();
            epochsAdvanced.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::yield();
        }
    });

    // Thread 3: Reclaims safe epochs (Returns to bitset pool)
    std::thread t3([&em, &active, &reclaimsRun]() {
        while (active.load(std::memory_order_relaxed)) {
            em.reclaimSafeEpochs();
            reclaimsRun.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::yield();
        }
    });

    // Thread 4: Registers/Unregisters watermarks (Also returns to pool and moves safe threshold)
    std::thread t4([&em, &active, &watermarkCycles]() {
        std::atomic<uint64_t> watermark{ 0 };
        while (active.load(std::memory_order_relaxed)) {
            em.registerWatermark(&watermark, "StressWatermark");
            watermark.store(em.getLatestEpochID(), std::memory_order_relaxed);
            em.unregisterWatermark(&watermark);
            watermarkCycles.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::yield();
        }
    });

    // Let them hammer the pools and locks for a brief moment
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    active.store(false, std::memory_order_relaxed);

    t1.join();
    t2.join();
    t3.join();
    t4.join();

    EXPECT_GT(batchesCreated.load(), 0u);
    EXPECT_GT(epochsAdvanced.load(), 0u);
    EXPECT_GT(reclaimsRun.load(), 0u);
    EXPECT_GT(watermarkCycles.load(), 0u);

    // Final cleanup: all destroyed entities should be reclaimed once the final epoch is sealed
    em.advanceEpoch();
    em.reclaimSafeEpochs();
    EXPECT_EQ(em.getEntityCount(), 0u);
}

TEST(EntityTest, ComponentManager_ZombieSafelyMovedDuringDefragmentation) {
    EntityManagerImpl em;
    struct DummyComponent {
        int payload;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::TestManagerBase;
    };

    TestManager cm(em);
    Entity A = em.create();
    Entity B = em.create();
    Entity C = em.create();

    auto iA = cm.addComponent(A);
    auto iB = cm.addComponent(B);
    auto iC = cm.addComponent(C);

    cm.elementAt<0>(iA).payload = 100;
    cm.elementAt<0>(iB).payload = 200;
    cm.elementAt<0>(iC).payload = 300;

    // Logically destroy C. It's now a Zombie inside cm's active array!
    em.destroy(C);

    // Manually remove component A. This will trigger a swap-and-pop compaction,
    // swapping C (the last element at index 3) into C's new home at index 1!
    cm.removeComponent(A);

    // C should be swapped into index 1 (which was A's index)
    EXPECT_EQ(cm.getInstance(C), 1);
    EXPECT_EQ(cm.elementAt<0>(1).payload, 300); // C's payload should be at index 1!

    cm.suspend();
    em.destroy(A);
    em.destroy(B);
}

TEST(EntityTest, ComponentManager_CatchupGarbageRemovesDeadEntities) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::TestManagerBase;
    };

    TestManager cm(em);
    Entity A = em.create();
    cm.addComponent(A);

    EXPECT_TRUE(cm.hasComponent(A));

    em.destroy(A);
    // State hasn't been swept yet, so it's still theoretically alive in the component manager!
    EXPECT_TRUE(cm.hasComponent(A));

    em.advanceEpoch();
    // Trigger GC sweep
    cm.gc(&cm, &TestManager::removeComponent);

    // State is now cleanly caught up!
    EXPECT_FALSE(cm.hasComponent(A));

    cm.suspend();
}

TEST(EntityTest, ComponentManager_MoveSemanticsRebindWatermark) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::TestManagerBase;
    };

    TestManager M1(em);
    constexpr size_t NUM = 1024;
    std::vector<Entity> A(NUM);
    em.create(NUM, A.data());
    for (auto e: A) {
        M1.addComponent(e);
    }

    em.destroy(NUM, A.data());
    em.flushNotifications();
    em.advanceEpoch(); // A is sealed in epoch 1

    // Move construct M2 from M1. This atomically rebinds the watermark!
    TestManager M2(std::move(M1));

    em.reclaimSafeEpochs(); // Reclaim safe epochs. M2's watermark is still at 1, holding it
                            // hostage!

    std::vector<Entity> B(NUM);
    em.create(NUM, B.data());
    for (size_t i = 0; i < NUM; ++i) {
        EXPECT_NE(EntityManagerImpl::getIndex(B[i]), 1);
    }

    M2.suspend();           // Suspend M2 (unregisters watermark)
    em.reclaimSafeEpochs(); // Reclaim safe epochs again.

    std::vector<Entity> C(NUM);
    em.create(NUM, C.data());
    // Now A[0]'s index 1 should be successfully recycled!
    EXPECT_EQ(EntityManagerImpl::getIndex(C[0]), 1);

    em.destroy(NUM, B.data());
    em.destroy(NUM, C.data());
}

TEST(EntityTest, AliveEntitiesStores17BitIndicesAndReinflatesViaGetEntity) {
    EntityManagerImpl em;
    EXPECT_TRUE(em.getEntity(0).isNull());

    std::atomic<uint64_t> pinWatermark{ 0 };
    em.registerWatermark(&pinWatermark, "PinWatermark");

    constexpr size_t NUM = 1024; // >= MIN_FREE_INDICES so recycled indices are reused immediately
    std::vector<Entity> A(NUM);
    em.create(NUM, A.data());
    uint32_t const firstIndex = EntityManagerImpl::getIndex(A[0]);
    EXPECT_EQ(firstIndex, 1u);
    EXPECT_EQ(EntityManagerImpl::getGeneration(A[0]), 0u);
    EXPECT_EQ(em.getEntity(firstIndex), A[0]);

    {
        PagedArenaBitset alive = em.getAliveEntities();
        EXPECT_TRUE(alive[firstIndex]);
    }

    // Destroy all of A while pinWatermark holds EBR purgatory open.
    em.destroy(NUM, A.data());
    em.flushNotifications();
    em.advanceEpoch();
    em.reclaimSafeEpochs(); // Blocked by pinWatermark!

    // Logical death is immediate, yet getEntity(index) still reinflates A[0]'s generation while
    // A[0] is protected in EBR purgatory!
    EXPECT_FALSE(em.isAlive(A[0]));
    EXPECT_FALSE(em.getAliveEntities()[firstIndex]);
    EXPECT_EQ(em.getEntity(firstIndex), A[0]);

    // Release EBR watermark so A's indices are reclaimed and their generations increment.
    em.unregisterWatermark(&pinWatermark);

    std::vector<Entity> B(NUM);
    em.create(NUM, B.data());
    // The first element of B inherits A[0]'s 17-bit index with generation 1.
    EXPECT_EQ(EntityManagerImpl::getIndex(B[0]), firstIndex);
    EXPECT_EQ(EntityManagerImpl::getGeneration(B[0]), 1u);
    EXPECT_NE(B[0], A[0]);
    EXPECT_EQ(em.getEntity(firstIndex), B[0]);
    EXPECT_TRUE(em.isAlive(B[0]));
    EXPECT_FALSE(em.isAlive(A[0]));

    PagedArenaBitset alive = em.getAliveEntities();
    EXPECT_TRUE(alive[firstIndex]);

    em.destroy(NUM, B.data());
}

TEST(EntityTest, LegacyManager_LogicalDeathIsImmediateDespiteEBR) {
    EntityManagerImpl em;
    std::atomic<uint64_t> w1{ 1 };
    em.registerWatermark(&w1, "DummyWatermark");

    Entity A = em.create();
    EXPECT_TRUE(em.isAlive(A));
    size_t const initialCount = em.getEntityCount();

    em.destroy(A);
    em.flushNotifications();

    // Even though A is stuck in the timeline (EBR holds it hostage),
    // it MUST be logically dead to observers immediately!
    EXPECT_FALSE(em.isAlive(A));
    EXPECT_EQ(em.getEntityCount(), initialCount - 1);

    em.unregisterWatermark(&w1);
}

TEST(EntityTest, LegacyManager_ImmuneToRecycledIndexCollisions) {
    EntityManagerImpl em;
    constexpr size_t NUM = 1024;
    std::vector<Entity> entities(NUM);
    em.create(NUM, entities.data());

    Entity A = entities[0];
    auto const indexA = EntityManagerImpl::getIndex(A);
    auto const genA = EntityManagerImpl::getGeneration(A);
    EXPECT_EQ(indexA, 1);
    EXPECT_EQ(genA, 0);

    // Simulate legacy manager storing A
    Entity storedA = A;

    em.destroy(NUM, entities.data());
    em.flushNotifications();
    em.advanceEpoch();
    em.reclaimSafeEpochs(); // Recycled!

    std::vector<Entity> entities2(NUM);
    em.create(NUM, entities2.data());
    Entity B = entities2[0];

    // B reuses index 1 but has generation 1
    EXPECT_EQ(EntityManagerImpl::getIndex(B), 1);
    EXPECT_EQ(EntityManagerImpl::getGeneration(B), 1);

    // The legacy manager wakes up and queries storedA
    EXPECT_FALSE(em.isAlive(storedA));     // Immune! Stored pointer is dead!
    EXPECT_NE(storedA.getId(), B.getId()); // Mathematically isolated!

    em.destroy(NUM, entities2.data());
}

TEST(EntityTest, ComponentManager_DestructorReleasesWatermark) {
    EntityManagerImpl em;
    constexpr size_t NUM = 1024;
    auto const firstIndex = [&em]() -> uint32_t {
        struct DummyComponent {
            float x;
        };
        struct TestManager : public TestManagerBase<DummyComponent> {
            using TestManagerBase::TestManagerBase;
        };

        std::vector<Entity> A(NUM);
        em.create(NUM, A.data());
        auto const index = EntityManagerImpl::getIndex(A[0]);
        EXPECT_EQ(index, 1);

        {
            TestManager cm(em);
            cm.addComponent(A[0]);

            em.destroy(NUM, A.data());
            em.flushNotifications();
        } // Scope closed! TestManager's destructor runs, unregistering its watermark!

        return index;
    }();

    em.advanceEpoch();
    em.reclaimSafeEpochs(); // Reclaim safe epochs. Since the manager is destroyed, nothing should
                            // block it!

    std::vector<Entity> B(NUM);
    em.create(NUM, B.data());

    // Index 1 should be successfully recycled!
    EXPECT_EQ(EntityManagerImpl::getIndex(B[0]), firstIndex);

    em.destroy(NUM, B.data());
}

TEST(EntityTest, ComponentManager_TOCTOU_WatermarkRaceCondition) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::TestManagerBase;

        struct CustomDestroyContext {
            EntityManagerImpl* pEm;
            Entity entityB;
        };

        void customDestroy(Entity const* entities, size_t const count,
                CustomDestroyContext& ctx) noexcept {
            for (size_t i = 0; i < count; ++i) {
                ctx.pEm->destroy(ctx.entityB);
                ctx.pEm->flushNotifications();
                ctx.pEm->advanceEpoch(); // Global epoch advances from 1 to 2! Seals B in epoch 1.
            }
        }
    };

    TestManager cm(em);
    Entity A = em.create();
    Entity B = em.create();
    cm.addComponent(A);
    cm.addComponent(B);

    // A is destroyed in epoch 0
    em.destroy(A);
    em.flushNotifications();

    // Advance epoch so A is sealed in epoch 0. Active epoch is 1.
    em.advanceEpoch();

    // Call gc to clean up A.
    // Inside the custom destructor callback, we simulate the TOCTOU race by advancing the epoch to
    // 2 and destroying B in epoch 1!
    TestManager::CustomDestroyContext ctx{ &em, B };
    cm.gc(&cm, &TestManager::customDestroy, ctx);

    // Now B has been destroyed in epoch 1, and the global epoch is 2.
    // Due to the TOCTOU race, gc() stored 2 in mMyWatermark at the end of A's sweep.
    // In the next gc sweep, B's destruction in epoch 1 will be completely skipped!

    // Let's trigger GC again
    em.advanceEpoch(); // global epoch = 3
    em.reclaimSafeEpochs();
    cm.gc(&cm, &TestManager::removeComponent);

    // If the TOCTOU race bug is present, B was skipped and is still active in mEntities (a ghost
    // object!) This assertion will FAIL under the bug, proving the existence of the race!
    EXPECT_FALSE(cm.hasComponent(B));
}

TEST(EntityTest, ComponentManager_CatchupGarbageExtractsDeadEntities) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::catchupGarbage;
        using TestManagerBase::TestManagerBase;
    };

    TestManager cm(em);
    Entity A = em.create();
    Entity B = em.create();
    cm.addComponent(A);
    cm.addComponent(B);

    em.destroy(A);
    em.flushNotifications();
    em.advanceEpoch(); // seals Epoch 0 containing A

    EXPECT_TRUE(cm.hasComponent(A));
    EXPECT_TRUE(cm.getPendingDestruction().empty());

    cm.catchupGarbage();

    // A remains in mEntities and the EBR watermark is held at 0 until A is physically evicted.
    EXPECT_TRUE(cm.getEntities()[EntityManager::getIndex(A)]);
    EXPECT_TRUE(cm.getEntities()[EntityManager::getIndex(B)]);
    EXPECT_TRUE(cm.getPendingDestruction()[EntityManager::getIndex(A)]);
    EXPECT_EQ(cm.getWatermark(), 0u);

    cm.gc(&cm, &TestManager::removeComponent);

    EXPECT_FALSE(cm.getEntities()[EntityManager::getIndex(A)]);
    EXPECT_TRUE(cm.getEntities()[EntityManager::getIndex(B)]);
    EXPECT_TRUE(cm.getPendingDestruction().empty());
    EXPECT_EQ(cm.getWatermark(), em.getLatestEpochID() - 1);

    em.destroy(B);
}

TEST(EntityTest, ComponentManager_CatchupGarbageLeapsOverCleanFrames) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::catchupGarbage;
        using TestManagerBase::TestManagerBase;
    };

    TestManager cm(em);
    Entity const dummy = em.create();
    Entity const blocker = em.create();
    cm.addComponent(dummy);
    cm.addComponent(blocker);

    // Destroy blocker in epoch 1 so advanceEpoch()'s background auto-leap stops at epoch 1
    // while blocker is still present in cm's entity bitset.
    em.destroy(blocker);

    // Seal epoch 1 (containing blocker) followed by 4 completely clean epochs (2..5).
    for (size_t i = 0; i < 5; ++i) {
        em.advanceEpoch();
    }

    // Explicitly remove blocker before catchupGarbage() so all 5 missed epochs (1..5)
    // have zero intersection with cm's current entity bitset, and watermark is still 0.
    cm.removeComponent(blocker);
    ASSERT_EQ(cm.getWatermark(), 0u);

    cm.catchupGarbage();

    EXPECT_TRUE(cm.getPendingDestruction().empty());
    EXPECT_EQ(cm.getWatermark(), 5u); // leaps forward to currentEpoch - 1 (which is 5)

    em.destroy(dummy);
}

TEST(EntityTest, ComponentManager_CatchupGarbageNeverSkipsActiveEpoch) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::catchupGarbage;
        using TestManagerBase::TestManagerBase;
    };

    TestManager cm(em);
    Entity dummy = em.create();
    cm.addComponent(dummy);

    em.destroy(dummy);
    em.flushNotifications();
    // Crucial: Do NOT call em.advanceEpoch(). Dummy's destruction is unsealed in Epoch 1.

    cm.catchupGarbage();

    EXPECT_TRUE(cm.getPendingDestruction().empty());
    EXPECT_EQ(cm.getWatermark(), 0); // Watermark stays behind at 0!

    em.advanceEpoch();
}

TEST(EntityTest, ComponentManager_GCLargeScaleEviction) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::TestManagerBase;
    };

    TestManager cm(em);
    constexpr size_t NUM = 1024;
    std::vector<Entity> entities(NUM);
    em.create(NUM, entities.data());

    for (auto e: entities) {
        cm.addComponent(e);
    }

    em.destroy(NUM, entities.data());
    em.flushNotifications();
    em.advanceEpoch();
    em.reclaimSafeEpochs();

    // Verify all components are physically active prior to gc()
    EXPECT_EQ(cm.getComponentCount(), NUM);

    cm.gc(&cm, &TestManager::removeComponents);

    // Verify all components were cleanly and physically purged
    EXPECT_EQ(cm.getComponentCount(), 0);
}


TEST(EntityTest, PagedArenaBitset_PopSetBits) {
    PagedArenaBitset bitset;
    for (uint32_t i = 0; i < 10; ++i) {
        bitset.add(i * 10);
    }
    EXPECT_EQ(bitset.size(), 10);

    uint32_t processedCount = 0;
    bitset.popSetBits([&](uint32_t bit) {
        processedCount++;
        if (processedCount == 5) {
            return false; // Stop!
        }
        return true; // Pop
    });

    EXPECT_EQ(processedCount, 5);
    EXPECT_EQ(bitset.size(), 6); // 10 originally - 4 popped successfully = 6 remaining!

    // Process the remainder
    uint32_t remainderCount = 0;
    bitset.popSetBits([&](uint32_t bit) {
        remainderCount++;
        return true;
    });

    EXPECT_EQ(remainderCount, 6);
    EXPECT_TRUE(bitset.empty());
}

TEST(EntityTest, ComponentManager_AmortizedGC) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public SingleInstanceComponentManager<DummyComponent> {
        explicit TestManager(EntityManager& em) noexcept
                : SingleInstanceComponentManager<DummyComponent>(em, "TestManager", true) {}
        using SingleInstanceComponentManager<DummyComponent>::gc;
    };

    TestManager cm(em);

    std::vector<Entity> entities(10);
    em.create(10, entities.data());

    for (auto e: entities) {
        cm.addComponent(e);
    }

    em.advanceEpoch();

    for (auto e: entities) {
        em.destroy(e);
    }

    em.advanceEpoch();

    // GC exactly 3 components this frame
    cm.gc(&cm, 3, &TestManager::removeComponent);

    // Watermark must still hold the epoch containing the remaining 7 un-evicted components.
    EXPECT_EQ(cm.getWatermark(), 1u);

    uint32_t aliveCount = 0;
    for (auto e: entities) {
        if (cm.hasComponent(e)) {
            aliveCount++;
        }
    }
    EXPECT_EQ(aliveCount, 7);

    // GC the remaining 7
    cm.gc(&cm, 10, &TestManager::removeComponent);

    // Once all pending components are physically evicted, the watermark advances.
    EXPECT_EQ(cm.getWatermark(), 2u);

    aliveCount = 0;
    for (auto e: entities) {
        if (cm.hasComponent(e)) {
            aliveCount++;
        }
    }
    EXPECT_EQ(aliveCount, 0);
}

TEST(EntityTest, ComponentManager_AutomatedLeapForward_LeapsStaticManagers) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::TestManagerBase;
    };

    TestManager cm(em);
    Entity A = em.create();
    Entity B = em.create();
    cm.addComponent(A);

    em.destroy(B);
    em.flushNotifications();
    em.advanceEpoch(); // Seals Epoch 0 containing B (which doesn't intersect cm)

    // Verify cm's watermark is automatically caught up to Epoch 1 without calling gc/catchup!
    EXPECT_EQ(cm.getWatermark(), 1);

    em.destroy(A);
}

TEST(EntityTest, ComponentManager_AutomatedLeapForward_BlocksOnIntersection) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::TestManagerBase;
    };

    TestManager cm(em);
    Entity A = em.create();
    cm.addComponent(A);

    em.destroy(A);
    em.flushNotifications();
    em.advanceEpoch(); // Seals Epoch 0 containing A (which intersects cm)

    // Verify cm's watermark is BLOCKED at 0 to prevent ID recycling before gc runs
    EXPECT_EQ(cm.getWatermark(), 0);

    // Call gc to purge A
    cm.gc(&cm, &TestManager::removeComponent);

    // Now it should be advanced to Epoch 1
    EXPECT_EQ(cm.getWatermark(), 1);
}

TEST(EntityTest, EntityInstanceIncrementDecrement) {
    struct DummyTag {};
    using Instance = EntityInstance<DummyTag>;

    Instance i{ 5 };
    Instance const prevInc = i++;
    EXPECT_EQ(prevInc.asValue(), 5u);
    EXPECT_EQ(i.asValue(), 6u);

    Instance const preInc = ++i;
    EXPECT_EQ(preInc.asValue(), 7u);
    EXPECT_EQ(i.asValue(), 7u);

    Instance const prevDec = i--;
    EXPECT_EQ(prevDec.asValue(), 7u);
    EXPECT_EQ(i.asValue(), 6u);

    Instance const preDec = --i;
    EXPECT_EQ(preDec.asValue(), 5u);
    EXPECT_EQ(i.asValue(), 5u);
}

TEST(EntityTest, GetAliveEntitiesOutParam) {
    EntityManagerImpl em;
    Entity entities[4];
    em.create(4, entities);

    PagedArenaBitset out;
    // Pre-populate with stale bits to ensure getAliveEntities overwrites existing contents.
    out.add(9999u);
    em.getAliveEntities(out);

    EXPECT_EQ(out.size(), 4u);
    EXPECT_FALSE(out[9999u]);
    for (Entity const e : entities) {
        EXPECT_TRUE(out[EntityManager::getIndex(e)]);
    }

    em.destroy(entities[1]);
    em.getAliveEntities(out);
    EXPECT_EQ(out.size(), 3u);
    EXPECT_TRUE(out[EntityManager::getIndex(entities[0])]);
    EXPECT_FALSE(out[EntityManager::getIndex(entities[1])]);
    EXPECT_TRUE(out[EntityManager::getIndex(entities[2])]);
    EXPECT_TRUE(out[EntityManager::getIndex(entities[3])]);

    em.destroy(entities[0]);
    em.destroy(entities[2]);
    em.destroy(entities[3]);
}

TEST(EntityTest, DestroyBatchesNotificationsAcrossSingleDestroyCalls) {
    EntityManagerImpl em;
    constexpr size_t COUNT = 20;
    Entity entities[COUNT];
    em.create(COUNT, entities);

    // Destroy entities[0] before registering the callback; registerChangeCallback must flush
    // pending notifications first so entities[0] is not spuriously delivered to the new callback.
    em.destroy(entities[0]);
    EXPECT_FALSE(em.isAlive(entities[0]));

    size_t callbackInvocations = 0;
    std::vector<Entity> notifiedEntities;
    int token = 0;
    em.registerChangeCallback(&token, [&](Slice<const Entity> slice) {
        callbackInvocations++;
        for (Entity const e : slice) {
            notifiedEntities.push_back(e);
        }
    });
    EXPECT_EQ(callbackInvocations, 0u);
    EXPECT_TRUE(notifiedEntities.empty());

    // Destroy 15 entities one by one; they must be buffered in mDirtyEntities without flushing.
    for (size_t i = 1; i <= 15; ++i) {
        em.destroy(entities[i]);
        EXPECT_FALSE(em.isAlive(entities[i]));
        EXPECT_EQ(callbackInvocations, 0u);
    }

    // The 16th single-entity destroy fills MAX_DIRTY_COUNT (16) and flushes the full batch at once.
    em.destroy(entities[16]);
    EXPECT_FALSE(em.isAlive(entities[16]));
    EXPECT_EQ(callbackInvocations, 1u);
    ASSERT_EQ(notifiedEntities.size(), 16u);
    for (size_t i = 0; i < 16; ++i) {
        EXPECT_EQ(notifiedEntities[i], entities[i + 1]);
    }

    // Destroy the remaining 3 entities; they stay buffered until advanceEpoch() or
    // flushNotifications().
    for (size_t i = 17; i < COUNT; ++i) {
        em.destroy(entities[i]);
        EXPECT_FALSE(em.isAlive(entities[i]));
    }
    EXPECT_EQ(callbackInvocations, 1u);

    // advanceEpoch() must flush any remaining buffered destructions before sealing the epoch.
    em.advanceEpoch();
    EXPECT_EQ(callbackInvocations, 2u);
    ASSERT_EQ(notifiedEntities.size(), 19u);
    for (size_t i = 0; i < 19; ++i) {
        EXPECT_EQ(notifiedEntities[i], entities[i + 1]);
    }

    em.unregisterChangeCallback(&token);
}

TEST(EntityTest, ComponentManager_PendingDestructionBlocksIndexRecycling) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::catchupGarbage;
        using TestManagerBase::TestManagerBase;
    };

    TestManager cm(em);
    constexpr size_t COUNT = 1200; // >= MIN_FREE_INDICES (1024)
    std::vector<Entity> deadEntities(COUNT);
    em.create(COUNT, deadEntities.data());
    for (Entity const e : deadEntities) {
        cm.addComponent(e);
    }

    em.destroy(COUNT, deadEntities.data());
    em.flushNotifications();
    em.advanceEpoch();

    // Harvest into mPendingDestruction without evicting yet.
    cm.catchupGarbage();
    EXPECT_EQ(cm.getPendingDestruction().size(), COUNT);

    // Advance and attempt reclamation; indices 1..COUNT must NOT be recycled while pending.
    em.advanceEpoch();
    em.reclaimSafeEpochs();

    std::vector<Entity> freshEntities(COUNT);
    em.create(COUNT, freshEntities.data());
    for (Entity const e : freshEntities) {
        EXPECT_GT(EntityManagerImpl::getIndex(e), COUNT);
    }

    // Now physically evict the pending components and reclaim.
    cm.gc(&cm, &TestManager::removeComponents);
    EXPECT_TRUE(cm.getPendingDestruction().empty());
    em.advanceEpoch();
    em.reclaimSafeEpochs();

    std::vector<Entity> recycledEntities(COUNT);
    em.create(COUNT, recycledEntities.data());
    EXPECT_EQ(EntityManagerImpl::getIndex(recycledEntities[0]), 1u);
    EXPECT_EQ(EntityManagerImpl::getGeneration(recycledEntities[0]), 1u);

    em.destroy(COUNT, freshEntities.data());
    em.destroy(COUNT, recycledEntities.data());
}

TEST(EntityTest, ComponentManager_ExplicitRemoveClearsPendingAndAdvancesWatermark) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::catchupGarbage;
        using TestManagerBase::TestManagerBase;
    };

    TestManager cm(em);
    Entity const deadEntity = em.create();
    Entity const liveEntity = em.create();
    cm.addComponent(deadEntity);
    cm.addComponent(liveEntity);

    em.destroy(deadEntity);
    em.flushNotifications();
    em.advanceEpoch(); // Seals deadEntity in Epoch 1

    cm.catchupGarbage();
    EXPECT_TRUE(cm.getPendingDestruction()[EntityManager::getIndex(deadEntity)]);
    EXPECT_EQ(cm.getWatermark(), 0u);

    // Explicitly removing the pending component clears mPendingDestruction and advances watermark.
    cm.removeComponent(deadEntity);
    EXPECT_TRUE(cm.getPendingDestruction().empty());
    EXPECT_EQ(cm.getWatermark(), 1u);

    // Subsequent gc() is a clean no-op with watermark still at 1.
    cm.gc(&cm, &TestManager::removeComponent);
    EXPECT_EQ(cm.getWatermark(), 1u);

    cm.removeComponent(liveEntity);
    em.destroy(liveEntity);
}

TEST(EntityTest, ComponentManager_CascadingDestroyDuringGcDoesNotCorruptPendingBitset) {
    EntityManagerImpl em;
    struct DummyComponent {
        Entity child;
    };
    struct CascadingManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::TestManagerBase;

        void destroyWithCascade(Entity const e) noexcept {
            Instance const ci = getInstance(e);
            if (!ci) {
                return;
            }
            Entity const child = elementAt<0>(ci).child;
            removeComponent(e);
            if (!child.isNull()) {
                removeComponent(child);
            }
            // Even if cascading removals drain mPendingDestruction mid-batch while popped
            // entities in the current batch buffer have not yet been removed, the watermark
            // must not advance until gcImpl() finishes the batch.
            if (getComponentCount() > 0) {
                EXPECT_EQ(getWatermark(), 0u);
            }
        }
    };

    // Case 1: Multi-batch cascading removals across 200 entities (verifies mSize consistency).
    {
        CascadingManager cm(em);
        constexpr size_t COUNT = 200; // Spans multiple 64-bit words and multiple 64-entity gc batches
        std::vector<Entity> entities(COUNT);
        em.create(COUNT, entities.data());

        for (size_t i = 0; i < COUNT; ++i) {
            auto const ci = cm.addComponent(entities[i]);
            // Pair each even entity with a later pending entity (both within the same batch and across batches)
            if (i % 2 == 0) {
                size_t const childIdx = (i + 77 < COUNT) ? (i + 77) : (i + 1);
                cm.elementAt<0>(ci).child = entities[childIdx];
            }
        }

        em.destroy(COUNT, entities.data());
        em.flushNotifications();
        em.advanceEpoch();

        cm.gc(&cm, &CascadingManager::destroyWithCascade);

        EXPECT_EQ(cm.getComponentCount(), 0u);
        EXPECT_EQ(cm.getPendingDestruction().size(), 0u);
        EXPECT_TRUE(cm.getPendingDestruction().empty());
        EXPECT_EQ(cm.getWatermark(), 1u);
    }

    // Case 2: 65 entities where entities[0].child = entities[64] (the sole entity outside the first
    // 64-entity batch). Processing entities[0] drains mPendingDestruction mid-batch while 63 popped
    // entities remain in the batch buffer; mInGc must prevent premature watermark advancement.
    {
        EntityManagerImpl em2;
        CascadingManager cm2(em2);
        constexpr size_t COUNT = 65;
        std::vector<Entity> entities(COUNT);
        em2.create(COUNT, entities.data());

        for (size_t i = 0; i < COUNT; ++i) {
            auto const ci = cm2.addComponent(entities[i]);
            if (i == 0) {
                cm2.elementAt<0>(ci).child = entities[64];
            }
        }

        em2.destroy(COUNT, entities.data());
        em2.flushNotifications();
        em2.advanceEpoch();

        cm2.gc(&cm2, &CascadingManager::destroyWithCascade);

        EXPECT_EQ(cm2.getComponentCount(), 0u);
        EXPECT_EQ(cm2.getPendingDestruction().size(), 0u);
        EXPECT_TRUE(cm2.getPendingDestruction().empty());
        EXPECT_EQ(cm2.getWatermark(), 1u);
    }
}

TEST(EntityTest, ComponentManager_CatchupCurrentGarbageHarvestsUnsealedEpoch) {
    EntityManagerImpl em;
    struct EmptyManager : public SingleInstanceComponentManager<> {
        explicit EmptyManager(EntityManager& em) noexcept
                : SingleInstanceComponentManager<>(em, "EmptyManager", false) {}
        using SingleInstanceComponentManager<>::catchupCurrentGarbage;
        using SingleInstanceComponentManager<>::gc;
        PagedArenaBitset const& getPendingDestruction() const noexcept {
            return mPendingDestruction;
        }
    };

    EmptyManager cm(em);

    // Advance once so current sealed fence is 1 and active unsealed epoch is 2.
    em.advanceEpoch();

    Entity const e1 = em.create();
    Entity const e2 = em.create();
    Entity const unrelated = em.create();
    cm.addComponent(e1);
    cm.addComponent(e2);

    // Destroy e1 and unrelated without calling advanceEpoch() (unsealed active epoch).
    em.destroy(e1);
    em.destroy(unrelated);

    // Normal gc() only inspects sealed epochs, so e1 remains until catchupCurrentGarbage().
    cm.gc(&cm, &EmptyManager::removeComponents);
    EXPECT_TRUE(cm.hasComponent(e1));
    EXPECT_EQ(cm.getWatermark(), 1u);

    // catchupCurrentGarbage() flushes mDirtyEntities and intersects the active unsealed epoch
    // WITHOUT advancing the EBR watermark past the last sealed fence.
    cm.catchupCurrentGarbage();
    EXPECT_EQ(cm.getPendingDestruction().size(), 1u);
    EXPECT_TRUE(cm.getPendingDestruction()[EntityManager::getIndex(e1)]);
    EXPECT_EQ(cm.getWatermark(), 1u);

    // Subsequent gc() drains e1 while keeping e2 intact and watermark at sealed fence 1.
    cm.gc(&cm, &EmptyManager::removeComponents);
    EXPECT_FALSE(cm.hasComponent(e1));
    EXPECT_TRUE(cm.hasComponent(e2));
    EXPECT_TRUE(cm.getPendingDestruction().empty());
    EXPECT_EQ(cm.getWatermark(), 1u);

    // Sealing the epoch later must be idempotent (e1 was already evicted).
    em.advanceEpoch();
    cm.gc(&cm, &EmptyManager::removeComponents);
    EXPECT_EQ(cm.getComponentCount(), 1u);
    EXPECT_EQ(cm.getWatermark(), 2u);

    cm.removeComponent(e2);
    em.destroy(e2);
}

TEST(EntityTest, EntityManager_AdvanceEpochElidesEmptyEpochsDuringStall) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::TestManagerBase;
    };

    TestManager cm(em);
    Entity const blocker = em.create();
    Entity const live = em.create();
    cm.addComponent(blocker);
    cm.addComponent(live);

    // Destroy blocker in epoch 1; cm does not run gc(), stalling reclamation at watermark 0.
    em.destroy(blocker);
    em.flushNotifications();

    // Advance 500 clean frames (simulating an active Engine calling endFrame() while cm is idle).
    constexpr uint64_t FRAMES = 500;
    for (uint64_t i = 0; i < FRAMES; ++i) {
        em.advanceEpoch();
    }

    EXPECT_EQ(em.getLatestEpochID(), 1u + FRAMES);
    EXPECT_EQ(cm.getWatermark(), 0u);

    // Empty epochs must be elided rather than accumulating unboundedly in mTimeline.
    std::vector<const PagedArenaBitset*> missed;
    uint64_t const fence = em.getMissedGarbage(missed, 0);
    EXPECT_EQ(fence, FRAMES);
    EXPECT_EQ(missed.size(), 1u);

    // Once the stalled manager finally runs gc(), the next clean advanceEpoch() must leap
    // across all elided empty epochs and reclaim epoch 1.
    cm.gc(&cm, &TestManager::removeComponent);
    EXPECT_EQ(cm.getWatermark(), FRAMES);
    em.advanceEpoch();

    em.getMissedGarbage(missed, 0);
    EXPECT_TRUE(missed.empty());
    EXPECT_EQ(cm.getWatermark(), FRAMES + 1u);

    cm.removeComponent(live);
    em.destroy(live);
}

TEST(EntityTest, ComponentManager_AutomatedLeapForward_AcrossElidedEmptyEpochs) {
    EntityManagerImpl em;
    struct DummyComponent {
        float x;
    };
    struct TestManager : public TestManagerBase<DummyComponent> {
        using TestManagerBase::TestManagerBase;
    };

    TestManager cm(em);
    Entity const blocker = em.create();
    Entity const unrelated = em.create();
    Entity const live = em.create();
    cm.addComponent(blocker);
    cm.addComponent(live);

    // Epoch 1: destroy unrelated (not in cm), then seal epoch 1 and advance 4 clean epochs (2..5).
    em.destroy(unrelated);
    em.flushNotifications();
    em.advanceEpoch(); // seals epoch 1 -> currentEpoch = 2
    for (int i = 0; i < 4; ++i) {
        em.advanceEpoch(); // elides empty epochs 2..5 -> currentEpoch = 6
    }

    // Epoch 6: destroy blocker (in cm) and seal it -> currentEpoch = 7.
    em.destroy(blocker);
    em.flushNotifications();
    em.advanceEpoch();

    // Leap-forward must advance past epoch 1 and the elided empty epochs (2..5) up to epoch 5,
    // reclaiming epoch 1 while still blocking epoch 6 (which intersects cm).
    EXPECT_EQ(cm.getWatermark(), 5u);
    std::vector<const PagedArenaBitset*> missed;
    em.getMissedGarbage(missed, 0);
    EXPECT_EQ(missed.size(), 1u);

    // After cm drains blocker, the next clean advanceEpoch() must leap to 7 and reclaim epoch 6.
    cm.gc(&cm, &TestManager::removeComponent);
    EXPECT_EQ(cm.getWatermark(), 6u);
    em.advanceEpoch(); // currentEpoch = 8
    EXPECT_EQ(cm.getWatermark(), 7u);

    em.getMissedGarbage(missed, 0);
    EXPECT_TRUE(missed.empty());

    cm.removeComponent(live);
    em.destroy(live);
}

TEST(EntityTest, EntityManager_BitsetPoolIsBoundedAfterStallRecovery) {
    EntityManagerImpl em;
    std::atomic<uint64_t> pinWatermark{ 0 };
    em.registerWatermark(&pinWatermark, "PinWatermark");

    // Accumulate 100 non-empty sealed epochs while watermark is pinned.
    constexpr size_t STALLED_EPOCHS = 100;
    for (size_t i = 0; i < STALLED_EPOCHS; ++i) {
        Entity const e = em.create();
        em.destroy(e);
        em.advanceEpoch();
    }

    std::vector<const PagedArenaBitset*> missed;
    em.getMissedGarbage(missed, 0);
    EXPECT_EQ(missed.size(), STALLED_EPOCHS);

    // Unblock and drain the entire backlog.
    em.unregisterWatermark(&pinWatermark);
    for (size_t i = 0; i < STALLED_EPOCHS; ++i) {
        em.reclaimSafeEpochs();
    }

    em.getMissedGarbage(missed, 0);
    EXPECT_TRUE(missed.empty());
    EXPECT_LE(em.getBitsetPoolSize(), EntityManagerImpl::MAX_BITSET_POOL_SIZE);
}



