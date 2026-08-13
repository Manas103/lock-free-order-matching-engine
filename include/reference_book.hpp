// Deliberately naive reference matcher: std::map of price -> std::deque of
// resting orders, one std::unordered_map for cancel lookup, allocation
// wherever the STL feels like it.
//
// This is the oracle, not the product. It is written to be *obviously*
// correct by inspection rather than fast: no bitmaps, no intrusive links, no
// pool, no index arithmetic. Every claim the fast book makes is checked by
// replaying the identical request sequence through this and diffing the
// resulting trade stream and book state exactly.
//
// (This is roughly the structure the sibling repo's engine uses for real.
// Using it as the test oracle here is on purpose: two independent
// implementations of the same specification are far more convincing than one
// implementation checked against its own assumptions.)
#pragma once
#include <cstdint>
#include <deque>
#include <map>
#include <unordered_map>
#include <vector>

#include "order_types.hpp"

namespace lfmatch {

class ReferenceBook {
public:
    struct RefOrder {
        uint64_t order_id;
        uint32_t qty;
    };

    void submit(const OrderRequest& req, uint32_t qty, std::vector<Trade>& out) {
        submitted_qty_ += qty;
        if (req.price_idx < 0 || req.price_idx >= price_levels_) {
            rejected_qty_ += qty;
            return;
        }
        uint32_t remaining = qty;
        if (req.side == Side::Buy) {
            while (remaining > 0 && !asks_.empty()) {
                auto it = asks_.begin();  // lowest ask
                if (!req.is_market && it->first > req.price_idx) break;
                auto& dq = it->second;
                while (remaining > 0 && !dq.empty()) {
                    RefOrder& r = dq.front();
                    const uint32_t q = remaining < r.qty ? remaining : r.qty;
                    out.push_back(Trade{r.order_id, req.order_id, it->first, q});
                    r.qty -= q;
                    remaining -= q;
                    traded_qty_ += q;
                    book_qty_ -= q;
                    if (r.qty == 0) {
                        loc_.erase(r.order_id);
                        dq.pop_front();
                    }
                }
                if (dq.empty()) asks_.erase(it);
            }
        } else {
            while (remaining > 0 && !bids_.empty()) {
                auto it = bids_.begin();  // highest bid (map is reverse-ordered)
                if (!req.is_market && it->first < req.price_idx) break;
                auto& dq = it->second;
                while (remaining > 0 && !dq.empty()) {
                    RefOrder& r = dq.front();
                    const uint32_t q = remaining < r.qty ? remaining : r.qty;
                    out.push_back(Trade{r.order_id, req.order_id, it->first, q});
                    r.qty -= q;
                    remaining -= q;
                    traded_qty_ += q;
                    book_qty_ -= q;
                    if (r.qty == 0) {
                        loc_.erase(r.order_id);
                        dq.pop_front();
                    }
                }
                if (dq.empty()) bids_.erase(it);
            }
        }

        if (remaining == 0) return;
        if (req.is_market) {
            discarded_qty_ += remaining;
            return;
        }
        if (req.side == Side::Buy) {
            bids_[req.price_idx].push_back({req.order_id, remaining});
        } else {
            asks_[req.price_idx].push_back({req.order_id, remaining});
        }
        loc_[req.order_id] = {req.side, req.price_idx};
        rested_qty_ += remaining;
        book_qty_ += remaining;
    }

    void cancel(uint64_t order_id) {
        auto it = loc_.find(order_id);
        if (it == loc_.end()) return;
        remove(it->second.side, it->second.price_idx, order_id, /*reduce_to=*/0);
        loc_.erase(it);
    }

    void reduce(uint64_t order_id, uint32_t new_qty) {
        auto it = loc_.find(order_id);
        if (it == loc_.end()) return;
        if (new_qty == 0) {
            remove(it->second.side, it->second.price_idx, order_id, 0);
            loc_.erase(it);
            return;
        }
        remove(it->second.side, it->second.price_idx, order_id, new_qty);
    }

    uint64_t submitted_qty() const { return submitted_qty_; }
    uint64_t traded_qty() const { return traded_qty_; }
    uint64_t rested_qty() const { return rested_qty_; }
    uint64_t cancelled_qty() const { return cancelled_qty_; }
    uint64_t discarded_qty() const { return discarded_qty_; }
    uint64_t rejected_qty() const { return rejected_qty_; }
    uint64_t book_qty() const { return book_qty_; }
    size_t resting_count() const { return loc_.size(); }

    uint64_t qty_at(Side side, int32_t px) const {
        // bids_ and asks_ are different types (the bid map is reverse-ordered
        // so that begin() is the best bid), so this cannot collapse into a
        // ternary over a common reference.
        if (side == Side::Buy) {
            auto it = bids_.find(px);
            return it == bids_.end() ? 0 : sum_qty(it->second);
        }
        auto it = asks_.find(px);
        return it == asks_.end() ? 0 : sum_qty(it->second);
    }

    bool best_bid(int32_t& px) const {
        if (bids_.empty()) return false;
        px = bids_.begin()->first;
        return true;
    }
    bool best_ask(int32_t& px) const {
        if (asks_.empty()) return false;
        px = asks_.begin()->first;
        return true;
    }

    void set_price_levels(int32_t n) { price_levels_ = n; }

private:
    static uint64_t sum_qty(const std::deque<RefOrder>& dq) {
        uint64_t t = 0;
        for (const auto& o : dq) t += o.qty;
        return t;
    }

    // reduce_to == 0 means remove entirely.
    void remove(Side side, int32_t px, uint64_t order_id, uint32_t reduce_to) {
        if (side == Side::Buy) {
            remove_in(bids_, px, order_id, reduce_to);
        } else {
            remove_in(asks_, px, order_id, reduce_to);
        }
    }

    template <typename MapT>
    void remove_in(MapT& m, int32_t px, uint64_t order_id, uint32_t reduce_to) {
        auto lit = m.find(px);
        if (lit == m.end()) return;
        auto& dq = lit->second;
        for (auto it = dq.begin(); it != dq.end(); ++it) {
            if (it->order_id != order_id) continue;
            if (reduce_to == 0) {
                cancelled_qty_ += it->qty;
                book_qty_ -= it->qty;
                dq.erase(it);
            } else {
                if (reduce_to >= it->qty) return;  // reduce-only
                const uint32_t delta = it->qty - reduce_to;
                it->qty = reduce_to;
                cancelled_qty_ += delta;
                book_qty_ -= delta;
            }
            break;
        }
        if (dq.empty()) m.erase(lit);
    }

    struct Loc {
        Side side;
        int32_t price_idx;
    };

    std::map<int32_t, std::deque<RefOrder>, std::greater<int32_t>> bids_;
    std::map<int32_t, std::deque<RefOrder>> asks_;
    std::unordered_map<uint64_t, Loc> loc_;

    int32_t price_levels_ = 8192;
    uint64_t submitted_qty_ = 0;
    uint64_t traded_qty_ = 0;
    uint64_t rested_qty_ = 0;
    uint64_t cancelled_qty_ = 0;
    uint64_t discarded_qty_ = 0;
    uint64_t rejected_qty_ = 0;
    uint64_t book_qty_ = 0;
};

}  // namespace lfmatch
