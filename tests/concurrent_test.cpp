// The concurrent test, and the one that justifies the whole architecture.
//
// Under real multi-threaded contention the *set* of trades is not
// reproducible run to run: which gateway's request reaches the matcher first
// depends on OS scheduling. So checking against a fixed expected output is
// meaningless. What must hold is stronger and testable:
//
//   For whatever order the matcher actually observed, the trade stream it
//   produced must be exactly the stream the reference matcher produces when
//   replayed over that same observed order.
//
// The matcher records the sequence it dequeued; after the run that sequence
// is replayed through the naive reference book and the two trade streams are
// diffed element by element. That is a linearizability-style check: it pins
// the concurrent engine to a sequential specification without pretending the
// interleaving was deterministic.
//
// Running at the same time: market-data readers validating a checksum over
// every snapshot they accept, and a trade consumer draining the output ring.
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "check.hpp"
#include "gateway_simulator.hpp"
#include "matching_engine.hpp"
#include "reference_book.hpp"

using namespace lfmatch;

int main(int argc, char** argv) {
    const size_t per_gateway = argc > 1 ? static_cast<size_t>(std::atoll(argv[1])) : 400000;
    const size_t num_gateways = argc > 2 ? static_cast<size_t>(std::atoll(argv[2])) : 4;
    const size_t num_readers = argc > 3 ? static_cast<size_t>(std::atoll(argv[3])) : 3;
    const size_t total = per_gateway * num_gateways;

    std::printf("== concurrent engine test ==\n");
    std::printf("  %zu gateways x %zu requests, %zu market-data readers\n", num_gateways,
                per_gateway, num_readers);

    MatchingEngine::Config cfg;
    cfg.num_gateways = num_gateways;
    cfg.ring_capacity = 1u << 14;
    cfg.trade_ring_capacity = 1u << 16;
    cfg.pool_capacity = 1u << 21;
    cfg.index_capacity = 1u << 22;
    cfg.publish_market_data = true;
    cfg.record_arrivals = true;
    cfg.arrivals_reserve = total + 16;
    MatchingEngine engine(cfg);

    std::atomic<bool> matcher_stop{false};
    std::atomic<bool> md_stop{false};
    std::atomic<bool> trades_stop{false};
    std::atomic<long long> pool_starved{0};
    std::atomic<long long> ring_full{0};

    // --- market-data readers ---------------------------------------------
    std::atomic<long long> torn{0}, accepted{0}, md_retries{0};
    std::atomic<long long> crossed{0};
    std::vector<std::thread> readers;
    for (size_t r = 0; r < num_readers; ++r) {
        readers.emplace_back([&] {
            BookSnapshot s;
            long long ok = 0, bad = 0, retry = 0, cross = 0;
            uint64_t last_version = 0;
            while (!md_stop.load(std::memory_order_acquire)) {
                if (!engine.market_data().try_read(s)) {
                    ++retry;
                    continue;
                }
                ++ok;
                if (snapshot_checksum(s) != s.checksum) ++bad;
                // A published snapshot must never show a crossed book.
                if (s.bid_levels > 0 && s.ask_levels > 0 && s.bid_px[0] >= s.ask_px[0]) ++cross;
                last_version = s.version;
            }
            (void)last_version;
            accepted.fetch_add(ok, std::memory_order_relaxed);
            torn.fetch_add(bad, std::memory_order_relaxed);
            md_retries.fetch_add(retry, std::memory_order_relaxed);
            crossed.fetch_add(cross, std::memory_order_relaxed);
        });
    }

    // --- trade consumer ---------------------------------------------------
    std::vector<Trade> observed_trades;
    observed_trades.reserve(total);
    std::thread trade_consumer([&] {
        Trade t;
        for (;;) {
            const bool stopping = trades_stop.load(std::memory_order_acquire);
            bool any = false;
            while (engine.trade_ring().pop(t)) {
                observed_trades.push_back(t);
                any = true;
            }
            if (!any) {
                if (stopping) return;
                std::this_thread::yield();
            }
        }
    });

    // --- matcher ----------------------------------------------------------
    std::thread matcher([&] { engine.run(matcher_stop); });

    // --- gateways ---------------------------------------------------------
    const auto t_start = std::chrono::steady_clock::now();
    std::vector<std::thread> gateways;
    for (size_t g = 0; g < num_gateways; ++g) {
        gateways.emplace_back([&, g] {
            GatewaySimulator::Params p;
            p.seed = 0xABCDEF ^ (g * 0x9E3779B9u);
            // Disjoint id space per gateway: no two sessions can ever mint
            // the same order id, which is what makes cancels unambiguous.
            p.order_id_base = (static_cast<uint64_t>(g) + 1) << 40;
            GatewaySimulator sim(p);
            auto& ring = engine.ring(g);
            long long starved = 0, full = 0;
            OrderRequest req;
            for (size_t i = 0; i < per_gateway; ++i) {
                while (!sim.next(engine.pool(), req)) {
                    ++starved;  // pool exhausted: real backpressure
                    std::this_thread::yield();
                }
                while (!ring.push(req)) {
                    ++full;
                    std::this_thread::yield();
                }
            }
            pool_starved.fetch_add(starved, std::memory_order_relaxed);
            ring_full.fetch_add(full, std::memory_order_relaxed);
        });
    }

    for (auto& t : gateways) t.join();
    // Release-store after the joins: every gateway push happens-before this,
    // so a matcher pass that reads stop==true and then drains empty has
    // provably seen the whole stream.
    matcher_stop.store(true, std::memory_order_release);
    matcher.join();
    const auto t_end = std::chrono::steady_clock::now();

    trades_stop.store(true, std::memory_order_release);
    trade_consumer.join();
    md_stop.store(true, std::memory_order_release);
    for (auto& t : readers) t.join();

    const double secs = std::chrono::duration<double>(t_end - t_start).count();
    std::printf("  processed %llu requests in %.2fs (%.0f orders/sec)\n",
                (unsigned long long)engine.processed(), secs,
                static_cast<double>(engine.processed()) / secs);
    std::printf("  gateway backpressure: %lld pool-exhausted waits, %lld ring-full waits\n",
                pool_starved.load(), ring_full.load());
    std::printf("  market data: %lld snapshots accepted, %lld retries, %lld torn, %lld crossed\n",
                accepted.load(), md_retries.load(), torn.load(), crossed.load());

    CHECK_EQ(engine.processed(), (uint64_t)total);
    CHECK_EQ(engine.arrivals().size(), total);
    CHECK_MSG(torn.load() == 0, "seqlock produced a torn snapshot");
    CHECK_MSG(crossed.load() == 0, "published snapshot showed a crossed book");
    CHECK(accepted.load() > 0);

    // --- linearizability-style replay -------------------------------------
    ReferenceBook ref;
    ref.set_price_levels(kDefaultPriceLevels);
    std::vector<Trade> ref_trades;
    ref_trades.reserve(observed_trades.size() + 16);
    for (const OrderRequest& req : engine.arrivals()) {
        switch (req.action) {
            case Action::New:
                ref.submit(req, req.qty, ref_trades);
                break;
            case Action::Cancel:
                ref.cancel(req.order_id);
                break;
            case Action::ReduceQty:
                ref.reduce(req.order_id, req.qty);
                break;
        }
    }

    std::printf("  replay: engine emitted %zu trades, reference produced %zu\n",
                observed_trades.size(), ref_trades.size());
    CHECK_EQ(observed_trades.size(), ref_trades.size());

    size_t first_diff = SIZE_MAX;
    const size_t n = observed_trades.size() < ref_trades.size() ? observed_trades.size()
                                                                : ref_trades.size();
    for (size_t i = 0; i < n; ++i) {
        if (!(observed_trades[i] == ref_trades[i])) {
            first_diff = i;
            break;
        }
    }
    CHECK_MSG(first_diff == SIZE_MAX,
              first_diff == SIZE_MAX ? "" : "trade streams diverge at index " +
                                                std::to_string(first_diff));

    CHECK_EQ(engine.book().traded_qty(), ref.traded_qty());
    CHECK_EQ(engine.book().rested_qty(), ref.rested_qty());
    CHECK_EQ(engine.book().cancelled_qty(), ref.cancelled_qty());
    CHECK_EQ(engine.book().book_qty(), ref.book_qty());
    CHECK_EQ(engine.book().resting_count(), ref.resting_count());

    std::string err;
    CHECK_MSG(engine.book().check_invariants(err), err);

    std::printf("  accounting: submitted=%llu traded=%llu rested=%llu cancelled=%llu "
                "discarded=%llu rejected=%llu still-resting=%llu\n",
                (unsigned long long)engine.book().submitted_qty(),
                (unsigned long long)engine.book().traded_qty(),
                (unsigned long long)engine.book().rested_qty(),
                (unsigned long long)engine.book().cancelled_qty(),
                (unsigned long long)engine.book().discarded_qty(),
                (unsigned long long)engine.book().rejected_qty(),
                (unsigned long long)engine.book().book_qty());

    return lfcheck::finish("concurrent_test");
}
