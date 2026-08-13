// Unit tests for the lock-free structures on their own, before any matching
// logic is layered on top. Several of these are multithreaded and are the
// primary ThreadSanitizer targets.
#include <atomic>
#include <cstdio>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

#include "check.hpp"
#include "gateway_simulator.hpp"
#include "order_index.hpp"
#include "order_pool.hpp"
#include "price_bitmap.hpp"
#include "seqlock_snapshot.hpp"
#include "spsc_ring_buffer.hpp"

using namespace lfmatch;

static void test_spsc_basic() {
    SpscRingBuffer<int> q(8);
    int v = 0;
    CHECK(!q.pop(v));  // empty
    for (int i = 0; i < 8; ++i) CHECK(q.push(i));
    CHECK(!q.push(99));  // full at capacity, not capacity-1
    for (int i = 0; i < 8; ++i) {
        CHECK(q.pop(v));
        CHECK_EQ(v, i);
    }
    CHECK(!q.pop(v));
    // Wrap-around: indices are monotonic counters, so this exercises the
    // mask path rather than a reset.
    for (int lap = 0; lap < 100; ++lap) {
        CHECK(q.push(lap));
        CHECK(q.pop(v));
        CHECK_EQ(v, lap);
    }
}

// Every item, exactly once, in order, across a real thread boundary.
static void test_spsc_threaded() {
    constexpr int kN = 500000;
    SpscRingBuffer<int> q(1024);
    std::atomic<bool> done{false};
    long long sum = 0;
    int last = -1;
    bool ordered = true;

    std::thread consumer([&] {
        int got = 0;
        int v;
        while (got < kN) {
            if (q.pop(v)) {
                if (v != last + 1) ordered = false;
                last = v;
                sum += v;
                ++got;
            } else {
                std::this_thread::yield();
            }
        }
        done.store(true, std::memory_order_release);
    });

    for (int i = 0; i < kN; ++i) {
        while (!q.push(i)) std::this_thread::yield();
    }
    consumer.join();

    CHECK(done.load(std::memory_order_acquire));
    CHECK_MSG(ordered, "SPSC delivered items out of order");
    const long long expect = (static_cast<long long>(kN) - 1) * kN / 2;
    CHECK_EQ(sum, expect);
}

static void test_pool_single_threaded() {
    OrderPool pool(16);
    CHECK_EQ(pool.free_count_unsafe(), 16u);
    std::vector<uint32_t> held;
    for (int i = 0; i < 16; ++i) {
        const uint32_t idx = pool.acquire();
        CHECK(idx != kNullIdx);
        held.push_back(idx);
    }
    CHECK_EQ(pool.acquire(), kNullIdx);  // exhausted -> backpressure
    CHECK_EQ(pool.free_count_unsafe(), 0u);

    // No slot handed out twice.
    std::set<uint32_t> uniq(held.begin(), held.end());
    CHECK_EQ(uniq.size(), size_t{16});

    for (uint32_t i : held) pool.release(i);
    CHECK_EQ(pool.free_count_unsafe(), 16u);
}

