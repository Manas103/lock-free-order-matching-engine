// A configurable gateway-to-match latency model: every accepted session
// message is assigned a virtual release time before the matcher is allowed
// to see it, so "how long does it take a message to travel from the
// gateway's wire to the matcher's book" is a stated, reproducible parameter
// of a simulation run rather than whatever the host's scheduler happened to
// do.
//
// This is deliberately a virtual clock, not wall time: a real sleep() per
// message would make a 300-session replay take hours and would make the
// result depend on OS jitter, defeating the point of a *deterministic*
// replay. The model still has to reorder messages that were enqueued in
// sequence order but assigned release times that cross each other --
// exactly the thing a real network does -- which is why the queue is a
// min-heap and not a plain FIFO.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <queue>
#include <vector>

namespace lfmatch {

// Deterministic RNG, independent of GatewaySimulator's so that enabling the
// latency model never perturbs the order flow it is delaying.
class LatencyRng {
public:
    explicit LatencyRng(uint64_t seed) : s_(seed ? seed : 0xD1B54A32D192ED03ull) {}
    uint64_t next() {
        s_ ^= s_ >> 12;
        s_ ^= s_ << 25;
        s_ ^= s_ >> 27;
        return s_ * 0x2545F4914F6CDD1Dull;
    }
    double uniform01() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }

private:
    uint64_t s_;
};

enum class LatencyShape { Fixed, Uniform, Normal };

struct LatencyModelConfig {
    LatencyShape shape = LatencyShape::Normal;
    uint64_t fixed_ns = 2000;
    uint64_t uniform_min_ns = 500;
    uint64_t uniform_max_ns = 5000;
    double normal_mean_ns = 2000.0;
    double normal_stddev_ns = 400.0;
    uint64_t seed = 42;
};

class LatencyModel {
public:
    explicit LatencyModel(const LatencyModelConfig& cfg) : cfg_(cfg), rng_(cfg.seed) {}

    uint64_t sample() {
        switch (cfg_.shape) {
            case LatencyShape::Fixed:
                return cfg_.fixed_ns;
            case LatencyShape::Uniform: {
                const uint64_t span = cfg_.uniform_max_ns - cfg_.uniform_min_ns;
                return cfg_.uniform_min_ns + static_cast<uint64_t>(rng_.uniform01() * span);
            }
            case LatencyShape::Normal: {
                // Box-Muller, deterministic from the seeded RNG above.
                const double u1 = std::max(rng_.uniform01(), 1e-12);
                const double u2 = rng_.uniform01();
                const double z = std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * 3.14159265358979323846 * u2);
                const double ns = cfg_.normal_mean_ns + z * cfg_.normal_stddev_ns;
                return ns > 0.0 ? static_cast<uint64_t>(ns) : 0;
            }
        }
        return 0;
    }

private:
    LatencyModelConfig cfg_;
    LatencyRng rng_;
};

// Holds items keyed by a release time (virtual nanoseconds) and releases
// them in non-decreasing release-time order, ties broken by submission
// order -- a stable reordering, not a random shuffle.
template <typename T>
class DelayQueue {
public:
    void push(uint64_t release_time_ns, T item) {
        heap_.push(Entry{release_time_ns, seq_++, std::move(item)});
    }
    bool empty() const { return heap_.empty(); }
    size_t size() const { return heap_.size(); }

    // Pops and returns the earliest-release item with release_time <=
    // `now_ns`. Returns false if nothing is due yet.
    bool pop_due(uint64_t now_ns, T& out) {
        if (heap_.empty() || heap_.top().release_time_ns > now_ns) return false;
        out = std::move(const_cast<Entry&>(heap_.top()).item);
        heap_.pop();
        return true;
    }
    // Drains everything regardless of release time, in release-time order --
    // used at end of a session to flush whatever is still in flight.
    bool pop_any(T& out) {
        if (heap_.empty()) return false;
        out = std::move(const_cast<Entry&>(heap_.top()).item);
        heap_.pop();
        return true;
    }
    uint64_t next_release_time() const { return heap_.top().release_time_ns; }

private:
    struct Entry {
        uint64_t release_time_ns;
        uint64_t seq;
        T item;
        bool operator>(const Entry& o) const {
            if (release_time_ns != o.release_time_ns) return release_time_ns > o.release_time_ns;
            return seq > o.seq;
        }
    };
    std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> heap_;
    uint64_t seq_ = 0;
};

}  // namespace lfmatch
