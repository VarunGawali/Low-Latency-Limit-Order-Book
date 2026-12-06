// Small demo: build a book, cross the spread, print trades and depth.
#include <cstdio>

#include "lob/order_book.hpp"

using namespace lob;

static void print_book(const OrderBook& book) {
    std::puts("        BIDS              ASKS");
    auto bids = book.depth(Side::Buy, 5);
    auto asks = book.depth(Side::Sell, 5);
    const std::size_t rows = bids.size() > asks.size() ? bids.size() : asks.size();
    for (std::size_t i = 0; i < rows; ++i) {
        if (i < bids.size()) std::printf("  %5u @ %-6lld", bids[i].qty, static_cast<long long>(bids[i].price));
        else                 std::printf("  %-14s", "");
        if (i < asks.size()) std::printf("    %5u @ %-6lld", asks[i].qty, static_cast<long long>(asks[i].price));
        std::puts("");
    }
}

int main() {
    OrderBook book;
    book.add_order(1, Side::Buy,  OrderType::Limit, 9950, 100);
    book.add_order(2, Side::Buy,  OrderType::Limit, 9940, 200);
    book.add_order(3, Side::Sell, OrderType::Limit, 10010, 150);
    book.add_order(4, Side::Sell, OrderType::Limit, 10020, 300);
    book.add_order(5, Side::Sell, OrderType::Limit, 10010, 50);

    std::puts("Initial book:");
    print_book(book);

    std::puts("\nAggressive BUY 180 @ 10020:");
    auto r = book.add_order(6, Side::Buy, OrderType::Limit, 10020, 180);
    for (const Trade& t : book.last_trades()) {
        std::printf("  TRADE maker=%llu taker=%llu %u @ %lld\n",
                    static_cast<unsigned long long>(t.maker_id), static_cast<unsigned long long>(t.taker_id),
                    t.qty, static_cast<long long>(t.price));
    }
    std::printf("  filled=%u remaining=%u\n\n", r.filled, r.remaining);
    print_book(book);
    return 0;
}
