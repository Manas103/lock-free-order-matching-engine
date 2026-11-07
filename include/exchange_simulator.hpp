// Ties the session layer, the latency model and the (unmodified) matching
// book into one deterministic, single-threaded exchange simulation.
//
// Deliberately single-threaded: the base matcher's concurrency and
// throughput are already measured and validated against a reference
// matcher and under real contention (see the base README). This extension
// asks a different question -- is the session correct and is the replay
// deterministic -- and a second thread would only add non-determinism to a
// test whose entire point is determinism. The gateway-to-match latency
// model's own reordering (via DelayQueue) is where "the network" lives in
// this simulation; the book itself processes one accepted request at a
// time, synchronously, exactly as the base matcher's single matching thread
// does.
#pragma once
#include <cstdint>
#include <vector>

#include "gateway_latency_model.hpp"
#include "intrusive_book.hpp"
#include "order_pool.hpp"
#include "order_types.hpp"
#include "session_gateway.hpp"
#include "session_protocol.hpp"

namespace lfmatch {

struct SimConfig {
    uint32_t pool_capacity = 1u << 20;
    size_t index_capacity = 1u << 21;
    ServerConfig server_cfg{};
    LatencyModelConfig latency_cfg{};
};

// One captured, applied event: the raw accepted frame plus the virtual time
// it was released to the book. This is exactly what a capture file records.
struct CapturedEvent {
    std::vector<uint8_t> raw_frame;
    uint64_t release_time_ns;
};

class SimulatedExchange {
public:
    explicit SimulatedExchange(const SimConfig& cfg)
        : cfg_(cfg),
          pool_(cfg.pool_capacity),
          book_(pool_, cfg.index_capacity),
          server_(cfg.server_cfg),
          latency_(cfg.latency_cfg) {
        trade_scratch_.reserve(64);
    }

    // Feeds one raw wire frame from the client. Returns the session verdict.
    // On Accepted, the request is placed on the latency-model delay queue
    // (not applied immediately) -- the caller must call drain_due() to let
    // virtual time advance and actually reach the book.
    Verdict offer(const std::vector<uint8_t>& raw, uint64_t enqueue_time_ns) {
        DecodedFrame f;
        const Verdict v = server_.on_frame(raw, f);
        if (v != Verdict::Accepted) return v;
        if (f.type == MsgType::NewOrder || f.type == MsgType::Cancel) {
            const uint64_t release = enqueue_time_ns + latency_.sample();
            delay_.push(release, CapturedEvent{raw, release});
            if (capture_) captured_->push_back(CapturedEvent{raw, release});
        }
        return v;
    }

    // Applies every delayed event whose release time is <= now. Returns the
    // number applied.
    size_t drain_due(uint64_t now_ns) {
        size_t n = 0;
        CapturedEvent ev;
        while (delay_.pop_due(now_ns, ev)) {
            apply(ev.raw_frame);
            ++n;
        }
        return n;
    }

    // End-of-session flush: applies whatever is still in the delay queue,
    // in release-time order, regardless of virtual "now". A real session
    // close drains in-flight messages rather than discarding them.
    size_t drain_all() {
        size_t n = 0;
        CapturedEvent ev;
        while (delay_.pop_any(ev)) {
            apply(ev.raw_frame);
            ++n;
        }
        return n;
    }

    void begin_capture(std::vector<CapturedEvent>* sink) {
        capture_ = true;
        captured_ = sink;
    }

    const IntrusiveBook<>& book() const { return book_; }
    const std::vector<Trade>& trades() const { return all_trades_; }

private:
    void apply(const std::vector<uint8_t>& raw) {
        DecodedFrame f;
        if (SessionCodec::decode(raw, f) != DecodeError::Ok) return;  // already validated once
        trade_scratch_.clear();
        if (f.type == MsgType::NewOrder) {
            const uint32_t idx = pool_.acquire();
            if (idx == kNullIdx) return;  // pool exhausted; dropped, not silently mis-booked
            OrderNode& n = pool_.node(idx);
            n.order_id = f.new_order.client_order_id;
            n.qty = f.new_order.qty;
            n.orig_qty = f.new_order.qty;
            n.price_idx = f.new_order.price_idx;
            n.side = f.new_order.side;
            n.resting = 0;
            n.next = kNullIdx;
            n.prev = kNullIdx;
            n.rest_seq = 0;

            OrderRequest req{};
            req.order_id = f.new_order.client_order_id;
            req.node_idx = idx;
            req.price_idx = f.new_order.price_idx;
            req.qty = f.new_order.qty;
            req.action = Action::New;
            req.side = f.new_order.side;
            req.is_market = f.new_order.is_market;
            book_.submit(req, trade_scratch_);
        } else if (f.type == MsgType::Cancel) {
            book_.cancel(f.cancel.client_order_id);
        }
        for (const Trade& t : trade_scratch_) all_trades_.push_back(t);
    }

    SimConfig cfg_;
    OrderPool pool_;
    IntrusiveBook<> book_;
    ServerSession server_;
    LatencyModel latency_;
    DelayQueue<CapturedEvent> delay_;
    std::vector<Trade> trade_scratch_;
    std::vector<Trade> all_trades_;
    bool capture_ = false;
    std::vector<CapturedEvent>* captured_ = nullptr;
};

}  // namespace lfmatch
