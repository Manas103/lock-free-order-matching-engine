// Exchange-simulator calibration: does fill probability depend on where in
// the queue an order rests, and how badly wrong is the simpler assumption
// that ignores queue position entirely?
//
// "Trade-through" is the naive assumption this calibrates against: treat
// every resting order at a touched price level as equally likely to fill,
// independent of how many orders are ahead of it. That is what a simulator
// implicitly assumes if it decides fills by "did the aggressor flow reach
// this price level" without modeling queue position at all. The calibrated
// model instead predicts a fill probability *per queue-rank bucket*, fit on
// one set of sessions and scored against a held-out set replayed through
// the real matching core -- the same core this repo already validates
// against a reference matcher, so "ground truth" here is the actual
// `IntrusiveBook`, not an assumed fill model.
//
// Rank is defined mechanically, not estimated: `IntrusiveBook::count_at`
// read immediately before an order rests is exactly the number of orders
// already ahead of it in that price level's FIFO list -- see
// `intrusive_book.hpp`. "Filled" means the order received at least one
// trade (partial or full) before it left the book, however it left (full
// fill, cancel after a partial, or reduce-to-zero); an order still resting
// unfilled at session end counts as not filled. That binary outcome is
// what a queue-aware fill model is actually trying to predict.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "gateway_simulator.hpp"
#include "intrusive_book.hpp"
#include "order_pool.hpp"
#include "order_types.hpp"

namespace lfmatch {

struct FillObservation {
    uint32_t rank;  // orders ahead at rest time (0 = front of queue)
    bool filled;    // received >=1 trade before leaving the book
};

// Replays one deterministic single-gateway session through the real
// matching core and records a FillObservation for every New limit order
// that actually comes to rest (marketable orders that fully trade away
// never rest, and are therefore not part of this study -- they were never
// exposed to queue risk in the first place).
class FillRankSession {
public:
    struct Params {
        uint64_t seed = 1;
        size_t num_requests = 300000;
        uint32_t pool_capacity = 1u << 18;
        size_t index_capacity_pow2 = 1u << 19;
    };

    static std::vector<FillObservation> run(const Params& p) {
        OrderPool pool(p.pool_capacity);
        IntrusiveBook<> book(pool, p.index_capacity_pow2);

        GatewaySimulator::Params gp;
        gp.seed = p.seed;
        GatewaySimulator sim(gp);

        // order_id -> rank at rest, for orders that are currently (or were)
        // resting. A second pass over `filled` at the end resolves outcomes.
        std::unordered_map<uint64_t, uint32_t> rank_at_rest;
        std::unordered_map<uint64_t, bool> filled;
        rank_at_rest.reserve(p.num_requests / 4);
        filled.reserve(p.num_requests / 4);

        std::vector<Trade> trades;
        OrderRequest req;
        for (size_t i = 0; i < p.num_requests; ++i) {
            if (!sim.next(pool, req)) break;  // pool exhausted; stop honestly

            if (req.action == Action::New) {
                const bool tracked = !req.is_market;
                const uint32_t rank_before =
                    tracked ? book.count_at(req.side, req.price_idx) : 0;
                trades.clear();
                book.submit(req, trades);
                for (const Trade& t : trades) filled[t.resting_order_id] = true;
                if (tracked && book.count_at(req.side, req.price_idx) > rank_before) {
                    // Count at this exact level grew by one order: this is
                    // the order that just rested, and it joined behind
                    // exactly `rank_before` others.
                    rank_at_rest.emplace(req.order_id, rank_before);
                }
            } else if (req.action == Action::Cancel) {
                book.cancel(req.order_id);
            } else {
                book.reduce(req.order_id, req.qty);
            }
        }

        std::vector<FillObservation> obs;
        obs.reserve(rank_at_rest.size());
        for (const auto& [oid, rank] : rank_at_rest) {
            const auto it = filled.find(oid);
            obs.push_back(FillObservation{rank, it != filled.end() && it->second});
        }
        return obs;
    }
};

// ---------------------------------------------------------------------
// Bucketing and calibration math. Pure functions over FillObservation
// vectors, independent of the matching core, so they can be unit tested
// against hand-computed numbers without running a session.
// ---------------------------------------------------------------------

// Quintile edges over `ranks`, i.e. 4 interior cut points that split the
// sorted ranks into 5 equal-count buckets. Computed once on the training
// set and reused, unchanged, to bucket the held-out set -- using held-out
// data to choose its own bucket edges would leak information the
// calibration is supposed to be scored without.
inline std::vector<uint32_t> quintile_edges(const std::vector<FillObservation>& obs) {
    std::vector<uint32_t> ranks;
    ranks.reserve(obs.size());
    for (const auto& o : obs) ranks.push_back(o.rank);
    std::sort(ranks.begin(), ranks.end());
    std::vector<uint32_t> edges;
    if (ranks.empty()) return edges;
    for (int k = 1; k < 5; ++k) {
        const size_t idx = std::min(ranks.size() - 1, (ranks.size() * static_cast<size_t>(k)) / 5);
        edges.push_back(ranks[idx]);
    }
    return edges;
}

inline int bucket_of(uint32_t rank, const std::vector<uint32_t>& edges) {
    int b = 0;
    for (uint32_t e : edges) {
        if (rank > e) ++b;
    }
    return std::min(b, 4);
}

// Empirical fill rate per bucket (NaN for an empty bucket, which a caller
// must treat as "unobserved", never as a zero rate).
inline std::vector<double> fill_rate_by_bucket(const std::vector<FillObservation>& obs,
                                                const std::vector<uint32_t>& edges) {
    uint64_t count[5] = {0, 0, 0, 0, 0};
    uint64_t fills[5] = {0, 0, 0, 0, 0};
    for (const auto& o : obs) {
        const int b = bucket_of(o.rank, edges);
        ++count[b];
        if (o.filled) ++fills[b];
    }
    std::vector<double> rate(5);
    for (int b = 0; b < 5; ++b) {
        rate[b] = count[b] == 0 ? std::nan("") : static_cast<double>(fills[b]) / count[b];
    }
    return rate;
}

inline double overall_fill_rate(const std::vector<FillObservation>& obs) {
    if (obs.empty()) return std::nan("");
    uint64_t fills = 0;
    for (const auto& o : obs) fills += o.filled ? 1 : 0;
    return static_cast<double>(fills) / obs.size();
}

// Mean absolute error, in percentage points, between a model's per-bucket
// prediction and the held-out ground truth rate, over however many buckets
// both sides actually observed.
inline double mean_abs_error_pp(const std::vector<double>& predicted,
                                 const std::vector<double>& ground_truth) {
    double sum = 0.0;
    int n = 0;
    for (size_t b = 0; b < predicted.size() && b < ground_truth.size(); ++b) {
        if (std::isnan(predicted[b]) || std::isnan(ground_truth[b])) continue;
        sum += std::abs(predicted[b] - ground_truth[b]) * 100.0;
        ++n;
    }
    return n == 0 ? std::nan("") : sum / n;
}

}  // namespace lfmatch
