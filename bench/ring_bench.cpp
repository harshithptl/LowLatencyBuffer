// Isolated SPSCBuffer benchmark. Uses the repo's spsc_buffer.hpp unchanged.
// usage: ring_bench <pingpong|pingpong_raw|paced|flood|floodlat> <m16|m128>
#include "llb/spsc_buffer.hpp"
#include <pthread.h>
#include <mach/thread_policy.h>
#include <mach/thread_act.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>
#include <vector>

static inline uint64_t tsc() { uint64_t t; asm volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t) :: "memory"); return t; }
static uint64_t cntfrq() { uint64_t f; asm volatile("mrs %0, cntfrq_el0" : "=r"(f)); return f; }
static const double FREQ = (double)cntfrq();   // 1 GHz on this M4
static const double NS = 1e9 / FREQ;

struct M16 { uint64_t seq, ts; };
struct alignas(128) M128 { uint64_t seq, ts; };

static void place(int tag) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    thread_affinity_policy_data_t p = { tag };
    thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_AFFINITY_POLICY,
                      (thread_policy_t)&p, THREAD_AFFINITY_POLICY_COUNT);
}
struct CpuLog {                    // bitmask of CPUs this thread was seen on
    uint32_t mask = 0;
    void sample() { size_t c; pthread_cpu_number_np(&c); mask |= 1u << c; }
};
static const char* cls(uint32_t m) {   // 0-5 efficiency, 6-9 performance (probed)
    bool e = m & 0x3F, p = m & 0x3C0;
    return p && !e ? "P" : e && !p ? "E" : "P+E";
}
static void fail(const char* what, uint64_t got, uint64_t want) {
    std::fprintf(stderr, "ORDER ERROR in %s: got %llu want %llu\n", what,
                 (unsigned long long)got, (unsigned long long)want);
    std::exit(1);
}
static void pct(const char* name, std::vector<uint64_t>& v) {
    std::sort(v.begin(), v.end());
    auto q = [&](double f) { return v[std::min(v.size() - 1, (size_t)(v.size() * f))] * NS; };
    std::printf("%s_p50=%.1f %s_p99=%.1f %s_p999=%.1f %s_max=%.1f ", name, q(.5), name, q(.99),
                name, q(.999), name, v.back() * NS);
}

template <class M> int pingpong() {
    const uint64_t W = 100'000, N = 1'000'000;
    llb::SPSCBuffer<M> a2b(1024), b2a(1024);
    CpuLog la, lb;
    std::thread b([&] {
        place(1); M m;
        for (uint64_t i = 0; i < W + N; ++i) {
            while (!a2b.try_pop(m)) {}
            if (m.seq != i) fail("pingpong echo", m.seq, i);
            while (!b2a.try_push(m)) {}
            if ((i & 4095) == 0) lb.sample();
        }
    });
    std::vector<uint64_t> rt(N);
    uint64_t t_begin = 0, t_end = 0;
    std::thread a([&] {
        place(2); M m{}, r;
        for (uint64_t i = 0; i < W + N; ++i) {
            if (i == W) t_begin = tsc();
            const uint64_t t0 = tsc();
            m.seq = i; m.ts = t0;
            while (!a2b.try_push(m)) {}
            while (!b2a.try_pop(r)) {}
            const uint64_t t1 = tsc();
            if (r.seq != i) fail("pingpong reply", r.seq, i);
            if (i >= W) rt[i - W] = t1 - t0;
            if ((i & 4095) == 0) la.sample();
        }
        t_end = tsc();
    });
    a.join(); b.join();
    std::printf("oneway_mean=%.1f ", (t_end - t_begin) * NS / (2.0 * N));
    pct("rt", rt);
    std::printf("cpus=%s/%s\n", cls(la.mask), cls(lb.mask));
    return 0;
}

// Ping-pong with no timer reads inside the loop: only the whole run is
// timed, so the result excludes per-trip measurement overhead.
template <class M> int pingpong_raw() {
    const uint64_t W = 100'000, N = 2'000'000;
    llb::SPSCBuffer<M> a2b(1024), b2a(1024);
    CpuLog la, lb;
    std::thread b([&] {
        place(1); M m;
        for (uint64_t i = 0; i < W + N; ++i) {
            while (!a2b.try_pop(m)) {}
            if (m.seq != i) fail("pingpong_raw echo", m.seq, i);
            while (!b2a.try_push(m)) {}
            if ((i & 65535) == 0) lb.sample();
        }
    });
    uint64_t t_begin = 0, t_end = 0;
    std::thread a([&] {
        place(2); M m{}, r;
        for (uint64_t i = 0; i < W + N; ++i) {
            if (i == W) t_begin = tsc();
            m.seq = i;
            while (!a2b.try_push(m)) {}
            while (!b2a.try_pop(r)) {}
            if (r.seq != i) fail("pingpong_raw reply", r.seq, i);
            if ((i & 65535) == 0) la.sample();
        }
        t_end = tsc();
    });
    a.join(); b.join();
    std::printf("oneway_mean=%.1f cpus=%s/%s\n", (t_end - t_begin) * NS / (2.0 * N), cls(la.mask), cls(lb.mask));
    return 0;
}

