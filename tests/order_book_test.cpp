// Matching-engine tests for OrderBook. No framework: each CHECK records a
// failure with its line, and main() returns non-zero if any failed.
#include "llb/order_book.hpp"
#include "llb/slab_allocator.hpp"
#include "llb/spsc_buffer.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

static int failures = 0;
static int checks = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        ++checks;                                                                \
        if (!(cond)) {                                                           \
            ++failures;                                                          \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                        \
    } while (0)
#define CHECK_PRICE(actual, expected) CHECK(std::fabs((actual) - (expected)) < 1e-9)

// One book around $100.00, ±$5 at $0.01, with its own slab and recycle ring.
struct Fixture {
    llb::SlabAllocator slab{1024};
    llb::SPSCBuffer<llb::Order*> recycle{1024};
    llb::OrderBook book{100.00, 0.01, 500, 1000, recycle};
    uint64_t next_id = 0;

    llb::Order* make(double price, uint32_t qty, char side) {
        return slab.create_order(next_id++, price, qty, side);
    }
    uint32_t buy(double price, uint32_t qty)  { return book.submit(make(price, qty, 'B')); }
    uint32_t sell(double price, uint32_t qty) { return book.submit(make(price, qty, 'S')); }

    // Orders the book has finished with, in the order it returned them.
    std::vector<llb::Order*> drain() {
        std::vector<llb::Order*> out;
        llb::Order* o;
        while (recycle.try_pop(o)) out.push_back(o);
        return out;
    }
};

static void passive_orders_rest() {
    Fixture f;
    CHECK(f.buy(99.99, 10) == 0);
    CHECK(f.sell(100.01, 10) == 0);
    CHECK(f.book.resting_count() == 2);
    CHECK_PRICE(f.book.best_bid_price(), 99.99);
    CHECK_PRICE(f.book.best_ask_price(), 100.01);
    CHECK(f.drain().empty());
}

static void exact_match_removes_both() {
    Fixture f;
    f.sell(100.01, 10);
    CHECK(f.buy(100.01, 10) == 1);
    CHECK(f.book.resting_count() == 0);
    CHECK(!f.book.has_bids());
    CHECK(!f.book.has_asks());
    CHECK(f.drain().size() == 2);           // resting sell and aggressive buy both retired
    CHECK(f.book.total_fills() == 1);
}

static void aggressive_remainder_rests_at_its_limit() {
    Fixture f;
    f.sell(100.01, 10);
    CHECK(f.buy(100.02, 15) == 1);
    CHECK(f.book.resting_count() == 1);
    CHECK(!f.book.has_asks());
    CHECK_PRICE(f.book.best_bid_price(), 100.02);   // remainder rests at its own price
    auto done = f.drain();
    CHECK(done.size() == 1 && done[0]->id == 0);    // only the filled sell came back
}

static void resting_order_partially_filled_keeps_its_place() {
    Fixture f;
    llb::Order* ask = f.make(100.01, 10, 'S');
    f.book.submit(ask);
    CHECK(f.buy(100.01, 4) == 1);
    CHECK(ask->quantity == 6);
    CHECK(f.book.resting_count() == 1);
    CHECK_PRICE(f.book.best_ask_price(), 100.01);
    CHECK(f.book.cancel(ask->id));                  // a partly filled order can still be cancelled
    CHECK(!f.book.has_asks());
}

static void better_price_matches_first() {
    Fixture f;
    f.sell(100.03, 10);                             // id 0
    f.sell(100.01, 10);                             // id 1, better price, arrived later
    CHECK(f.buy(100.05, 10) == 1);
    CHECK_PRICE(f.book.best_ask_price(), 100.03);
    CHECK(!f.book.cancel(1));                       // the better-priced ask was filled
    CHECK(f.book.cancel(0));
}

static void earlier_order_matches_first_at_one_price() {
    Fixture f;
    f.sell(100.01, 10);                             // id 0
    f.sell(100.01, 10);                             // id 1
    f.sell(100.01, 10);                             // id 2
    CHECK(f.buy(100.01, 15) == 2);                  // all of id 0, half of id 1
    CHECK(!f.book.cancel(0));
    CHECK(f.book.cancel(1));
    CHECK(f.book.cancel(2));
}

