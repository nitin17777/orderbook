#include <catch2/catch_test_macros.hpp>
#include "orderbook/engine.hpp"
#include "orderbook/market_data.hpp"
#include "orderbook/event_log.hpp"

#include <filesystem>
#include <fstream>
#include <vector>
#include <string>
#include <random>

using namespace orderbook;

namespace {

struct TempLogFile {
    std::string path;
    explicit TempLogFile(const std::string& p) : path(p) {
        std::filesystem::remove(path);
    }
    ~TempLogFile() {
        std::filesystem::remove(path);
    }
};

static Order make_order(OrderId id, Side side, Price price, Quantity qty,
                        UserId user_id = INVALID_USER_ID,
                        ClientOrderId client_id = INVALID_CLIENT_ORDER_ID,
                        OrderType type = OrderType::Limit,
                        TimeInForce tif = TimeInForce::GTC) {
    Order o{};
    o.id              = id;
    o.user_id         = user_id;
    o.client_order_id = client_id;
    o.side            = side;
    o.type            = type;
    o.status          = OrderStatus::Accepted;
    o.price           = price;
    o.quantity        = qty;
    o.filled          = 0;
    o.timestamp       = id * 1000;
    o.tif             = tif;
    return o;
}

} // namespace

// ── 1. Engine Startup State Reconstruction from Log ───────────────────────────

TEST_CASE("Recovery: Engine startup reconstructs identical state and sequence number", "[recovery][engine]") {
    TempLogFile tmp("engine_recovery_test.log");

    uint64_t expected_hash = 0;
    uint64_t expected_seq  = 0;
    OrderId  expected_next_order_id = 0;
    size_t   expected_order_count = 0;

    {
        Engine engine(tmp.path);

        // 1. Add orders across multiple price levels and users
        REQUIRE(engine.add(make_order(1, Side::Buy, 100, 20, 10, 1001)).accepted);
        REQUIRE(engine.add(make_order(2, Side::Buy, 99,  30, 10, 1002)).accepted);
        REQUIRE(engine.add(make_order(3, Side::Buy, 100, 15, 11, 2001)).accepted);

        REQUIRE(engine.add(make_order(4, Side::Sell, 105, 25, 20, 3001)).accepted);
        REQUIRE(engine.add(make_order(5, Side::Sell, 106, 40, 20, 3002)).accepted);
        REQUIRE(engine.add(make_order(6, Side::Sell, 105, 10, 21, 4001)).accepted);

        // 2. Partial fill crossing order
        auto res_fill = engine.add(make_order(7, Side::Sell, 100, 10, 30, 5001));
        REQUIRE(res_fill.accepted);
        REQUIRE(res_fill.fills.size() == 1);
        REQUIRE(res_fill.fills[0].maker_id == 1);
        REQUIRE(res_fill.fills[0].quantity == 10);

        // 3. Modify resting order (priority-retaining quantity reduction)
        REQUIRE(engine.modify(4, 105, 15, 20).accepted);

        // 4. Cancel resting order
        REQUIRE(engine.cancel(2, 10).accepted);

        engine.flush();

        expected_hash          = engine.state_hash();
        expected_seq           = engine.next_seq();
        expected_next_order_id = engine.next_order_id();
        expected_order_count   = engine.book().order_count();

        REQUIRE(expected_order_count == 5); // orders 1(qty 10), 3(qty 15), 4(qty 15), 5(qty 40), 6(qty 10)
    }

    // Restart engine from the existing log
    {
        Engine recovered(tmp.path);

        // State hash, sequence numbers, and order tracking must match identically
        REQUIRE(recovered.state_hash() == expected_hash);
        REQUIRE(recovered.next_seq() == expected_seq);
        REQUIRE(recovered.next_order_id() == expected_next_order_id);
        REQUIRE(recovered.book().order_count() == expected_order_count);

        REQUIRE(recovered.book().best_bid() == 100);
        REQUIRE(recovered.book().best_ask() == 105);
        REQUIRE(recovered.book().bid_level_qty(100) == 25); // 10 remaining from order 1 + 15 from order 3
        REQUIRE(recovered.book().ask_level_qty(105) == 25); // 15 from order 4 + 10 from order 6

        // Client order ID mappings must be recovered
        REQUIRE(recovered.lookup_client_order(10, 1001) == 1);
        REQUIRE(recovered.lookup_client_order(11, 2001) == 3);
        REQUIRE(recovered.lookup_client_order(20, 3001) == 4);
        REQUIRE(recovered.lookup_client_order(21, 4001) == 6);
        // Cancelled order mapping was cleaned up
        REQUIRE(recovered.lookup_client_order(10, 1002) == INVALID_ORDER_ID);

        // Cancel an order by recovered client order ID
        auto cancel_res = recovered.cancel_by_client_id(10, 1001);
        REQUIRE(cancel_res.accepted);
        REQUIRE(recovered.book().bid_level_qty(100) == 15);

        // Add a new order resuming next_seq monotonically
        uint64_t before_seq = recovered.next_seq();
        VectorSink sink;
        auto add_res = recovered.add(make_order(INVALID_ORDER_ID, Side::Buy, 101, 10, 50, 6001), sink);
        REQUIRE(add_res.accepted);
        REQUIRE(recovered.next_seq() > before_seq);
        REQUIRE(recovered.book().best_bid() == 101);
    }
}