// One message every 2 us so the ring never builds a queue.
template <class M> int paced() {
    const uint64_t W = 20'000, N = 200'000;
    const uint64_t gap = (uint64_t)(2e-6 * FREQ);
    llb::SPSCBuffer<M> ring(1024);
    std::vector<uint64_t> lat(N);
    CpuLog lp, lc;
    std::thread c([&] {
        place(1); M m;
        for (uint64_t i = 0; i < W + N; ++i) {
            while (!ring.try_pop(m)) {}
            const uint64_t now = tsc();
            if (m.seq != i) fail("paced", m.seq, i);
            if (i >= W) lat[i - W] = now - m.ts;
            if ((i & 1023) == 0) lc.sample();
        }
    });
    std::thread p([&] {
        place(2); M m{};
        uint64_t next = tsc() + gap;
        for (uint64_t i = 0; i < W + N; ++i) {
            while (tsc() < next) {}
            next += gap;
            m.seq = i; m.ts = tsc();
            while (!ring.try_push(m)) {}
            if ((i & 1023) == 0) lp.sample();
        }
    });
    p.join(); c.join();
    pct("lat", lat);
    std::printf("cpus=%s/%s\n", cls(lp.mask), cls(lc.mask));
    return 0;
}

// Throughput: push sequence numbers as fast as possible, no timestamps.
template <class M> int flood() {
    const uint64_t N = 50'000'000;
    llb::SPSCBuffer<M> ring(1024);
    CpuLog lp, lc;
    uint64_t t0 = 0, t1 = 0;
    std::atomic<bool> go{false};
    std::thread c([&] {
        place(1); M m;
        go.store(true, std::memory_order_release);
        for (uint64_t i = 0; i < N; ++i) {
            while (!ring.try_pop(m)) {}
            if (m.seq != i) fail("flood", m.seq, i);
            if ((i & 65535) == 0) lc.sample();
        }
        t1 = tsc();
    });
    std::thread p([&] {
        place(2); M m{};
        while (!go.load(std::memory_order_acquire)) {}
        t0 = tsc();
        for (uint64_t i = 0; i < N; ++i) {
            m.seq = i;
            while (!ring.try_push(m)) {}
            if ((i & 65535) == 0) lp.sample();
        }
    });
    p.join(); c.join();
    const double sec = (t1 - t0) / FREQ;
    std::printf("mmsgs_per_s=%.1f ns_per_msg=%.2f cpus=%s/%s\n", N / sec / 1e6, sec * 1e9 / N,
                cls(lp.mask), cls(lc.mask));
    return 0;
}

// The old baseline's method: unpaced producer, timestamp per message.
template <class M> int floodlat() {
    const uint64_t W = 100'000, N = 1'000'000;
    llb::SPSCBuffer<M> ring(1024);
    std::vector<uint64_t> lat(N);
    CpuLog lp, lc;
    std::thread c([&] {
        place(1); M m;
        for (uint64_t i = 0; i < W + N; ++i) {
            while (!ring.try_pop(m)) {}
            const uint64_t now = tsc();
            if (m.seq != i) fail("floodlat", m.seq, i);
            if (i >= W) lat[i - W] = now - m.ts;
            if ((i & 4095) == 0) lc.sample();
        }
    });
    std::thread p([&] {
        place(2); M m{};
        for (uint64_t i = 0; i < W + N; ++i) {
            m.seq = i; m.ts = tsc();
            while (!ring.try_push(m)) {}
            if ((i & 4095) == 0) lp.sample();
        }
    });
    p.join(); c.join();
    pct("lat", lat);
    std::printf("cpus=%s/%s\n", cls(lp.mask), cls(lc.mask));
    return 0;
}

int main(int argc, char** argv) {
    if (argc != 3) { std::fprintf(stderr, "usage: %s mode m16|m128\n", argv[0]); return 2; }
    const bool big = !std::strcmp(argv[2], "m128");
    const std::string_view mode = argv[1];
    std::printf("mode=%s msg=%s ", argv[1], argv[2]);
    if (mode == "pingpong") return big ? pingpong<M128>() : pingpong<M16>();
    if (mode == "pingpong_raw") return big ? pingpong_raw<M128>() : pingpong_raw<M16>();
    if (mode == "paced")    return big ? paced<M128>()    : paced<M16>();
    if (mode == "flood")    return big ? flood<M128>()    : flood<M16>();
    if (mode == "floodlat") return big ? floodlat<M128>() : floodlat<M16>();
    return 2;
}
