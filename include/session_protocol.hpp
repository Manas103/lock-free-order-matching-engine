// Sequenced binary order-entry protocol, modeled on how real FIX/OUCH-style
// sessions work: every message carries a monotonic per-session sequence
// number, a logon must precede any order traffic, a sequence gap triggers a
// resend request rather than silent loss, and every frame is checksummed so
// a corrupted byte on the wire is caught before it is ever interpreted as a
// different, valid-looking message.
//
// This is a session-and-conformance layer, not a new wire format exercise:
// the point is "would a malformed or out-of-sequence client be caught and
// rejected without corrupting the book", which is exactly the claim this
// extension measures.
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

#include "crc32.hpp"
#include "order_types.hpp"

namespace lfmatch {

enum class MsgType : uint8_t {
    Logon = 1,
    Heartbeat = 2,
    NewOrder = 3,
    Cancel = 4,
    ResendRequest = 5,
    SequenceReset = 6,
    Logout = 7,
};

// Header is 13 bytes: length(4) + type(1) + seq(8). Every frame also carries
// a trailing 4-byte CRC32 over everything before it, including the header.
struct SessionNewOrder {
    uint64_t client_order_id;
    Side side;
    int32_t price_idx;
    uint32_t qty;
    bool is_market;
};

struct SessionCancel {
    uint64_t client_order_id;
};

struct SessionResendRequest {
    uint64_t begin_seq;
    uint64_t end_seq;
};

struct SessionSequenceReset {
    uint64_t new_seq;
};

struct SessionLogon {
    uint64_t session_id;
};

// Decoded frame, independent of the raw bytes it came from.
struct DecodedFrame {
    MsgType type;
    uint64_t seq;
    SessionNewOrder new_order{};
    SessionCancel cancel{};
    SessionResendRequest resend{};
    SessionSequenceReset reset{};
    SessionLogon logon{};
};

enum class DecodeError {
    Ok,
    TooShort,
    LengthMismatch,
    BadChecksum,
    UnknownType,
    WrongPayloadSize,
};

namespace detail {
inline void put_u32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v));
    out.push_back(static_cast<uint8_t>(v >> 8));
    out.push_back(static_cast<uint8_t>(v >> 16));
    out.push_back(static_cast<uint8_t>(v >> 24));
}
inline void put_u64(std::vector<uint8_t>& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(v >> (i * 8)));
}
inline uint32_t get_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint64_t get_u64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (i * 8);
    return v;
}
inline size_t payload_size(MsgType t) {
    switch (t) {
        case MsgType::Logon:
            return 8;
        case MsgType::Heartbeat:
            return 0;
        case MsgType::NewOrder:
            return 18;  // 8 + 1 + 4 + 4 + 1
        case MsgType::Cancel:
            return 8;
        case MsgType::ResendRequest:
            return 16;
        case MsgType::SequenceReset:
            return 8;
        case MsgType::Logout:
            return 0;
    }
    return 0;
}
}  // namespace detail

