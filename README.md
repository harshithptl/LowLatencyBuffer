# LowLatencyBuffer

A price-time priority matching engine fed through a lock-free single-producer single-consumer (SPSC) ring buffer, with a slab allocator and a pointer-recycle ring keeping the hot path free of `malloc` and `new`.

On an Apple M4: about 125 ns P50 from submit to book, about 25 ns per book operation, and a 35 to 40 ns one-way handoff through the ring alone.

Built and benchmarked on an Apple M4 under macOS. The data structures are portable C++; the benchmark's timer (`cntvct_el0`) and thread-placement code are ARM/macOS-specific.

## Result

Submit-to-book latency, P50: **125 to 166 ns** across 5 runs. Average time inside the book per operation: **23 to 28 ns**.

| Run | P50 | P99 | Book op mean |
|---|---|---|---|
| 1 | 166 ns | 21.5 µs | 28.4 ns |
| 2 | 125 ns | 16.4 µs | 26.2 ns |
| 3 | 125 ns | 2.8 µs | 24.4 ns |
| 4 | 125 ns | 19.0 µs | 24.4 ns |
| 5 | 125 ns | 18.0 µs | 22.9 ns |

What these numbers are:

- **Submit-to-book** is measured from the producer's timestamp, taken just before it pushes into the ring, to the moment the consumer finishes the book operation. It includes the cross-core handoff, which is the largest part of the median, and any time spent queued behind earlier messages. It is not the cost of matching alone. With the ring alone (`ring_bench`, see Benchmarks), a one-way handoff measures 35 to 60 ns.
- **Book op** is `submit()` or `cancel()` timed by itself on the consumer thread. That is the matching cost.
- The counter (`cntvct_el0`) reports 1 GHz on the M4 (`cntfrq_el0`), so one tick is 1 ns, but its value only advances in steps of about 41.67 ns. Every number is quantized to that step: 125 ns is three steps. The benchmark reads the frequency from `cntfrq_el0` at startup.
- **Earlier versions of this README were 41.67× too high.** They assumed a 24 MHz counter (41.67 ns per tick, the unit `mach_absolute_time` uses) and reported a P50 of 5.2 µs, which was really 125 ns. A second clock (`std::chrono::steady_clock`) confirms the corrected figures.
- P99 and max come from moments when the work ring backs up: a preemption by the macOS scheduler or a slow stretch lets hundreds of messages queue, and each one waits for the ones ahead of it. macOS has no hard thread pinning (see Measurement notes).
- Every run processes the same deterministic order flow (seed 12345) and ends with the same book: 32,527 fills, 23,451 resting orders.
- Not every run looks like the table. In the batch of five run straight after a build, the first run's consumer fell behind and the work ring filled (P50 16 µs), and another ran with book operations twice as slow (P50 333 ns), which looks like time on an efficiency core. macOS gives no way to rule either out.

Setup for the table above: Apple M4 (4 performance + 6 efficiency cores), 16 GB, macOS 15.7.3, Homebrew Clang 22.1.0, CMake 4.2.3, Release build, 5 consecutive runs on battery power, December 2026.

### The id lookup fix

The first version mapped order ids to orders with `std::unordered_map`. That version was never committed, so the numbers below come from a reconstruction of it, measured in December 2026 against the current code.