static void limit_price_is_respected() {
    Fixture f;
    f.sell(100.05, 10);
    CHECK(f.buy(100.02, 10) == 0);                  // buyer won't pay 100.05
    CHECK(f.book.resting_count() == 2);
    CHECK_PRICE(f.book.best_bid_price(), 100.02);
    CHECK_PRICE(f.book.best_ask_price(), 100.05);
}

static void sweep_across_levels_stops_at_limit() {
    Fixture f;
    f.sell(100.01, 10);
    f.sell(100.02, 10);
    f.sell(100.03, 10);
    f.sell(100.06, 10);                             // beyond the buyer's limit
    CHECK(f.buy(100.04, 35) == 3);
    CHECK_PRICE(f.book.best_ask_price(), 100.06);
    CHECK_PRICE(f.book.best_bid_price(), 100.04);   // 5 left over rests at the limit
    CHECK(f.book.resting_count() == 2);
    CHECK(f.drain().size() == 3);
}

static void sell_side_mirrors_buy_side() {
    Fixture f;
    f.buy(99.99, 10);                               // id 0
    f.buy(99.98, 10);                               // id 1
    CHECK(f.sell(99.97, 15) == 2);
    CHECK_PRICE(f.book.best_bid_price(), 99.98);
    CHECK(!f.book.has_asks());
    CHECK(!f.book.cancel(0));
    CHECK(f.book.cancel(1));
}

static void cancel_rules() {
    Fixture f;
    f.buy(99.99, 10);                               // id 0
    CHECK(f.book.cancel(0));
    CHECK(!f.book.cancel(0));                       // already cancelled
    CHECK(!f.book.cancel(500));                     // never submitted
    CHECK(!f.book.cancel(5000));                    // beyond max_order_id
    CHECK(f.book.resting_count() == 0);
    CHECK(f.drain().size() == 1);
}

static void cancelling_best_moves_top_of_book() {
    Fixture f;
    f.sell(100.01, 10);                             // id 0
    f.sell(104.00, 10);                             // id 1, far away
    CHECK(f.book.cancel(0));
    CHECK_PRICE(f.book.best_ask_price(), 104.00);   // walked past the empty levels
    CHECK(f.book.cancel(1));
    CHECK(!f.book.has_asks());
    f.buy(99.00, 10);                               // id 2
    f.buy(96.00, 10);                               // id 3
    CHECK(f.book.cancel(2));
    CHECK_PRICE(f.book.best_bid_price(), 96.00);
}

static void out_of_range_price_is_rejected() {
    Fixture f;
    CHECK(f.buy(106.00, 10) == 0);
    CHECK(f.sell(94.00, 10) == 0);
    CHECK(f.book.resting_count() == 0);
    CHECK(f.drain().size() == 2);                   // both returned to the producer
    CHECK(f.buy(105.00, 10) == 0);                  // the band's edges are inside
    CHECK(f.sell(95.00, 10) == 1);                  // crosses the bid at 105.00
}

static void filled_orders_free_their_ids() {
    Fixture f;
    f.sell(100.01, 10);                             // id 0
    f.buy(100.01, 10);                              // id 1
    CHECK(!f.book.cancel(0));
    CHECK(!f.book.cancel(1));
}

int main() {
    struct { const char* name; void (*fn)(); } tests[] = {
        {"passive orders rest", passive_orders_rest},
        {"exact match removes both", exact_match_removes_both},
        {"aggressive remainder rests at its limit", aggressive_remainder_rests_at_its_limit},
        {"partly filled resting order keeps its place", resting_order_partially_filled_keeps_its_place},
        {"better price matches first", better_price_matches_first},
        {"earlier order matches first at one price", earlier_order_matches_first_at_one_price},
        {"limit price is respected", limit_price_is_respected},
        {"sweep across levels stops at limit", sweep_across_levels_stops_at_limit},
        {"sell side mirrors buy side", sell_side_mirrors_buy_side},
        {"cancel rules", cancel_rules},
        {"cancelling best moves top of book", cancelling_best_moves_top_of_book},
        {"out-of-range price is rejected", out_of_range_price_is_rejected},
        {"filled orders free their ids", filled_orders_free_their_ids},
    };
    for (auto& t : tests) {
        const int before = failures;
        t.fn();
        std::printf("%s %s\n", failures == before ? "ok  " : "FAIL", t.name);
    }
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
