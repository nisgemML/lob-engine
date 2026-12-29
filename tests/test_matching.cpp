// test_matching.cpp — end-to-end matching engine integration tests.
//
// Tests the full pipeline: MarketDataMsg → MatchingEngine → ExecutionReport.
// Validates both correctness and that the SPSC queues wire up properly.

#include "core/matching_engine.hpp"
#include <atomic>
#include <cstdio>
#include <thread>
#include <chrono>
#include <vector>
#include <cassert>

using namespace engine;
using namespace std::chrono_literals;

static int passed = 0;
static int failed = 0;

#define CHECK(cond, msg) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL [%s:%d] %s\n", __FILE__, __LINE__, msg); \
            ++failed; \
        } else { \
            ++passed; \
        } \
    } while(0)

// Poll the engine's outbound queue with a timeout.
static bool wait_for_report(MatchingEngine& eng, ExecutionReport& out,
                             int timeout_ms = 2000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (eng.poll_report(out)) return true;
        __builtin_ia32_pause();
    }
    return false;
}

static MarketDataMsg make_msg(MarketDataMsg::Type type, OrderId id,
                               SymbolId sym, Side side, Price price, Qty qty,
                               OrderType otype = OrderType::Limit) {
    MarketDataMsg m{};
    m.msg_type   = type;
    m.order_id   = id;
    m.symbol     = sym;
    m.side       = side;
    m.price      = price;
    m.qty        = qty;
    m.order_type = otype;
    return m;
}

// ── Tests ─────────────────────────────────────────────────────────────────────

static void test_cross_generates_report() {
    MatchingEngine eng;
    eng.register_symbol(0);
    eng.start();

    // Post a resting sell.
    auto sell = make_msg(MarketDataMsg::Type::NewOrder, 1, 0,
                         Side::Sell, to_price(100.0), 100);
    while (!eng.submit(sell)) {}
    std::this_thread::sleep_for(5ms);  // let engine process

    // Aggressive buy — should cross.
    auto buy  = make_msg(MarketDataMsg::Type::NewOrder, 2, 0,
                         Side::Buy,  to_price(100.0), 100);
    while (!eng.submit(buy)) {}

    ExecutionReport rpt;
    bool got = wait_for_report(eng, rpt);
    CHECK(got,                           "Execution report received");
    CHECK(rpt.exec_qty == 100,           "Fill qty == 100");
    CHECK(rpt.exec_price == to_price(100.0), "Fill price == 100.0");

    eng.stop();
}

static void test_cancel_before_match() {
    MatchingEngine eng;
    eng.register_symbol(0);
    eng.start();

    auto sell = make_msg(MarketDataMsg::Type::NewOrder, 10, 0,
                         Side::Sell, to_price(100.0), 200);
    while (!eng.submit(sell)) {}
    std::this_thread::sleep_for(5ms);

    auto cancel = make_msg(MarketDataMsg::Type::CancelOrder, 10, 0,
                           Side::Sell, 0, 0);
    while (!eng.submit(cancel)) {}
    std::this_thread::sleep_for(5ms);

    // Buy should NOT produce a fill (sell was cancelled).
    auto buy = make_msg(MarketDataMsg::Type::NewOrder, 11, 0,
                        Side::Buy, to_price(100.0), 200);
    while (!eng.submit(buy)) {}

    ExecutionReport rpt;
    bool got = wait_for_report(eng, rpt, 50);  // short timeout
    CHECK(!got, "No fill after cancel");

    eng.stop();
}

static void test_multi_symbol_isolation() {
    MatchingEngine eng;
    eng.register_symbol(0);
    eng.register_symbol(1);
    eng.start();

    // Sell on symbol 0 at 100.
    while (!eng.submit(make_msg(MarketDataMsg::Type::NewOrder, 20, 0,
                                Side::Sell, to_price(100.0), 100))) {}
    std::this_thread::sleep_for(5ms);

    // Buy on symbol 1 at 100 — different symbol, should NOT cross with symbol 0.
    while (!eng.submit(make_msg(MarketDataMsg::Type::NewOrder, 21, 1,
                                Side::Buy,  to_price(100.0), 100))) {}

    ExecutionReport rpt;
    bool got = wait_for_report(eng, rpt, 50);
    CHECK(!got, "Cross-symbol orders do not match");

    eng.stop();
}