- **Per operation, the map costs about 30 ns more.** Replaying the same order flow on one thread with no rings, a book operation averaged 47 ns with the map and 16 ns with the vector. (The threaded table above shows 25 to 28 ns for the vector, probably because there each new Order has to be fetched from the producer core's cache.) Each insert allocates a hash node, each erase frees one, lookups follow pointers through memory, and growing the table rehashes everything (the slowest single operation took about 78 µs).
- **End to end, the P50 went from about 59 µs to 125 ns.** That is far more than the per-operation cost. At 47 ns per operation the consumer falls behind the unpaced producer, so the 1,024-slot work ring fills and each message waits behind about a thousand others. Reserving the map's capacity up front did not prevent it (P50 about 55 µs).
- **With the producer paced, the gap is small.** At one message every microsecond, the map version's P50 was 125 ns and the vector's 83 ns. The fix matters because it keeps the consumer comfortably faster than the input rate.

Replacing the map with a `std::vector<Order*>` indexed directly by id (one allocation at startup, one load per lookup) is what keeps the consumer ahead.

## What's in the repo

```
include/llb/
  spsc_buffer.hpp       SPSC ring (header-only template)
  slab_allocator.hpp    fixed-size Order pool with an intrusive free list
  order.hpp             Order: 128-byte aligned, carries its own list links
  order_book.hpp        price-time priority order book
  ingress_message.hpp   24-byte NEW_ORDER / CANCEL message for the work ring
src/
  slab_allocator.cpp
  order_book.cpp
main.cpp                producer (order flow generator) / consumer (matching engine) benchmark
bench/
  ring_bench.cpp        the SPSC ring alone: ping-pong, paced and flood
  book_bench.cpp        the order book alone: cost per operation type, worst cases, depth
tests/
  order_book_test.cpp   matching rules: price-time priority, partial fills, cancels, rejects
CMakeLists.txt
```

## Architecture

```
 producer thread                                   consumer thread
 ───────────────                                   ───────────────
 slab.allocate() ──> IngressMessage ── work_ring ──> OrderBook.submit() / cancel()
       ^             (NEW_ORDER | CANCEL)                  │
       │                                                   │ filled / cancelled / rejected
 slab.deallocate() <──────────── recycle_ring <────────────┘ (batched)
```

- **One work ring for both message types.** A cancel must be processed after the submit it targets. Separate rings per type would let a cancel overtake its order.
- **The slab is touched only by the producer.** The book never frees memory. Orders it is done with go back through the recycle ring and the producer deallocates them, so the allocator needs no locks.

### SPSC ring

- **Power-of-two capacity**: the index wraps with `& mask` instead of `%`.
- **Cache-line isolation**: `write_idx` and `read_idx` are `alignas(128)`, so producer and consumer never write the same coherency line.
- **Shadow indices**: each side keeps a plain local copy of the other side's index and only does an `acquire` load when that copy says the ring looks full or empty.
- **One slot reserved** to tell full from empty, so usable capacity is `capacity - 1`.

### Order book

- **Flat arrays per side.** `bids[]` and `asks[]` each hold `2 * ticks_each_side + 1` levels (1,001 in the benchmark: plus or minus $5 at a $0.01 tick around $100). Prices are `int64_t` in integer price units (cents in the benchmark), so there is no floating-point rounding. A price maps to index `(price − reference_price) / tick_size + ticks_each_side`, so finding a level is one array load. Prices outside the band, or between two ticks, are rejected; the subtraction is overflow-checked.
- **Price-time priority.** Each level is an intrusive doubly-linked FIFO, built from the `next`/`prev` links inside `Order`. Matching consumes from the head (oldest first) and new orders append at the tail. Cancels unlink in O(1).
- **Top of book** is tracked as `best_bid_idx` / `best_ask_idx` and walked past empty levels after a level drains.
- **O(1) cancel by id** through the direct-indexed `id_map` described above. Ids must be below `max_order_id`.
- **Batched recycles.** Freed orders collect in a local 128-entry buffer and are pushed to the recycle ring once at the end of each operation, not one atomic push per order.
- Each level is 24 bytes (head, tail, order count, total quantity); both sides together are about 48 KB.

### Slab allocator

- One contiguous arena, allocated once with `posix_memalign(128, ...)`.
- Free orders are threaded into a singly-linked list through `Order::next`, so allocating and freeing are each a pointer swap with no extra storage.
- Sized at 131,072 orders in the benchmark so the book can grow before the producer has to wait on recycles.

### Producer back-pressure

When the work ring is full, the producer drains the recycle ring while it waits. Otherwise both rings could fill and neither thread could make progress.

## Build and run

Requires a C++26-capable compiler (recent Clang or GCC) and CMake 3.25 or newer. The benchmark must run on Apple Silicon (it reads `cntvct_el0` and uses Mach thread APIs).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/LowLatencyBuffer             # full system: producer, ring, book
ctest --test-dir build               # matching tests
./build/book_bench                   # the book alone
./build/ring_bench pingpong m16      # the ring alone (modes: pingpong, pingpong_raw, paced, flood, floodlat)
```

Release builds use `-O3 -mcpu=apple-m4 -ffast-math -flto` on Apple ARM, `-march=native` elsewhere.

The benchmark runs 10,000 warm-up messages, then measures 100,000. The order flow is 60% passive new orders (1 to 15 cents from mid), 30% cancels of a random earlier id, and 10% aggressive orders that cross the spread with larger size. It prints:

```
--- ORDER BOOK BENCHMARK (NS) ---
Samples, Mean, P50, P99, Max      submit-to-book latency
--- BOOK STATS ---
Fills, Resting orders             final book state (same every run)
Book op mean, Book op max         time inside submit()/cancel()
Best bid, Best ask
```

### Measurement notes

- Threads get `QOS_CLASS_USER_INTERACTIVE` and `THREAD_AFFINITY_POLICY` tags. On macOS these are hints that steer toward performance cores. They do not pin a thread to a core the way Linux does.
- The consumer hot-spins when the ring is empty. Yielding on idle made macOS deschedule it between bursts.
- `thread_time_constraint_policy` (macOS real-time scheduling) is requested. It used to fail with `KERN_INVALID_ARGUMENT` and print a warning; in the December 2026 runs above it was accepted with no warning. Its effect on the results has not been measured.

## Tests

`tests/order_book_test.cpp` checks the matching rules through the book's public API and the recycle ring: resting orders, exact and partial fills, price priority before time priority, limit prices, sweeps across levels, the sell side, cancel rules (found, repeated, unknown, out of range), top-of-book moving after a cancel, rejection of out-of-range and between-tick prices, extreme `int64` prices without overflow, and invalid book parameters. 16 tests, 78 checks, passing in Debug and Release.

Writing them found one bug: a rejected order was queued for recycling but not flushed, so its slab slot only came back on the next operation. Fixed.

The ring was also run under ThreadSanitizer (ping-pong, paced and flood modes, about 2.4 million handoffs) with no reports. A deliberate race in a test program was reported, so the tool was active.

## Benchmarks

Both run on one machine with nothing pinned, so treat them as a guide, not a specification. Ranges are across 3 runs (book) or 10-run medians on two days (ring), Release build, December 2026.

### The ring alone (`ring_bench`)

Every mode checks that messages arrive in order.

| Measurement | Result |
|---|---|
| One-way handoff (`pingpong_raw`: whole run timed once) | 35 to 40 ns |
| One-way handoff (`pingpong`: timer read every trip) | 58 to 68 ns |
| Paced, one message every 2 µs, P50 | 83 ns |
| Throughput, 16-byte messages | 218 to 266 million/s |
| Throughput, messages padded to 128 bytes | 35 million/s |

Padding each slot to its own cache line does not change latency and cuts throughput about 7×: unpadded, 8 messages share a line and cross between cores together.

### The book alone (`book_bench`)

Single-threaded, straight into the book. Each figure includes 9 to 12 ns of timer overhead (two `isb; mrs` reads), measured and printed by the benchmark.

**Cost by operation type**, same order flow as `main.cpp`, mean ns:

| Operation | Share | Mean |
|---|---|---|
| Passive insert | 60% | 10 to 13 |
| Aggressive (at least one fill) | 10% | 38 to 53 |
| Cancel, order found | 9% | 32 to 54 |
| Cancel, order already gone | 21% | 9 to 12 |
| All | | 15 to 20 |

Two thirds of cancels target orders that were already filled or cancelled; those are a single load and cost almost nothing.

**Top-of-book walk.** When the best level empties, the book walks to the next non-empty level. Mean ns for the operation that empties it:

| Next level is N away | Fill empties it | Cancel empties it |
|---|---|---|
| 1 | 12 to 14 | 12 to 14 |
| 10 | 14 to 17 | 13 to 14 |
| 100 | 38 to 40 | 36 to 39 |
| 1,000 | 274 to 277 | 255 to 257 |

Emptying a whole side is the worst case: the walk runs to the end of the 1,001-level band, about 255 to 275 ns.

**Sweeps.** One buy filling every order on L levels of K orders:

| Fills | Whole operation | Per fill |
|---|---|---|
| 1 | 12 to 13 ns | 12 to 13 ns |
| 10 | 45 to 48 ns | 4.5 to 4.8 ns |
| 100 | 0.53 to 0.58 µs | 5.3 to 5.8 ns |
| 1,000 | 5.5 to 5.6 µs | 5.5 to 5.6 ns |

**Depth.** D orders resting, then 100,000 operations, half cancels of random live orders and half passive inserts, mean ns:

| Resting orders | Order memory | Insert | Cancel | Cancel P99 |
|---|---|---|---|---|
| 1,000 | 0.1 MiB | 11 | 19 | 42 |
| 10,000 | 1.2 MiB | 12 | 22 to 23 | 42 |
| 100,000 | 12 MiB | 13 to 15 | 82 to 127 | 250 to 334 |
| 1,000,000 | 122 MiB | 14 to 16 | 271 to 322 | 459 to 1,625 |

Inserts stay flat. Cancels slow down once the Orders no longer fit in cache: a cancel follows a chain of dependent loads (the `id_map` slot, the Order, its neighbours in the FIFO), and with a million resting orders each one is likely a trip to main memory.

## Limitations

- The benchmark is macOS on Apple Silicon only.
- Tests cover the matching rules on one thread. There are no stress tests of the two threads together beyond the ThreadSanitizer run. The order book is also used in [Clearline](https://github.com/harshithptl/clearline), which adds per-fill reporting and serves it over gRPC.
- `Order::timestamp_ns` and `Order::start_tsc` are declared but unused. The latency timestamp travels in `IngressMessage::start_tsc`.

## Next

- Linux `PREEMPT_RT` port with real core pinning, to measure the ring without macOS scheduler noise.
- Benchmark scenarios still missing: varying ring sizes and slab pressure.
