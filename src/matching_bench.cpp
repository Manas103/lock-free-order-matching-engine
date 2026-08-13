// Throughput and per-request processing latency under concurrent gateway
// load, plus the cost of publishing market data on every event.
//
// What "processing latency" means here: wall-clock time inside the single
// call that matches / cancels / amends one request against the book, i.e.
// the matching work itself, isolated from queueing. Under a saturating
// offline benchmark the end-to-end submit-to-processed time is dominated by
// queue depth (gateways generate far faster than one matcher can drain),
// which says more about the load generator than the engine -- so it is not
// reported as if it were a latency SLA.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "gateway_simulator.hpp"
#include "latency_stats.hpp"
#include "matching_engine.hpp"

using namespace lfmatch;

namespace {

struct RunResult {
    double seconds = 0;
    uint64_t processed = 0;
    uint64_t trades = 0;
    long long pool_starved = 0;
    long long ring_full = 0;
    long long md_accepted = 0;
    long long md_retries = 0;
    long long md_torn = 0;
    uint64_t published = 0;
};

RunResult run(size_t num_gateways, size_t per_gateway, bool publish_md, size_t num_readers,
              bool measure_latency, LatencySamples* out_latency, bool publish_on_change = false) {
    const size_t total = num_gateways * per_gateway;

    MatchingEngine::Config cfg;
    cfg.num_gateways = num_gateways;
    cfg.ring_capacity = 1u << 15;
    cfg.trade_ring_capacity = 1u << 17;
    cfg.pool_capacity = 1u << 21;
    cfg.index_capacity = 1u << 22;
    cfg.publish_market_data = publish_md;
    cfg.publish_on_top_of_book_change = publish_on_change;
    cfg.record_arrivals = false;
    cfg.measure_latency = measure_latency;
    cfg.latency_reserve = measure_latency ? total + 16 : 0;
    MatchingEngine engine(cfg);

    std::atomic<bool> matcher_stop{false}, md_stop{false}, trades_stop{false};
    std::atomic<long long> pool_starved{0}, ring_full{0};
    std::atomic<long long> md_accepted{0}, md_retries{0}, md_torn{0};
    std::atomic<uint64_t> trade_count{0};

    std::vector<std::thread> readers;
    for (size_t r = 0; r < num_readers; ++r) {
        readers.emplace_back([&] {
            BookSnapshot s;
            long long ok = 0, retry = 0, torn = 0;
            while (!md_stop.load(std::memory_order_acquire)) {
                if (!engine.market_data().try_read(s)) {
                    ++retry;
                    continue;
                }
                ++ok;
                if (snapshot_checksum(s) != s.checksum) ++torn;
            }
            md_accepted.fetch_add(ok, std::memory_order_relaxed);
            md_retries.fetch_add(retry, std::memory_order_relaxed);
            md_torn.fetch_add(torn, std::memory_order_relaxed);
        });
    }

    std::thread trade_consumer([&] {
        Trade t;
        uint64_t n = 0;
        for (;;) {
            const bool stopping = trades_stop.load(std::memory_order_acquire);
            bool any = false;
            while (engine.trade_ring().pop(t)) {
                ++n;
                any = true;
            }
            if (!any) {
                if (stopping) break;
                std::this_thread::yield();
            }
        }
        trade_count.store(n, std::memory_order_relaxed);
    });

    std::thread matcher([&] { engine.run(matcher_stop); });

    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> gateways;
    for (size_t g = 0; g < num_gateways; ++g) {
        gateways.emplace_back([&, g] {
            GatewaySimulator::Params p;
            p.seed = 0x1234567 ^ (g * 0x9E3779B9u);
            p.order_id_base = (static_cast<uint64_t>(g) + 1) << 40;
            GatewaySimulator sim(p);
            auto& ring = engine.ring(g);
            long long starved = 0, full = 0;
            OrderRequest req;
            for (size_t i = 0; i < per_gateway; ++i) {
                while (!sim.next(engine.pool(), req)) {
                    ++starved;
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
    matcher_stop.store(true, std::memory_order_release);
    matcher.join();
    const auto t1 = std::chrono::steady_clock::now();

    trades_stop.store(true, std::memory_order_release);
    trade_consumer.join();
    md_stop.store(true, std::memory_order_release);
    for (auto& t : readers) t.join();

    if (out_latency) {
        for (uint64_t v : engine.latency_ns()) out_latency->add(v);
    }

    RunResult r;
    r.seconds = std::chrono::duration<double>(t1 - t0).count();
    r.processed = engine.processed();
    r.trades = trade_count.load(std::memory_order_relaxed);
    r.pool_starved = pool_starved.load();
    r.ring_full = ring_full.load();
    r.md_accepted = md_accepted.load();
    r.md_retries = md_retries.load();
    r.md_torn = md_torn.load();
    r.published = engine.published();
    return r;
}

}  // namespace

int main(int argc, char** argv) {
    const size_t per_gateway = argc > 1 ? static_cast<size_t>(std::atoll(argv[1])) : 1000000;

    std::printf("== matching engine benchmark ==\n");
    std::printf("hardware_concurrency = %u\n\n", std::thread::hardware_concurrency());

    std::printf("--- throughput vs gateway count (market data published on every event, "
                "2 reader threads) ---\n");
    std::printf("%-10s %-14s %-16s %-14s %-12s %-12s\n", "gateways", "requests", "orders/sec",
                "trades", "pool waits", "ring waits");
    for (size_t g : {size_t{1}, size_t{2}, size_t{4}, size_t{8}}) {
        const RunResult r = run(g, per_gateway, /*publish_md=*/true, /*readers=*/2,
                                /*measure_latency=*/false, nullptr);
        std::printf("%-10zu %-14llu %-16.0f %-14llu %-12lld %-12lld\n", g,
                    (unsigned long long)r.processed,
                    static_cast<double>(r.processed) / r.seconds,
                    (unsigned long long)r.trades, r.pool_starved, r.ring_full);
    }

    std::printf("\n--- what market-data publication actually costs (4 gateways, 2 readers) ---\n");
    {
        const RunResult off = run(4, per_gateway, false, 0, false, nullptr);
        const RunResult every = run(4, per_gateway, true, 2, false, nullptr, false);
        const RunResult onchange = run(4, per_gateway, true, 2, false, nullptr, true);
        const double off_rate = static_cast<double>(off.processed) / off.seconds;
        const double every_rate = static_cast<double>(every.processed) / every.seconds;
        const double onchange_rate = static_cast<double>(onchange.processed) / onchange.seconds;
        std::printf("  no publication        : %10.0f orders/sec   (baseline)\n", off_rate);
        std::printf("  publish every event   : %10.0f orders/sec   (%.0f%% of baseline, %llu snapshots)\n",
                    every_rate, 100.0 * every_rate / off_rate,
                    (unsigned long long)every.published);
        std::printf("  publish on TOB change : %10.0f orders/sec   (%.0f%% of baseline, %llu snapshots"
                    " = %.1f%% of events)\n",
                    onchange_rate, 100.0 * onchange_rate / off_rate,
                    (unsigned long long)onchange.published,
                    100.0 * static_cast<double>(onchange.published) /
                        static_cast<double>(onchange.processed));
        std::printf("  readers saw %lld snapshots / %lld retries / %lld torn (every-event mode)\n",
                    every.md_accepted, every.md_retries, every.md_torn);
    }

    std::printf("\n--- per-request processing latency (4 gateways, market data on) ---\n");
    {
        LatencySamples lat(4 * per_gateway + 16);
        const RunResult r = run(4, per_gateway, true, 2, true, &lat);
        std::printf("  %llu requests in %.2fs\n", (unsigned long long)r.processed, r.seconds);
        lat.print("process(request)");
        std::printf("\n  Note: the timestamp pair around each request is itself ~20-40ns of\n"
                    "  the measurement, so p50 at this scale is near the clock's resolution\n"
                    "  floor, not a precise figure for the matching work alone.\n");
    }
    return 0;
}
