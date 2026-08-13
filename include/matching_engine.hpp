// The engine: N gateway rings in, one matching thread, one market-data
// seqlock out, one trade ring out.
//
// Where the lock-free boundary sits
// ---------------------------------
// Lock-free (in fact wait-free): the gateway rings, the trade ring, and the
// market-data writer.
// Lock-free with retry: the order pool's free list, and market-data readers.
// Not lock-free, by design: book mutation itself. Exactly one thread ever
// touches the book. A concurrently-mutable price-time-priority book is a
// research problem -- and even if you had one, matching is inherently a
// serialisation point, because "which resting order does this aggressor hit
// first" only has an answer once you have fixed an order of events. So the
// honest architecture is to make the *serialisation cheap* and to make sure
// nothing else in the system can ever block that one thread. That is what
// the structures around it are for.
//
// Fairness across gateways
// ------------------------
// Per-gateway rings buy zero-CAS ingest but hand the merge policy back to
// the consumer. This drains up to kDrainBatch requests per gateway per pass
// and then moves on, rather than draining a gateway to empty. A busy
// gateway can therefore delay a quiet one by at most kDrainBatch requests
// per pass instead of starving it indefinitely. That is a real policy
// decision with a real cost: a single shared MPMC queue would give exact
// arrival ordering for free, which this does not.
#pragma once
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include "intrusive_book.hpp"
#include "order_pool.hpp"
#include "order_types.hpp"
#include "seqlock_snapshot.hpp"
#include "spsc_ring_buffer.hpp"

namespace lfmatch {

class MatchingEngine {
public:
    struct Config {
        size_t num_gateways = 4;
        size_t ring_capacity = size_t{1} << 16;
        size_t trade_ring_capacity = size_t{1} << 16;
        uint32_t pool_capacity = uint32_t{1} << 20;
        size_t index_capacity = size_t{1} << 21;
        bool publish_market_data = true;
        // Rebuild and publish only when top-of-book actually moved. Cuts the
        // publish cost dramatically (see the benchmark) but conflates updates
        // that only touch depth levels 2..N -- readers still see a consistent
        // book, just not every deep-level change as its own tick. Real venues
        // make exactly this trade on their depth feeds.
        bool publish_on_top_of_book_change = false;
        bool record_arrivals = false;  // for the replay/linearizability check
        size_t arrivals_reserve = 0;
        bool measure_latency = false;
        size_t latency_reserve = 0;
    };

    static constexpr size_t kDrainBatch = 64;

    explicit MatchingEngine(const Config& cfg)
        : cfg_(cfg), pool_(cfg.pool_capacity), book_(pool_, cfg.index_capacity),
          trade_ring_(cfg.trade_ring_capacity) {
        rings_.reserve(cfg.num_gateways);
        for (size_t i = 0; i < cfg.num_gateways; ++i) {
            rings_.emplace_back(std::make_unique<SpscRingBuffer<OrderRequest>>(cfg.ring_capacity));
        }
        if (cfg.record_arrivals) arrivals_.reserve(cfg.arrivals_reserve);
        if (cfg.measure_latency) latency_ns_.reserve(cfg.latency_reserve);
        trade_scratch_.reserve(256);
    }

    OrderPool& pool() { return pool_; }
    SpscRingBuffer<OrderRequest>& ring(size_t gw) { return *rings_[gw]; }
    SpscRingBuffer<Trade>& trade_ring() { return trade_ring_; }
    const SeqlockPublisher& market_data() const { return md_; }
    const IntrusiveBook<>& book() const { return book_; }
    const std::vector<OrderRequest>& arrivals() const { return arrivals_; }
    const std::vector<uint64_t>& latency_ns() const { return latency_ns_; }
    uint64_t processed() const { return processed_.load(std::memory_order_relaxed); }
    // Valid once the matching thread has joined.
    uint64_t published() const { return published_; }

    // Matching thread body. Returns once `stop` is set *and* every ring has
    // been drained. Reading `stop` before the drain pass is what makes that
    // safe: producers publish `stop` with release after their final push, so
    // a pass that observes stop==true and then finds every ring empty has
    // provably seen every request.
    void run(std::atomic<bool>& stop) {
        for (;;) {
            const bool stopping = stop.load(std::memory_order_acquire);
            const size_t n = drain_pass();
            if (n == 0) {
                if (stopping) return;
                std::this_thread::yield();
            }
        }
    }

private:
    size_t drain_pass() {
        size_t handled = 0;
        OrderRequest req;
        for (auto& ring : rings_) {
            for (size_t k = 0; k < kDrainBatch; ++k) {
                if (!ring->pop(req)) break;
                handle(req);
                ++handled;
            }
        }
        if (handled) processed_.fetch_add(handled, std::memory_order_relaxed);
        return handled;
    }

    void handle(const OrderRequest& req) {
        if (cfg_.record_arrivals) arrivals_.push_back(req);

        trade_scratch_.clear();
        const auto t0 = cfg_.measure_latency ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
        switch (req.action) {
            case Action::New:
                book_.submit(req, trade_scratch_);
                break;
            case Action::Cancel:
                book_.cancel(req.order_id);
                break;
            case Action::ReduceQty:
                book_.reduce(req.order_id, req.qty);
                break;
        }
        if (cfg_.publish_market_data && top_of_book_moved()) {
            book_.build_snapshot(snap_);
            md_.publish(snap_);
            ++published_;
        }
        if (cfg_.measure_latency) {
            const auto t1 = std::chrono::steady_clock::now();
            latency_ns_.push_back(
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                                          .count()));
        }

        // Spin rather than drop: the correctness tests need every trade, and
        // a dropped execution report is not a thing a matching engine may do.
        for (const Trade& t : trade_scratch_) {
            while (!trade_ring_.push(t)) std::this_thread::yield();
        }
    }

    // Cheap gate in front of the (comparatively expensive) snapshot rebuild:
    // both best-price lookups are one bitmap scan and both quantity reads are
    // one array load. Always true when the mode is off, so the branch
    // collapses for callers that want every event published.
    bool top_of_book_moved() {
        if (!cfg_.publish_on_top_of_book_change) return true;
        int32_t bb = -1, ba = -1;
        uint64_t bq = 0, aq = 0;
        if (book_.best_bid(bb)) bq = book_.qty_at(Side::Buy, bb);
        if (book_.best_ask(ba)) aq = book_.qty_at(Side::Sell, ba);
        if (bb == last_bb_ && ba == last_ba_ && bq == last_bq_ && aq == last_aq_) return false;
        last_bb_ = bb;
        last_ba_ = ba;
        last_bq_ = bq;
        last_aq_ = aq;
        return true;
    }

    Config cfg_;
    OrderPool pool_;
    IntrusiveBook<> book_;
    std::vector<std::unique_ptr<SpscRingBuffer<OrderRequest>>> rings_;
    SpscRingBuffer<Trade> trade_ring_;
    SeqlockPublisher md_;
    BookSnapshot snap_;
    std::vector<Trade> trade_scratch_;
    std::vector<OrderRequest> arrivals_;
    std::vector<uint64_t> latency_ns_;
    int32_t last_bb_ = -2, last_ba_ = -2;
    uint64_t last_bq_ = 0, last_aq_ = 0;
    uint64_t published_ = 0;
    alignas(64) std::atomic<uint64_t> processed_{0};
};

}  // namespace lfmatch
