// Demonstration binary: the textbook seqlock, with a plain (non-atomic)
// payload, and why this project does not use it.
//
// The algorithm below is the one every seqlock description shows, and it is
// what the Linux kernel does. On x86 it produces correct results. Under the
// C++ memory model it is still a data race -- the writer stores to `data_`
// and readers load from it with no happens-before edge between them, which
// is undefined behaviour regardless of what the hardware does.
//
// Build with -DBUILD_RACE_DEMO=ON and run under ThreadSanitizer to see the
// report. The version the engine actually uses (seqlock_snapshot.hpp) keeps
// the same algorithm but makes the payload relaxed atomics, which is
// well-defined, costs nothing extra on x86, and is TSan-clean.
//
//   cmake -DENABLE_TSAN=ON -DBUILD_RACE_DEMO=ON ..
//   setarch -R ./seqlock_race_demo
//
// (setarch -R disables ASLR; TSan's shadow-memory mapping does not survive
// the address-space layout WSL2 hands it otherwise.)
#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

#include "seqlock_snapshot.hpp"

using namespace lfmatch;

namespace {

class NaiveSeqlock {
public:
    // Same initial publish as the real implementation, so the only
    // difference between the two is plain vs. relaxed-atomic payload access
    // and any tearing measured here is attributable to that alone.
    NaiveSeqlock() { publish(BookSnapshot{}); }

    void publish(const BookSnapshot& in) noexcept {
        BookSnapshot s = in;
        s.checksum = snapshot_checksum(s);
        const uint32_t s0 = seq_.load(std::memory_order_relaxed);
        seq_.store(s0 + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        data_ = s;  // plain non-atomic store: races with every reader
        std::atomic_thread_fence(std::memory_order_release);
        seq_.store(s0 + 2, std::memory_order_relaxed);
    }

    bool try_read(BookSnapshot& out) const noexcept {
        const uint32_t s0 = seq_.load(std::memory_order_acquire);
        if (s0 & 1u) return false;
        out = data_;  // plain non-atomic load: races with the writer
        std::atomic_thread_fence(std::memory_order_acquire);
        return seq_.load(std::memory_order_relaxed) == s0;
    }

private:
    alignas(64) std::atomic<uint32_t> seq_{0};
    BookSnapshot data_{};
};

}  // namespace

int main() {
    std::printf("naive seqlock (plain payload) -- expect a ThreadSanitizer data-race report\n");
    NaiveSeqlock lock;
    std::atomic<bool> stop{false};
    std::atomic<long long> torn{0}, ok{0};

    std::vector<std::thread> readers;
    for (int r = 0; r < 3; ++r) {
        readers.emplace_back([&] {
            BookSnapshot s;
            while (!stop.load(std::memory_order_acquire)) {
                if (!lock.try_read(s)) continue;
                ok.fetch_add(1, std::memory_order_relaxed);
                if (snapshot_checksum(s) != s.checksum) torn.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    BookSnapshot s;
    for (uint64_t v = 1; v <= 200000; ++v) {
        s.version = v;
        s.bid_levels = kSnapshotDepth;
        s.ask_levels = kSnapshotDepth;
        for (int i = 0; i < kSnapshotDepth; ++i) {
            s.bid_px[i] = static_cast<int32_t>(4000 - i);
            s.bid_qty[i] = v + static_cast<uint64_t>(i);
            s.ask_px[i] = static_cast<int32_t>(4001 + i);
            s.ask_qty[i] = v * 2 + static_cast<uint64_t>(i);
        }
        lock.publish(s);
    }
    stop.store(true, std::memory_order_release);
    for (auto& t : readers) t.join();

    std::printf("accepted=%lld torn=%lld\n", ok.load(), torn.load());
    std::printf("Note: torn==0 here proves nothing -- the race is undefined behaviour\n"
                "whether or not this particular run happens to produce a wrong value.\n");
    return 0;
}