static void test_throughput_smoke() {
    MatchingEngine eng;
    eng.register_symbol(0);
    eng.start();

    static constexpr int kOrders = 100'000;
    auto t0 = std::chrono::steady_clock::now();

    for (int i = 1; i <= kOrders; ++i) {
        Side s = (i % 2 == 0) ? Side::Buy : Side::Sell;
        auto msg = make_msg(MarketDataMsg::Type::NewOrder, i, 0, s,
                            to_price(100.0 + (i % 5) * 0.01), 100);
        while (!eng.submit(msg)) __builtin_ia32_pause();
    }

    // Wait for engine to drain.
    std::this_thread::sleep_for(200ms);
    eng.stop();

    auto elapsed = std::chrono::steady_clock::now() - t0;
    double sec = std::chrono::duration<double>(elapsed).count();
    double rate = kOrders / sec / 1e6;

    printf("  Throughput smoke: %.2f M msgs/sec (%d orders in %.1f ms)\n",
           rate, kOrders, sec * 1000.0);
    CHECK(eng.messages_processed() > 0, "Engine processed messages");
}

static void test_market_order_e2e() {
    MatchingEngine eng;
    eng.register_symbol(0);
    eng.start();

    // Rest a sell.
    while (!eng.submit(make_msg(MarketDataMsg::Type::NewOrder, 30, 0,
                                Side::Sell, to_price(50.0), 500))) {}
    std::this_thread::sleep_for(5ms);

    // Market buy for 300.
    while (!eng.submit(make_msg(MarketDataMsg::Type::NewOrder, 31, 0,
                                Side::Buy, 0, 300, OrderType::Market))) {}

    ExecutionReport rpt;
    bool got = wait_for_report(eng, rpt);
    CHECK(got,                "Market order filled");
    CHECK(rpt.exec_qty == 300, "Full fill for market order");

    eng.stop();
}

// Rest one large sell, then send `n` one-lot buys: n matches, n reports.
static void submit_matches(MatchingEngine& eng, int n) {
    while (!eng.submit(make_msg(MarketDataMsg::Type::NewOrder, 1, 0,
                                Side::Sell, to_price(100.0), Qty(n)))) {
        std::this_thread::yield();
    }
    for (int i = 0; i < n; ++i) {
        while (!eng.submit(make_msg(MarketDataMsg::Type::NewOrder, OrderId(i + 2), 0,
                                    Side::Buy, to_price(100.0), 1))) {
            std::this_thread::yield();
        }
    }
}

// Default policy: nobody reads, so the outbound queue overflows. Every report
// must be either delivered or counted as dropped.
static void test_full_outbound_queue_counts_drops() {
    constexpr int kMatches = 100'000;   // more than the 65,536-slot queue holds
    MatchingEngine eng;
    eng.register_symbol(0);
    eng.start(-1);
    submit_matches(eng, kMatches);
    eng.stop();

    uint64_t received = 0;
    ExecutionReport rpt;
    while (eng.poll_report(rpt)) ++received;
    CHECK(eng.matches_generated() == kMatches, "All orders matched");
    CHECK(eng.reports_dropped() > 0,           "Overflow is counted");
    CHECK(received + eng.reports_dropped() == kMatches, "Received + dropped == matches");
}

// Opt-in policy: with a separate reader, the engine waits and loses nothing.
static void test_wait_when_outbound_full_loses_nothing() {
    constexpr int kMatches = 200'000;
    MatchingEngine eng;
    eng.register_symbol(0);
    eng.set_wait_when_outbound_full(true);
    eng.start(-1);

    std::atomic<bool> stopped{false};
    uint64_t received = 0;
    std::thread reader([&] {
        std::this_thread::sleep_for(50ms);   // start late so the queue fills
        ExecutionReport rpt;
        for (;;) {
            const bool last_pass = stopped.load(std::memory_order_acquire);
            while (eng.poll_report(rpt)) ++received;
            if (last_pass) break;
            std::this_thread::yield();
        }
    });
    submit_matches(eng, kMatches);
    eng.stop();                              // reader is still running here
    stopped.store(true, std::memory_order_release);
    reader.join();

    CHECK(eng.reports_dropped() == 0, "Nothing dropped");
    CHECK(received == kMatches,       "Every report received");
}

static MarketDataMsg cancel_msg(OrderId id) {
    MarketDataMsg m{};
    m.msg_type = MarketDataMsg::Type::CancelOrder;
    m.order_id = id;
    return m;
}

