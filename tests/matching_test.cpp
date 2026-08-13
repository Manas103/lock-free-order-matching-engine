// Matching correctness: hand-written edge cases first, then a large
// randomised stream diffed against the naive reference matcher.
#include <cstdio>
#include <string>
#include <vector>

#include "check.hpp"
#include "gateway_simulator.hpp"
#include "intrusive_book.hpp"
#include "order_pool.hpp"
#include "reference_book.hpp"

using namespace lfmatch;

namespace {

// Small helper so the hand-written cases read like order entry rather than
// pool bookkeeping.
struct Harness {
    OrderPool pool{4096};
    IntrusiveBook<> book{pool, 8192};
    std::vector<Trade> trades;

    void send(uint64_t id, Side side, int32_t px, uint32_t qty, bool market = false) {
        const uint32_t idx = pool.acquire();
        OrderNode& n = pool.node(idx);
        n.order_id = id;
        n.qty = qty;
        n.orig_qty = qty;
        n.price_idx = px;
        n.side = side;
        n.resting = 0;
        n.next = kNullIdx;
        n.prev = kNullIdx;
        n.rest_seq = 0;

        OrderRequest req{};
        req.order_id = id;
        req.node_idx = idx;
        req.price_idx = px;
        req.qty = qty;
        req.action = Action::New;
        req.side = side;
        req.is_market = market;
        book.submit(req, trades);
    }

