// bench/bench_latency.cpp - per-operation latency, with percentiles.
//
// 1. Book only, one thread: add a passive order, cancel a live order, and an
//    incoming order that trades against exactly one resting order.
// 2. Round trip through the engine thread: submit an order that will trade,
//    and wait for its execution report. Both SPSC queues and the book are in it.
//
// Every timed operation is checked, and the program exits with an error if one
// did not do what its label says. An earlier version added 500,000 resting
// orders to a book that holds 65,536, so most of its timed adds were refused
// and none of its timed cancels found an order. Its numbers were removed.
//
// The cost of reading the clock is included in every sample and printed.
//
// Usage: bench_latency [client_cpu engine_cpu] [samples]
//   Without CPUs nothing is pinned. scripts/latency_report.sh runs it both ways.
#include "core/matching_engine.hpp"
#include "core/order_book.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <vector>

using namespace engine;

static uint64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

static void require(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "INVALID RUN: %s\n", what);
    std::exit(1);
}

static void report(std::vector<uint64_t>& v, const char* label) {
    std::sort(v.begin(), v.end());
    auto at = [&](double p) { return static_cast<unsigned long>(v[static_cast<std::size_t>(p * double(v.size() - 1))]); };
    std::printf("%-24s p50 %6lu  p99 %6lu  p99.9 %7lu  p99.99 %8lu  max %9lu ns\n",
                label, at(0.50), at(0.99), at(0.999), at(0.9999), at(1.0));
}

static constexpr int kLevels = 200;      // price levels on each side
static constexpr int kLive   = 10'000;   // live orders kept while timing

static Price bid_price(int level) { return to_price(99.99) - level * to_price(0.01); }
static Price ask_price(int level) { return to_price(100.01) + level * to_price(0.01); }

static void bench_book(int samples) {
    uint64_t fills = 0;
    auto sink = [&](const ExecutionReport&) { ++fills; };
    auto book = std::make_unique<OrderBook>(0, sink);
    OrderId next = 1;
    auto order = [&](Side s, Price p, Qty q) {
        Order o{};
        o.id = next++; o.price = p; o.qty = q; o.qty_remaining = q;
        o.side = s; o.type = OrderType::Limit; o.status = OrderStatus::New;
        return o;
    };
    for (int l = 0; l < kLevels; ++l) {
        require(book->add_order(order(Side::Buy,  bid_price(l), 1000)), "seed bid refused");
        require(book->add_order(order(Side::Sell, ask_price(l), 1000)), "seed ask refused");
    }

    // Passive adds and cancels over the first 20 levels. The oldest live order
    // is cancelled after each add, so the book stays the same size.
    std::deque<OrderId> live;
    std::vector<uint64_t> add, cancel, trade;
    add.reserve(std::size_t(samples)); cancel.reserve(std::size_t(samples)); trade.reserve(std::size_t(samples));
    for (int i = 0; i < kLive + samples; ++i) {
        const int  l = (i * 7) % 20;
        const Order o = (i & 1) ? order(Side::Buy, bid_price(l), 100) : order(Side::Sell, ask_price(l), 100);
        const uint64_t t0 = now_ns();
        const bool     ok = book->add_order(o);
        const uint64_t t1 = now_ns();
        require(ok, "a timed add was refused");
        live.push_back(o.id);
        if (i < kLive) continue;                 // filling up: not timed
        add.push_back(t1 - t0);
        const OrderId  victim = live.front(); live.pop_front();
        const uint64_t t2 = now_ns();
        const bool     found = book->cancel_order(victim);
        const uint64_t t3 = now_ns();
        require(found, "a timed cancel found no order");
        cancel.push_back(t3 - t2);
    }
    require(fills == 0, "a passive order traded");

    // Each incoming order trades 10 against one resting order; the 10 are then
    // put back, so the best level never runs out.
    for (int i = 0; i < samples; ++i) {
        const bool     buy    = i & 1;
        const Order    in     = buy ? order(Side::Buy, ask_price(0), 10) : order(Side::Sell, bid_price(0), 10);
        const uint64_t before = fills;
        const uint64_t t0 = now_ns();
        const bool     ok = book->add_order(in);
        const uint64_t t1 = now_ns();
        require(ok && fills == before + 1, "a timed trade did not make exactly one fill");
        trade.push_back(t1 - t0);
        require(book->add_order(buy ? order(Side::Sell, ask_price(0), 10) : order(Side::Buy, bid_price(0), 10)), "refill refused");
    }
    report(add,    "add (passive)");
    report(cancel, "cancel");
    report(trade,  "add (one trade)");
}

