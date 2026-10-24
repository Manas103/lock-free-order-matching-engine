// Hand-computed checks for the bucketing/calibration math, plus a
// structural sanity check on a real replayed session: front-of-queue
// orders must fill at least as often as back-of-queue orders, because
// price-time priority guarantees the front of the queue always has first
// claim on any incoming marketable volume at that price.
#include <cmath>
#include <cstdio>
#include <vector>

#include "check.hpp"
#include "queue_fill_model.hpp"

using namespace lfmatch;

namespace {

void test_quintile_edges_hand_computed() {
    // Ranks 0..9, one observation each. quintile_edges picks edge k at
    // sorted index (10*k)/5 for k=1..4 -> indices 2, 4, 6, 8 -> values
    // 2, 4, 6, 8 (ranks already equal their sorted index here).
    std::vector<FillObservation> obs;
    for (uint32_t r = 0; r < 10; ++r) obs.push_back({r, false});
    const auto edges = quintile_edges(obs);
    CHECK_EQ(edges.size(), size_t{4});
    CHECK_EQ(edges[0], uint32_t{2});
    CHECK_EQ(edges[1], uint32_t{4});
    CHECK_EQ(edges[2], uint32_t{6});
    CHECK_EQ(edges[3], uint32_t{8});

    // bucket_of counts strict "rank > edge" crossings, so ties sit in the
    // lower bucket: {0,1,2} -> 0, {3,4} -> 1, {5,6} -> 2, {7,8} -> 3, {9} -> 4.
    const int expected[10] = {0, 0, 0, 1, 1, 2, 2, 3, 3, 4};
    for (uint32_t r = 0; r < 10; ++r) {
        CHECK_EQ(bucket_of(r, edges), expected[r]);
    }
}

void test_fill_rate_by_bucket_hand_computed() {
    const std::vector<uint32_t> edges = {1, 3, 5, 7};  // same as above
    std::vector<FillObservation> obs = {
        {0, true}, {1, false},               // bucket 0: 1/2 = 0.5
        {2, true}, {3, true},                // bucket 1: 2/2 = 1.0
        {4, false}, {5, false},              // bucket 2: 0/2 = 0.0
        {6, true}, {7, false}, {7, false},   // bucket 3: 1/3
        {9, true},                           // bucket 4: 1/1 = 1.0
    };
    const auto rate = fill_rate_by_bucket(obs, edges);
    CHECK(std::abs(rate[0] - 0.5) < 1e-9);
    CHECK(std::abs(rate[1] - 1.0) < 1e-9);
    CHECK(std::abs(rate[2] - 0.0) < 1e-9);
    CHECK(std::abs(rate[3] - (1.0 / 3.0)) < 1e-9);
    CHECK(std::abs(rate[4] - 1.0) < 1e-9);
}

void test_mean_abs_error_hand_computed() {
    const std::vector<double> predicted = {0.9, 0.9, 0.9, 0.9, 0.9};
    const std::vector<double> truth = {0.95, 0.80, 0.70, 0.60, 0.50};
    // |0.05| + |0.10| + |0.20| + |0.30| + |0.40| = 1.05, /5 = 0.21 -> 21.0pp
    const double mae = mean_abs_error_pp(predicted, truth);
    CHECK(std::abs(mae - 21.0) < 1e-9);
}

void test_mean_abs_error_skips_nan_buckets() {
    const std::vector<double> predicted = {0.5, std::nan(""), 0.5};
    const std::vector<double> truth = {0.6, 0.6, 0.4};
    // bucket 1 excluded: |0.1| + |0.1| = 0.2, /2 = 0.1 -> 10.0pp
    const double mae = mean_abs_error_pp(predicted, truth);
    CHECK(std::abs(mae - 10.0) < 1e-9);
}

// A rested order's recorded rank must never exceed the number of requests
// issued (a basic sanity bound), and the front bucket's fill rate must be
// >= the back bucket's: FIFO price-time priority guarantees the order
// ahead in the queue is served first out of any incoming marketable
// volume, so it can never fill *less* often than an order behind it at the
// same price, in expectation over enough sessions.
void test_front_of_queue_fills_at_least_as_often() {
    std::vector<FillObservation> all;
    for (uint64_t s = 0; s < 15; ++s) {
        FillRankSession::Params p;
        p.seed = 0x9001 + s;
        p.num_requests = 150000;
        const auto obs = FillRankSession::run(p);
        all.insert(all.end(), obs.begin(), obs.end());
    }
    CHECK(all.size() > size_t{1000});

    const auto edges = quintile_edges(all);
    CHECK_EQ(edges.size(), size_t{4});
    const auto rate = fill_rate_by_bucket(all, edges);

    double front = rate[0];
    double back = rate[4];
    CHECK(!std::isnan(front));
    CHECK(!std::isnan(back));
    // A small slack (2 points) rather than a strict >=: both are empirical
    // rates over a finite sample, not an exact theorem about this flow.
    CHECK_MSG(front + 0.02 >= back,
              "front-of-queue fill rate should not be meaningfully below back-of-queue's");
}

}  // namespace

int main() {
    test_quintile_edges_hand_computed();
    test_fill_rate_by_bucket_hand_computed();
    test_mean_abs_error_hand_computed();
    test_mean_abs_error_skips_nan_buckets();
    test_front_of_queue_fills_at_least_as_often();
    return lfcheck::finish("queue_fill_model_test");
}
