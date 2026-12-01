#include <catch2/catch_test_macros.hpp>
#include "orderbook/engine.hpp"
#include "orderbook/ledger.hpp"

#include <filesystem>
#include <random>
#include <vector>

using namespace orderbook;

namespace {

Order make_user_order(OrderId id, UserId uid, Side s, OrderType t, Price p, Quantity q, TimeInForce tif = TimeInForce::GTC) {
    Order o{};
    o.id        = id;
    o.user_id   = uid;
    o.side      = s;
    o.type      = t;
    o.price     = p;
    o.quantity  = q;
    o.tif       = tif;
    o.timestamp = id;
    return o;
}

} // namespace

TEST_CASE("BalanceLedger - Pre-Trade Rejection Leaves Book and WAL Untouched", "[ledger]") {
    const std::string log_path = "tmp_ledger_reject.log";
    std::filesystem::remove(log_path);

    {
        Engine engine(log_path);
        BalanceLedger ledger;
        engine.attach_ledger(&ledger);

        // User 1 has 500 Quote, User 2 has 10 Base
        ledger.deposit(1, Asset::Quote, 500);
        ledger.deposit(2, Asset::Base, 10);

        // User 1 tries to buy 10 @ 100 (requires 1000 Quote > 500) -> REJECTED
        VectorSink sink;
        auto res1 = engine.add(make_user_order(1, 1, Side::Buy, OrderType::Limit, 100, 10), sink);
        CHECK(!res1.accepted);
        CHECK(res1.reason == RejectReason::InsufficientFunds);
        CHECK(engine.book().order_count() == 0);
        CHECK(ledger.balance(1).quote_available == 500);
        CHECK(ledger.balance(1).quote_locked == 0);
        REQUIRE(sink.events.size() == 1);
        CHECK(sink.events[0].tag() == EventTag::OrderRejected);
        CHECK(sink.events[0].rejected.reason == RejectReason::InsufficientFunds);

        // User 2 tries to sell 20 @ 100 (requires 20 Base > 10) -> REJECTED
        auto res2 = engine.add(make_user_order(2, 2, Side::Sell, OrderType::Limit, 100, 20));
        CHECK(!res2.accepted);
        CHECK(res2.reason == RejectReason::InsufficientFunds);
        CHECK(engine.book().order_count() == 0);
        CHECK(ledger.balance(2).base_available == 10);
        CHECK(ledger.balance(2).base_locked == 0);

        // WAL must have 0 records because rejected orders never reach the WAL
        engine.flush();
        CHECK(EventLog::read_all(log_path).empty());
        CHECK(ledger.verify_conservation());
    }
    std::filesystem::remove(log_path);
}

TEST_CASE("BalanceLedger - Reserve, Price Improvement Settlement, and Cancel Release", "[ledger]") {
    const std::string log_path = "tmp_ledger_settle.log";
    std::filesystem::remove(log_path);

    {
        Engine engine(log_path);
        BalanceLedger ledger;
        engine.attach_ledger(&ledger);

        ledger.deposit(1, Asset::Base, 100);   // Seller
        ledger.deposit(2, Asset::Quote, 5000); // Buyer

        // 1. Seller places Sell 10 @ 100 -> reserves 10 Base
        auto r1 = engine.add(make_user_order(1, 1, Side::Sell, OrderType::Limit, 100, 10));
        REQUIRE(r1.accepted);
        CHECK(ledger.balance(1).base_available == 90);
        CHECK(ledger.balance(1).base_locked == 10);

        // 2. Buyer places Buy 4 @ 120 (crosses Sell @ 100!)
        // Reserves 4 * 120 = 480 Quote; fills 4 @ 100 -> pays 400 Quote, refunds 80 Quote!
        auto r2 = engine.add(make_user_order(2, 2, Side::Buy, OrderType::Limit, 120, 4));
        REQUIRE(r2.accepted);
        REQUIRE(r2.fills.size() == 1);

        CHECK(ledger.balance(1).base_available == 90);
        CHECK(ledger.balance(1).base_locked == 6);
        CHECK(ledger.balance(1).quote_available == 400);

        CHECK(ledger.balance(2).base_available == 4);
        CHECK(ledger.balance(2).quote_available == 4600);
        CHECK(ledger.balance(2).quote_locked == 0);

        // 3. Seller cancels remaining 6 Base -> released back to available
        auto rc = engine.cancel(1, 1);
        REQUIRE(rc.accepted);
        CHECK(ledger.balance(1).base_available == 96);
        CHECK(ledger.balance(1).base_locked == 0);

        CHECK(ledger.verify_conservation());
    }
    std::filesystem::remove(log_path);
}

