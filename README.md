# LowLatencyBuffer

A price-time priority matching engine fed through a lock-free single-producer single-consumer (SPSC) ring buffer, with a slab allocator and a pointer-recycle ring keeping the hot path free of `malloc` and `new`.

Built and benchmarked on an Apple M4 under macOS. The data structures are portable C++; the benchmark's timer (`cntvct_el0`) and thread-placement code are ARM/macOS-specific.

## Result

Submit-to-book latency, P50: **125 to 166 ns** across 5 runs. Average time inside the book per operation: **25 to 28 ns**.

| Run | P50 | P99 | Book op mean |
|---|---|---|---|
| 1 | 166 ns | 18.6 µs | 28.3 ns |
| 2 | 125 ns | 14.4 µs | 26.7 ns |
| 3 | 125 ns | 20.7 µs | 27.4 ns |
| 4 | 125 ns | 3.4 µs | 26.8 ns |
| 5 | 125 ns | 19.6 µs | 25.3 ns |

What these numbers are:

- **Submit-to-book** is measured from the producer's timestamp, taken just before it pushes into the ring, to the moment the consumer finishes the book operation. It includes the cross-core handoff, which is the largest part of the median, and any time spent queued behind earlier messages. It is not the cost of matching alone. In a separate ring-only benchmark (not in this repo yet), a one-way handoff measured 35 to 60 ns.
- **Book op** is `submit()` or `cancel()` timed by itself on the consumer thread. That is the matching cost.
- The counter (`cntvct_el0`) reports 1 GHz on the M4 (`cntfrq_el0`), so one tick is 1 ns, but its value only advances in steps of about 41.67 ns. Every number is quantized to that step: 125 ns is three steps. The benchmark reads the frequency from `cntfrq_el0` at startup.
- **Earlier versions of this README were 41.67× too high.** They assumed a 24 MHz counter (41.67 ns per tick, the unit `mach_absolute_time` uses) and reported a P50 of 5.2 µs, which was really 125 ns. A second clock (`std::chrono::steady_clock`) confirms the corrected figures.
- P99 and max come from moments when the work ring backs up: a preemption by the macOS scheduler or a slow stretch lets hundreds of messages queue, and each one waits for the ones ahead of it. macOS has no hard thread pinning (see Measurement notes).
- Every run processes the same deterministic order flow (seed 12345) and ends with the same book: 32,527 fills, 23,451 resting orders.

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

- **Flat arrays per side.** `bids[]` and `asks[]` each hold `2 * ticks_each_side + 1` levels (1,001 in the benchmark: plus or minus $5 at a $0.01 tick around $100). A price maps to an index by its tick distance from the reference price, so finding a level is one array load. Prices out of range are rejected.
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
./build/LowLatencyBuffer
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

## Limitations

- The benchmark is macOS on Apple Silicon only.
- No unit tests in this repo. The order book is also used, with tests, in [Clearline](https://github.com/harshithptl/clearline), which adds per-fill reporting and serves it over gRPC.
- `Order::timestamp_ns` and `Order::start_tsc` are declared but unused. The latency timestamp travels in `IngressMessage::start_tsc`.
- Prices are `double` and mapped to a level with `std::round`, so a price between two ticks is silently rounded to the nearest tick instead of rejected.

## Next

- Linux `PREEMPT_RT` port with real core pinning, to measure the ring without macOS scheduler noise.
- Move the benchmark out of `main.cpp` into separate scenarios (ring alone, varying ring sizes, slab pressure).
