# lob-engine

[![CI](https://github.com/nisgemML/lob-engine/actions/workflows/ci.yml/badge.svg)](https://github.com/nisgemML/lob-engine/actions/workflows/ci.yml)

A from-scratch C++20 limit-order-book matching engine for Linux x86-64:
struct-of-arrays price levels, a level search that starts at the best price, intrusive per-level order
lists, a fixed pool with free-list, and lock-free SPSC ingress. No heap
allocation, mutexes, syscalls or page faults on the matching path (the book
prefaults itself; `bench_depth` counts 0 faults while matching).

**In 30 seconds**
- **Correctness:** fill-by-fill equality with an independent reference model
  on 5 × 1M random events in CI, under ASan, UBSan and TSan.
- **Real data:** [tick-to-trade](https://github.com/nisgemML/tick-to-trade)
  replays a real NASDAQ day (2020-01-30, 423M messages) through this engine.
  Sent NASDAQ's own executions as incoming orders, it trades the same resting
  order as NASDAQ on **99.76% of 213,331** for AAPL, MSFT and TSLA. All 503
  differences have one identified cause. The rebuilt books also equal an
  independent reference at all 12 cut points (52,745 price levels).
- **New best price:** adding and cancelling at a new best price fell from
  2,968 ns to 30 ns at 4,000 levels, by storing the best price at the end of
  the array.
- **Deep books (bug #16):** the order index's hash collapsed under
  sequential order ids. One cancel took 3.5 ms with 8,000 live orders. Now
  cancel is ~55 ns, flat to 60,000 live orders, and a structural test pins it.
- **Order to fill report:** 309 ns p50, 381 ns p99, 757 ns p99.9, through both
  queues and the engine thread. Laptop under WSL2, pinned but not isolated; see
  [PROFILING.md](PROFILING.md).
- **Real depth (bug #25):** an order at a price with no level read every level on
  its side, about 5,000 for AAPL. A load test on real NASDAQ timing exposed it: 2 us
  a message, against 50 ns in the benchmarks. Fixing it took the slowest 1% at 100x
  speed from 2.1 ms to 14 us.
- **25 issues found and documented below,** each with how it was caught.
- **Execution algorithms:** TWAP, VWAP and POV parent-order execution on top
  of the book: passive pegging at the near touch, IOC catch-up when behind
  schedule, a hard limit price, and arrival-price / interval-VWAP TCA. Every
  fill is re-checked by an independent sink over 60 seeded runs. See
  [Execution algorithms](#execution-algorithms-twap--vwap--pov).

This is a single-symbol book plus the plumbing around it. What it deliberately
does not do is listed in [LIMITATIONS.md](LIMITATIONS.md).

> Formerly published as `options-engine`. The core is instrument-agnostic and
> the old name overstated it; renamed to say what it is.

---

## Correctness

The book is checked against an independent reference model
(`std::map<Price, deque<Order>>`, written from the spec) on **1,000,000
random events per seed, across 5 seeds in CI** (plus a 10,000,000-event
run in a dedicated CI job) — limit, market, IOC, FOK, cancel, modify
(both increases and decreases) — with equality asserted after every event
on:

- the exact fill sequence (aggressor, passive, price, qty), which is what
  enforces price-time priority, including priority loss on a modify-up;
- best bid/ask;
- no crossed book;
- quantity conservation: `submitted == 2·filled + resting + cancelled + rejected + expired`.

The reference model also mirrors the engine's fixed order-capacity limit
(`OrderBook::kMaxOrders`), so a long run diverging only because it hit
that documented boundary isn't mistaken for a bug.

`tests/test_conservation.cpp`. Runs in CI under ASan, UBSan, and TSan.

Separately, `tools/replay_trace.cpp` proves determinism directly: it
records a binary trace of a random event stream and the fills it
produced, then replays that trace through a **fresh** `OrderBook` in a
second process and byte-diffs the fills. This checks something the
differential test doesn't — that the same input reliably reproduces the
same output byte-for-byte, independent of whether that output matches
the reference model. Building it caught two real bugs by running it
under UBSan rather than trusting a clean compile: a misaligned-reference
UB from packing the on-disk struct, and — more subtly — uninitialized
struct padding that made two independent recordings of the identical
input produce non-identical files (verified fixed with a direct file
`cmp` across two separate process runs, not just the tool's own
verdict). Runs as the `ReplayDeterminism` ctest entry.

This test found five bugs, all now fixed:
1. an unfilled **market order was booked as a resting limit** at its price;
2. **IOC/FOK ignored their limit price** and swept through the book like a market order;
3. **FOK was not atomic** — it executed partial fills and then reported a reject;
4. **`modify_order` kept queue position on a quantity increase**, instead of
   losing priority as real exchange semantics require. Found by extending
   the fuzzer's modify generator to exercise increases (previously
   decrease-only) and the reference model's `modify_in` to match — the old
   code then failed the fill-sequence check at a fixed, reproducible seed;
5. **capacity rejection could orphan an empty price level.** `add_order`
   inserts a new price level *before* checking whether a slot is available
   for the order; if the slot pool was full (`kMaxOrders` = 65,536), the
   function returned "rejected" but left the just-created, empty level
   sitting in the book — corrupting `best_quote()` and permanently
   consuming one of the fixed level slots. Found only once the model was
   made capacity-aware (previously it had no order cap, so it never ran
   long enough in the same process to hit this) and the fuzzer was run
   past 65,536 concurrently-resting orders — the 1M-event/seed default
   never gets there; the 10M-event CI job does.

**Extending this codebase for multi-symbol support, order-flow realism,
end-to-end integration, and a recovery story surfaced seven more bugs —
all now fixed and regression-tested:**

6. **`MultiSymbolEngine` did not compile at all.** It called
   `SPSCQueue::pop()` and `MatchingEngine::on_message()` — neither
   exists (the real names are `try_pop()`/`try_push()` and `submit()`).
   Uncaught because nothing anywhere in this codebase ever instantiated
   the class template and called `start()` on it — a class template's
   member function bodies are only fully checked when actually
   instantiated. Confirmed by writing a one-file program that did
   exactly that: two hard compile errors, exactly at those two call
   sites. `tests/test_multi_symbol_engine.cpp` is the fix's regression
   suite (40 assertions) — nothing else in the repo exercised this class
   before.
7. **`MultiSymbolEngine`'s routing was internally inconsistent.**
   `register_symbol` placed a symbol by hashing its ticker STRING;
   `submit` picked a shard by masking the message's raw integer id — two
   unrelated computations. Even with bug 6 fixed, messages would very
   likely route to a shard that never registered that symbol. Fixed by
   recording the shard chosen at registration time and routing by table
   lookup at submit time, not a second hash.
8. **`SCHED_FIFO` was applied unconditionally, regardless of whether the
   requested core pin actually succeeded.** Fine for one dedicated
   engine, dangerous for `MultiSymbolEngine` on any machine with fewer
   cores than shards. Measured directly: two busy-poll `SCHED_FIFO`
   threads sharing one CPU split scheduled iterations ~8,800:1 in 300ms
   — not a deadlock, but severe starvation. `MatchingEngine::start(int
   cpu_id)` now couples pinning and `SCHED_FIFO` together: `cpu_id < 0`
   skips both. This hit again, independently, while building
   `tools/soak_test.cpp` — a first version hung well past its configured
   duration with the *default* `start()` call, before the fix was
   applied there too.
9. **`bench_replay.cpp`'s naive-`std::map`-baseline comparison read the
   trace file with the wrong on-disk struct layout entirely** — a raw
   `{uint64_t; MarketDataMsg}` guess instead of the actual packed
   `TraceEvent` format `TraceWriter` wrote. It silently misinterpreted
   every record: confirmed directly, it reported "Fills: 0" out of
   500,000 events including a documented 20%+ aggressive/crossing share,
   and a fabricated "18.4 M msg/sec" throughput. Fixed; the real number
   (5.12 M msg/sec) reverses the section's old conclusion — lob-engine is
   faster than the naive baseline on raw throughput, not slower. See
   `BENCHMARK_RESULTS.md`.
10. **`ReplayResult`'s three `uint64_t` counters had no default member
    initializers,** and every call site declares `ReplayResult result;`
    — for an aggregate with no initializers, that's indeterminate stack
    garbage until `replay()`'s `++result.events_replayed` adds 1 to
    whatever was already there. Confirmed directly: a real run printed
    "Events replayed: 32400697324457" against a 500,000-event trace.
    Fixed with `= 0` initializers; `tests/test_replay.cpp` is the
    regression coverage (also the first dedicated test file
    `include/core/replay.hpp` ever had).
11. **A genuine, ASan-confirmed heap-buffer-overflow READ in
    `MarketDataIngestion::ingest()`.** Payload-length validation happened
    *after* constructing a `std::span::subspan()` from unvalidated input
    — `subspan(offset, count)` with `count` exceeding the real buffer is
    undefined behavior, not clamped, so the "validation" that followed
    was comparing a value against itself and could never fail. A
    truncated or malformed wire message reads past the end of the actual
    allocation. First attempt to reproduce under ASan showed nothing (a
    shrunk `std::vector` doesn't reclaim capacity, masking the overread
    from ASan's default, non-container-annotated detection); forcing a
    real reallocation with `shrink_to_fit()` produced a definitive
    `AddressSanitizer: unknown-crash ... in memcpy`. Fixed by validating
    the raw buffer size before constructing the subspan at all — this is
    a feed handler; its entire job is parsing untrusted network input.
    `tests/test_market_data.cpp` is the regression suite (37
    assertions) — the first dedicated test coverage `MarketDataIngestion`
    ever had outside the fuzzer.
12. **Large fixed-size objects as plain stack locals — hit three times
    while extending this codebase, once pre-existing.**
    `tests/test_order_book.cpp`'s `BookFixture` held a 4.4MB `OrderBook`
    directly as a member; `test_fok_atomicity` constructs three such
    fixtures in one function. Confirmed: `AddressSanitizer:
    stack-overflow ... in test_fok_atomicity` (a plain Release build
    never showed the problem — ASan's stack-redzone overhead is what
    pushed an already-borderline case over the 8MB default limit). The
    same class of bug then hit twice more while writing this update's
    own new example code (`MatchingEngine` at ~5.5MB plus
    `MarketDataIngestion::OutboundQueue` at ~2.5MB as plain locals is
    exactly 8.0MB before a single other variable). All fixed by
    heap-allocating via `std::make_unique` — see `docs/design.md` §9 for
    the full write-up and the convention to follow when extending this
    codebase further.
13. **A genuine data race in `examples/recovery_demo.cpp`, caught under
    TSan.** The demo read `OrderBook::best_quote()` from the main thread
    based on a `sleep_for()` "the matching thread has probably finished
    by now" assumption, while the engine's own matching thread (per this
    codebase's single-threaded-matching design) was still running and
    could still be concurrently writing to the same book. A sleep is not
    a synchronization primitive; only `MatchingEngine::stop()`'s
    `thread::join()` establishes a real happens-before relationship.
    Fixed by reordering: call `stop()` before reading any book state, in
    both phases of the demo. `MatchingEngine::book_for()`'s doc comment
    now states this constraint explicitly, since this bug is exactly what
    a caller of that accessor needs to avoid.
14. **`bench_cache.cpp`'s TSC calibration loop was silently eliminated by
    the optimizer, corrupting every absolute number it ever reported.**
    Its calibration used a non-`volatile` accumulator; under this
    project's own build flags (`-O3 -march=native`), the compiler proved
    the variable's final value was never observed and deleted the entire
    10-million-iteration loop — confirmed by disassembly, where the
    function's two `rdtsc()` calls ended up back-to-back with nothing
    between them. Five runs before the fix measured 0.08–0.32 GHz on a
    machine whose real clock is 2.1 GHz; every ns/scan figure this
    benchmark ever printed was wrong by whatever random factor that
    run's broken calibration produced. Fixed with `volatile` (the same
    fix `bench_avx2.cpp`'s calibration already used correctly for the
    identical pattern). The corrected measurement also overturned this
    section's own conclusion: the previously-reported "1.29x-1.45x SoA
    speedup" does not reproduce — 10 runs post-fix at the deepest tested
    level averaged ~1.02x, within this environment's noise floor, not a
    demonstrated win. See `PROFILING.md` §3 for the full, honest
    accounting, including what remains structurally true (SoA touches
    fewer cache lines, provably) versus what this specific noisy
    measurement can no longer claim.
15. **`TraceWriter` silently discarded write failures, and running on
    real multi-core hardware for the first time found a concrete way
    that bites.** `fopen(path, "wb")` failing left the writer object in a
    no-op state with zero indication anything was wrong — no error
    printed, `events_written()` simply stayed 0. Confirmed as a real,
    reproducible failure mode, not hypothetical: on WSL2, running
    `bench_replay` under `sudo` against a trace file that already existed
    and was owned by a different (non-root) user, `fopen()` failed
    outright — root did not get the usual Unix bypass-ownership-checks
    behavior for truncating an existing file in this specific
    environment. The result: "Generated trace: 0 events" printed,
    immediately followed by a completely normal-looking 500,000-event
    replay — because the replay was silently reading a stale, valid trace
    file left over from an earlier non-`sudo` run, not the fresh one that
    (silently) failed to get written. Fixed: `TraceWriter` now reports the
    real `errno` reason immediately and exposes `is_open()`;
    `bench_replay.cpp`'s `generate_trace()` hard-fails instead of
    silently continuing; `recovery_demo.cpp` and `test_replay.cpp` both
    got explicit `is_open()` checks. See `include/core/replay.hpp`.
16. **The order index collapsed under sequential order ids, the normal
    case.** Its "Fibonacci hash" was `(id * 2654435761) >> 32`, which is
    about `0.618 × id`. Consecutive ids landed in overlapping adjacent
    slots, so 60,000 live orders formed **one 60,000-slot probe cluster**.
    Deletion was also O(cluster²): it re-probed every following entry
    instead of doing a single backward-shift pass. With 8,000 live orders
    one cancel took **3.5 ms**. The docs claimed "~1.5 expected probe
    length" and blamed *modulo* hashing for clustering sequential ids,
    which it doesn't. Every benchmark and the conservation test kept the
    book shallow, so nothing caught it. Found by measuring add/cancel cost
    against depth (`bench/bench_depth.cpp`). Fixed with a top-bits
    Fibonacci hash and true backward-shift deletion: cancel is ~55 ns flat
    to 60,000 orders. `tests/test_order_index.cpp` asserts the longest
    cluster stays small, a structural check rather than a timing one. A
    timing check was tried first, and the old hash alone passed it.
    See docs/design.md §6.
17. **"Zero syscalls on the matching path" was false for a cold book.**
    The 4.4 MiB `OrderBook` wrote only some of its arrays at construction.
    The rest faulted in during matching: **516 minor page faults in the
    first 1M events**, then ~0. The constructor now writes every array, and
    the count is 0. Separately, `util::PoolAllocator` ignored `mlock`
    failure (shown as an unprivileged user: a 16 MiB slab silently failed to
    lock under the default 8 MiB limit) and applied `MADV_HUGEPAGE` after
    `MAP_POPULATE` had already faulted every page in at 4 KB. Both are
    fixed, and `is_locked()` now reports the outcome. The docs also
    described this allocator as the engine's memory strategy. The engine
    never used it.
18. **Tests that could not fail, and a stress test CI never ran.** Three
    queue tests ignored `try_push`/`try_pop` results and read possibly
    uninitialized values. One counted a pop as received whether or not it
    returned anything. The SPSC wrap-around test recorded `prev` and never
    checked it, so reordering or duplication across wraps would pass. The
    stress test spun with `PAUSE` only and never finished on one vCPU
    (killed at 150 s), which is why it was manual-only. It now verifies
    exact order, backs off to `yield`, runs in ~2 s, and is in ctest.
    Found via 13 compiler warnings, now 0.
19. **A new best price shifted the whole book.** The best level sat at index
    0, so adding and cancelling an order at a new best price took ~3.0 µs
    with 4,000 levels. The best level is now stored last and new bests skip
    the level search: ~30 ns at every depth tested. The worst price is now
    the slow end. See docs/design.md §3 and `bench/bench_best_level.cpp`.
20. **A duplicate live order id was accepted.** The index entry was
    overwritten, so the first order stayed in the book but could not be
    cancelled by id, and a crossing duplicate could trade. `add_order` now
    rejects an id that is already live, before matching.
21. **Execution reports were dropped silently.** `on_execution` ignored a
    failed push to a full outbound queue. In tick-to-trade, about 60% of
    fills went missing at 1M events with nothing to show it. Drops are now
    counted (`reports_dropped()`), and `set_wait_when_outbound_full(true)`
    makes the engine wait instead. Waiting is opt-in because it needs a
    separate reader thread: submitting and polling on one thread could
    deadlock.
22. **Refused orders vanished without a word.** The engine ignored
    `add_order`'s result, so a sender could not tell a refused order from a
    resting one. `set_report_rejects(true)` now sends a report with a reason:
    duplicate id, insufficient liquidity (FOK), book full, unknown order or
    unknown symbol. An order that partly traded before the book was full gets
    its fills first, then a reject for the unfilled quantity.
23. **The book was too small for a real one.** It held 4,096 price levels per
    side. Replaying NASDAQ's AAPL for 2020-01-30 through the engine, the bid
    side reached 4,232 levels at 15:45, and the engine refused 11,006 orders
    from then on. Earlier replays compared the book only at three cut points
    in the day and missed it. The limit is now 8,192 per side, tested with a
    5,000-level book. Cost in `bench_depth`: about 1-3 ns per operation.
24. **The latency benchmark timed refused orders.** `bench_latency` added
    500,000 resting orders to a book that holds 65,536. Only 65,136 timed adds
    were accepted, and none of the 500,000 timed cancels found an order, so its
    published numbers were meaningless. It now checks every timed operation and
    exits with an error if one fails. CI runs it as a test.
25. **A new price read the whole side.** The level search stopped only on a
    match, and an order at a price without a level matches nothing. Every
    benchmark here used 200 levels or fewer for it, where that cost little.
    AAPL has about 5,000. The load test in
    [tick-to-trade](https://github.com/nisgemML/tick-to-trade) showed the engine
    needing about 2 us a message on the real book, against 50 ns in these
    benchmarks. Add and cancel at a new price near the best went from 1,854 to
    63 ns (`bench_deep_book`, shared container). The search now uses the sort order, and the
    shifting of levels avoids a slow path in the C library's `memmove`. The test
    compares it with counting levels one by one, for sides of 0 to 5,000 levels.

---

## Benchmark Results

Every number below is pasted from a committed run in
[BENCHMARK_RESULTS.md](BENCHMARK_RESULTS.md); `scripts/update_readme.py` refuses
to let the two drift. Results are from a container or a laptop, as labelled;
isolated-core numbers are pending and are **not** predicted here.

<!-- BENCH:START -->
### Order flow replay — 500K synthetic events (Ubuntu 24.04 LTS, GCC 13.3.0, -O3 -march=native (AVX2), x86-64 container (no `isolcpus`, no `SCHED_FIFO`))

| Metric | Value |
|--------|-------|
| Submit latency p50 | **37 ns** |
| Submit latency p99 | 47 ns |
| Submit latency p99.9 | 166 ns |
<!-- BENCH:END -->

p99.9 is scheduler jitter from the container. See
[docs/linux-tuning.md](docs/linux-tuning.md) for the isolated-core setup;
the table will be replaced by an isolated run when one is recorded.

This is the cost of a push while the engine is busy. `PROFILING.md` §1 has add,
cancel, trade and order-to-fill latencies from `bench_latency`.

### AVX2 vs scalar scan (no longer used, see bug #25) — N=128 price levels, 5M iterations

| Method | p50 | p90 | p99 | Speedup |
|--------|-----|-----|-----|---------|
| Scalar | 67 ns | 90 ns | 115 ns | 1× |
| AVX2 (`VPCMPEQQ`) | **42 ns** | 53 ns | 64 ns | **1.6×** |

AVX2 compares 4× int64 per instruction vs scalar 1×, so it needs a quarter of the iterations. The measured gain is 1.6×, not 4×. Re-run for this audit: 70 vs 43 ns at p50, twice. See `bench/bench_avx2.cpp`.

### Add / cancel cost vs book depth — `bench_depth`, sequential order ids

| Live orders | add | cancel | longest index cluster | page faults while matching |
|---|---|---|---|---|
| 1,000 | 110–124 ns | 54–64 ns | 1 | 2 |
| 8,000 | 79–93 ns | 53–65 ns | 1 | 0 |
| 60,000 | 83–86 ns | 60 ns | 2 | 0 |

Before bug #16's fix, cancel cost was 62 µs at 1,000 live orders and
3.5 ms at 8,000, and 16,000 did not finish. See BENCHMARK_RESULTS.md.

(An earlier "hot path cost breakdown" table listed per-component figures,
including a pool allocator the engine doesn't use and an SPSC figure that
conflicted with the measured one, with no benchmark behind them.
It has been removed.)

---

## Architecture

```
Feed (UDP/sim)
      │
      ▼
┌─────────────────────┐
│  MarketDataIngestion │  ← decode wire format, seq-gap detection, normalize
└──────────┬──────────┘
           │  SPSC queue  (lock-free, cache-line-separated heads)
           ▼
┌─────────────────────┐
│   MatchingEngine     │  ← pinned thread, SCHED_FIFO, busy-poll
│  ┌───────────────┐  │
│  │  OrderBook[N] │  │  ← SoA layout, sorted levels, pool-allocated slots
│  └───────────────┘  │
└──────────┬──────────┘
           │  SPSC queue
           ▼
┌─────────────────────┐
│   ExecutionLayer     │  ← position tracking, P&L, downstream dispatch
└─────────────────────┘
```

The matching path takes **no mutexes, makes no heap allocations, and makes no
system calls** after startup. That now includes page faults: the 4.6 MiB book
is fully written at construction (bug #17).

---

## Key Design Decisions

### Level search: faster code against fewer steps

The search used to scan `prices[]` with AVX2, four prices per instruction. That
made each step cheaper: 42 ns against 67 ns for a scalar scan at 128 levels
(`bench_avx2`). But it still read the whole side when the price had no level.

Levels are sorted, so the search does not need to. It starts at the best price,
looks at eight levels one by one, then doubles its steps, then halves them. The
cost grows with the logarithm of the distance from the best price:

<picture><source media="(prefers-color-scheme: dark)" srcset="docs/deep-book-dark.svg"><img alt="Nanoseconds to add and cancel an order at a new price in a book with 5,000 levels, by distance from the best price, before and after the change." src="docs/deep-book-light.svg" width="800"></picture>

Laptop under WSL2, pinned but not isolated, built without `-mavx2` as
tick-to-trade builds it. The numbers are in [docs/deep-book.txt](docs/deep-book.txt)
and `scripts/record_deep_book.sh` makes both. At a price that already has a level,
far from the best, the cost fell too; near the best it rose from 36 to 42 ns. What is left
at a new price far from the best is moving the levels in between.

On real NASDAQ messages at 100 times their speed, the slowest 1% in the queue and
the book went from 2.1 ms to 14 us
([tick-to-trade](https://github.com/nisgemML/tick-to-trade#how-does-it-behave-when-the-market-is-busy)).

### Cache-aware order book — struct-of-arrays

The classic `std::map<Price, std::list<Order*>>` LOB requires a tree traversal
and pointer-chase per match — each a likely cache miss.

Struct-of-arrays separates hot (price) from cold (qty, count):

```
prices[]       ... [99.85] [99.90] [99.95]   ← searched; best price last
qtys[]         ... [  200] [  500] [ 1000]   ← touched only when needed
order_counts[] ... [    1] [    2] [    3]
```

At N=128 levels: `prices[]` = 1 KB → fits entirely in L1 (32–64 KB).
Cache-miss rates have not been measured; see [LIMITATIONS.md](LIMITATIONS.md).

**The level-index stability bug:** The original design stored a `level_idx`
array index in each order slot for O(1) cancel. But `remove_level()` uses
`memmove` to keep the arrays sorted — invalidating stored indices. Fixed by
storing the order's **price** instead (stable across shifts) and doing an
O(depth) `find_level(price)` on cancel. The scan starts at the best price,
where most cancels happen, so it is usually short.

### Lock-free SPSC — release/acquire only

```cpp
// Producer: write payload, then release-store the index.
buffer_[wp] = item;
write_pos_.store(next, std::memory_order_release);

// Consumer: acquire-load (pairs with above), then read payload.
if (rp == write_pos_.load(std::memory_order_acquire)) return false;
out = buffer_[rp];
```

Two atomic variables, no mutex, no CAS, no ABA. Producer and consumer heads
on **separate 64-byte cache lines** — no false sharing. Push cost is in `PROFILING.md`.

### Order slots — fixed pool with a free list

Resting orders live in fixed arrays inside `OrderBook`, linked by slot index.
Taking or returning a slot pops or pushes the head of a free list, so the
matching path never calls the allocator. `util::PoolAllocator` is a separate,
tested component that the engine does not use.

### Fibonacci hashing

Order ID → slot lookup uses Fibonacci hashing (`key × 2⁶⁴/φ >> shift`).
Sequential ids spread evenly: with 60,000 of them live, the longest run of
occupied slots is 2. An earlier version of this hash did the opposite (bug #16).

---

## Execution algorithms (TWAP / VWAP / POV)

`include/exec/` is a client of `OrderBook`, not part of the matching path. It
takes a parent order ("buy 20,000 over 60 s, no higher than 100.15") and works
it as child orders in the same book everyone else trades in.

**Schedule** (`exec/schedule.hpp`) is pure arithmetic. At time *t* it gives
`due(t)`, what should already be filled (everything before the current
bucket), and `target(t)`, what the algo is working toward by the end of the
current bucket.

| Algo | Buckets | Target |
|---|---|---|
| TWAP | N equal slices | `Q × (k+1) / N` after bucket k |
| VWAP | one per profile entry | `Q ×` cumulative share of an expected volume profile (normalised) |
| POV | none | `rate / (1 − rate) ×` other participants' volume, so own / total = rate |

Cumulative targets are computed from the cumulative fraction, never by adding
rounded slices, so 1,000 over 3 buckets ends at 1,000, not 999.

**Tactics** (`exec/exec_algo.hpp`):

- **Passive.** The part of the current bucket not yet done rests as one limit
  child at the near touch, capped at the limit. If someone steps ahead, it is
  cancelled and reposted. If the bucket's target grows, it is resized with
  `modify_order`, which loses time priority on an increase, as on a real venue.
- **Catch-up.** Anything below `due(t)` is crossed with an IOC at the far touch
  (one level of impact), unless the far touch is through the limit.
- **POV** is aggressive-only: it crosses whatever its participation target says
  it is behind.
- **Close.** At the end of the window the remainder is swept up to the limit
  (or by a market order if there is none), the child is cancelled, and what the
  limit prevented is reported as `unfilled_qty`, not hidden.

**TCA** (`ExecReport`): average fill vs arrival mid and vs the interval VWAP of
all trades in the window (both in bps, + = cost), realised participation, and
passive vs aggressive quantity, children, cancels and resizes.

### Verification

`tests/test_exec_algo.cpp` runs the algos against `exec/market_sim.hpp`, a
deterministic synthetic flow (makers around a random-walk mid, collared IOC
takers, optional trend). It does **not** trust the algo's own counters: the
book's callback goes through a separate sink that attributes fills by order-id
range and re-checks, on every fill and step:

- own quantity never exceeds the parent (no overfill);
- no own fill is worse than the limit;
- no child id fills more than `max_child_qty`;
- the sink's own-fill total equals the algo's;
- the algo is never ahead of `target(t)`, and TWAP/VWAP have met `due(t)` by
  every bucket's midpoint;
- nothing of ours is left resting in the book at the end.

These hold over 60 runs (10 seeds × 3 algos × 2 sides, with up, down and flat
trends, with and without limits). POV at 10% realises 9–11% participation. A
limit-priced buy in a rally stops buying and reports the rest unfilled.
`tests/test_exec_schedule.cpp` checks the schedule arithmetic to the share,
including exact bucket boundaries over a 6.5-hour session in nanoseconds.

`./build/exec_algo_demo [seed] [trend]` prints a TCA table. Default run
(seed 42, mild uptrend):

```
algo               filled   unfill  passive     aggr   kids   arrival    avg px    vs arr   vs VWAP   part%
TWAP x12            20000        0    20000        0     24  100.0000  100.1378   13.78bp    1.31bp   0.95%
VWAP U-shape        20000        0    20000        0     39  100.0000  100.1649   16.49bp    4.44bp   0.96%
POV 10%             20000        0        0    20000    710  100.0000  100.0257    2.57bp    0.83bp  10.00%
TWAP lim 100.15     13333     6667    13333        0     19  100.0000  100.0268    2.68bp  -12.70bp   0.58%
```

These are synthetic-market numbers. They show the mechanics and the TCA
arithmetic working; they say nothing about execution quality on a real venue.

### Bugs found while building it

1. **VWAP lost a share to floating-point rounding.** `floor(1000 × 0.3)` is
   299, because 0.3 is 0.29999999999999998 in binary. Caught by the exact
   schedule test; cumulative targets now round to nearest, which stays monotone.
2. **A limit-priced TWAP sent 15,019 child orders for one parent.** When the
   algo was behind schedule it pulled its resting child to cross, even when the
   far touch was through the limit and no IOC could be sent, then reposted the
   same child next step, every step. Seen in the demo's child count. The child
   is now only pulled when crossing is actually allowed.
3. **The simulator let a limit order "complete" in a rally it should have sat
   out.** Simulated takers were bare market orders. Once stale quotes were
   cancelled during a trend, a 400-lot swept dollars deep through the thin book
   and filled the resting limit far from the market. No invariant broke (every
   fill was within the limit), which is why it looked fine. Takers are now
   IOCs collared a few ticks past the mid, as real venues collar market orders.

---

## Project Layout

```
lob-engine/
├── include/
│   ├── core/
│   │   ├── types.hpp                # Price, Qty, Order, ExecutionReport
│   │   ├── spsc_queue.hpp           # Lock-free SPSC (release/acquire, no fence)
│   │   ├── mpmc_queue.hpp           # Bounded MPMC (Vyukov per-slot sequence)
│   │   ├── order_book.hpp           # SoA LOB, level search
│   │   ├── matching_engine.hpp      # Orchestrator + thread management +
│   │   │                            # checked CPU pin / SCHED_FIFO status
│   │   ├── multi_symbol_engine.hpp  # Symbol-hashed sharding across N
│   │   │                            # MatchingEngines — see README's
│   │   │                            # Correctness section, bugs 6-8
│   │   ├── market_data.hpp          # Wire format decoder + ingestion
│   │   ├── execution_layer.hpp      # Position tracking + P&L
│   │   └── replay.hpp               # Binary trace writer/replayer — also
│   │                                 # the mechanism examples/recovery_demo.cpp
│   │                                 # uses for crash recovery
│   ├── exec/
│   │   ├── schedule.hpp        # TWAP / VWAP / POV due/target arithmetic
│   │   ├── exec_algo.hpp       # Parent-order execution + TCA report
│   │   └── market_sim.hpp      # Deterministic synthetic flow for tests/demo
│   └── util/
│       ├── allocator.hpp       # mmap pool allocator (mlock'd slab)
│       ├── histogram.hpp       # Lock-free latency histogram
│       ├── logger.hpp          # Lock-free async logger via SPSC
│       └── perf_counters.hpp   # perf_event_open RAII wrapper (see
│                                # PROFILING.md — perf_event_open() itself
│                                # returns ENOENT in this sandbox)
├── examples/
│   ├── feed_to_execution_demo.cpp   # Real end-to-end pipeline: raw wire
│   │                                 # bytes -> MarketDataIngestion ->
│   │                                 # MatchingEngine -> ExecutionReport
│   ├── exec_algo_demo.cpp           # TWAP vs VWAP vs POV TCA table on one
│   │                                 # simulated market
│   └── recovery_demo.cpp            # Crash recovery via TraceWriter/
│                                     # OrderFlowReplay: reconstructs exact
│                                     # pre-crash book state
├── bench/
│   ├── bench_replay.cpp        # Order flow replay — p50/p99 histogram,
│   │                            # now multi-symbol, bursty, with Modify
│   │                            # traffic, and a corrected naive baseline
│   ├── bench_deep_book.cpp    # add + cancel with 5,000 price levels
│   ├── bench_avx2.cpp          # AVX2 vs scalar find_level comparison
│   ├── bench_latency.cpp       # p50-p99.99 for add, cancel, trade and round trip
│   ├── bench_throughput.cpp    # Sustained msgs/sec
│   ├── bench_multisymbol.cpp   # Real MultiSymbolEngine throughput —
│   │                            # previously bypassed the actual class
│   │                            # entirely with a hand-rolled stand-in
│   └── bench_cache.cpp         # SoA vs AoS speedup at each book depth
├── tools/
│   ├── replay_trace.cpp        # Record/replay a trace, byte-diff fills —
│   │                            # determinism check, distinct from
│   │                            # include/core/replay.hpp's latency replay
│   └── soak_test.cpp           # Long-running stability check: memory
│                                # growth, latency, correctness under
│                                # sustained load
├── tests/                      # 24 ctest entries, listed under Testing
├── cmake/
│   └── run_replay_determinism.cmake  # ctest driver for ReplayDeterminism
├── fuzz/                       # libFuzzer harness for wire parser
├── docs/
│   ├── design.md               # Rationale for every non-obvious decision,
│   │                            # including two hazard classes found while
│   │                            # extending this codebase (§5d, §9)
│   └── linux-tuning.md         # isolcpus, SCHED_FIFO, C-states, DPDK
├── scripts/
│   ├── build.sh                # Build + test + optional benchmark driver
│   └── profile.sh              # perf record + FlameGraph generation
├── BENCHMARK_RESULTS.md        # Committed benchmark numbers
└── .github/workflows/ci.yml    # Release, TSan, ASan, UBSan, conservation-long
```

---

## Building

**Requirements:** GCC ≥ 12 or Clang ≥ 16, CMake ≥ 3.22, Ninja, Linux x86-64.

```bash
# Release build + all tests
./scripts/build.sh

# Release build + benchmarks
./scripts/build.sh --bench

# ThreadSanitizer (validates SPSC/MPMC concurrent correctness)
./scripts/build.sh --tsan

# AddressSanitizer
./scripts/build.sh --asan

# Manual
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS="-mavx2"
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

---

## Testing

| Suite | Assertions | What it covers |
|-------|-----------|----------------|
| `test_order_book` | 54 | Price-time priority, FIFO, cancel, partial fills, modify increase/decrease priority, IOC remainder expiry, FOK atomicity, self-trade prevention, 100K-event property invariant |
| `test_spsc` | 13 | 2M-item FIFO ordering, wrap-around stress, concurrent — TSan-clean |
| `test_mpmc` | 24 | 1P×1C through 8P×4C — every item received exactly once |
| `test_spsc_unit` | 13 | Full, empty and wrap-around behavior on one thread |
| `test_order_index` | 20,019 | Hash index at 60,000 live orders: longest cluster, wrap-around, delete and re-add |
| `test_matching` | 37 | End-to-end cross, cancel-before-match, multi-symbol isolation, reject reasons, waiting when the outbound queue is full |
| `test_allocator` | 84 | Exhaust/recover, free-list integrity, 1M alloc/free cycles |
| `test_histogram` | 21 | Bucket indexing, percentile accuracy, concurrent recording |
| `test_multi_symbol_engine` | 40 | Routing consistency, unregistered-symbol rejection, honest pin/realtime status — the class did not compile before this suite existed |
| `test_replay` | 11 | `ReplayResult` zero-init regression, trace round-trip, bad-magic rejection — `replay.hpp` had no dedicated tests before |
| `test_market_data` | 37 | Wire decode correctness, gap detection, and the heap-overflow regression — `MarketDataIngestion` had no dedicated tests before |
| `feed_to_execution_demo` | 20 | Wire bytes → feed handler → matching engine → execution report, end to end |
| `recovery_demo` | 15 | WAL-replay reconstructs exact pre-crash book state |
| `test_exec_schedule` | 39 | TWAP/VWAP/POV targets exact to the share, monotone, boundary-exact over a session in ns, invalid params |
| `test_exec_algo` | 118 | Completion, schedule adherence, POV participation, limit price in a rally/selloff, max child size, determinism, 60-run invariant sweep — all re-checked by an independent fill sink |
| `exec_algo_demo` | pass/fail | TCA table; fails on any overfill or limit violation |
| `soak_test` (smoke) | pass/fail | 15s sustained-load correctness + memory-growth check; see `BENCHMARK_RESULTS.md` for a real 75s run |
| `test_conservation` | 1M events × 5 seeds (+10M in a dedicated CI job) | Model-based differential fuzzer — see Correctness above |
| `replay_trace` (`ReplayDeterminism`) | 500K-event trace | Record → replay in a fresh process → fills byte-identical |
| `bench_latency` (smoke) | pass/fail | Every timed operation really happened |
| **All of the above** | 24 ctest entries | **0 failures, in Release, ASan+UBSan and TSan** |

---

## What Is Not Here (Intentionally)

**Network transport:** `MarketDataIngestion` accepts `span<const uint8_t>`.
A kernel-bypass receiver would feed the same function; none is built here.
`examples/feed_to_execution_demo.cpp` demonstrates the integration piece
that transport plugs into — draining `MarketDataIngestion`'s output and
calling `MatchingEngine::submit()` — which had no code anywhere
connecting the two before that file existed.

**Formal persistence guarantees:** `examples/recovery_demo.cpp`
demonstrates the reconstruction half of a WAL-based recovery story using
machinery this codebase already has (`TraceWriter`/`OrderFlowReplay`,
already proven byte-exact deterministic elsewhere) — log every event,
destroy the engine, replay the log through a fresh one, and the
reconstructed book state matches pre-crash state exactly, verified by
content. Left out: fsync durability policy for the log file itself, log
rotation, and compaction — see LIMITATIONS.md.

**Multi-symbol parallelism** is implemented (`MultiSymbolEngine`, one
thread per shard, hash-routed by symbol) — but did not compile at all
until its test was written (see Correctness, bugs 6-8). Scaling numbers
from one core and from an 8-core WSL2 laptop are in `PROFILING.md` §4. What's still out of scope regardless of core count is
anything *cross-symbol*: combo/spread books, position limits by
underlying — see LIMITATIONS.md.

**Risk / pre-trade checks:** Fat-finger and position limits live between
ingestion and matching — architecturally uninteresting comparisons.
