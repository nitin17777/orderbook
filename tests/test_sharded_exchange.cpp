#include <catch2/catch_test_macros.hpp>
#include "orderbook/market_simulator.hpp"
#include "orderbook/sharded_exchange.hpp"

#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

using namespace orderbook;

TEST_CASE("ShardedExchange - Symbol Isolation & Independent Event Streams", "[sharding]") {
    const std::string dir = "tmp_shard_test_logs";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    MarketSimulator sim_btc(101, WorkloadProfile::balanced());
    MarketSimulator sim_eth(202, WorkloadProfile::aggressive_taker());
    auto btc_cmds = sim_btc.generate(1000);
    auto eth_cmds = sim_eth.generate(1000);

    // 1. Reference single-symbol runs
    std::vector<Event> ref_btc_events, ref_eth_events;
    uint64_t ref_btc_hash = 0, ref_eth_hash = 0;
    {
        Engine e_btc(dir + "/ref_btc.log", DurabilityPolicy::Buffered);
        VectorSink s_btc;
        for (const auto& c : btc_cmds) {
            if (c.kind == SimCommandKind::LimitOrder || c.kind == SimCommandKind::MarketOrder) e_btc.add(c.to_order(), s_btc);
            else if (c.kind == SimCommandKind::CancelOrder) e_btc.cancel(c.id, c.user_id, c.timestamp, s_btc);
            else e_btc.modify(c.id, c.price, c.quantity, c.user_id, c.timestamp, s_btc);
        }
        ref_btc_events = std::move(s_btc.events);
        ref_btc_hash = e_btc.state_hash();

        Engine e_eth(dir + "/ref_eth.log", DurabilityPolicy::Buffered);
        VectorSink s_eth;
        for (const auto& c : eth_cmds) {
            if (c.kind == SimCommandKind::LimitOrder || c.kind == SimCommandKind::MarketOrder) e_eth.add(c.to_order(), s_eth);
            else if (c.kind == SimCommandKind::CancelOrder) e_eth.cancel(c.id, c.user_id, c.timestamp, s_eth);
            else e_eth.modify(c.id, c.price, c.quantity, c.user_id, c.timestamp, s_eth);
        }
        ref_eth_events = std::move(s_eth.events);
        ref_eth_hash = e_eth.state_hash();
    }

    // 2. ShardedExchange with 2 shards (BTC on Shard 0, ETH on Shard 1)
    std::mutex ev_mu;
    std::unordered_map<std::string, std::vector<Event>> sharded_events;

    {
        ShardedExchange ex(
            2, dir, DurabilityPolicy::Buffered, WaitStrategy::AdaptiveYield,
            [&](const std::string& sym, const Event& ev) {
                std::lock_guard<std::mutex> lock(ev_mu);
                sharded_events[sym].push_back(ev);
            });

        uint32_t btc_idx = ex.register_symbol("BTC-USD", 0);
        uint32_t eth_idx = ex.register_symbol("ETH-USD", 1);
        CHECK(ex.shard_for("BTC-USD") == 0);
        CHECK(ex.shard_for("ETH-USD") == 1);

        ex.start();

        // Interleave submissions across both symbols
        for (size_t i = 0; i < 1000; ++i) {
            const auto& cb = btc_cmds[i];
            if (cb.kind == SimCommandKind::LimitOrder || cb.kind == SimCommandKind::MarketOrder) ex.submit_add(btc_idx, cb.to_order());
            else if (cb.kind == SimCommandKind::CancelOrder) ex.submit_cancel(btc_idx, cb.id, cb.user_id, cb.timestamp);
            else ex.submit_modify(btc_idx, cb.id, cb.price, cb.quantity, cb.user_id, cb.timestamp);

            const auto& ce = eth_cmds[i];
            if (ce.kind == SimCommandKind::LimitOrder || ce.kind == SimCommandKind::MarketOrder) ex.submit_add(eth_idx, ce.to_order());
            else if (ce.kind == SimCommandKind::CancelOrder) ex.submit_cancel(eth_idx, ce.id, ce.user_id, ce.timestamp);
            else ex.submit_modify(eth_idx, ce.id, ce.price, ce.quantity, ce.user_id, ce.timestamp);
        }

        ex.stop();

        CHECK(ex.engine_for("BTC-USD").state_hash() == ref_btc_hash);
        CHECK(ex.engine_for("ETH-USD").state_hash() == ref_eth_hash);
    }

    REQUIRE(sharded_events["BTC-USD"].size() == ref_btc_events.size());
    REQUIRE(sharded_events["ETH-USD"].size() == ref_eth_events.size());

    for (size_t i = 0; i < ref_btc_events.size(); ++i) {
        CHECK(std::memcmp(&sharded_events["BTC-USD"][i], &ref_btc_events[i], sizeof(Event)) == 0);
    }
    for (size_t i = 0; i < ref_eth_events.size(); ++i) {
        CHECK(std::memcmp(&sharded_events["ETH-USD"][i], &ref_eth_events[i], sizeof(Event)) == 0);
    }

    std::filesystem::remove_all(dir);
}