// The real ABA exercise: many threads hammering acquire/release on a small
// pool, which maximises slot reuse and therefore the chance that a stale
// head observation lines up with a recycled slot.
static void test_pool_threaded() {
    constexpr int kThreads = 8;
    constexpr int kIters = 200000;
    constexpr uint32_t kCapacity = 64;  // small on purpose: forces heavy reuse

    OrderPool pool(kCapacity);
    std::atomic<long long> ops{0};
    std::atomic<long long> starved{0};
    std::atomic<bool> corrupted{false};

    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t) {
        ts.emplace_back([&, t] {
            for (int i = 0; i < kIters; ++i) {
                const uint32_t idx = pool.acquire();
                if (idx == kNullIdx) {
                    starved.fetch_add(1, std::memory_order_relaxed);
                    std::this_thread::yield();
                    continue;
                }
                if (idx >= kCapacity) {
                    corrupted.store(true, std::memory_order_relaxed);
                    continue;
                }
                // Write a thread-private marker, then check nobody else
                // wrote to the same node while we owned it. A double-handout
                // (the classic ABA symptom) shows up here.
                OrderNode& n = pool.node(idx);
                n.order_id = (static_cast<uint64_t>(t) << 40) | static_cast<uint64_t>(i);
                const uint64_t expect = n.order_id;
                for (int spin = 0; spin < 4; ++spin) {
                    if (n.order_id != expect) {
                        corrupted.store(true, std::memory_order_relaxed);
                        break;
                    }
                }
                pool.release(idx);
                ops.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : ts) th.join();

    CHECK_MSG(!corrupted.load(), "pool handed the same slot to two owners at once");
    CHECK_EQ(pool.free_count_unsafe(), kCapacity);
    std::printf("  pool: %lld successful acquire/release pairs, %lld backpressure hits\n",
                ops.load(), starved.load());
}

static void test_bitmap() {
    PriceBitmap<8192> b;
    int32_t out;
    CHECK(b.empty());
    CHECK(!b.find_first(out));
    CHECK(!b.find_last(out));

    b.set(0);
    b.set(4095);
    b.set(8191);
    CHECK(b.find_first(out));
    CHECK_EQ(out, 0);
    CHECK(b.find_last(out));
    CHECK_EQ(out, 8191);
    CHECK(b.test(4095));
    CHECK(!b.test(4094));

    CHECK(b.find_next_above(0, out));
    CHECK_EQ(out, 4095);
    CHECK(b.find_next_above(4095, out));
    CHECK_EQ(out, 8191);
    CHECK(!b.find_next_above(8191, out));

    CHECK(b.find_next_below(8191, out));
    CHECK_EQ(out, 4095);
    CHECK(b.find_next_below(4095, out));
    CHECK_EQ(out, 0);
    CHECK(!b.find_next_below(0, out));

    b.clear(0);
    CHECK(b.find_first(out));
    CHECK_EQ(out, 4095);
    b.clear(4095);
    b.clear(8191);
    CHECK(b.empty());

    // Cross-check the whole structure against a plain std::set over a
    // randomised set/clear workload -- the summary level is exactly the kind
    // of thing that works for the cases you thought of and breaks on the
    // ones you did not.
    Rng rng(12345);
    std::set<int32_t> ref;
    PriceBitmap<8192> b2;
    bool ok = true;
    for (int i = 0; i < 200000 && ok; ++i) {
        const int32_t p = static_cast<int32_t>(rng.below(8192));
        if (rng.below(2)) {
            b2.set(p);
            ref.insert(p);
        } else {
            b2.clear(p);
            ref.erase(p);
        }
        if (ref.empty()) {
            ok = b2.empty() && !b2.find_first(out);
            continue;
        }
        int32_t lo, hi;
        ok = b2.find_first(lo) && lo == *ref.begin() && b2.find_last(hi) && hi == *ref.rbegin();
    }
    CHECK_MSG(ok, "bitmap disagreed with std::set reference");
}

static void test_order_index() {
    OrderIndex idx(1024);
    uint32_t v;
    CHECK(!idx.find(1, v));
    idx.insert(1, 10);
    idx.insert(2, 20);
    CHECK(idx.find(1, v));
    CHECK_EQ(v, 10u);
    CHECK(idx.erase(1));
    CHECK(!idx.find(1, v));
    CHECK(idx.find(2, v));
    CHECK_EQ(v, 20u);
    CHECK(!idx.erase(1));

    // Backward-shift deletion is the part that can silently corrupt probe
    // chains, so churn far more inserts/erases through the table than it has
    // slots and cross-check every step against std::unordered_map.
    Rng rng(999);
    OrderIndex t(4096);
    std::unordered_map<uint64_t, uint32_t> ref;
    bool ok = true;
    for (int i = 0; i < 300000 && ok; ++i) {
        const uint64_t key = rng.below(3000);
        if (rng.below(2)) {
            if (ref.size() < 1500) {
                const uint32_t val = rng.below(100000);
                t.insert(key, val);
                ref[key] = val;
            }
        } else {
            const bool a = t.erase(key);
            const bool b = ref.erase(key) > 0;
            ok = (a == b);
        }
        if (!ok) break;
        if (t.size() != ref.size()) {
            ok = false;
            break;
        }
        // Every live key must still be reachable after any shifting.
        if ((i % 1000) == 0) {
            for (const auto& kv : ref) {
                uint32_t got;
                if (!t.find(kv.first, got) || got != kv.second) {
                    ok = false;
                    break;
                }
            }
        }
    }
    CHECK_MSG(ok, "OrderIndex diverged from std::unordered_map");
}

// The seqlock property test: one writer publishing continuously, several
// readers validating a checksum over every snapshot they accept. Any torn
// read at all -- not just one that happens to look structurally wrong --
// fails the checksum.
static void test_seqlock_threaded() {
    constexpr int kReaders = 4;
    SeqlockPublisher pub;
    std::atomic<bool> stop{false};
    std::atomic<long long> torn{0};
    std::atomic<long long> accepted{0};
    std::atomic<long long> retries{0};

    std::vector<std::thread> readers;
    for (int r = 0; r < kReaders; ++r) {
        readers.emplace_back([&] {
            BookSnapshot s;
            long long local_ok = 0, local_torn = 0, local_retry = 0;
            while (!stop.load(std::memory_order_acquire)) {
                if (!pub.try_read(s)) {
                    ++local_retry;
                    continue;
                }
                ++local_ok;
                if (snapshot_checksum(s) != s.checksum) ++local_torn;
            }
            accepted.fetch_add(local_ok, std::memory_order_relaxed);
            torn.fetch_add(local_torn, std::memory_order_relaxed);
            retries.fetch_add(local_retry, std::memory_order_relaxed);
        });
    }

    BookSnapshot s;
    for (uint64_t v = 1; v <= 400000; ++v) {
        s.version = v;
        s.bid_levels = kSnapshotDepth;
        s.ask_levels = kSnapshotDepth;
        for (int i = 0; i < kSnapshotDepth; ++i) {
            s.bid_px[i] = static_cast<int32_t>(4000 - v % 97 - i);
            s.bid_qty[i] = v * 3 + static_cast<uint64_t>(i);
            s.ask_px[i] = static_cast<int32_t>(4001 + v % 89 + i);
            s.ask_qty[i] = v * 7 + static_cast<uint64_t>(i);
        }
        pub.publish(s);
    }
    stop.store(true, std::memory_order_release);
    for (auto& t : readers) t.join();

    CHECK_EQ(torn.load(), 0LL);
    CHECK(accepted.load() > 0);
    std::printf("  seqlock: %lld snapshots accepted, %lld retries (write in flight), %lld torn\n",
                accepted.load(), retries.load(), torn.load());
}

int main() {
    std::printf("== lock-free structure tests ==\n");
    test_spsc_basic();
    test_spsc_threaded();
    test_pool_single_threaded();
    test_pool_threaded();
    test_bitmap();
    test_order_index();
    test_seqlock_threaded();
    return lfcheck::finish("structures_test");
}
