// Single-threaded OrderBook benchmark: no rings between threads, no queue.
//
//   mix    main.cpp's order flow, timed per operation type
//   walk   top-of-book walk across N empty levels after the best level empties
//   sweep  one aggressive order filling L levels x K orders
//   depth  insert and cancel cost with 1k to 1M orders resting
//
// usage: book_bench [mix|walk|sweep|depth|all]   (default all)
#include "llb/order_book.hpp"
#include "llb/slab_allocator.hpp"
#include "llb/spsc_buffer.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

static inline uint64_t tsc() { uint64_t t; asm volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t) :: "memory"); return t; }
static inline uint64_t cntfrq() { uint64_t f; asm volatile("mrs %0, cntfrq_el0" : "=r"(f)); return f; }
static const double NS = 1e9 / (double)cntfrq();

// A book with its own slab and recycle ring. drain() plays the producer's
// part and returns finished Orders to the slab.
struct Rig {
    llb::SlabAllocator slab;
    llb::SPSCBuffer<llb::Order*> recycle{8192};
    llb::OrderBook book;
    uint64_t next_id = 0;
    Rig(size_t slab_orders, size_t max_ids) : slab(slab_orders), book(10'000, 1, 500, max_ids, recycle) {}   // cents
    llb::Order* make(int64_t price, uint32_t qty, char side) {
        llb::Order* o = slab.create_order(next_id++, price, qty, side);
        if (!o) { std::fprintf(stderr, "slab exhausted\n"); std::exit(1); }
        return o;
    }
    void drain() { llb::Order* o; while (recycle.try_pop(o)) slab.deallocate(o); }
};
static int64_t price_at(int idx) { return 10'000 + (idx - 500); }   // cents at level idx

struct Stats {                     // per-sample ticks; mean from the exact sum
    std::vector<uint64_t> v;
    uint64_t sum = 0;
    void add(uint64_t t) { v.push_back(t); sum += t; }
    double mean() const { return v.empty() ? 0 : sum * NS / v.size(); }
    double q(double f) {
        std::sort(v.begin(), v.end());
        return v.empty() ? 0 : v[std::min(v.size() - 1, (size_t)(v.size() * f))] * NS;
    }
};

static double timer_overhead() {
    Stats s;
    for (int i = 0; i < 1'000'000; ++i) { const uint64_t a = tsc(); const uint64_t b = tsc(); s.add(b - a); }
    return s.mean();
}

static void mix() {
    const size_t warm_up = 10'000, iters = 100'000, total = warm_up + iters;
    auto r = std::make_unique<Rig>(131'072, total);
    std::mt19937_64 rng(12345);
    Stats passive, aggressive, cancel_hit, cancel_miss, all;
    for (uint64_t i = 0; i < total; ++i) {
        const uint32_t roll = rng() % 100;
        const bool do_cancel = (roll >= 60 && roll < 90 && r->next_id > 0);
        const bool do_aggressive = (roll >= 90);
        uint64_t t0, t1;
        Stats* bucket;
        if (do_cancel) {
            const uint64_t id = rng() % r->next_id;
            t0 = tsc(); const bool hit = r->book.cancel(id); t1 = tsc();
            bucket = hit ? &cancel_hit : &cancel_miss;
        } else {
            const bool buy = (rng() & 1u);
            int64_t price; uint32_t qty;   // cents, same draws as main.cpp
            if (do_aggressive) { price = buy ? 10'010 : 9'990; qty = 30; }
            else { const int64_t off = static_cast<int64_t>(rng() % 15) + 1; price = buy ? (10'000 - off) : (10'000 + off); qty = 10; }
            llb::Order* o = r->make(price, qty, buy ? 'B' : 'S');
            t0 = tsc(); const uint32_t fills = r->book.submit(o); t1 = tsc();
            bucket = fills ? &aggressive : &passive;
        }
        if (i >= warm_up) { bucket->add(t1 - t0); all.add(t1 - t0); }
        r->drain();
    }
    std::printf("\n[mix] main.cpp's order flow, %zu measured operations, ns\n", iters);
    std::printf("%-26s %7s %6s %7s %7s %7s %9s\n", "operation", "count", "share", "mean", "p50", "p99", "max");
    auto row = [&](const char* name, Stats& s) {
        std::printf("%-26s %7zu %5.1f%% %7.1f %7.1f %7.1f %9.1f\n", name, s.v.size(),
                    100.0 * s.v.size() / all.v.size(), s.mean(), s.q(.5), s.q(.99), s.q(1.0));
    };
    row("passive insert", passive);
    row("aggressive (>= 1 fill)", aggressive);
    row("cancel, order found", cancel_hit);
    row("cancel, already gone", cancel_miss);
    row("all", all);
    std::printf("fills=%llu resting=%zu (must be 32527 / 23451)\n",
                (unsigned long long)r->book.total_fills(), r->book.resting_count());
}

// The best ask sits at the bottom of the band and the next ask `gap` levels
// above it. Emptying the best level makes the book walk `gap` levels.
static void walk() {
    const int R = 100'000;
    std::printf("\n[walk] best ask level empties; next ask is N levels away, ns per operation\n");
    std::printf("%8s %18s %18s\n", "N", "fill empties it", "cancel empties it");
    for (int gap : {1, 10, 100, 1000}) {
        auto r = std::make_unique<Rig>(1024, 4 * R + 16);
        r->book.submit(r->make(price_at(gap), 1, 'S'));          // the far ask stays put
        Stats fill, cancel;
        for (int i = 0; i < R; ++i) {
            r->book.submit(r->make(price_at(0), 1, 'S'));         // new best ask at the bottom
            llb::Order* b = r->make(price_at(0), 1, 'B');
            uint64_t t0 = tsc(); r->book.submit(b); uint64_t t1 = tsc();
            fill.add(t1 - t0);
            r->drain();
            llb::Order* s = r->make(price_at(0), 1, 'S');
            r->book.submit(s);
            t0 = tsc(); r->book.cancel(s->id); t1 = tsc();
            cancel.add(t1 - t0);
            r->drain();
        }
        std::printf("%8d %18.1f %18.1f\n", gap, fill.mean(), cancel.mean());
    }
}

// L ask levels with K orders each, then one buy that fills all of them.
// One extra ask rests just past the buyer's limit, so after the sweep the
// top-of-book walk is a single level; the walk table measures longer walks.
static void sweep() {
    std::printf("\n[sweep] one buy fills every order on L levels x K orders, ns\n");
    std::printf("%6s %6s %8s %12s %12s\n", "L", "K", "fills", "per order", "per fill");
    const struct { int L, K, reps; } cfg[] = {{1, 1, 20'000}, {1, 10, 20'000}, {10, 10, 5'000}, {100, 10, 1'000}};
    for (auto c : cfg) {
        const size_t per_rep = (size_t)c.L * c.K + 1;
        auto r = std::make_unique<Rig>(per_rep + 1024, per_rep * c.reps + 16);
        r->book.submit(r->make(price_at(501 + c.L), 1, 'S'));     // stopper, never filled
        Stats s;
        for (int rep = 0; rep < c.reps; ++rep) {
            for (int l = 0; l < c.L; ++l)
                for (int k = 0; k < c.K; ++k) r->book.submit(r->make(price_at(501 + l), 1, 'S'));
            llb::Order* b = r->make(price_at(501 + c.L - 1), (uint32_t)(c.L * c.K), 'B');
            const uint64_t t0 = tsc(); const uint32_t fills = r->book.submit(b); const uint64_t t1 = tsc();
            if (fills != (uint32_t)(c.L * c.K)) { std::fprintf(stderr, "sweep: %u fills\n", fills); std::exit(1); }
            s.add(t1 - t0);
            r->drain();
        }
        std::printf("%6d %6d %8d %12.1f %12.1f\n", c.L, c.K, c.L * c.K, s.mean(), s.mean() / (c.L * c.K));
    }
}

// D orders rest across the band; then a steady mix of cancels of random live
// orders and new passive inserts at random levels keeps the depth at D.
static void depth() {
    std::printf("\n[depth] D resting orders, then 100k ops (half cancel, half insert), ns\n");
    std::printf("%10s %10s %14s %14s %14s\n", "D", "Orders MiB", "insert mean", "cancel mean", "cancel p99");
    const size_t M = 100'000;
    for (size_t D : {1'000ul, 10'000ul, 100'000ul, 1'000'000ul}) {
        auto r = std::make_unique<Rig>(D + M + 1024, D + M + 16);
        std::mt19937_64 rng(7);
        std::vector<uint64_t> live; live.reserve(D + M);
        auto rest_one = [&]() -> llb::Order* {
            const bool buy = rng() & 1u;
            const int idx = buy ? (int)(rng() % 500) : 501 + (int)(rng() % 500);
            return r->make(price_at(idx), 10, buy ? 'B' : 'S');
        };
        for (size_t i = 0; i < D; ++i) { llb::Order* o = rest_one(); r->book.submit(o); live.push_back(o->id); }
        Stats ins, can;
        for (size_t i = 0; i < M; ++i) {
            if (i & 1) {
                const size_t k = rng() % live.size();
                const uint64_t id = live[k]; live[k] = live.back(); live.pop_back();
                const uint64_t t0 = tsc(); r->book.cancel(id); const uint64_t t1 = tsc();
                can.add(t1 - t0);
                r->drain();
            } else {
                llb::Order* o = rest_one();
                const uint64_t t0 = tsc(); r->book.submit(o); const uint64_t t1 = tsc();
                ins.add(t1 - t0);
                live.push_back(o->id);
            }
        }
        std::printf("%10zu %10.1f %14.1f %14.1f %14.1f\n", D, D * sizeof(llb::Order) / 1048576.0,
                    ins.mean(), can.mean(), can.q(.99));
    }
}

int main(int argc, char** argv) {
    const char* what = argc > 1 ? argv[1] : "all";
    const bool all = !std::strcmp(what, "all");
    std::printf("timer overhead per measurement: %.1f ns mean (included in every figure below)\n", timer_overhead());
    if (all || !std::strcmp(what, "mix")) mix();
    if (all || !std::strcmp(what, "walk")) walk();
    if (all || !std::strcmp(what, "sweep")) sweep();
    if (all || !std::strcmp(what, "depth")) depth();
    return 0;
}
