// Unit checks for the exchange-simulator extension: encode/decode round
// trip, corruption detection, sequence-gap/resend recovery, and SHA-256
// against the standard FIPS 180-4 known-answer vectors (so a bug in the
// hash itself, not just in how it is used, would be caught here rather
// than only showing up as a mismatched replay digest later).
#include <cstdio>
#include <vector>

#include "check.hpp"
#include "exchange_simulator.hpp"
#include "protocol_conformance.hpp"
#include "session_gateway.hpp"
#include "session_protocol.hpp"
#include "sha256.hpp"

using namespace lfmatch;

static void test_sha256_known_vectors() {
    CHECK_MSG(Sha256::digest_of({}) ==
                  "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
              "empty-string SHA-256 known-answer vector");
    std::vector<uint8_t> abc = {'a', 'b', 'c'};
    CHECK_MSG(Sha256::digest_of(abc) ==
                  "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
              "\"abc\" SHA-256 known-answer vector");
}

static void test_codec_round_trip() {
    SessionNewOrder o{};
    o.client_order_id = 12345;
    o.side = Side::Buy;
    o.price_idx = 4096;
    o.qty = 77;
    o.is_market = false;
    auto raw = SessionCodec::encode_new_order(9, o);
    DecodedFrame f;
    CHECK(SessionCodec::decode(raw, f) == DecodeError::Ok);
    CHECK(f.type == MsgType::NewOrder);
    CHECK_EQ(f.seq, uint64_t{9});
    CHECK_EQ(f.new_order.client_order_id, uint64_t{12345});
    CHECK(f.new_order.side == Side::Buy);
    CHECK_EQ(f.new_order.price_idx, int32_t{4096});
    CHECK_EQ(f.new_order.qty, uint32_t{77});
}

static void test_corrupted_checksum_is_rejected() {
    SessionCancel c{};
    c.client_order_id = 1;
    auto raw = SessionCodec::encode_cancel(1, c);
    raw.back() ^= 0x01;
    DecodedFrame f;
    CHECK(SessionCodec::decode(raw, f) == DecodeError::BadChecksum);
}

static void test_truncated_frame_is_rejected() {
    SessionCancel c{};
    c.client_order_id = 1;
    auto raw = SessionCodec::encode_cancel(1, c);
    raw.resize(raw.size() - 3);
    DecodedFrame f;
    const DecodeError e = SessionCodec::decode(raw, f);
    CHECK(e != DecodeError::Ok);
}

static void test_server_requires_logon_first() {
    ServerConfig scfg;
    ServerSession server(scfg);
    SessionCancel c{};
    c.client_order_id = 1;
    auto raw = SessionCodec::encode_cancel(0, c);
    DecodedFrame f;
    CHECK(server.on_frame(raw, f) == Verdict::NotLoggedOn);
}

static void test_gap_then_resend_recovers_exactly() {
    ClientSession client;
    ServerConfig scfg;
    ServerSession server(scfg);

    std::vector<std::vector<uint8_t>> sent;
    sent.push_back(client.send_logon(1));
    for (int i = 0; i < 5; ++i) {
        SessionNewOrder o{};
        o.client_order_id = static_cast<uint64_t>(100 + i);
        o.side = Side::Buy;
        o.price_idx = 10;
        o.qty = 1;
        sent.push_back(client.send_new_order(o));
    }

    DecodedFrame f;
    CHECK(server.on_frame(sent[0], f) == Verdict::Accepted);
    CHECK(server.on_frame(sent[1], f) == Verdict::Accepted);
    // sent[2], sent[3] dropped by the simulated network.
    CHECK(server.on_frame(sent[4], f) == Verdict::GapDetected);
    CHECK_EQ(server.expected_seq(), uint64_t{2});

    auto resent = client.resend(server.expected_seq(), 3);
    CHECK_EQ(resent.size(), size_t{2});
    for (const auto& raw : resent) {
        CHECK(server.on_frame(raw, f) == Verdict::Accepted);
    }
    CHECK(server.on_frame(sent[4], f) == Verdict::Accepted);
    CHECK_EQ(server.expected_seq(), uint64_t{5});
}

static void test_duplicate_seq_rejected_not_reapplied() {
    ClientSession client;
    ServerConfig scfg;
    ServerSession server(scfg);
    auto logon = client.send_logon(1);
    SessionNewOrder o{};
    o.client_order_id = 1;
    o.side = Side::Buy;
    o.price_idx = 10;
    o.qty = 1;
    auto order = client.send_new_order(o);

    DecodedFrame f;
    CHECK(server.on_frame(logon, f) == Verdict::Accepted);
    CHECK(server.on_frame(order, f) == Verdict::Accepted);
    CHECK(server.on_frame(order, f) == Verdict::DuplicateSeq);  // same frame again
}

static void test_deterministic_replay_matches_digest() {
    SimConfig cfg;
    cfg.server_cfg.price_levels = 8192;
    cfg.latency_cfg.shape = LatencyShape::Normal;
    cfg.latency_cfg.seed = 77;

    ClientSession client;
    std::vector<std::vector<uint8_t>> frames;
    frames.push_back(client.send_logon(77));
    for (int i = 0; i < 50; ++i) {
        SessionNewOrder o{};
        o.client_order_id = static_cast<uint64_t>(5000 + i);
        o.side = (i % 2) ? Side::Buy : Side::Sell;
        o.price_idx = 4000 + (i % 30);
        o.qty = static_cast<uint32_t>(1 + i);
        frames.push_back(client.send_new_order(o));
    }

    auto run_once = [&]() -> std::string {
        SimulatedExchange ex(cfg);
        uint64_t now = 0;
        for (const auto& raw : frames) {
            ex.offer(raw, now);
            now += 100;
            ex.drain_due(now);
        }
        ex.drain_due(now + 1'000'000);
        ex.drain_all();
        std::vector<uint8_t> blob;
        for (const Trade& t : ex.trades()) {
            const uint8_t* p = reinterpret_cast<const uint8_t*>(&t);
            blob.insert(blob.end(), p, p + sizeof(Trade));
        }
        return Sha256::digest_of(blob);
    };

    const std::string d1 = run_once();
    const std::string d2 = run_once();
    CHECK_MSG(d1 == d2, "digest mismatch: " + d1 + " vs " + d2);
}

static void test_conformance_corpus_catches_every_category() {
    ConformanceResult r = run_conformance_suite(5, 100, 8192);
    CHECK_EQ(r.caught, r.total);
    run_clean_sessions(10, 100, 8192, r);
    CHECK_EQ(r.clean_false_rejects, 0);
}

int main() {
    test_sha256_known_vectors();
    test_codec_round_trip();
    test_corrupted_checksum_is_rejected();
    test_truncated_frame_is_rejected();
    test_server_requires_logon_first();
    test_gap_then_resend_recovers_exactly();
    test_duplicate_seq_rejected_not_reapplied();
    test_deterministic_replay_matches_digest();
    test_conformance_corpus_catches_every_category();
    return lfcheck::finish("session_protocol_test");
}