// Encodes one frame: [len:4][type:1][seq:8][payload][crc32:4]. `len` covers
// the whole frame including itself, so a receiver can read 4 bytes and know
// exactly how many more to read off the wire.
class SessionCodec {
public:
    static std::vector<uint8_t> encode_logon(uint64_t seq, uint64_t session_id) {
        std::vector<uint8_t> body;
        detail::put_u64(body, session_id);
        return frame(MsgType::Logon, seq, body);
    }
    static std::vector<uint8_t> encode_heartbeat(uint64_t seq) {
        return frame(MsgType::Heartbeat, seq, {});
    }
    static std::vector<uint8_t> encode_logout(uint64_t seq) {
        return frame(MsgType::Logout, seq, {});
    }
    static std::vector<uint8_t> encode_new_order(uint64_t seq, const SessionNewOrder& o) {
        std::vector<uint8_t> body;
        detail::put_u64(body, o.client_order_id);
        body.push_back(static_cast<uint8_t>(o.side));
        detail::put_u32(body, static_cast<uint32_t>(o.price_idx));
        detail::put_u32(body, o.qty);
        body.push_back(o.is_market ? 1 : 0);
        return frame(MsgType::NewOrder, seq, body);
    }
    static std::vector<uint8_t> encode_cancel(uint64_t seq, const SessionCancel& c) {
        std::vector<uint8_t> body;
        detail::put_u64(body, c.client_order_id);
        return frame(MsgType::Cancel, seq, body);
    }
    static std::vector<uint8_t> encode_resend_request(uint64_t seq,
                                                        const SessionResendRequest& r) {
        std::vector<uint8_t> body;
        detail::put_u64(body, r.begin_seq);
        detail::put_u64(body, r.end_seq);
        return frame(MsgType::ResendRequest, seq, body);
    }
    static std::vector<uint8_t> encode_sequence_reset(uint64_t seq,
                                                        const SessionSequenceReset& r) {
        std::vector<uint8_t> body;
        detail::put_u64(body, r.new_seq);
        return frame(MsgType::SequenceReset, seq, body);
    }

    static DecodeError decode(const std::vector<uint8_t>& raw, DecodedFrame& out) {
        if (raw.size() < 13 + 4) return DecodeError::TooShort;
        const uint32_t declared_len = detail::get_u32(raw.data());
        if (declared_len != raw.size()) return DecodeError::LengthMismatch;

        const uint32_t stored_crc = detail::get_u32(raw.data() + raw.size() - 4);
        const uint32_t actual_crc = Crc32::compute(raw.data(), raw.size() - 4);
        if (stored_crc != actual_crc) return DecodeError::BadChecksum;

        const uint8_t type_byte = raw[4];
        if (type_byte < 1 || type_byte > 7) return DecodeError::UnknownType;
        const MsgType type = static_cast<MsgType>(type_byte);
        const uint64_t seq = detail::get_u64(raw.data() + 5);

        const size_t payload_len = raw.size() - 13 - 4;
        if (payload_len != detail::payload_size(type)) return DecodeError::WrongPayloadSize;

        out = DecodedFrame{};
        out.type = type;
        out.seq = seq;
        const uint8_t* p = raw.data() + 13;
        switch (type) {
            case MsgType::Logon:
                out.logon.session_id = detail::get_u64(p);
                break;
            case MsgType::Heartbeat:
            case MsgType::Logout:
                break;
            case MsgType::NewOrder:
                out.new_order.client_order_id = detail::get_u64(p);
                out.new_order.side = static_cast<Side>(p[8]);
                out.new_order.price_idx = static_cast<int32_t>(detail::get_u32(p + 9));
                out.new_order.qty = detail::get_u32(p + 13);
                out.new_order.is_market = p[17] != 0;
                break;
            case MsgType::Cancel:
                out.cancel.client_order_id = detail::get_u64(p);
                break;
            case MsgType::ResendRequest:
                out.resend.begin_seq = detail::get_u64(p);
                out.resend.end_seq = detail::get_u64(p + 8);
                break;
            case MsgType::SequenceReset:
                out.reset.new_seq = detail::get_u64(p);
                break;
        }
        return DecodeError::Ok;
    }

private:
    static std::vector<uint8_t> frame(MsgType type, uint64_t seq,
                                       const std::vector<uint8_t>& body) {
        std::vector<uint8_t> out;
        const uint32_t total_len = static_cast<uint32_t>(13 + body.size() + 4);
        detail::put_u32(out, total_len);
        out.push_back(static_cast<uint8_t>(type));
        detail::put_u64(out, seq);
        out.insert(out.end(), body.begin(), body.end());
        const uint32_t crc = Crc32::compute(out.data(), out.size());
        detail::put_u32(out, crc);
        return out;
    }
};

}  // namespace lfmatch
