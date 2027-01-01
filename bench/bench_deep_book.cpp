// bench/bench_deep_book.cpp - add + cancel in a book as deep as a real one.
//
// AAPL on NASDAQ had about 5,000 price levels on 2020-01-30. The other
// benchmarks use 200 or fewer, and so missed that an order at a price without a
// level read every level on its side (README issue 25).
//
// Usage: bench_deep_book [levels]     Pin it with taskset.
#include "core/order_book.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <vector>

using namespace engine;
using Clock = std::chrono::steady_clock;

int main(int argc, char** argv) {
    const int levels = argc > 1 ? std::atoi(argv[1]) : 5'000;
    if (levels < 10 || levels >= int(OrderBook::kMaxLevels)) { std::fprintf(stderr, "levels: 10 to 8191\n"); return 2; }
    constexpr int   kOps = 40'000, kRuns = 7;
    constexpr Price kGap = 20'000;              // levels are 2 cents apart, so there is room between them
    uint64_t fills = 0;
    auto sink = [&](const ExecutionReport&) { ++fills; };
    auto book = std::make_unique<OrderBook>(1, sink);
    OrderId next = 1;
    auto add = [&](Price p) {
        Order o{};
        o.id = next++; o.price = p; o.qty = o.qty_remaining = 100;
        o.symbol = 1; o.side = Side::Buy; o.type = OrderType::Limit;
        if (!book->add_order(o)) { std::fprintf(stderr, "INVALID RUN: order refused\n"); std::exit(1); }
        return o.id;
    };
    const Price best = to_price(1'000.0);
    for (int i = 0; i < levels; ++i) for (int k = 0; k < 3; ++k) add(best - i * kGap);

    std::mt19937 rng(1);
    std::printf("%d levels, ns per add + cancel, median of %d runs\n", levels, kRuns);
    std::printf("%-22s %14s %14s\n", "places from the best", "at a level", "at a new price");
    for (const int depth : {5, 50, 200, 500, 1'000, 2'000}) {
        if (depth * 3 / 2 >= levels) break;
        double ns[2];
        for (const int fresh : {0, 1}) {
            std::vector<double> t;
            for (int r = 0; r < kRuns; ++r) {
                const auto t0 = Clock::now();
                for (int i = 0; i < kOps; ++i) {
                    const Price p = best - (depth / 2 + int(rng() % unsigned(depth))) * kGap - (fresh ? kGap / 2 : 0);
                    if (!book->cancel_order(add(p))) { std::fprintf(stderr, "INVALID RUN: cancel failed\n"); return 1; }
                }
                t.push_back(std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / kOps);
            }
            std::sort(t.begin(), t.end());
            ns[fresh] = t[kRuns / 2];
        }
        std::printf("%8d to %-10d %14.0f %14.0f\n", depth / 2, depth * 3 / 2, ns[0], ns[1]);
    }
    return fills == 0 ? 0 : 1;
}
