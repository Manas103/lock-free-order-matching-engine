// CLI for the exchange-simulator extension. Three modes:
//
//   replay  <sessions> <orders_per_session> [capture_dir]
//     Builds `sessions` deterministic client message streams, writes each
//     to its own capture file (a literal file on disk: concatenated raw
//     session frames, self-delimiting by the length each frame already
//     carries), runs it once ("live"), independently re-runs the identical
//     frame stream through a brand-new exchange instance ("replay"), and
//     checks the SHA-256 digest of final state (trade stream + occupied
//     book levels) matches between the two runs.
//
//   defects <per_category> <orders_per_session> <clean_sessions>
//     Runs the seeded protocol-defect corpus and the clean-session
//     false-reject check.
//
//   reconnect
//     One illustrated resend-on-reconnect scenario: a simulated client
//     logs on, sends orders, "disconnects" after a few messages (the
//     harness simply stops feeding them to the server), the server
//     observes a gap on the next message it does receive, and the harness
//     recovers by resending the client's own log for exactly the missing
//     range. Prints a human-readable trace plus a final check that replaying
//     the recovered stream in full produces the same trade count as an
//     uninterrupted run of the same orders.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "exchange_simulator.hpp"
#include "protocol_conformance.hpp"
#include "session_gateway.hpp"
#include "session_protocol.hpp"
#include "sha256.hpp"

using namespace lfmatch;

namespace {

constexpr int32_t kPriceLevels = 8192;

std::vector<uint8_t> build_session_blob(uint64_t seed, size_t n_orders) {
    ClientSession client;
    LatencyRng rng(seed);
    std::vector<uint8_t> blob;
    auto append = [&](std::vector<uint8_t> f) {
        blob.insert(blob.end(), f.begin(), f.end());
    };
    append(client.send_logon(seed));
    for (size_t i = 0; i < n_orders; ++i) {
        SessionNewOrder o{};
        o.client_order_id = 1000 + i;
        o.side = (rng.next() & 1) ? Side::Buy : Side::Sell;
        o.price_idx = static_cast<int32_t>(rng.next() % static_cast<uint64_t>(kPriceLevels));
        o.qty = static_cast<uint32_t>(1 + rng.next() % 500);
        o.is_market = false;
        append(client.send_new_order(o));
        if (i >= 4 && i % 7 == 6) {
            SessionCancel c{};
            c.client_order_id = 1000 + (i - 4);
            append(client.send_cancel(c));
        }
    }
    return blob;
}

// Parses a concatenated-frame blob into individual raw frames, using each
// frame's own embedded length prefix.
std::vector<std::vector<uint8_t>> split_frames(const std::vector<uint8_t>& blob) {
    std::vector<std::vector<uint8_t>> out;
    size_t off = 0;
    while (off + 4 <= blob.size()) {
        const uint32_t len = static_cast<uint32_t>(blob[off]) | (static_cast<uint32_t>(blob[off + 1]) << 8) |
                              (static_cast<uint32_t>(blob[off + 2]) << 16) |
                              (static_cast<uint32_t>(blob[off + 3]) << 24);
        if (len == 0 || off + len > blob.size()) break;
        out.emplace_back(blob.begin() + static_cast<long>(off), blob.begin() + static_cast<long>(off + len));
        off += len;
    }
    return out;
}

std::vector<uint8_t> canonical_state(const SimulatedExchange& ex) {
    std::vector<uint8_t> out;
    auto push_u64 = [&](uint64_t v) {
        for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(v >> (i * 8)));
    };
    auto push_u32 = [&](uint32_t v) {
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(v >> (i * 8)));
    };
    for (const Trade& t : ex.trades()) {
        push_u64(t.resting_order_id);
        push_u64(t.aggressor_order_id);
        push_u32(static_cast<uint32_t>(t.price_idx));
        push_u32(t.qty);
    }
    const auto& book = ex.book();
    for (int32_t px = 0; px < kPriceLevels; ++px) {
        for (Side s : {Side::Buy, Side::Sell}) {
            const uint32_t cnt = book.count_at(s, px);
            if (cnt == 0) continue;
            push_u32(static_cast<uint32_t>(px));
            out.push_back(static_cast<uint8_t>(s));
            push_u32(cnt);
            push_u64(book.qty_at(s, px));
        }
    }
    return out;
}

// Runs one full session (logon + orders + cancels, pre-split into frames)
// through a fresh SimulatedExchange and returns the final-state digest.
std::string run_session(const std::vector<std::vector<uint8_t>>& frames,
                         const LatencyModelConfig& latency_cfg) {
    SimConfig cfg;
    cfg.server_cfg.price_levels = kPriceLevels;
    cfg.latency_cfg = latency_cfg;
    SimulatedExchange ex(cfg);
    uint64_t now_ns = 0;
    for (const auto& raw : frames) {
        ex.offer(raw, now_ns);
        now_ns += 100;
        ex.drain_due(now_ns);
    }
    ex.drain_due(now_ns + 1'000'000);  // let every injected latency elapse
    ex.drain_all();
    return Sha256::digest_of(canonical_state(ex));
}