// Every refusal must come back to the sender, with the right reason.
static void test_rejects_are_reported() {
    using T = MarketDataMsg::Type;
    MatchingEngine eng;
    eng.register_symbol(0);
    eng.set_report_rejects(true);
    eng.start(-1);
    auto send = [&](const MarketDataMsg& m) {
        while (!eng.submit(m)) std::this_thread::yield();
    };
    auto expect = [&](OrderId id, RejectReason why, Qty leaves, const char* what) {
        ExecutionReport r{};
        CHECK(wait_for_report(eng, r), what);
        CHECK(r.exec_type == ExecType::Rejected && r.reject_reason == why, what);
        CHECK(r.order_id == id && r.exec_qty == 0 && r.leaves_qty == leaves, what);
    };

    send(make_msg(T::NewOrder, 1, 0, Side::Sell, to_price(100.0), 50));
    send(make_msg(T::NewOrder, 1, 0, Side::Sell, to_price(101.0), 5));
    expect(1, RejectReason::DuplicateOrderId, 5, "duplicate live id");

    send(make_msg(T::NewOrder, 2, 0, Side::Buy, to_price(100.0), 80, OrderType::FOK));
    expect(2, RejectReason::InsufficientLiquidity, 80, "FOK for 80 against 50");

    send(cancel_msg(999));
    expect(999, RejectReason::UnknownOrder, 0, "cancel of an unknown id");

    send(make_msg(T::ModifyOrder, 998, 0, Side::Buy, 0, 10));
    expect(998, RejectReason::UnknownOrder, 0, "modify of an unknown id");

    send(make_msg(T::NewOrder, 3, 7, Side::Buy, to_price(100.0), 10));
    expect(3, RejectReason::UnknownSymbol, 10, "unregistered symbol");

    // Cancelling an order that has already filled is the everyday case.
    send(make_msg(T::NewOrder, 4, 0, Side::Buy, to_price(100.0), 50));
    ExecutionReport fill{};
    CHECK(wait_for_report(eng, fill) && fill.exec_type == ExecType::Fill &&
          fill.reject_reason == RejectReason::None, "fills carry no reject reason");
    send(cancel_msg(1));
    expect(1, RejectReason::UnknownOrder, 0, "cancel after the order filled");

    CHECK(eng.rejects_generated() == 6 && eng.matches_generated() == 1,
          "rejects and matches are counted separately");
    eng.stop();
}

// A limit order can trade first and only then find the book full. The sender
// must see the fill, and then a reject for exactly the unfilled remainder.
static void test_partial_fill_then_book_full() {
    using T = MarketDataMsg::Type;
    MatchingEngine eng;
    eng.register_symbol(0);
    eng.set_report_rejects(true);
    eng.start(-1);
    auto send = [&](const MarketDataMsg& m) {
        while (!eng.submit(m)) std::this_thread::yield();
    };
    OrderId id = 1;
    for (std::size_t i = 0; i < OrderBook::kMaxLevels; ++i)   // fill every bid level
        send(make_msg(T::NewOrder, id++, 0, Side::Buy, to_price(50.0) + Price(i), 1));
    send(make_msg(T::NewOrder, id++, 0, Side::Sell, to_price(90.0), 30));
    send(make_msg(T::NewOrder, id,   0, Side::Buy,  to_price(95.0), 100));

    ExecutionReport r{};
    CHECK(wait_for_report(eng, r) && r.order_id == id && r.exec_qty == 30, "trades 30 first");
    CHECK(wait_for_report(eng, r) && r.order_id == id && r.exec_type == ExecType::Rejected &&
          r.reject_reason == RejectReason::BookFull && r.leaves_qty == 70,
          "then a reject for the remaining 70");
    eng.stop();
}

// Existing consumers count reports as fills, so the default must not change.
static void test_rejects_are_silent_by_default() {
    MatchingEngine eng;
    eng.register_symbol(0);
    eng.start(-1);
    while (!eng.submit(cancel_msg(999))) std::this_thread::yield();
    eng.stop();
    ExecutionReport r{};
    CHECK(!eng.poll_report(r), "no report unless asked for");
    CHECK(eng.rejects_generated() == 1, "but it is still counted");
}

int main() {
    printf("=== Matching Engine Integration Tests ===\n\n");

    test_cross_generates_report();
    test_cancel_before_match();
    test_multi_symbol_isolation();
    test_market_order_e2e();
    test_throughput_smoke();
    test_full_outbound_queue_counts_drops();
    test_wait_when_outbound_full_loses_nothing();
    test_rejects_are_reported();
    test_partial_fill_then_book_full();
    test_rejects_are_silent_by_default();

    printf("\nResults: %d passed, %d failed\n", passed, failed);
    return failed > 0 ? 1 : 0;
}
