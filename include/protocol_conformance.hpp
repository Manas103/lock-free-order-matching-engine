// Seeded protocol-defect corpus for the exchange-simulator conformance
// claim: take a clean, valid session and corrupt exactly one message at a
// time, in one of several realistic ways, then feed the corrupted stream to
// a fresh ServerSession and check that the corruption is rejected rather
// than silently applied to the book.
//
// "Caught" means the session layer returned anything other than Accepted
// for the corrupted frame -- not that it was classified into any specific
// bucket. A simulator's conformance job is to keep bad input off the book;
// which rejection reason fired is a diagnostic, not the pass/fail criterion.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "gateway_latency_model.hpp"
#include "session_gateway.hpp"
#include "session_protocol.hpp"

namespace lfmatch {

enum class DefectKind {
    SequenceGap,
    DuplicateSeq,
    BadChecksum,
    TruncatedFrame,
    InvalidSide,
    ZeroQty,
    OversizedQty,
    OutOfBandPrice,
    MessageBeforeLogon,
    SequenceRollback,
    Count,
};

inline const char* defect_name(DefectKind k) {
    switch (k) {
        case DefectKind::SequenceGap:
            return "sequence_gap";
        case DefectKind::DuplicateSeq:
            return "duplicate_seq";
        case DefectKind::BadChecksum:
            return "bad_checksum";
        case DefectKind::TruncatedFrame:
            return "truncated_frame";
        case DefectKind::InvalidSide:
            return "invalid_side";
        case DefectKind::ZeroQty:
            return "zero_qty";
        case DefectKind::OversizedQty:
            return "oversized_qty";
        case DefectKind::OutOfBandPrice:
            return "out_of_band_price";
        case DefectKind::MessageBeforeLogon:
            return "message_before_logon";
        case DefectKind::SequenceRollback:
            return "sequence_rollback";
        default:
            return "unknown";
    }
}

// Builds one clean ClientSession (logon + `n_orders` valid new orders, 0-
// based seq) and, for `kind != none`, corrupts the message at `target_idx`
// (an index into the logon+orders stream) according to `kind`. Returns the
// raw frame stream the server should see, and whether this is a "clean"
// run (no corruption applied, used for the false-reject check).
inline std::vector<std::vector<uint8_t>> build_defect_stream(DefectKind kind, uint64_t seed,
                                                               size_t n_orders,
                                                               int32_t price_levels) {
    LatencyRng rng(seed * 7919 + 13);
    std::vector<std::vector<uint8_t>> frames;
    frames.push_back(SessionCodec::encode_logon(0, seed));
    for (size_t i = 0; i < n_orders; ++i) {
        SessionNewOrder o{};
        o.client_order_id = 1000 + i;
        o.side = (rng.next() & 1) ? Side::Buy : Side::Sell;
        o.price_idx = static_cast<int32_t>(rng.next() % static_cast<uint64_t>(price_levels));
        o.qty = static_cast<uint32_t>(1 + rng.next() % 500);
        o.is_market = false;
        frames.push_back(SessionCodec::encode_new_order(i + 1, o));
    }
    if (kind == DefectKind::Count) return frames;

    const size_t target = 1 + (seed % n_orders);  // never corrupt the logon itself
    auto& raw = frames[target];
    switch (kind) {
        case DefectKind::SequenceGap: {
            DecodedFrame f;
            SessionCodec::decode(raw, f);
            SessionNewOrder dup = f.new_order;
            raw = SessionCodec::encode_new_order(f.seq + 3, dup);  // skip ahead
            break;
        }
        case DefectKind::DuplicateSeq: {
            raw = frames[target - 1];  // resend an already-accepted seq verbatim
            break;
        }
        case DefectKind::BadChecksum: {
            raw[raw.size() - 1] ^= 0xFF;  // flip a byte inside the trailing CRC
            break;
        }
        case DefectKind::TruncatedFrame: {
            raw.resize(raw.size() - 5);
            break;
        }
        case DefectKind::InvalidSide: {
            DecodedFrame f;
            SessionCodec::decode(raw, f);
            SessionNewOrder bad = f.new_order;
            raw = SessionCodec::encode_new_order(f.seq, bad);
            raw[21] = 9;  // side byte (header 13 + client_order_id 8), now neither 0 nor 1
            // CRC must be recomputed after hand-editing the payload byte.
            const uint32_t crc = Crc32::compute(raw.data(), raw.size() - 4);
            raw[raw.size() - 4] = static_cast<uint8_t>(crc);
            raw[raw.size() - 3] = static_cast<uint8_t>(crc >> 8);
            raw[raw.size() - 2] = static_cast<uint8_t>(crc >> 16);
            raw[raw.size() - 1] = static_cast<uint8_t>(crc >> 24);
            break;
        }
        case DefectKind::ZeroQty: {
            DecodedFrame f;
            SessionCodec::decode(raw, f);
            SessionNewOrder bad = f.new_order;
            bad.qty = 0;
            raw = SessionCodec::encode_new_order(f.seq, bad);
            break;
        }
        case DefectKind::OversizedQty: {
            DecodedFrame f;
            SessionCodec::decode(raw, f);
            SessionNewOrder bad = f.new_order;
            bad.qty = 0xFFFFFFFFu;
            raw = SessionCodec::encode_new_order(f.seq, bad);
            break;
        }
        case DefectKind::OutOfBandPrice: {
            DecodedFrame f;
            SessionCodec::decode(raw, f);
            SessionNewOrder bad = f.new_order;
            bad.price_idx = price_levels + 500;
            raw = SessionCodec::encode_new_order(f.seq, bad);
            break;
        }
        case DefectKind::MessageBeforeLogon: {
            frames.erase(frames.begin());  // drop the logon; first frame is now a NewOrder
            break;
        }
        case DefectKind::SequenceRollback: {
            DecodedFrame f;
            SessionCodec::decode(raw, f);
            raw = SessionCodec::encode_sequence_reset(f.seq, SessionSequenceReset{0});
            break;
        }
        default:
            break;
    }
    return frames;
}

struct ConformanceResult {
    int categories = 0;
    int caught = 0;
    int total = 0;
    int clean_false_rejects = 0;
    int clean_sessions = 0;
};

// Runs `per_category` seeded defects for each of the 9 real categories
// (DefectKind::Count excluded, it is the "no corruption" marker used by the
// clean-session check below) through a fresh ServerSession each time.
inline ConformanceResult run_conformance_suite(int per_category, size_t n_orders,
                                                int32_t price_levels) {
    ConformanceResult r;
    r.categories = static_cast<int>(DefectKind::Count);
    for (int k = 0; k < r.categories; ++k) {
        const DefectKind kind = static_cast<DefectKind>(k);
        for (int trial = 0; trial < per_category; ++trial) {
            const uint64_t seed = static_cast<uint64_t>(k) * 100003ull + static_cast<uint64_t>(trial) + 1;
            auto frames = build_defect_stream(kind, seed, n_orders, price_levels);
            ServerConfig scfg;
            scfg.price_levels = price_levels;
            ServerSession server(scfg);
            bool caught_here = false;
            for (const auto& raw : frames) {
                DecodedFrame out;
                const Verdict v = server.on_frame(raw, out);
                if (is_rejected(v)) {
                    caught_here = true;
                    break;
                }
            }
            ++r.total;
            if (caught_here) ++r.caught;
        }
    }
    return r;
}

// Runs `n_clean` entirely valid sessions through a fresh ServerSession each
// and counts any frame that was wrongly rejected -- the false-reject half
// of the claim.
inline void run_clean_sessions(int n_clean, size_t n_orders, int32_t price_levels,
                                ConformanceResult& r) {
    for (int trial = 0; trial < n_clean; ++trial) {
        const uint64_t seed = 900000ull + static_cast<uint64_t>(trial);
        auto frames = build_defect_stream(DefectKind::Count, seed, n_orders, price_levels);
        ServerConfig scfg;
        scfg.price_levels = price_levels;
        ServerSession server(scfg);
        ++r.clean_sessions;
        for (const auto& raw : frames) {
            DecodedFrame out;
            const Verdict v = server.on_frame(raw, out);
            if (is_rejected(v)) ++r.clean_false_rejects;
        }
    }
}

}  // namespace lfmatch