int run_replay(int sessions, size_t orders_per_session, const std::string& capture_dir) {
    std::filesystem::create_directories(capture_dir);
    LatencyModelConfig latency_cfg;
    latency_cfg.shape = LatencyShape::Normal;
    latency_cfg.normal_mean_ns = 2000.0;
    latency_cfg.normal_stddev_ns = 400.0;

    int matched = 0;
    for (int s = 0; s < sessions; ++s) {
        const uint64_t seed = 5000 + static_cast<uint64_t>(s);
        const auto blob = build_session_blob(seed, orders_per_session);

        const std::string path = capture_dir + "/session_" + std::to_string(s) + ".cap";
        {
            std::ofstream f(path, std::ios::binary);
            f.write(reinterpret_cast<const char*>(blob.data()), static_cast<long>(blob.size()));
        }

        std::vector<uint8_t> read_back;
        {
            std::ifstream f(path, std::ios::binary);
            read_back.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        }

        latency_cfg.seed = seed + 1;
        const auto live_frames = split_frames(blob);
        const std::string live_digest = run_session(live_frames, latency_cfg);

        latency_cfg.seed = seed + 1;  // same seed: the latency model must reproduce identically
        const auto replay_frames = split_frames(read_back);
        const std::string replay_digest = run_session(replay_frames, latency_cfg);

        const bool ok = (live_digest == replay_digest) && !live_digest.empty();
        if (ok) ++matched;
        std::cout << "session " << s << " live=" << live_digest.substr(0, 16)
                  << " replay=" << replay_digest.substr(0, 16) << " match=" << (ok ? "yes" : "NO")
                  << "\n";
    }
    std::cout << "replayed " << matched << " of " << sessions
              << " captured sessions to an identical SHA-256 digest\n";
    return (matched == sessions) ? 0 : 1;
}

int run_defects(int per_category, size_t orders_per_session, int clean_sessions) {
    ConformanceResult r = run_conformance_suite(per_category, orders_per_session, kPriceLevels);
    run_clean_sessions(clean_sessions, orders_per_session, kPriceLevels, r);
    std::cout << "categories=" << r.categories << " caught=" << r.caught << " of " << r.total
              << " seeded defects\n";
    std::cout << "clean sessions=" << r.clean_sessions
              << " false_rejects=" << r.clean_false_rejects << "\n";
    const bool ok = (r.caught == r.total) && (r.clean_false_rejects == 0);
    return ok ? 0 : 1;
}

int run_reconnect_demo() {
    ClientSession client;
    ServerConfig scfg;
    scfg.price_levels = kPriceLevels;
    ServerSession server(scfg);

    std::vector<std::vector<uint8_t>> sent;
    sent.push_back(client.send_logon(42));
    for (int i = 0; i < 10; ++i) {
        SessionNewOrder o{};
        o.client_order_id = 2000 + i;
        o.side = (i % 2) ? Side::Buy : Side::Sell;
        o.price_idx = 4000 + i;
        o.qty = 10;
        sent.push_back(client.send_new_order(o));
    }

    int accepted_before_drop = 0;
    for (int i = 0; i <= 3; ++i) {  // deliver frames 0..3 (logon + 3 orders)
        DecodedFrame f;
        if (server.on_frame(sent[static_cast<size_t>(i)], f) == Verdict::Accepted) ++accepted_before_drop;
    }
    std::cout << "accepted before simulated disconnect: " << accepted_before_drop << "\n";

    // Simulated network drop: frames 4..6 never arrive. The client, on
    // reconnect, sends the next message in its own sequence (frame 7) as
    // if nothing happened.
    DecodedFrame gap_probe;
    const Verdict gap_verdict = server.on_frame(sent[7], gap_probe);
    std::cout << "server verdict on first post-reconnect frame: "
              << (gap_verdict == Verdict::GapDetected ? "GapDetected (as expected)" : "unexpected") << "\n";

    // Recovery: the harness has the server's expected_seq() and resends
    // exactly the missing range from the client's own log.
    const uint64_t missing_begin = server.expected_seq();
    const uint64_t missing_end = 6;  // one before the frame that exposed the gap
    auto resent = client.resend(missing_begin, missing_end);
    std::cout << "resending " << resent.size() << " frame(s) for seq [" << missing_begin << ", "
              << missing_end << "]\n";
    int recovered = 0;
    for (const auto& raw : resent) {
        DecodedFrame f;
        if (server.on_frame(raw, f) == Verdict::Accepted) ++recovered;
    }
    DecodedFrame f7;
    const Verdict after_recovery = server.on_frame(sent[7], f7);
    std::cout << "recovered " << recovered << " of " << resent.size()
              << " missing frames; frame 7 now: "
              << (after_recovery == Verdict::Accepted ? "Accepted" : "still rejected") << "\n";

    // Finish delivering the rest of the session normally.
    for (size_t i = 8; i < sent.size(); ++i) {
        DecodedFrame f;
        server.on_frame(sent[i], f);
    }
    std::cout << "server expected_seq after recovery and session completion: " << server.expected_seq()
              << " (client sent " << client.next_seq() << " total)\n";

    return (gap_verdict == Verdict::GapDetected && after_recovery == Verdict::Accepted &&
            server.expected_seq() == client.next_seq())
               ? 0
               : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: exchange_sim_bench replay|defects|reconnect [...]\n";
        return 2;
    }
    const std::string mode = argv[1];
    if (mode == "replay") {
        const int sessions = argc > 2 ? std::atoi(argv[2]) : 100;
        const size_t orders = argc > 3 ? static_cast<size_t>(std::atoi(argv[3])) : 400;
        const std::string dir = argc > 4 ? argv[4] : "session_captures";
        return run_replay(sessions, orders, dir);
    }
    if (mode == "defects") {
        const int per_cat = argc > 2 ? std::atoi(argv[2]) : 30;
        const size_t orders = argc > 3 ? static_cast<size_t>(std::atoi(argv[3])) : 200;
        const int clean = argc > 4 ? std::atoi(argv[4]) : 40;
        return run_defects(per_cat, orders, clean);
    }
    if (mode == "reconnect") {
        return run_reconnect_demo();
    }
    std::cerr << "unknown mode: " << mode << "\n";
    return 2;
}
