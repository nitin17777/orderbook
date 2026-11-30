#include <catch2/catch_test_macros.hpp>
#include "orderbook/market_simulator.hpp"
#include "orderbook/engine.hpp"
#include "orderbook/book.hpp"
#include "orderbook/fast_book.hpp"

#include <algorithm>
#include <filesystem>
#include <numeric>
#include <string>
#include <vector>

using namespace orderbook;

TEST_CASE("Workload Generator - Deterministic Reproducibility", "[workload]") {
    const uint64_t seed = 777123;
    const size_t num_cmds = 1000;

    // 1. Two separate simulators constructed with the same seed and profile
    MarketSimulator sim1(seed, WorkloadProfile::balanced());
    MarketSimulator sim2(seed, WorkloadProfile::balanced());

    auto cmds1 = sim1.generate(num_cmds);
    auto cmds2 = sim2.generate(num_cmds);

    REQUIRE(cmds1.size() == num_cmds);
    REQUIRE(cmds2.size() == num_cmds);

    for (size_t i = 0; i < num_cmds; ++i) {
        const auto& c1 = cmds1[i];
        const auto& c2 = cmds2[i];
        CHECK(c1.kind == c2.kind);
        CHECK(c1.role == c2.role);
        CHECK(c1.id == c2.id);
        CHECK(c1.user_id == c2.user_id);
        CHECK(c1.client_order_id == c2.client_order_id);
        CHECK(c1.side == c2.side);
        CHECK(c1.order_type == c2.order_type);
        CHECK(c1.price == c2.price);
        CHECK(c1.quantity == c2.quantity);
        CHECK(c1.timestamp == c2.timestamp);
        CHECK(c1.tif == c2.tif);
    }

    // 2. Reseeded simulator produces the exact same sequence again
    sim1.reset(seed);
    auto cmds1_reset = sim1.generate(num_cmds);
    for (size_t i = 0; i < num_cmds; ++i) {
        CHECK(cmds1[i].id == cmds1_reset[i].id);
        CHECK(cmds1[i].price == cmds1_reset[i].price);
        CHECK(cmds1[i].quantity == cmds1_reset[i].quantity);
    }

    // 3. Execution on Engine yields identical state hashes and sequence numbers
    const std::string log1 = "test_sim_engine1.log";
    const std::string log2 = "test_sim_engine2.log";
    std::filesystem::remove(log1);
    std::filesystem::remove(log2);

    {
        Engine engine1(log1);
        Engine engine2(log2);

        sim1.reset(seed);
        sim2.reset(seed);

        sim1.run(engine1, num_cmds);
        sim2.run(engine2, num_cmds);

        CHECK(engine1.state_hash() == engine2.state_hash());
        CHECK(engine1.next_seq() == engine2.next_seq());
        CHECK(engine1.book().order_count() == engine2.book().order_count());
        CHECK(engine1.book().order_count() > 0);
    }
    std::filesystem::remove(log1);
    std::filesystem::remove(log2);
}

TEST_CASE("Workload Generator - Seed Sensitivity", "[workload]") {
    const size_t num_cmds = 200;
    MarketSimulator simA(11111, WorkloadProfile::balanced());
    MarketSimulator simB(99999, WorkloadProfile::balanced());

    auto cmdsA = simA.generate(num_cmds);
    auto cmdsB = simB.generate(num_cmds);

    size_t identical_matches = 0;
    for (size_t i = 0; i < num_cmds; ++i) {
        if (cmdsA[i].price == cmdsB[i].price &&
            cmdsA[i].quantity == cmdsB[i].quantity &&
            cmdsA[i].side == cmdsB[i].side &&
            cmdsA[i].kind == cmdsB[i].kind) {
            ++identical_matches;
        }
    }
    // With different seeds, exact coincidences of (price, qty, side, kind) should be minimal
    CHECK(identical_matches < num_cmds / 4);
}

TEST_CASE("Workload Generator - Named Workload Profiles", "[workload]") {
    const uint64_t seed = 4242;
    const size_t n = 2000;

    SECTION("Balanced Profile") {
        MarketSimulator sim(seed, WorkloadProfile::balanced());
        auto cmds = sim.generate(n);

        size_t limits = 0, markets = 0, cancels = 0, modifies = 0;
        for (const auto& c : cmds) {
            if (c.kind == SimCommandKind::LimitOrder) limits++;
            else if (c.kind == SimCommandKind::MarketOrder) markets++;
            else if (c.kind == SimCommandKind::CancelOrder) cancels++;
            else if (c.kind == SimCommandKind::ModifyOrder) modifies++;
        }

        CHECK(limits > 0);
        CHECK(markets > 0);
        CHECK(cancels > 0);
        CHECK(modifies > 0);
        CHECK(limits > markets);
    }

    SECTION("MarketMakerHeavy Profile") {
        MarketSimulator sim(seed, WorkloadProfile::market_maker_heavy());
        auto cmds = sim.generate(n);

        size_t cancels = 0;
        size_t mm_ops = 0;
        for (const auto& c : cmds) {
            if (c.kind == SimCommandKind::CancelOrder) cancels++;
            if (c.role == AgentRole::MarketMaker) mm_ops++;
        }

        // MarketMakerHeavy has 45% cancel weight and 85% MM ratio
        double cancel_ratio = static_cast<double>(cancels) / n;
        double mm_ratio = static_cast<double>(mm_ops) / n;

        CHECK(cancel_ratio > 0.25);
        CHECK(mm_ratio > 0.70);
    }

    SECTION("AggressiveTaker Profile") {
        MarketSimulator sim(seed, WorkloadProfile::aggressive_taker());
        auto cmds = sim.generate(n);

        size_t market_orders = 0;
        uint64_t total_qty = 0;
        for (const auto& c : cmds) {
            if (c.kind == SimCommandKind::MarketOrder) market_orders++;
            total_qty += c.quantity;
        }

        double market_ratio = static_cast<double>(market_orders) / n;
        double avg_qty = static_cast<double>(total_qty) / n;

        CHECK(market_ratio > 0.15);
        // Aggressive taker uses larger lot sizes (size_log_mean = 3.0)
        CHECK(avg_qty > 10.0);
    }

    SECTION("DeepBook Profile") {
        MarketSimulator sim(seed, WorkloadProfile::deep_book());
        const std::string log_deep = "test_sim_deep.log";
        std::filesystem::remove(log_deep);
        {
            Engine engine(log_deep);
            sim.run(engine, n);
            // Deep book should maintain a large resting book depth
            CHECK(engine.book().order_count() > 200);
        }
        std::filesystem::remove(log_deep);
    }
}

