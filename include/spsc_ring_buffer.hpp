// Wait-free bounded single-producer/single-consumer ring buffer.
//
// Why not one shared multi-producer queue?
// -----------------------------------------
// A bounded MPMC queue (Vyukov's per-slot-sequence design) needs at least
// one compare_exchange per push, and every producer contends on the same
// enqueue cursor. This project instead gives *each* gateway thread its own
// SPSC ring and has the matcher drain them round-robin. That trade is:
//
//   + zero CAS anywhere on the ingest path -- push/pop are a relaxed load,
//     a plain store, and one release/acquire store. No retry loop at all,
//     so both operations are *wait-free*, not merely lock-free.
//   + no cross-producer cache-line contention: two gateways never touch
//     the same atomic.
//   - the consumer must poll N rings instead of one, so cost grows with
//     gateway count even when most rings are empty.
//   - global arrival order across gateways is now decided by the matcher's
//     polling policy, not by a single atomic cursor. Fairness becomes an
//     explicit design choice (see matching_engine.hpp) rather than a
//     property you inherit for free.
//
// The cached-index trick
// ----------------------
// A naive implementation loads the *other* side's atomic index on every
// operation, which drags a contended cache line across cores on every
// single push. Each side here keeps a private, non-atomic cached copy of
// the other's index and only re-reads the real atomic when the cached
// value claims the ring is full (producer) or empty (consumer). Under
// steady flow the shared line is touched once per lap, not once per item.
//
// Layout: head_ + cached_tail_ are producer-private state and share one
// cache line; tail_ + cached_head_ are consumer-private and share another.
// Splitting them this way is the whole point of the alignas -- if head_ and
// tail_ shared a line, every push would invalidate the consumer's copy and
// the cached-index optimisation would buy nothing.
#pragma once
#include <atomic>
#include <cstddef>
#include <vector>

namespace lfmatch {

template <typename T>
class SpscRingBuffer {
public:
    explicit SpscRingBuffer(size_t capacity_pow2)
        : capacity_(capacity_pow2), mask_(capacity_pow2 - 1), buf_(capacity_pow2) {}

    SpscRingBuffer(const SpscRingBuffer&) = delete;
    SpscRingBuffer& operator=(const SpscRingBuffer&) = delete;

    // Producer thread only.
    bool push(const T& v) noexcept {
        const size_t h = head_.load(std::memory_order_relaxed);  // we are the only writer
        if (h - cached_tail_ >= capacity_) {
            // Cached view says full -- pay for the shared line and re-check.
            cached_tail_ = tail_.load(std::memory_order_acquire);
            if (h - cached_tail_ >= capacity_) return false;
        }
        buf_[h & mask_] = v;
        // Release: everything written to buf_ (and to anything the payload
        // points at, e.g. the pool node this request refers to) happens
        // before the consumer's matching acquire on head_.
        head_.store(h + 1, std::memory_order_release);
        return true;
    }

    // Consumer thread only.
    bool pop(T& out) noexcept {
        const size_t t = tail_.load(std::memory_order_relaxed);  // we are the only writer
        if (t >= cached_head_) {
            cached_head_ = head_.load(std::memory_order_acquire);
            if (t >= cached_head_) return false;
        }
        out = buf_[t & mask_];
        // Release so the producer's `full` check cannot observe the slot as
        // reusable before we have finished copying out of it.
        tail_.store(t + 1, std::memory_order_release);
        return true;
    }

    // Approximate -- both indices are read without synchronisation, so this
    // is only ever a hint (used for progress reporting, never for control
    // flow that needs to be exact).
    size_t size_approx() const noexcept {
        return head_.load(std::memory_order_relaxed) - tail_.load(std::memory_order_relaxed);
    }

    size_t capacity() const noexcept { return capacity_; }

private:
    const size_t capacity_;
    const size_t mask_;
    std::vector<T> buf_;

    alignas(64) std::atomic<size_t> head_{0};
    size_t cached_tail_{0};  // producer-private

    alignas(64) std::atomic<size_t> tail_{0};
    size_t cached_head_{0};  // consumer-private

    alignas(64) char tail_pad_[64]{};  // keep the next object off our last line
};

}  // namespace lfmatch