    bool invariants_hold() {
        std::string err;
        const bool ok = book.check_invariants(err);
        if (!ok) std::printf("  invariant failure: %s\n", err.c_str());
        return ok;
    }
};

void test_rest_and_cross() {
    Harness h;
    h.send(1, Side::Sell, 100, 50);
    CHECK_EQ(h.trades.size(), size_t{0});
    CHECK_EQ(h.book.qty_at(Side::Sell, 100), uint64_t{50});
    int32_t px;
    CHECK(h.book.best_ask(px));
    CHECK_EQ(px, 100);
    CHECK(!h.book.best_bid(px));

    h.send(2, Side::Buy, 100, 30);  // crosses, partial fill of the resting order
    CHECK_EQ(h.trades.size(), size_t{1});
    CHECK_EQ(h.trades[0].resting_order_id, uint64_t{1});
    CHECK_EQ(h.trades[0].aggressor_order_id, uint64_t{2});
    CHECK_EQ(h.trades[0].qty, uint32_t{30});
    CHECK_EQ(h.trades[0].price_idx, 100);
    CHECK_EQ(h.book.qty_at(Side::Sell, 100), uint64_t{20});
    CHECK(!h.book.best_bid(px));  // fully filled aggressor rests nothing
    CHECK(h.invariants_hold());
}

// Price-time priority is the whole specification, so check it directly
// rather than inferring it from a trade count.
void test_time_priority() {
    Harness h;
    h.send(10, Side::Sell, 200, 10);
    h.send(11, Side::Sell, 200, 10);
    h.send(12, Side::Sell, 200, 10);
    h.send(13, Side::Buy, 200, 25);

    CHECK_EQ(h.trades.size(), size_t{3});
    CHECK_EQ(h.trades[0].resting_order_id, uint64_t{10});  // oldest first
    CHECK_EQ(h.trades[1].resting_order_id, uint64_t{11});
    CHECK_EQ(h.trades[2].resting_order_id, uint64_t{12});
    CHECK_EQ(h.trades[2].qty, uint32_t{5});  // partial on the third
    CHECK_EQ(h.book.qty_at(Side::Sell, 200), uint64_t{5});
    CHECK(h.invariants_hold());
}

// Better price wins over earlier arrival.
void test_price_priority() {
    Harness h;
    h.send(20, Side::Sell, 205, 10);  // arrives first, worse price
    h.send(21, Side::Sell, 203, 10);
    h.send(22, Side::Sell, 204, 10);
    h.send(23, Side::Buy, 210, 25);

    CHECK_EQ(h.trades.size(), size_t{3});
    CHECK_EQ(h.trades[0].price_idx, 203);
    CHECK_EQ(h.trades[1].price_idx, 204);
    CHECK_EQ(h.trades[2].price_idx, 205);
    CHECK(h.invariants_hold());
}

void test_limit_does_not_walk_past_limit() {
    Harness h;
    h.send(30, Side::Sell, 300, 10);
    h.send(31, Side::Sell, 305, 10);
    h.send(32, Side::Buy, 302, 25);  // may only take the 300 level

    CHECK_EQ(h.trades.size(), size_t{1});
    CHECK_EQ(h.trades[0].price_idx, 300);
    CHECK_EQ(h.book.qty_at(Side::Buy, 302), uint64_t{15});  // remainder rests
    CHECK_EQ(h.book.qty_at(Side::Sell, 305), uint64_t{10});
    CHECK(h.invariants_hold());
}

void test_market_order_semantics() {
    Harness h;
    h.send(40, Side::Sell, 400, 10);
    h.send(41, Side::Sell, 999, 10);       // far away, but a market order takes it
    h.send(42, Side::Buy, 0, 25, true);    // market: 25 wanted, 20 available

    CHECK_EQ(h.trades.size(), size_t{2});
    CHECK_EQ(h.book.discarded_qty(), uint64_t{5});  // unfilled remainder discarded
    int32_t px;
    CHECK(!h.book.best_bid(px));  // never rests
    CHECK(h.invariants_hold());

    // Market order into an empty book discards everything.
    Harness h2;
    h2.send(50, Side::Buy, 0, 7, true);
    CHECK_EQ(h2.trades.size(), size_t{0});
    CHECK_EQ(h2.book.discarded_qty(), uint64_t{7});
    CHECK(h2.invariants_hold());
}

void test_cancel_and_reduce() {
    Harness h;
    h.send(60, Side::Buy, 500, 100);
    h.book.cancel(999999);  // never existed: silent no-op
    CHECK_EQ(h.book.qty_at(Side::Buy, 500), uint64_t{100});

    h.book.reduce(60, 60);
    CHECK_EQ(h.book.qty_at(Side::Buy, 500), uint64_t{60});
    h.book.reduce(60, 80);  // reduce-only: never grows
    CHECK_EQ(h.book.qty_at(Side::Buy, 500), uint64_t{60});
    CHECK(h.invariants_hold());

    // Reduce keeps queue position -- order 60 must still fill before 61.
    h.send(61, Side::Buy, 500, 10);
    h.send(62, Side::Sell, 500, 65);
    CHECK_EQ(h.trades.size(), size_t{2});
    CHECK_EQ(h.trades[0].resting_order_id, uint64_t{60});
    CHECK_EQ(h.trades[0].qty, uint32_t{60});
    CHECK_EQ(h.trades[1].resting_order_id, uint64_t{61});
    CHECK(h.invariants_hold());

    h.book.cancel(61);
    int32_t px;
    CHECK(!h.book.best_bid(px));  // level emptied, bitmap bit cleared
    CHECK(h.invariants_hold());
}

void test_out_of_band_rejected() {
    Harness h;
    h.send(70, Side::Buy, kDefaultPriceLevels + 10, 5);
    h.send(71, Side::Sell, -3, 5);
    CHECK_EQ(h.book.rejected_qty(), uint64_t{10});
    CHECK_EQ(h.book.resting_count(), size_t{0});
    CHECK(h.invariants_hold());
}

// Nodes must come back to the pool. A leak here would eventually starve the
// gateways, which is the failure mode a pool-based design has to rule out.
void test_pool_is_returned() {
    Harness h;
    const uint32_t before = h.pool.free_count_unsafe();
    h.send(80, Side::Sell, 600, 10);
    h.send(81, Side::Buy, 600, 10);  // both fully filled
    CHECK_EQ(h.pool.free_count_unsafe(), before);
    h.send(82, Side::Sell, 601, 10);
    CHECK_EQ(h.pool.free_count_unsafe(), before - 1);  // one resting
    h.book.cancel(82);
    CHECK_EQ(h.pool.free_count_unsafe(), before);
}

// The main event: a long randomised stream through both implementations,
// diffed exactly.
void test_against_reference(size_t n_requests) {
    OrderPool pool(1u << 21);
    IntrusiveBook<> book(pool, 1u << 22);
    ReferenceBook ref;
    ref.set_price_levels(kDefaultPriceLevels);

    GatewaySimulator::Params p;
    p.seed = 0xC0FFEE;
    p.order_id_base = 1;
    GatewaySimulator sim(p);

    std::vector<OrderRequest> stream;
    stream.reserve(n_requests);
    std::vector<Trade> fast_trades, ref_trades;
    fast_trades.reserve(n_requests);
    ref_trades.reserve(n_requests);

    size_t exhausted = 0;
    for (size_t i = 0; i < n_requests; ++i) {
        OrderRequest req;
        if (!sim.next(pool, req)) {
            ++exhausted;
            break;
        }
        stream.push_back(req);
        switch (req.action) {
            case Action::New:
                book.submit(req, fast_trades);
                break;
            case Action::Cancel:
                book.cancel(req.order_id);
                break;
            case Action::ReduceQty:
                book.reduce(req.order_id, req.qty);
                break;
        }
    }
    CHECK_EQ(exhausted, size_t{0});

    for (const OrderRequest& req : stream) {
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

    std::printf("  replayed %zu requests -> %zu trades (fast) / %zu (reference)\n",
                stream.size(), fast_trades.size(), ref_trades.size());

    CHECK_EQ(fast_trades.size(), ref_trades.size());
    size_t first_diff = SIZE_MAX;
    const size_t n = fast_trades.size() < ref_trades.size() ? fast_trades.size()
                                                            : ref_trades.size();
    for (size_t i = 0; i < n; ++i) {
        if (!(fast_trades[i] == ref_trades[i])) {
            first_diff = i;
            break;
        }
    }
    CHECK_MSG(first_diff == SIZE_MAX,
              first_diff == SIZE_MAX ? "" : "trade streams diverge at index " +
                                                std::to_string(first_diff));

    // Full-depth book diff, every level on both sides.
    size_t level_mismatch = 0, levels_checked = 0;
    for (int32_t px = 0; px < kDefaultPriceLevels; ++px) {
        for (int s = 0; s < 2; ++s) {
            const Side side = s == 0 ? Side::Buy : Side::Sell;
            const uint64_t a = book.qty_at(side, px);
            const uint64_t b = ref.qty_at(side, px);
            if (a || b) ++levels_checked;
            if (a != b) ++level_mismatch;
        }
    }
    CHECK_EQ(level_mismatch, size_t{0});
    std::printf("  diffed %zu occupied price levels across both sides\n", levels_checked);

    CHECK_EQ(book.resting_count(), ref.resting_count());
    CHECK_EQ(book.traded_qty(), ref.traded_qty());
    CHECK_EQ(book.rested_qty(), ref.rested_qty());
    CHECK_EQ(book.cancelled_qty(), ref.cancelled_qty());
    CHECK_EQ(book.discarded_qty(), ref.discarded_qty());
    CHECK_EQ(book.rejected_qty(), ref.rejected_qty());
    CHECK_EQ(book.submitted_qty(), ref.submitted_qty());
    CHECK_EQ(book.book_qty(), ref.book_qty());

    std::string err;
    CHECK_MSG(book.check_invariants(err), err);

    std::printf("  accounting: submitted=%llu traded=%llu rested=%llu cancelled=%llu "
                "discarded=%llu rejected=%llu resting=%llu\n",
                (unsigned long long)book.submitted_qty(), (unsigned long long)book.traded_qty(),
                (unsigned long long)book.rested_qty(), (unsigned long long)book.cancelled_qty(),
                (unsigned long long)book.discarded_qty(),
                (unsigned long long)book.rejected_qty(), (unsigned long long)book.book_qty());
}

// Different seeds explore different orderings; a single seed proves much
// less than it looks like it does.
void test_multi_seed_soak(int seeds, size_t per_seed) {
    int failures = 0;
    for (int s = 0; s < seeds; ++s) {
        OrderPool pool(1u << 19);
        IntrusiveBook<> book(pool, 1u << 20);
        ReferenceBook ref;
        ref.set_price_levels(kDefaultPriceLevels);

        GatewaySimulator::Params p;
        p.seed = 0x51EED + static_cast<uint64_t>(s) * 7919;
        p.order_id_base = 1;
        GatewaySimulator sim(p);

        std::vector<OrderRequest> stream;
        std::vector<Trade> ft, rt;
        for (size_t i = 0; i < per_seed; ++i) {
            OrderRequest req;
            if (!sim.next(pool, req)) break;
            stream.push_back(req);
            if (req.action == Action::New) book.submit(req, ft);
            else if (req.action == Action::Cancel) book.cancel(req.order_id);
            else book.reduce(req.order_id, req.qty);
        }
        for (const OrderRequest& req : stream) {
            if (req.action == Action::New) ref.submit(req, req.qty, rt);
            else if (req.action == Action::Cancel) ref.cancel(req.order_id);
            else ref.reduce(req.order_id, req.qty);
        }
        std::string err;
        if (ft != rt || !book.check_invariants(err) || book.book_qty() != ref.book_qty()) {
            ++failures;
            std::printf("  seed %llu FAILED: %s\n", (unsigned long long)p.seed, err.c_str());
        }
    }
    CHECK_EQ(failures, 0);
    std::printf("  soak: %d seeds x %zu requests, all matched the reference\n", seeds, per_seed);
}

}  // namespace

int main(int argc, char** argv) {
    const size_t n = argc > 1 ? static_cast<size_t>(std::atoll(argv[1])) : 1000000;
    std::printf("== matching correctness tests ==\n");
    test_rest_and_cross();
    test_time_priority();
    test_price_priority();
    test_limit_does_not_walk_past_limit();
    test_market_order_semantics();
    test_cancel_and_reduce();
    test_out_of_band_rejected();
    test_pool_is_returned();
    std::printf("-- randomised diff against reference matcher --\n");
    test_against_reference(n);
    std::printf("-- multi-seed soak --\n");
    test_multi_seed_soak(25, 40000);
    return lfcheck::finish("matching_test");
}