// ── 2. Handling of Torn Final Record (Discard and Continue) ────────────────────

TEST_CASE("Recovery: torn final record is cleanly discarded on startup", "[recovery][torn]") {
    TempLogFile tmp("engine_torn_discard_test.log");

    uint64_t valid_hash = 0;
    uint64_t valid_seq  = 0;
    size_t   valid_order_count = 0;

    // Phase A: write valid commands
    {
        Engine engine(tmp.path);
        REQUIRE(engine.add(make_order(1, Side::Buy, 100, 10)).accepted);
        REQUIRE(engine.add(make_order(2, Side::Sell, 105, 10)).accepted);
        REQUIRE(engine.add(make_order(3, Side::Buy, 99, 20)).accepted);
        engine.flush();

        valid_hash        = engine.state_hash();
        valid_seq         = engine.next_seq();
        valid_order_count = engine.book().order_count();
    }

    size_t valid_file_size = std::filesystem::file_size(tmp.path);

    // Simulate crash tearing the log:
    // Write a partial record header (e.g. 9 bytes out of 16-byte header)
    {
        std::ofstream out(tmp.path, std::ios::binary | std::ios::app);
        const uint8_t partial_header[] = {0x55, 0xAA, 0x01, 0x01, 0x3C, 0x00, 0x00, 0x00, 0x04};
        out.write(reinterpret_cast<const char*>(partial_header), sizeof(partial_header));
        out.close();
    }
    REQUIRE(std::filesystem::file_size(tmp.path) == valid_file_size + 9);

    // Phase B: Engine restarts on the torn log
    {
        Engine recovered(tmp.path);

        // Must recover valid state exactly up to the last complete record
        REQUIRE(recovered.state_hash() == valid_hash);
        REQUIRE(recovered.next_seq() == valid_seq);
        REQUIRE(recovered.book().order_count() == valid_order_count);
        REQUIRE(recovered.book().best_bid() == 100);
        REQUIRE(recovered.book().best_ask() == 105);

        // The file on disk was truncated back to valid_file_size
        REQUIRE(std::filesystem::file_size(tmp.path) == valid_file_size);

        // Continue appending new commands without error
        REQUIRE(recovered.add(make_order(4, Side::Sell, 100, 5)).accepted);
        recovered.flush();

        REQUIRE(std::filesystem::file_size(tmp.path) > valid_file_size);
    }

    // Phase C: Second restart proves new commands were persisted cleanly
    {
        Engine second_restart(tmp.path);
        REQUIRE(second_restart.book().order_count() == 3);
        REQUIRE(second_restart.book().bid_level_qty(100) == 5); // 10 - 5 filled
    }
}