static void bench_round_trip(int samples, int engine_cpu) {
    MatchingEngine eng;
    eng.register_symbol(0);
    eng.start(engine_cpu);
    require(engine_cpu < 0 || eng.is_pinned(), "the engine thread could not be pinned");
    OrderId id = 1;
    auto send = [&](Side s, Price p, Qty q) {
        MarketDataMsg m{};
        m.msg_type = MarketDataMsg::Type::NewOrder;
        m.order_id = id++; m.side = s; m.price = p; m.qty = q; m.order_type = OrderType::Limit;
        while (!eng.submit(m)) __builtin_ia32_pause();
        return m.order_id;
    };
    uint64_t sent = 0;
    for (int l = 0; l < kLevels; ++l) { send(Side::Buy, bid_price(l), 1000); send(Side::Sell, ask_price(l), 1000); sent += 2; }
    std::vector<uint64_t> rt, push; rt.reserve(std::size_t(samples)); push.reserve(std::size_t(samples));
    const int warmup = samples / 10;
    for (int i = 0; i < warmup + samples; ++i) {
        const bool buy = i & 1;
        while (eng.messages_processed() < sent) __builtin_ia32_pause();   // engine idle before each sample
        ExecutionReport r{};
        const uint64_t t0 = now_ns();
        const OrderId  me = send(buy ? Side::Buy : Side::Sell, buy ? ask_price(0) : bid_price(0), 10);
        const uint64_t tp = now_ns();
        while (!eng.poll_report(r)) __builtin_ia32_pause();
        const uint64_t t1 = now_ns();
        require(r.order_id == me && r.exec_qty == 10, "the report was not for the order just sent");
        if (i >= warmup) { rt.push_back(t1 - t0); push.push_back(tp - t0); }
        send(buy ? Side::Sell : Side::Buy, buy ? ask_price(0) : bid_price(0), 10);                   // refill
        sent += 2;
    }
    const bool rt_prio = eng.is_realtime();
    eng.stop();
    report(push, "submit (queue push)");
    report(rt,   "order to fill report");
    std::printf("engine thread: %s, %s\n", engine_cpu < 0 ? "not pinned" : "pinned", rt_prio ? "SCHED_FIFO" : "normal priority");
}

int main(int argc, char** argv) {
    const int client = argc > 2 ? std::atoi(argv[1]) : -1;
    const int engine = argc > 2 ? std::atoi(argv[2]) : -1;
    const int samples = argc == 2 ? std::atoi(argv[1]) : argc > 3 ? std::atoi(argv[3]) : 1'000'000;
    require(samples >= 10'000, "use at least 10,000 samples");
    if (client >= 0) {
        cpu_set_t set; CPU_ZERO(&set); CPU_SET(client, &set);
        require(pthread_setaffinity_np(pthread_self(), sizeof set, &set) == 0, "could not pin the client thread");
    }
    std::vector<uint64_t> clock; clock.reserve(std::size_t(samples));
    for (int i = 0; i < samples; ++i) { const uint64_t a = now_ns(); clock.push_back(now_ns() - a); }
    std::printf("%d samples each, %d levels a side, %d live orders\n", samples, kLevels, kLive);
    report(clock, "clock read (included)");
    bench_book(samples);
    bench_round_trip(samples, engine);
    return 0;
}
