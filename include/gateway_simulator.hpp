// Synthetic order flow for one gateway.
//
// Each gateway owns a disjoint order-id range and only ever cancels or
// amends its *own* orders, which is how a real session works and which is
// what makes multi-gateway runs meaningful rather than a free-for-all.
//
// The generator is fully deterministic for a given seed -- no clock reads,
// no thread ids, no global state -- so the exact same request stream can be
// replayed through the reference matcher. That determinism is what the
// correctness test is built on.
//
// Cancels target a bounded ring of recently submitted ids rather than a
// tracked live set, because the gateway genuinely does not know which of its
// orders have filled: it finds out from the execution stream, asynchronously.
// So a fair fraction of cancels land on orders that are already gone, which
// is exactly the race a real venue sees and which the book treats as a
// silent no-op.
#pragma once
#include <cstdint>
#include <vector>

#include "order_pool.hpp"
#include "order_types.hpp"

namespace lfmatch {

class Rng {
public:
    explicit Rng(uint64_t seed) : s_(seed ? seed : 0x9E3779B97F4A7C15ull) {}
    uint64_t next() {
        s_ ^= s_ >> 12;
        s_ ^= s_ << 25;
        s_ ^= s_ >> 27;
        return s_ * 0x2545F4914F6CDD1Dull;
    }
    uint32_t below(uint32_t n) { return static_cast<uint32_t>((next() >> 32) % n); }

private:
    uint64_t s_;
};

class GatewaySimulator {
public:
    struct Params {
        uint64_t seed = 1;
        uint64_t order_id_base = 0;
        int32_t price_levels = 8192;
        int32_t band = 40;       // how far from mid orders are placed
        uint32_t min_qty = 1;
        uint32_t max_qty = 500;
        uint32_t cancel_pct = 18;
        uint32_t reduce_pct = 7;
        uint32_t market_pct = 3;   // of New orders
        uint32_t cross_pct = 32;   // of New limit orders, priced to cross
        uint32_t reject_per_1000 = 1;  // priced outside the band on purpose
        size_t recent_ring = 4096;
    };

    explicit GatewaySimulator(const Params& p)
        : p_(p), rng_(p.seed), mid_(p.price_levels / 2), recent_(p.recent_ring, 0) {}

    // Fills `req`, allocating a pool node for New orders. Returns false only
    // when the pool is exhausted -- the caller's cue to back off, since the
    // matcher has not yet freed enough nodes.
    bool next(OrderPool& pool, OrderRequest& req) {
        if (rng_.below(64) == 0) {
            mid_ += static_cast<int32_t>(rng_.below(3)) - 1;
            const int32_t lo = p_.band + 2;
            const int32_t hi = p_.price_levels - p_.band - 2;
            if (mid_ < lo) mid_ = lo;
            if (mid_ > hi) mid_ = hi;
        }

        const uint32_t roll = rng_.below(100);
        if (recent_filled_ > 0 && roll < p_.cancel_pct) {
            req = {};
            req.order_id = pick_recent();
            req.node_idx = kNullIdx;
            req.action = Action::Cancel;
            return true;
        }
        if (recent_filled_ > 0 && roll < p_.cancel_pct + p_.reduce_pct) {
            req = {};
            req.order_id = pick_recent();
            req.node_idx = kNullIdx;
            req.action = Action::ReduceQty;
            req.qty = 1 + rng_.below(p_.max_qty / 2 + 1);
            return true;
        }

        const uint32_t idx = pool.acquire();
        if (idx == kNullIdx) return false;

        const uint64_t oid = p_.order_id_base + (seq_++);
        const Side side = rng_.below(2) ? Side::Buy : Side::Sell;
        const uint32_t qty = p_.min_qty + rng_.below(p_.max_qty - p_.min_qty + 1);
        const bool is_market = rng_.below(100) < p_.market_pct;

        int32_t px;
        if (rng_.below(1000) < p_.reject_per_1000) {
            // Deliberately outside the band, so the rejection path is
            // exercised in every long run rather than only in a unit test.
            px = side == Side::Buy ? p_.price_levels + 5 : -5;
        } else if (is_market) {
            px = mid_;  // ignored for market orders, but kept in range
        } else if (rng_.below(100) < p_.cross_pct) {
            px = side == Side::Buy ? mid_ + static_cast<int32_t>(rng_.below(p_.band))
                                   : mid_ - static_cast<int32_t>(rng_.below(p_.band));
        } else {
            px = side == Side::Buy ? mid_ - 1 - static_cast<int32_t>(rng_.below(p_.band))
                                   : mid_ + 1 + static_cast<int32_t>(rng_.below(p_.band));
        }

        OrderNode& n = pool.node(idx);
        n.order_id = oid;
        n.qty = qty;
        n.orig_qty = qty;
        n.price_idx = px;
        n.side = side;
        n.resting = 0;
        n.next = kNullIdx;
        n.prev = kNullIdx;
        n.rest_seq = 0;

        req = {};
        req.order_id = oid;
        req.node_idx = idx;
        req.price_idx = px;
        req.qty = qty;
        req.action = Action::New;
        req.side = side;
        req.is_market = is_market;

        recent_[recent_pos_] = oid;
        recent_pos_ = (recent_pos_ + 1) % recent_.size();
        if (recent_filled_ < recent_.size()) ++recent_filled_;
        return true;
    }

private:
    // Only ever picks from slots that have actually been written, so early
    // cancels target real order ids instead of the zero-initialised tail.
    uint64_t pick_recent() {
        return recent_[rng_.below(static_cast<uint32_t>(recent_filled_))];
    }

    Params p_;
    Rng rng_;
    int32_t mid_;
    uint64_t seq_ = 0;
    std::vector<uint64_t> recent_;
    size_t recent_pos_ = 0;
    size_t recent_filled_ = 0;
};

}  // namespace lfmatch