TEST_CASE("Workload Generator - Execution on OrderBook and FastOrderBook", "[workload]") {
    const uint64_t seed = 98765;
    const size_t n = 2000;

    MarketSimulator sim_book(seed, WorkloadProfile::balanced());
    OrderBook book;
    sim_book.run(book, n);

    MarketSimulator sim_fast(seed, WorkloadProfile::balanced());
    FastOrderBook fast_book;
    sim_fast.run(fast_book, n);

    CHECK(book.order_count() > 0);
    CHECK(fast_book.order_count() > 0);
}

TEST_CASE("Workload Generator - Conversion to Engine Order and Command", "[workload]") {
    SimCommand sc;
    sc.kind = SimCommandKind::LimitOrder;
    sc.role = AgentRole::MarketMaker;
    sc.id = 101;
    sc.user_id = 1000;
    sc.client_order_id = 10100;
    sc.side = Side::Buy;
    sc.order_type = OrderType::Limit;
    sc.price = 5020;
    sc.quantity = 25;
    sc.timestamp = 1234567;
    sc.tif = TimeInForce::GTC;

    Order o = sc.to_order();
    CHECK(o.id == 101);
    CHECK(o.user_id == 1000);
    CHECK(o.client_order_id == 10100);
    CHECK(o.side == Side::Buy);
    CHECK(o.type == OrderType::Limit);
    CHECK(o.price == 5020);
    CHECK(o.quantity == 25);
    CHECK(o.timestamp == 1234567);
    CHECK(o.tif == TimeInForce::GTC);

    Command cmd = sc.to_command();
    CHECK(cmd.type == CommandType::AddOrder);
    CHECK(cmd.order.id == 101);
    CHECK(cmd.order.price == 5020);

    // Cancel conversion
    sc.kind = SimCommandKind::CancelOrder;
    Command cancel_cmd = sc.to_command();
    CHECK(cancel_cmd.type == CommandType::CancelOrder);
    CHECK(cancel_cmd.cancel_id == 101);

    // Modify conversion
    sc.kind = SimCommandKind::ModifyOrder;
    sc.price = 5025;
    sc.quantity = 30;
    Command mod_cmd = sc.to_command();
    CHECK(mod_cmd.type == CommandType::ModifyOrder);
    CHECK(mod_cmd.mod.id == 101);
    CHECK(mod_cmd.mod.new_price == 5025);
    CHECK(mod_cmd.mod.new_quantity == 30);
}

TEST_CASE("Workload Generator - Gateway JSON Wire Protocol Serialization", "[workload]") {
    SimCommand limit_cmd;
    limit_cmd.kind = SimCommandKind::LimitOrder;
    limit_cmd.id = 42;
    limit_cmd.user_id = 100;
    limit_cmd.client_order_id = 4200;
    limit_cmd.side = Side::Buy;
    limit_cmd.order_type = OrderType::Limit;
    limit_cmd.price = 5050;
    limit_cmd.quantity = 15;
    limit_cmd.tif = TimeInForce::GTC;

    std::string json_limit = limit_cmd.to_gateway_json();
    CHECK(json_limit.find("\"type\":\"place_order\"") != std::string::npos);
    CHECK(json_limit.find("\"side\":\"buy\"") != std::string::npos);
    CHECK(json_limit.find("\"price\":5050") != std::string::npos);
    CHECK(json_limit.find("\"quantity\":15") != std::string::npos);
    CHECK(json_limit.find("\"tif\":\"gtc\"") != std::string::npos);

    SimCommand cancel_cmd;
    cancel_cmd.kind = SimCommandKind::CancelOrder;
    cancel_cmd.id = 42;
    cancel_cmd.user_id = 100;
    std::string json_cancel = cancel_cmd.to_gateway_json();
    CHECK(json_cancel.find("\"type\":\"cancel_order\"") != std::string::npos);
    CHECK(json_cancel.find("\"order_id\":42") != std::string::npos);

    SimCommand mod_cmd;
    mod_cmd.kind = SimCommandKind::ModifyOrder;
    mod_cmd.id = 42;
    mod_cmd.user_id = 100;
    mod_cmd.price = 5060;
    mod_cmd.quantity = 20;
    std::string json_mod = mod_cmd.to_gateway_json();
    CHECK(json_mod.find("\"type\":\"modify_order\"") != std::string::npos);
    CHECK(json_mod.find("\"price\":5060") != std::string::npos);
    CHECK(json_mod.find("\"quantity\":20") != std::string::npos);
}
