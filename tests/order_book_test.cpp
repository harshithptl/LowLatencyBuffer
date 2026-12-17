// Matching-engine tests for OrderBook. No framework: each CHECK records a
// failure with its line, and main() returns non-zero if any failed.
#include "llb/order_book.hpp"
#include "llb/slab_allocator.hpp"
#include "llb/spsc_buffer.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <stdexcept>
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
#define CHECK_PRICE(actual, expected) CHECK((actual) == (expected))   // exact: prices are integers

// One book around $100.00 with its own slab and recycle ring. Prices are
// int64_t cents (10000 = $100.00); the default tick is 1 cent, ±500 ticks.
struct Fixture {
    llb::SlabAllocator slab{1024};
    llb::SPSCBuffer<llb::Order*> recycle{1024};
    llb::OrderBook book;
    uint64_t next_id = 0;

    explicit Fixture(int64_t tick = 1) : book(10'000, tick, 500, 1000, recycle) {}

    llb::Order* make(int64_t price, uint32_t qty, char side) {
        return slab.create_order(next_id++, price, qty, side);
    }
    uint32_t buy(int64_t price, uint32_t qty)  { return book.submit(make(price, qty, 'B')); }
    uint32_t sell(int64_t price, uint32_t qty) { return book.submit(make(price, qty, 'S')); }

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
    CHECK(f.buy(9999, 10) == 0);
    CHECK(f.sell(10001, 10) == 0);
    CHECK(f.book.resting_count() == 2);
    CHECK_PRICE(f.book.best_bid_price(), 9999);
    CHECK_PRICE(f.book.best_ask_price(), 10001);
    CHECK(f.drain().empty());
}

static void exact_match_removes_both() {
    Fixture f;
    f.sell(10001, 10);
    CHECK(f.buy(10001, 10) == 1);
    CHECK(f.book.resting_count() == 0);
    CHECK(!f.book.has_bids());
    CHECK(!f.book.has_asks());
    CHECK(f.drain().size() == 2);           // resting sell and aggressive buy both retired
    CHECK(f.book.total_fills() == 1);
}

static void aggressive_remainder_rests_at_its_limit() {
    Fixture f;
    f.sell(10001, 10);
    CHECK(f.buy(10002, 15) == 1);
    CHECK(f.book.resting_count() == 1);
    CHECK(!f.book.has_asks());
    CHECK_PRICE(f.book.best_bid_price(), 10002);   // remainder rests at its own price
    auto done = f.drain();
    CHECK(done.size() == 1 && done[0]->id == 0);    // only the filled sell came back
}

static void resting_order_partially_filled_keeps_its_place() {
    Fixture f;
    llb::Order* ask = f.make(10001, 10, 'S');
    f.book.submit(ask);
    CHECK(f.buy(10001, 4) == 1);
    CHECK(ask->quantity == 6);
    CHECK(f.book.resting_count() == 1);
    CHECK_PRICE(f.book.best_ask_price(), 10001);
    CHECK(f.book.cancel(ask->id));                  // a partly filled order can still be cancelled
    CHECK(!f.book.has_asks());
}

static void better_price_matches_first() {
    Fixture f;
    f.sell(10003, 10);                             // id 0
    f.sell(10001, 10);                             // id 1, better price, arrived later
    CHECK(f.buy(10005, 10) == 1);
    CHECK_PRICE(f.book.best_ask_price(), 10003);
    CHECK(!f.book.cancel(1));                       // the better-priced ask was filled
    CHECK(f.book.cancel(0));
}

static void earlier_order_matches_first_at_one_price() {
    Fixture f;
    f.sell(10001, 10);                             // id 0
    f.sell(10001, 10);                             // id 1
    f.sell(10001, 10);                             // id 2
    CHECK(f.buy(10001, 15) == 2);                  // all of id 0, half of id 1
    CHECK(!f.book.cancel(0));
    CHECK(f.book.cancel(1));
    CHECK(f.book.cancel(2));
}

static void limit_price_is_respected() {
    Fixture f;
    f.sell(10005, 10);
    CHECK(f.buy(10002, 10) == 0);                  // buyer won't pay 10005
    CHECK(f.book.resting_count() == 2);
    CHECK_PRICE(f.book.best_bid_price(), 10002);
    CHECK_PRICE(f.book.best_ask_price(), 10005);
}

static void sweep_across_levels_stops_at_limit() {
    Fixture f;
    f.sell(10001, 10);
    f.sell(10002, 10);
    f.sell(10003, 10);
    f.sell(10006, 10);                             // beyond the buyer's limit
    CHECK(f.buy(10004, 35) == 3);
    CHECK_PRICE(f.book.best_ask_price(), 10006);
    CHECK_PRICE(f.book.best_bid_price(), 10004);   // 5 left over rests at the limit
    CHECK(f.book.resting_count() == 2);
    CHECK(f.drain().size() == 3);
}

static void sell_side_mirrors_buy_side() {
    Fixture f;
    f.buy(9999, 10);                               // id 0
    f.buy(9998, 10);                               // id 1
    CHECK(f.sell(9997, 15) == 2);
    CHECK_PRICE(f.book.best_bid_price(), 9998);
    CHECK(!f.book.has_asks());
    CHECK(!f.book.cancel(0));
    CHECK(f.book.cancel(1));
}

static void cancel_rules() {
    Fixture f;
    f.buy(9999, 10);                               // id 0
    CHECK(f.book.cancel(0));
    CHECK(!f.book.cancel(0));                       // already cancelled
    CHECK(!f.book.cancel(500));                     // never submitted
    CHECK(!f.book.cancel(5000));                    // beyond max_order_id
    CHECK(f.book.resting_count() == 0);
    CHECK(f.drain().size() == 1);
}

static void cancelling_best_moves_top_of_book() {
    Fixture f;
    f.sell(10001, 10);                             // id 0
    f.sell(10400, 10);                             // id 1, far away
    CHECK(f.book.cancel(0));
    CHECK_PRICE(f.book.best_ask_price(), 10400);   // walked past the empty levels
    CHECK(f.book.cancel(1));
    CHECK(!f.book.has_asks());
    f.buy(9900, 10);                               // id 2
    f.buy(9600, 10);                               // id 3
    CHECK(f.book.cancel(2));
    CHECK_PRICE(f.book.best_bid_price(), 9600);
}

static void out_of_range_price_is_rejected() {
    Fixture f;
    CHECK(f.buy(10600, 10) == 0);
    CHECK(f.sell(9400, 10) == 0);
    CHECK(f.book.resting_count() == 0);
    CHECK(f.drain().size() == 2);                   // both returned to the producer
    CHECK(f.buy(10500, 10) == 0);                  // the band's edges are inside
    CHECK(f.sell(9500, 10) == 1);                  // crosses the bid at 10500
}

static void filled_orders_free_their_ids() {
    Fixture f;
    f.sell(10001, 10);                             // id 0
    f.buy(10001, 10);                              // id 1
    CHECK(!f.book.cancel(0));
    CHECK(!f.book.cancel(1));
}

static void price_between_ticks_is_rejected() {
    Fixture f(5);                                   // 5-cent tick
    CHECK(f.buy(10003, 10) == 0);                   // $100.03 is not on a tick
    CHECK(f.book.resting_count() == 0);
    CHECK(f.drain().size() == 1);                   // rejected, returned to the producer
    CHECK(f.buy(10005, 10) == 0);                   // $100.05 is
    CHECK_PRICE(f.book.best_bid_price(), 10005);
    CHECK(f.sell(10005, 10) == 1);
}

static void extreme_prices_are_rejected_without_overflow() {
    Fixture f;
    CHECK(f.buy(std::numeric_limits<int64_t>::max(), 10) == 0);
    CHECK(f.sell(std::numeric_limits<int64_t>::min(), 10) == 0);
    CHECK(f.buy(-1, 10) == 0);
    CHECK(f.book.resting_count() == 0);
    CHECK(f.drain().size() == 3);
}

static void invalid_book_parameters_throw() {
    llb::SPSCBuffer<llb::Order*> recycle(16);
    bool threw = false;
    try { llb::OrderBook b(10'000, 0, 500, 10, recycle); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);
    threw = false;
    try { llb::OrderBook b(10'000, 1, -1, 10, recycle); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);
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
        {"price between ticks is rejected", price_between_ticks_is_rejected},
        {"extreme prices are rejected without overflow", extreme_prices_are_rejected_without_overflow},
        {"invalid book parameters throw", invalid_book_parameters_throw},
    };
    for (auto& t : tests) {
        const int before = failures;
        t.fn();
        std::printf("%s %s\n", failures == before ? "ok  " : "FAIL", t.name);
    }
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
