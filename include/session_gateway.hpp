// Server-side session validation plus a client-side send log that makes
// "resend on reconnect" possible.
//
// The client (ClientSession) assigns itself a monotonic sequence number on
// every message it sends and keeps every frame it has ever sent, in order.
// That log is what a real order-entry client keeps too: the exchange never
// stores your own messages for you, so if a connection drops mid-session the
// only way to prove nothing was lost is to resend from the client's own
// record of what it sent.
//
// The server (ServerSession) tracks the sequence number it expects next. A
// sequence higher than expected is a gap: rather than silently accepting it
// (which would corrupt the book's view of what order the client intended)
// or silently dropping it (which would lose an order), the server rejects it
// and the harness drives recovery by resending the client's log for exactly
// the missing range. A sequence at or below the highest one already accepted
// is a duplicate and is rejected outright, never re-applied to the book.
#pragma once
#include <cstdint>
#include <vector>

#include "session_protocol.hpp"

namespace lfmatch {

enum class Verdict {
    Accepted,
    Malformed,
    BadChecksum,
    GapDetected,
    DuplicateSeq,
    SequenceRollback,
    NotLoggedOn,
    AlreadyLoggedOn,
    AfterLogout,
    InvalidSide,
    InvalidQty,
    InvalidPrice,
    ResendRangeInvalid,
};

inline bool is_rejected(Verdict v) { return v != Verdict::Accepted; }

class ClientSession {
public:
    std::vector<uint8_t> send_new_order(const SessionNewOrder& o) {
        auto raw = SessionCodec::encode_new_order(next_seq_++, o);
        log_.push_back(raw);
        return raw;
    }
    std::vector<uint8_t> send_cancel(const SessionCancel& c) {
        auto raw = SessionCodec::encode_cancel(next_seq_++, c);
        log_.push_back(raw);
        return raw;
    }
    std::vector<uint8_t> send_logon(uint64_t session_id) {
        auto raw = SessionCodec::encode_logon(next_seq_++, session_id);
        log_.push_back(raw);
        return raw;
    }
    // Resends every logged frame whose seq is in [begin, end], in order --
    // exactly what a real client does when told (or when it infers, from a
    // reconnect) that a range did not get through.
    std::vector<std::vector<uint8_t>> resend(uint64_t begin, uint64_t end) const {
        std::vector<std::vector<uint8_t>> out;
        for (const auto& raw : log_) {
            DecodedFrame f;
            if (SessionCodec::decode(raw, f) != DecodeError::Ok) continue;
            if (f.seq >= begin && f.seq <= end) out.push_back(raw);
        }
        return out;
    }
    uint64_t next_seq() const { return next_seq_; }
    size_t log_size() const { return log_.size(); }

private:
    uint64_t next_seq_ = 0;
    std::vector<std::vector<uint8_t>> log_;
};

struct ServerConfig {
    int32_t price_levels = 8192;
    uint32_t max_qty = 1'000'000;
};

class ServerSession {
public:
    explicit ServerSession(const ServerConfig& cfg) : cfg_(cfg) {}

    // Returns the verdict and, when Accepted, fills `out`. Advances internal
    // state only on Accepted or on a legitimate SequenceReset.
    Verdict on_frame(const std::vector<uint8_t>& raw, DecodedFrame& out) {
        DecodedFrame f;
        const DecodeError de = SessionCodec::decode(raw, f);
        if (de == DecodeError::BadChecksum) return Verdict::BadChecksum;
        if (de != DecodeError::Ok) return Verdict::Malformed;

        if (f.type == MsgType::Logon) {
            if (logged_on_) return Verdict::AlreadyLoggedOn;
        } else if (!logged_on_) {
            return Verdict::NotLoggedOn;
        } else if (logged_out_) {
            return Verdict::AfterLogout;
        }

        if (f.seq < expected_seq_) return Verdict::DuplicateSeq;
        if (f.seq > expected_seq_) return Verdict::GapDetected;

        if (f.type == MsgType::SequenceReset) {
            if (f.reset.new_seq < expected_seq_) return Verdict::SequenceRollback;
            expected_seq_ = f.reset.new_seq;
            out = f;
            return Verdict::Accepted;
        }
        if (f.type == MsgType::ResendRequest) {
            if (f.resend.begin_seq > f.resend.end_seq) return Verdict::ResendRangeInvalid;
        }
        if (f.type == MsgType::NewOrder) {
            if (f.new_order.side != Side::Buy && f.new_order.side != Side::Sell) {
                return Verdict::InvalidSide;
            }
            if (f.new_order.qty == 0 || f.new_order.qty > cfg_.max_qty) {
                return Verdict::InvalidQty;
            }
            if (!f.new_order.is_market &&
                (f.new_order.price_idx < 0 || f.new_order.price_idx >= cfg_.price_levels)) {
                return Verdict::InvalidPrice;
            }
        }

        if (f.type == MsgType::Logon) logged_on_ = true;
        if (f.type == MsgType::Logout) logged_out_ = true;

        ++expected_seq_;
        out = f;
        return Verdict::Accepted;
    }

    uint64_t expected_seq() const { return expected_seq_; }

private:
    ServerConfig cfg_;
    uint64_t expected_seq_ = 0;
    bool logged_on_ = false;
    bool logged_out_ = false;
};

}  // namespace lfmatch