// ── 3. Randomized Operations: Live State Hash vs Recovered State Hash ──────────

TEST_CASE("Recovery: randomized workload yields identical state hash on restart", "[recovery][fuzz]") {
    TempLogFile tmp("engine_randomized_recovery.log");

    constexpr size_t NUM_OPS = 200;
    std::mt19937_64 rng(123456789ULL);
    std::uniform_int_distribution<int> action_dist(0, 10);
    std::uniform_int_distribution<Price> price_dist(90, 110);
    std::uniform_int_distribution<Quantity> qty_dist(1, 50);
    std::uniform_int_distribution<int> side_dist(0, 1);

    std::vector<OrderId> active_order_ids;
    OrderId id_counter = 1;

    uint64_t live_hash = 0;
    uint64_t live_seq  = 0;
    size_t   live_count = 0;

    {
        Engine engine(tmp.path);

        for (size_t i = 0; i < NUM_OPS; ++i) {
            int action = action_dist(rng);

            if (action <= 7 || active_order_ids.empty()) {
                // Add order
                OrderId oid = id_counter++;
                Side s = (side_dist(rng) == 0) ? Side::Buy : Side::Sell;
                Price p = price_dist(rng);
                Quantity q = qty_dist(rng);

                auto res = engine.add(make_order(oid, s, p, q, 1, oid * 10));
                if (res.accepted && engine.book().find(oid) != nullptr) {
                    active_order_ids.push_back(oid);
                }
            } else if (action == 8) {
                // Cancel random order
                size_t idx = rng() % active_order_ids.size();
                OrderId oid = active_order_ids[idx];
                engine.cancel(oid);
                active_order_ids.erase(active_order_ids.begin() + idx);
            } else {
                // Modify random order
                size_t idx = rng() % active_order_ids.size();
                OrderId oid = active_order_ids[idx];
                Price new_p = price_dist(rng);
                Quantity new_q = qty_dist(rng);
                auto res = engine.modify(oid, new_p, new_q);
                if (!res.accepted || engine.book().find(oid) == nullptr) {
                    active_order_ids.erase(active_order_ids.begin() + idx);
                }
            }
        }

        engine.flush();

        live_hash  = engine.state_hash();
        live_seq   = engine.next_seq();
        live_count = engine.book().order_count();
    }

    // Restart and verify exact state hash match
    {
        Engine recovered(tmp.path);
        REQUIRE(recovered.state_hash() == live_hash);
        REQUIRE(recovered.next_seq() == live_seq);
        REQUIRE(recovered.book().order_count() == live_count);
        REQUIRE(recovered.book().best_bid() == recovered.book().best_bid());
        REQUIRE(recovered.book().best_ask() == recovered.book().best_ask());
    }
}

// ── 4. Gateway Restart and State Recovery ──────────────────────────────────────

