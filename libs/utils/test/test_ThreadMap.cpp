/*
 * Copyright (C) 2026 The Android Open Source Project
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

#include <private/utils/ThreadMap.h>

#include <utils/algorithm.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

using namespace utils;

namespace utils {

struct ThreadMapTestPeer {
    using Map = ThreadMap<uint64_t>;

    // A plain alias rather than an alias template: Clang 17 checks access to an alias template
    // where it is used, outside this friend, and rejects the private type.
    using ReadSlotStage = Map::ReadSlotStage;

    template <typename Hook>
    static uint64_t getWithHook(Map const& map, Map::key_type const tid, Hook&& hook) noexcept {
        return map.getWithHook(tid, hook);
    }
};

} // namespace utils

namespace {

// Upper bound on the overtime catch-up phase after minDriverIterations so a
// starved or broken test fails via its progress assertion rather than hanging.
constexpr auto CONCURRENT_TEST_TIMEOUT = std::chrono::seconds(5);

// Number of tight iterations each thread executes between cooperative yields.
// 1024 keeps lock-free contention hot in long uninterrupted bursts (~50-500
// yields per test) while preventing either thread from starving the other on
// single-core or oversubscribed CI runners.
constexpr size_t YIELD_INTERVAL = 1024u;
static_assert((YIELD_INTERVAL & (YIELD_INTERVAL - 1u)) == 0u,
        "YIELD_INTERVAL must be a power of two");

void waitForTwoThreadStart(std::atomic<uint32_t>& ready) noexcept {
    ready.fetch_add(1, std::memory_order_acq_rel);
    while (ready.load(std::memory_order_acquire) < 2) {
        std::this_thread::yield();
    }
}

struct YieldGate {
    bool const due;
    size_t const tick;
    bool yielded = false;

    // Yields on `phase` of a `phaseCount`-step cycle of yield ticks. Remaining
    // phases fall through to the harness's end-of-iteration yield so single-core
    // schedulers observe both mid-iteration (populated) and post-iteration states.
    void yieldOnPhase(size_t const phase, size_t const phaseCount) noexcept {
        if (due && (tick % phaseCount) == phase) {
            std::this_thread::yield();
            yielded = true;
        }
    }
};

// Runs a two-thread concurrent stress test with uniform scheduling hygiene:
// - Both threads rendezvous before entering their loops.
// - The driver runs at least `minDriverIterations` and continues until
//   `peerQuotaMet()` is true (bounded by CONCURRENT_TEST_TIMEOUT).
// - Both threads yield every YIELD_INTERVAL iterations. The driver may yield at
//   state-sensitive mid-iteration points via `YieldGate`; otherwise the harness
//   yields automatically at the end of the iteration.
template<typename PeerQuotaMet, typename DriverStep, typename PeerStep>
void runTwoThreadStress(size_t const minDriverIterations, PeerQuotaMet&& peerQuotaMet,
        DriverStep&& driverStep, PeerStep&& peerStep) {
    std::atomic<uint32_t> ready{0};
    std::atomic<bool> done{false};

    std::thread peer([&]() {
        waitForTwoThreadStart(ready);
        size_t iter = 0;
        while (!done.load(std::memory_order_acquire)) {
            peerStep();
            if ((++iter & (YIELD_INTERVAL - 1u)) == 0u) {
                std::this_thread::yield();
            }
        }
    });

    std::thread driver([&]() {
        waitForTwoThreadStart(ready);
        auto const deadline = std::chrono::steady_clock::now() + CONCURRENT_TEST_TIMEOUT;
        size_t yieldTick = 0;
        for (size_t iter = 0; iter < minDriverIterations || !peerQuotaMet(); ++iter) {
            bool const yieldDue = ((iter + 1u) & (YIELD_INTERVAL - 1u)) == 0u;
            YieldGate yieldGate{yieldDue, yieldTick};
            driverStep(iter, yieldGate);
            if (yieldDue) {
                ++yieldTick;
                if (iter >= minDriverIterations && std::chrono::steady_clock::now() >= deadline) {
                    break;
                }
                if (!yieldGate.yielded) {
                    std::this_thread::yield();
                }
            }
        }
        done.store(true, std::memory_order_release);
    });

    driver.join();
    peer.join();
}

} // namespace

TEST(ThreadMapTest, BasicOperations) {
    ThreadMap<int> map(4);
    EXPECT_EQ(4u, map.getCapacity());
    EXPECT_TRUE(map.empty());
    EXPECT_EQ(0u, map.size());

    // Current thread should not be present initially
    EXPECT_FALSE(map.contains());
    EXPECT_EQ(0, map.get());
    EXPECT_EQ((decltype(map)::INVALID_INDEX), map.findIndex());

    // Register current thread at slot 0
    map.set(0, 42);
    EXPECT_FALSE(map.empty());
    EXPECT_EQ(1u, map.size());
    EXPECT_TRUE(map.contains());
    EXPECT_EQ(0u, map.findIndex());
    EXPECT_EQ(42, map.get());

    // Update value for the current thread at slot 0
    map.set(0, 100);
    EXPECT_EQ(100, map.get());

    // Erase current thread
    EXPECT_TRUE(map.erase());
    EXPECT_FALSE(map.contains());
    EXPECT_TRUE(map.empty());
    EXPECT_EQ(0u, map.size());

    // Erasing non-existent thread returns false
    EXPECT_FALSE(map.erase());
}

TEST(ThreadMapTest, MultiThreadedStaticSlots) {
    constexpr uint32_t THREAD_COUNT = 8;
    constexpr size_t ITERATIONS = 5000;

    ThreadMap<size_t> map(THREAD_COUNT);
    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    threads.reserve(THREAD_COUNT);

    for (uint32_t i = 0; i < THREAD_COUNT; ++i) {
        threads.emplace_back([&map, &start, i]() {
            // Assign dedicated slot for each thread (matching JobSystem worker pool)
            map.set(i, i * 42);

            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            for (size_t iter = 0; iter < ITERATIONS; ++iter) {
                EXPECT_TRUE(map.contains());
                EXPECT_EQ(i * 42, map.get());
                EXPECT_EQ(i, map.findIndex());
            }

            map.eraseAt(i);
        });
    }

    start.store(true, std::memory_order_release);

    for (auto& t : threads) {
        t.join();
    }

    EXPECT_TRUE(map.empty());
}

TEST(ThreadMapTest, SlotReassignment) {
    ThreadMap<int> map(1);
    std::thread t1([] {});
    std::thread t2([] {});
    auto const tid1 = t1.get_id();
    auto const tid2 = t2.get_id();
    t1.join();
    t2.join();

    // First thread uses slot 0
    map.set(0, 100, tid1);
    EXPECT_EQ(100, map.get(tid1));
    EXPECT_EQ(0, map.get(tid2));

    // First thread emancipates slot 0
    EXPECT_TRUE(map.eraseAt(0));
    EXPECT_EQ(0, map.get(tid1));
    EXPECT_EQ(0, map.get(tid2));

    // Second thread claims slot 0
    map.set(0, 200, tid2);
    EXPECT_EQ(0, map.get(tid1));
    EXPECT_EQ(200, map.get(tid2));

    EXPECT_TRUE(map.eraseAt(0));
    EXPECT_TRUE(map.empty());
}

TEST(ThreadMapTest, ConcurrentReaderWhileOtherThreadActive) {
    // 200k set/erase cycles provide a few ms of contention; 1000 reader probes
    // ensure meaningful overlap even under oversubscription.
    constexpr size_t MIN_WORKER_ITERATIONS = 200000u;
    constexpr uint32_t MIN_READER_PROBES = 1000u;

    ThreadMap<int> map(2);
    std::atomic<uint32_t> errors{0};
    std::atomic<uint32_t> readerProbes{0};

    std::thread t1([] {});
    std::thread t2([] {});
    auto const tid1 = t1.get_id();
    auto const tid2 = t2.get_id();
    t1.join();
    t2.join();

    runTwoThreadStress(
            MIN_WORKER_ITERATIONS,
            [&]() { return readerProbes.load(std::memory_order_relaxed) >= MIN_READER_PROBES; },
            [&](size_t, YieldGate& yieldGate) {
                map.set(0, 42, tid2);
                // Phase 0 yields while slot 0 holds tid2; phase 1 yields after eraseAt().
                yieldGate.yieldOnPhase(0, 2);
                map.eraseAt(0);
            },
            [&]() {
                // tid1 is never registered; get(tid1) must always return 0
                if (map.get(tid1) != 0) {
                    errors.fetch_add(1, std::memory_order_relaxed);
                }
                readerProbes.fetch_add(1, std::memory_order_relaxed);
            });

    EXPECT_EQ(0u, errors.load())
            << "Reader querying unregistered tid observed another thread's value!";
    EXPECT_GE(readerProbes.load(), MIN_READER_PROBES);
}

TEST(ThreadMapTest, ConcurrentSetAndFindIndexDataRace) {
    // 50k set/erase cycles against concurrent findIndex() linear scans; 1000
    // reader probes ensure overlap before the writer exits.
    constexpr size_t MIN_WRITER_ITERATIONS = 50000u;
    constexpr uint32_t MIN_READER_PROBES = 1000u;

    ThreadMap<int> map(2);
    std::atomic<uint32_t> invalidFinds{0};
    std::atomic<uint32_t> readerProbes{0};

    std::thread t1([] {});
    std::thread t2([] {});
    auto const tid1 = t1.get_id();
    auto const tid2 = t2.get_id();
    t1.join();
    t2.join();

    runTwoThreadStress(
            MIN_WRITER_ITERATIONS,
            [&]() { return readerProbes.load(std::memory_order_relaxed) >= MIN_READER_PROBES; },
            [&](size_t, YieldGate& yieldGate) {
                map.set(0, 42, tid1);
                // Phase 0 yields while slot 0 holds tid1; phase 1 yields after eraseAt().
                yieldGate.yieldOnPhase(0, 2);
                map.eraseAt(0);
            },
            [&]() {
                uint32_t const idx = map.findIndex(tid2);
                if (idx == 0) {
                    invalidFinds.fetch_add(1, std::memory_order_relaxed);
                }
                readerProbes.fetch_add(1, std::memory_order_relaxed);
            });

    EXPECT_EQ(0u, invalidFinds.load())
            << "findIndex(tid2) erroneously returned slot 0 during concurrent set/erase!";
    EXPECT_GE(readerProbes.load(), MIN_READER_PROBES);
}

TEST(ThreadMapTest, ConcurrentSetReaderDataRace) {
    // 500k in-place set() overwrites (no erase, so cheaper per iteration than
    // set+erase tests); 100 valid non-zero reads ensure the reader observed
    // live payloads written concurrently.
    constexpr size_t MIN_WRITER_ITERATIONS = 500000u;
    constexpr uint64_t MAX_PAYLOAD = MIN_WRITER_ITERATIONS;
    constexpr uint32_t MIN_VALID_READS = 100u;

    ThreadMap<uint64_t> map(2);
    std::atomic<uint32_t> validNonZeroReads{0};
    std::atomic<uint32_t> outOfRange{0};

    std::thread t1([] {});
    auto const tid1 = t1.get_id();
    t1.join();

    runTwoThreadStress(
            MIN_WRITER_ITERATIONS,
            [&]() { return validNonZeroReads.load(std::memory_order_relaxed) >= MIN_VALID_READS; },
            [&](size_t const iter, YieldGate&) {
                uint64_t const payload = (iter % MAX_PAYLOAD) + 1u;
                map.set(0, payload, tid1);
            },
            [&]() {
                uint64_t const val = map.get(tid1);
                if (val != 0) {
                    if (val > MAX_PAYLOAD) {
                        outOfRange.fetch_add(1, std::memory_order_relaxed);
                    }
                    validNonZeroReads.fetch_add(1, std::memory_order_relaxed);
                }
            });

    EXPECT_EQ(0u, outOfRange.load());
    EXPECT_GE(validNonZeroReads.load(), MIN_VALID_READS)
            << "Reader should have observed valid non-zero payloads during set()!";
}

TEST(ThreadMapTest, JobSystemAdoptEmancipatePattern) {
    constexpr uint32_t CAPACITY = 16;
    constexpr uint32_t THREAD_COUNT = 8;
    constexpr size_t ITERATIONS = 2000;

    ThreadMap<uint64_t> map(CAPACITY);
    std::atomic<uint32_t> slotMask{(1u << CAPACITY) - 1u};
    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    threads.reserve(THREAD_COUNT);

    for (uint32_t t = 0; t < THREAD_COUNT; ++t) {
        threads.emplace_back([&map, &slotMask, &start, t]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }

            for (size_t iter = 0; iter < ITERATIONS; ++iter) {
                // 1. Claim a slot from bitmask (simulating JobSystem::adopt)
                uint32_t mask = slotMask.load(std::memory_order_relaxed);
                uint32_t slot = 0;
                while (true) {
                    if (mask == 0) {
                        std::this_thread::yield();
                        mask = slotMask.load(std::memory_order_relaxed);
                        continue;
                    }
                    slot = static_cast<uint32_t>(utils::ctz(mask));
                    if (slotMask.compare_exchange_weak(mask, mask & ~(1u << slot),
                            std::memory_order_acquire, std::memory_order_relaxed)) {
                        break;
                    }
                }

                // 2. Set exclusive slot
                uint64_t const payload = (static_cast<uint64_t>(t) << 32) | iter;
                map.set(slot, payload);

                // 3. Verify self lookup
                EXPECT_TRUE(map.contains());
                EXPECT_EQ(payload, map.get());
                EXPECT_EQ(slot, map.findIndex());

                // 4. Erase slot (simulating JobSystem::emancipate)
                EXPECT_TRUE(map.eraseAt(slot));
                EXPECT_FALSE(map.contains());

                // 5. Release slot back to mask
                slotMask.fetch_or(1u << slot, std::memory_order_release);
            }
        });
    }

    start.store(true, std::memory_order_release);

    for (auto& thread : threads) {
        thread.join();
    }

    EXPECT_TRUE(map.empty());
}

TEST(ThreadMapTest, EraseAbaProtection) {
    // 200k set/verify/erase cycles on slot 1 while t1 hammers slot 0; 1000 t1
    // iterations ensure both threads execute concurrently.
    constexpr size_t MIN_T2_ITERATIONS = 200000u;
    constexpr uint32_t MIN_T1_ITERATIONS = 1000u;

    ThreadMap<uint64_t> map(2);
    std::atomic<uint32_t> stolenSlots{0};
    std::atomic<uint32_t> t1Iters{0};

    std::thread dummyA([] {});
    std::thread dummyB([] {});
    auto const tidA = dummyA.get_id();
    auto const tidB = dummyB.get_id();
    dummyA.join();
    dummyB.join();

    runTwoThreadStress(
            MIN_T2_ITERATIONS,
            [&]() { return t1Iters.load(std::memory_order_relaxed) >= MIN_T1_ITERATIONS; },
            [&](size_t, YieldGate& yieldGate) {
                map.set(1, 222, tidB);
                // Phase 0 yields while tidB is resident in slot 1; phase 1 yields after erase().
                yieldGate.yieldOnPhase(0, 2);
                if (!map.contains(tidB) || map.get(tidB) != 222) {
                    stolenSlots.fetch_add(1, std::memory_order_relaxed);
                }
                map.erase(tidB);
            },
            [&]() {
                map.set(0, 111, tidA);
                map.erase(tidA);
                map.erase(tidA);
                t1Iters.fetch_add(1, std::memory_order_relaxed);
            });

    EXPECT_EQ(0u, stolenSlots.load())
            << "erase(tidA) suffered from a race and unregistered tidB's slot!";
    EXPECT_GE(t1Iters.load(), MIN_T1_ITERATIONS);
}

TEST(ThreadMapTest, ConcurrentSlotReassignmentReaderConsistency) {
    constexpr uint64_t VAL1 = 0x1111222233334444ull;
    constexpr uint64_t VAL2 = 0xAAAABBBBCCCCDDDDull;
    // 200k full reassignment cycles (tid1 -> empty -> tid2 -> empty) on a single
    // slot; 50 hits per tid confirm the reader observed both assignments.
    constexpr size_t MIN_WRITER_ITERATIONS = 200000u;
    constexpr uint32_t MIN_HITS_PER_TID = 50u;

    ThreadMap<uint64_t> map(1);
    std::atomic<uint32_t> errors{0};
    std::atomic<uint32_t> hits1{0};
    std::atomic<uint32_t> hits2{0};

    std::thread t1([] {});
    std::thread t2([] {});
    auto const tid1 = t1.get_id();
    auto const tid2 = t2.get_id();
    t1.join();
    t2.join();

    runTwoThreadStress(
            MIN_WRITER_ITERATIONS,
            [&]() {
                return hits1.load(std::memory_order_relaxed) >= MIN_HITS_PER_TID &&
                        hits2.load(std::memory_order_relaxed) >= MIN_HITS_PER_TID;
            },
            [&](size_t, YieldGate& yieldGate) {
                map.set(0, VAL1, tid1);
                // Cycle yields across VAL1 live (0), VAL2 live (1), and empty (2).
                yieldGate.yieldOnPhase(0, 3);
                map.eraseAt(0);
                map.set(0, VAL2, tid2);
                yieldGate.yieldOnPhase(1, 3);
                map.eraseAt(0);
            },
            [&]() {
                uint64_t const v1 = map.get(tid1);
                if (v1 == VAL1) {
                    hits1.fetch_add(1, std::memory_order_relaxed);
                } else if (v1 != 0) {
                    errors.fetch_add(1, std::memory_order_relaxed);
                }

                uint64_t const v2 = map.get(tid2);
                if (v2 == VAL2) {
                    hits2.fetch_add(1, std::memory_order_relaxed);
                } else if (v2 != 0) {
                    errors.fetch_add(1, std::memory_order_relaxed);
                }
            });

    EXPECT_EQ(0u, errors.load())
            << "Reader observed torn or cross-thread value during slot reassignment!";
    EXPECT_GE(hits1.load(), MIN_HITS_PER_TID);
    EXPECT_GE(hits2.load(), MIN_HITS_PER_TID);
}

TEST(ThreadMapTest, DeterministicSlotReassignmentAbaProtection) {
    constexpr uint64_t VAL1 = 0x1111222233334444ull;
    constexpr uint64_t VAL2 = 0xAAAABBBBCCCCDDDDull;
    constexpr uint64_t VAL3 = 0x5555666677778888ull;

    using Stage = ThreadMapTestPeer::ReadSlotStage;

    std::thread t1([] {});
    std::thread t2([] {});
    auto const tid1 = t1.get_id();
    auto const tid2 = t2.get_id();
    t1.join();
    t2.join();

    // 1. Classic ABA across erase + reassignment to tid2 + reassignment back to tid1:
    //    value is loaded while tid2 owns the slot, then tid1 reclaims the slot before
    //    the post-read tid re-check. The seq counter must reject the stale tid2 value.
    {
        ThreadMap<uint64_t> map(1);
        map.set(0, VAL1, tid1);
        uint64_t const observed = ThreadMapTestPeer::getWithHook(map, tid1,
                [&](Stage const stage) {
                    if (stage == Stage::AFTER_SEQ_LOAD) {
                        EXPECT_TRUE(map.eraseAt(0));
                        map.set(0, VAL2, tid2);
                    } else if (stage == Stage::AFTER_VALUE_LOAD) {
                        EXPECT_TRUE(map.eraseAt(0));
                        map.set(0, VAL3, tid1);
                    }
                });
        EXPECT_EQ(0u, observed);
        EXPECT_EQ(VAL3, map.get(tid1));
    }

    // 2. Erase + reassignment to the same tid1 between seq load and value load must be rejected.
    {
        ThreadMap<uint64_t> map(1);
        map.set(0, VAL1, tid1);
        uint64_t const observed = ThreadMapTestPeer::getWithHook(map, tid1,
                [&](Stage const stage) {
                    if (stage == Stage::AFTER_SEQ_LOAD) {
                        EXPECT_TRUE(map.eraseAt(0));
                        map.set(0, VAL2, tid1);
                    }
                });
        EXPECT_EQ(0u, observed);
        EXPECT_EQ(VAL2, map.get(tid1));
    }

    // 3. Erase + reassignment to tid2 before value load must be rejected by the tid re-check.
    {
        ThreadMap<uint64_t> map(1);
        map.set(0, VAL1, tid1);
        uint64_t const observed = ThreadMapTestPeer::getWithHook(map, tid1,
                [&](Stage const stage) {
                    if (stage == Stage::AFTER_SEQ_LOAD) {
                        EXPECT_TRUE(map.eraseAt(0));
                        map.set(0, VAL2, tid2);
                    }
                });
        EXPECT_EQ(0u, observed);
        EXPECT_EQ(VAL2, map.get(tid2));
    }

    // 4. In-place value update for the same tid1 does not bump seq and remains readable.
    {
        ThreadMap<uint64_t> map(1);
        map.set(0, VAL1, tid1);
        uint64_t const observed = ThreadMapTestPeer::getWithHook(map, tid1,
                [&](Stage const stage) {
                    if (stage == Stage::AFTER_SEQ_LOAD) {
                        map.set(0, VAL3, tid1);
                    }
                });
        EXPECT_EQ(VAL3, observed);
    }
}


