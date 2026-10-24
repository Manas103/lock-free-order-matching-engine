// Exchange-simulator calibration: fit a queue-rank-aware fill-probability
// model on one set of sessions, score it against replay ground truth from a
// disjoint held-out set, and compare it to the "trade-through" assumption
// that ignores queue rank entirely. See queue_fill_model.hpp for exactly
// what is measured and why.
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "queue_fill_model.hpp"

using namespace lfmatch;

namespace {

std::vector<FillObservation> pool_sessions(uint64_t seed_base, int n_sessions,
                                            size_t requests_per_session) {
    std::vector<FillObservation> all;
    for (int s = 0; s < n_sessions; ++s) {
        FillRankSession::Params p;
        p.seed = seed_base + static_cast<uint64_t>(s) * 0x9E3779B97F4A7C15ull;
        p.num_requests = requests_per_session;
        auto obs = FillRankSession::run(p);
        all.insert(all.end(), obs.begin(), obs.end());
    }
    return all;
}

}  // namespace

int main(int argc, char** argv) {
    const int n_sessions = argc > 1 ? std::atoi(argv[1]) : 20;
    const size_t requests_per_session = argc > 2 ? static_cast<size_t>(std::atoll(argv[2])) : 300000;

    std::printf("== exchange-simulator fill-model calibration ==\n");
    std::printf("training: %d sessions x %zu requests, seed base 0x1\n", n_sessions,
                requests_per_session);
    std::printf("held-out: %d sessions x %zu requests, seed base 0x2 (disjoint seeds)\n\n",
                n_sessions, requests_per_session);

    const auto train = pool_sessions(0x1, n_sessions, requests_per_session);
    const auto holdout = pool_sessions(0x2, n_sessions, requests_per_session);

    std::printf("training observations (orders that rested): %zu\n", train.size());
    std::printf("held-out observations (orders that rested): %zu\n\n", holdout.size());

    const auto edges = quintile_edges(train);
    const auto calibrated = fill_rate_by_bucket(train, edges);  // the queue-aware model's prediction
    const double trade_through_rate = overall_fill_rate(train);  // queue-blind prediction
    std::vector<double> trade_through(5, trade_through_rate);

    const auto ground_truth = fill_rate_by_bucket(holdout, edges);

    std::printf("%-6s %-10s %-16s %-16s %-16s\n", "rank", "n", "ground truth", "calibrated",
                "trade-through");
    for (int b = 0; b < 5; ++b) {
        uint64_t n = 0;
        for (const auto& o : holdout) {
            if (bucket_of(o.rank, edges) == b) ++n;
        }
        const char* label = b == 0 ? "Q1 (front)" : b == 4 ? "Q5 (back)" : "Qx";
        std::printf("%-6d %-10llu %-16.4f %-16.4f %-16.4f\n", b, (unsigned long long)n,
                    ground_truth[b], calibrated[b], trade_through[b]);
        (void)label;
    }

    const double mae_calibrated = mean_abs_error_pp(calibrated, ground_truth);
    const double mae_trade_through = mean_abs_error_pp(trade_through, ground_truth);

    std::printf("\ncalibrated model mean abs error vs. held-out ground truth: %.2f percentage points\n",
                mae_calibrated);
    std::printf("trade-through assumption mean abs error vs. held-out ground truth: %.2f percentage points\n",
                mae_trade_through);

    std::printf("\nbucket edges (orders ahead, inclusive upper bound): ");
    for (uint32_t e : edges) std::printf("%u ", e);
    std::printf("\n");
    return 0;
}