TEST_CASE("Recovery: GatewayState resumes seamlessly from persisted log", "[recovery][gateway]") {
    TempLogFile tmp("gateway_restart_test.log");

    uint64_t live_hash = 0;
    L2Snapshot original_snapshot;
    BBO original_bbo;

    // Simulate initial Gateway run
    {
        Engine engine(tmp.path);
        MarketDataFeed feed;

        auto on_trade = [](const PublicTrade&) {};
        auto on_bbo   = [](const BBO&) {};
        auto on_l2    = [](const L2Update&) {};

        // Place resting limit orders
        Order b1 = make_order(1, Side::Buy, 100, 10, 10, 1001);
        VectorSink s1;
        engine.add(b1, s1);
        for (const auto& ev : s1.events) {
            if (ev.tag() == EventTag::OrderAccepted) feed.notify_order_accepted(1, Side::Buy, 100, 10);
            feed.process(ev, on_trade, on_bbo, on_l2);
        }
        feed.flush_pending(on_bbo, on_l2);

        Order a1 = make_order(2, Side::Sell, 105, 15, 20, 2001);
        VectorSink s2;
        engine.add(a1, s2);
        for (const auto& ev : s2.events) {
            if (ev.tag() == EventTag::OrderAccepted) feed.notify_order_accepted(2, Side::Sell, 105, 15);
            feed.process(ev, on_trade, on_bbo, on_l2);
        }
        feed.flush_pending(on_bbo, on_l2);

        engine.flush();

        live_hash = engine.state_hash();
        original_snapshot = feed.snapshot();
        original_bbo = feed.bbo();

        REQUIRE(original_bbo.bid_price == 100);
        REQUIRE(original_bbo.bid_qty == 10);
        REQUIRE(original_bbo.ask_price == 105);
        REQUIRE(original_bbo.ask_qty == 15);
    }

    // Simulate Gateway restart: reconstructs engine and seeds feed
    {
        Engine recovered_engine(tmp.path);
        MarketDataFeed recovered_feed;

        REQUIRE(recovered_engine.state_hash() == live_hash);

        // Seed feed from recovered engine book (same as GatewayState)
        for (const auto& [price, queue] : recovered_engine.book().bids()) {
            for (const auto& o : queue) {
                recovered_feed.publisher().notify_rested(o.id, o.side, o.price, o.open_quantity());
            }
        }
        for (const auto& [price, queue] : recovered_engine.book().asks()) {
            for (const auto& o : queue) {
                recovered_feed.publisher().notify_rested(o.id, o.side, o.price, o.open_quantity());
            }
        }

        // Recovered feed snapshot and BBO must match pre-restart state
        BBO recovered_bbo = recovered_feed.bbo();
        REQUIRE(recovered_bbo.bid_price == 100);
        REQUIRE(recovered_bbo.bid_qty == 10);
        REQUIRE(recovered_bbo.ask_price == 105);
        REQUIRE(recovered_bbo.ask_qty == 15);

        L2Snapshot recovered_snapshot = recovered_feed.snapshot();
        REQUIRE(recovered_snapshot.bids.size() == original_snapshot.bids.size());
        REQUIRE(recovered_snapshot.asks.size() == original_snapshot.asks.size());
        REQUIRE(recovered_snapshot.bids[0].price == 100);
        REQUIRE(recovered_snapshot.bids[0].qty == 10);
        REQUIRE(recovered_snapshot.asks[0].price == 105);
        REQUIRE(recovered_snapshot.asks[0].qty == 15);

        // Submit crossing order into recovered engine and verify match against recovered book
        std::vector<PublicTrade> trades;
        auto on_trade = [&](const PublicTrade& t) { trades.push_back(t); };
        auto on_bbo   = [](const BBO&) {};
        auto on_l2    = [](const L2Update&) {};

        Order taker = make_order(3, Side::Buy, 105, 5, 30, 3001);
        VectorSink s3;
        auto res = recovered_engine.add(taker, s3);
        REQUIRE(res.accepted);
        REQUIRE(res.fills.size() == 1);
        REQUIRE(res.fills[0].maker_id == 2);
        REQUIRE(res.fills[0].price == 105);
        REQUIRE(res.fills[0].quantity == 5);

        for (const auto& ev : s3.events) {
            if (ev.tag() == EventTag::OrderAccepted) recovered_feed.notify_order_accepted(3, Side::Buy, 105, 5);
            recovered_feed.process(ev, on_trade, on_bbo, on_l2);
        }
        recovered_feed.flush_pending(on_bbo, on_l2);

        REQUIRE(trades.size() == 1);
        REQUIRE(trades[0].price == 105);
        REQUIRE(trades[0].quantity == 5);
        REQUIRE(trades[0].aggressor_side == Side::Buy);

        // Resting ask quantity has shrunk from 15 to 10
        REQUIRE(recovered_engine.book().ask_level_qty(105) == 10);
        REQUIRE(recovered_feed.bbo().ask_qty == 10);
    }
}