TEST_CASE("BalanceLedger - Modify Funds Check and Adjustment", "[ledger]") {
    const std::string log_path = "tmp_ledger_mod.log";
    std::filesystem::remove(log_path);

    {
        Engine engine(log_path);
        BalanceLedger ledger;
        engine.attach_ledger(&ledger);

        ledger.deposit(1, Asset::Quote, 1000);
        auto r1 = engine.add(make_user_order(1, 1, Side::Buy, OrderType::Limit, 100, 5)); // locks 500
        REQUIRE(r1.accepted);
        CHECK(ledger.balance(1).quote_available == 500);
        CHECK(ledger.balance(1).quote_locked == 500);

        // Try to modify up to 10 @ 110 (needs 1100 > 1000 total) -> REJECTED
        auto rm_fail = engine.modify(1, 110, 10, 1);
        CHECK(!rm_fail.accepted);
        CHECK(rm_fail.reason == RejectReason::InsufficientFunds);
        CHECK(ledger.balance(1).quote_available == 500);
        CHECK(ledger.balance(1).quote_locked == 500);

        // Shrink to 3 @ 100 -> releases 200
        auto rm_ok = engine.modify(1, 100, 3, 1);
        CHECK(rm_ok.accepted);
        CHECK(ledger.balance(1).quote_available == 700);
        CHECK(ledger.balance(1).quote_locked == 300);

        CHECK(ledger.verify_conservation());
    }
    std::filesystem::remove(log_path);
}

TEST_CASE("BalanceLedger - Randomized Conservation & Journal Reconstruction", "[ledger]") {
    const std::string log_path = "tmp_ledger_fuzz.log";
    std::filesystem::remove(log_path);

    {
        Engine engine(log_path);
        BalanceLedger ledger;
        engine.attach_ledger(&ledger);

        constexpr int NUM_USERS = 10;
        for (UserId u = 1; u <= NUM_USERS; ++u) {
            ledger.deposit(u, Asset::Base, 1000);
            ledger.deposit(u, Asset::Quote, 100000);
        }

        std::mt19937_64 rng(991122);
        std::vector<std::pair<OrderId, UserId>> active_orders;
        OrderId next_id = 1;

        for (int step = 0; step < 1500; ++step) {
            uint64_t op = rng() % 10;
            if (op < 6 || active_orders.empty()) {
                UserId uid = 1 + (rng() % NUM_USERS);
                Side s = (rng() % 2 == 0) ? Side::Buy : Side::Sell;
                OrderType t = (rng() % 5 == 0) ? OrderType::Market : OrderType::Limit;
                Price p = (t == OrderType::Market) ? 0 : static_cast<Price>(95 + (rng() % 11));
                Quantity q = 1 + (rng() % 25);
                TimeInForce tif = (t == OrderType::Market) ? TimeInForce::IOC
                                : ((rng() % 6 == 0) ? TimeInForce::IOC : TimeInForce::GTC);

                OrderId oid = next_id++;
                auto res = engine.add(make_user_order(oid, uid, s, t, p, q, tif));
                if (res.accepted && engine.book().find(oid) != nullptr) {
                    active_orders.emplace_back(oid, uid);
                }
            } else if (op < 8) {
                size_t idx = rng() % active_orders.size();
                auto [oid, uid] = active_orders[idx];
                engine.cancel(oid, uid);
                active_orders.erase(active_orders.begin() + idx);
            } else {
                size_t idx = rng() % active_orders.size();
                auto [oid, uid] = active_orders[idx];
                Price np = static_cast<Price>(95 + (rng() % 11));
                Quantity nq = 1 + (rng() % 20);
                engine.modify(oid, np, nq, uid);
                if (engine.book().find(oid) == nullptr) {
                    active_orders.erase(active_orders.begin() + idx);
                }
            }

            REQUIRE(ledger.verify_conservation());
        }

        // Verify total funds conserved at exact initial deposits
        CHECK(ledger.total_available(Asset::Base) + ledger.total_locked(Asset::Base) == NUM_USERS * 1000ULL);
        CHECK(ledger.total_available(Asset::Quote) + ledger.total_locked(Asset::Quote) == NUM_USERS * 100000ULL);

        // Reconstruct full ledger from double-entry journal and compare every user balance
        BalanceLedger reconstructed = BalanceLedger::reconstruct_from_journal(ledger.entries());
        CHECK(reconstructed.all_balances() == ledger.all_balances());
    }
    std::filesystem::remove(log_path);
}
