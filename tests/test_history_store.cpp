#include <catch2/catch_test_macros.hpp>
#include "orderbook/engine.hpp"
#include "orderbook/history_store.hpp"
#include "orderbook/ledger.hpp"

#include <chrono>
#include <filesystem>
#include <memory>

using namespace orderbook;

namespace {

Order make_hist_order(OrderId id, UserId uid, Side s, Price p, Quantity q, Timestamp ts) {
    Order o{};
    o.id        = id;
    o.user_id   = uid;
    o.side      = s;
    o.type      = OrderType::Limit;
    o.price     = p;
    o.quantity  = q;
    o.tif       = TimeInForce::GTC;
    o.timestamp = ts;
    return o;
}

} // namespace

TEST_CASE("AsyncHistoryStore - Orders, Trades, and Ledger Queries Match Event Stream", "[history]") {
    const std::string log_path = "tmp_history_store.log";
    std::filesystem::remove(log_path);

    auto backend = std::make_shared<InMemoryHistoryBackend>();
    {
        AsyncHistoryStore store(backend, 4096, 16, 2);
        Engine engine(log_path);
        BalanceLedger ledger;
        engine.attach_ledger(&ledger);

        ledger.deposit(10, Asset::Base, 100);
        ledger.deposit(20, Asset::Quote, 50000);

        // Helper sink forwarding events to AsyncHistoryStore
        auto submit = [&](Order o) {
            store.record_order_submitted(o);
            auto res = engine.add(o, store);
            return res;
        };

        // 1. User 10 sells 10 @ 100 (ts=1000)
        auto r1 = submit(make_hist_order(1, 10, Side::Sell, 100, 10, 1000));
        REQUIRE(r1.accepted);

        // 2. User 20 buys 4 @ 100 (ts=2000) -> partial fill
        auto r2 = submit(make_hist_order(2, 20, Side::Buy, 100, 4, 2000));
        REQUIRE(r2.accepted);
        REQUIRE(r2.fills.size() == 1);

        // 3. User 20 buys 6 @ 105 (ts=3000) -> fills remaining 6 @ 100
        auto r3 = submit(make_hist_order(3, 20, Side::Buy, 105, 6, 3000));
        REQUIRE(r3.accepted);
        REQUIRE(r3.fills.size() == 1);

        // Forward ledger journal entries asynchronously
        for (const auto& le : ledger.entries()) {
            store.record_ledger_entry(le, 3500);
        }

        store.flush();

        // Verify totals
        CHECK(backend->total_orders() == 3);
        CHECK(backend->total_trades() == 2);
        CHECK(backend->total_ledger_entries() == ledger.entries().size());

        // Per-user order queries
        auto u10_orders = backend->query_orders_by_user(10);
        REQUIRE(u10_orders.size() == 1);
        CHECK(u10_orders[0].status == OrderStatus::Filled);
        CHECK(u10_orders[0].filled_qty == 10);

        auto u20_orders = backend->query_orders_by_user(20);
        REQUIRE(u20_orders.size() == 2);

        // Time-range order query
        auto range_orders = backend->query_orders_by_time(1500, 2500);
        REQUIRE(range_orders.size() == 1);
        CHECK(range_orders[0].order_id == 2);

        // Per-user trade queries
        auto u10_trades = backend->query_trades_by_user(10);
        REQUIRE(u10_trades.size() == 2);
        CHECK(u10_trades[0].quantity == 4);
        CHECK(u10_trades[1].quantity == 6);
        CHECK(u10_trades[0].price == 100);
        CHECK(u10_trades[1].price == 100);

        // Time-range trade query (engine timestamps are assigned in monotonic order)
        auto all_trades = backend->query_trades_by_time(0, UINT64_MAX);
        REQUIRE(all_trades.size() == 2);

        // Verify PostgreSQL batch SQL formatter
        std::string sql = format_postgres_batch_sql(all_trades);
        CHECK(sql.find("INSERT INTO trades") != std::string::npos);
        CHECK(sql.find("ON CONFLICT (seq) DO NOTHING;") != std::string::npos);

        // Ledger queries
        auto u20_ledger = backend->query_ledger_by_user(20);
        CHECK(!u20_ledger.empty());
    }
    std::filesystem::remove(log_path);
}

TEST_CASE("AsyncHistoryStore - Slow, Down, and Disabled DB Do Not Affect Engine", "[history]") {
    const std::string log_path = "tmp_history_fault.log";
    std::filesystem::remove(log_path);

    SECTION("Disabled Database (nullptr backend)") {
        AsyncHistoryStore disabled_store(nullptr);
        Engine engine(log_path);
        auto res = engine.add(make_hist_order(1, 1, Side::Buy, 100, 10, 100), disabled_store);
        CHECK(res.accepted);
        CHECK(engine.book().order_count() == 1);
        CHECK(disabled_store.dropped_events() == 0);
    }

    SECTION("Down Database (backend unavailable)") {
        auto backend = std::make_shared<InMemoryHistoryBackend>();
        backend->set_available(false);
        AsyncHistoryStore store(backend, 1024, 16, 2);
        Engine engine(log_path);

        for (OrderId i = 1; i <= 20; ++i) {
            auto res = engine.add(make_hist_order(i, 1, Side::Buy, 100, 5, 100 + i), store);
            REQUIRE(res.accepted);
        }

        store.flush();
        CHECK(engine.book().order_count() == 20);
        CHECK(store.failed_batches() > 0);
        CHECK(store.is_degraded());
        CHECK(backend->total_orders() == 0);
    }

    SECTION("Slow Database Bounded-Queue Non-Blocking Drop") {
        auto backend = std::make_shared<InMemoryHistoryBackend>();
        backend->set_artificial_delay_ms(30); // simulate slow DB write
        AsyncHistoryStore store(backend, 4, 2, 1); // tiny bounded queue of 4 items
        Engine engine(log_path);

        auto t0 = std::chrono::steady_clock::now();
        for (OrderId i = 1; i <= 100; ++i) {
            auto res = engine.add(make_hist_order(i, 1, Side::Buy, 100, 5, 100 + i), store);
            REQUIRE(res.accepted);
        }
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();

        // 100 orders must complete almost instantaneously without waiting on 30ms DB writes
        CHECK(elapsed_ms < 25);
        CHECK(engine.book().order_count() == 100);
        CHECK(store.dropped_events() > 0);
        store.stop();
    }

    std::filesystem::remove(log_path);
}
