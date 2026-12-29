// bench/bench_best_level.cpp - cost of creating and removing a price level at
// the top of the book, as the number of resting levels grows.
//
// new_best : add an order at a NEW best bid, then cancel it. The level is
//            created and destroyed each time, so any array shifting shows up.
// at_best  : the same add + cancel at the EXISTING best bid. No level is
//            created. This is the control: it should stay flat with depth.
//
// Usage: bench_best_level [runs] [levels] [new_best|at_best]
//   default: 9 runs at every depth, both cases; prints median [min-max].
//   With a depth and a case it runs only that, 50x longer, so hardware counters
//   measured around the process describe one thing (scripts/hw_bench.sh).
#include "core/order_book.hpp"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

using namespace engine;
using Clock = std::chrono::steady_clock;

static Order bid(uint64_t id, Price px) {
    Order o{};
    o.id = id;
    o.type = OrderType::Limit;
    o.side = Side::Buy;
    o.price = px;
    o.qty = o.qty_remaining = 10;
    return o;
}

static double add_cancel_ns(OrderBook& book, uint64_t& id, Price px, int n) {
    int bad = 0;
    const auto t0 = Clock::now();
    for (int i = 0; i < n; ++i) {
        bad += !book.add_order(bid(id, px));
        bad += !book.cancel_order(id);
        ++id;
    }
    const auto t1 = Clock::now();
    if (bad) { std::fprintf(stderr, "%d operations failed\n", bad); std::exit(1); }
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / n;
}

static void print_stats(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    std::printf("  %8.1f [%7.1f -%8.1f]", v[v.size() / 2], v.front(), v.back());
}

int main(int argc, char** argv) {
    const int runs = argc > 1 ? std::max(1, std::atoi(argv[1])) : 9;
    constexpr int   kOps  = 20'000;
    constexpr Price kBest = 100'000;

    if (argc > 3) {
        const int  levels = std::atoi(argv[2]);
        const bool fresh  = std::strcmp(argv[3], "new_best") == 0;
        auto on_fill = [](const ExecutionReport&) {};
        auto book = std::make_unique<OrderBook>(0, on_fill);
        uint64_t id = 1;
        for (int i = 0; i < levels; ++i)
            if (!book->add_order(bid(id++, kBest - i))) { std::fprintf(stderr, "setup failed\n"); return 1; }
        std::vector<double> v;
        for (int r = 0; r < runs; ++r) v.push_back(add_cancel_ns(*book, id, fresh ? kBest + 1 : kBest, kOps * 50));
        std::sort(v.begin(), v.end());
        std::printf("pairs=%lld ns=%.1f\n", (long long)runs * kOps * 50, v[v.size() / 2]);
        return 0;
    }

    std::printf("ns per add+cancel pair, median [min - max] of %d runs\n", runs);
    std::printf("%7s  %29s  %29s\n", "levels", "new_best", "at_best (control)");
    for (int levels : {10, 100, 500, 1000, 2000, 4000}) {
        auto on_fill = [](const ExecutionReport&) {};
        auto book = std::make_unique<OrderBook>(0, on_fill);
        uint64_t id = 1;
        for (int i = 0; i < levels; ++i)
            if (!book->add_order(bid(id++, kBest - i))) { std::fprintf(stderr, "setup failed\n"); return 1; }

        add_cancel_ns(*book, id, kBest + 1, kOps);  // warm-up, discarded
        std::vector<double> fresh, existing;
        for (int r = 0; r < runs; ++r) {
            fresh.push_back(add_cancel_ns(*book, id, kBest + 1, kOps));
            existing.push_back(add_cancel_ns(*book, id, kBest, kOps));
        }
        std::printf("%7d", levels);
        print_stats(fresh);
        print_stats(existing);
        std::printf("\n");
    }
}
