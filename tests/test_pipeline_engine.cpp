#include <catch2/catch_test_macros.hpp>
#include "orderbook/engine.hpp"
#include "orderbook/market_simulator.hpp"
#include "orderbook/pipeline_engine.hpp"

#include <cstring>
#include <filesystem>
#include <vector>

using namespace orderbook;

TEST_CASE("PipelineEngine - Byte-Identical Event Stream vs Single-Threaded Engine", "[pipeline]") {
    const std::string st_log = "tmp_pipe_st.log";
    const std::string mt_log = "tmp_pipe_mt.log";
    std::filesystem::remove(st_log);
    std::filesystem::remove(mt_log);

    MarketSimulator sim(42, WorkloadProfile::balanced());
    auto cmds = sim.generate(3000);

    // 1. Single-threaded M1 reference run
    std::vector<Event> st_events;
    uint64_t st_hash = 0;
    uint64_t st_seq  = 0;
    {
        Engine st_engine(st_log, DurabilityPolicy::Buffered);
        VectorSink sink;
        for (const auto& cmd : cmds) {
            if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                st_engine.add(cmd.to_order(), sink);
            } else if (cmd.kind == SimCommandKind::CancelOrder) {
                st_engine.cancel(cmd.id, cmd.user_id, cmd.timestamp, sink);
            } else if (cmd.kind == SimCommandKind::ModifyOrder) {
                st_engine.modify(cmd.id, cmd.price, cmd.quantity, cmd.user_id, cmd.timestamp, sink);
            }
        }
        st_events = std::move(sink.events);
        st_hash = st_engine.state_hash();
        st_seq  = st_engine.next_seq();
    }

    // 2. 3-Stage Threaded PipelineEngine run (BusySpin)
    std::vector<Event> mt_events;
    mt_events.reserve(st_events.size());
    uint64_t mt_hash = 0;
    uint64_t mt_seq  = 0;
    {
        PipelineEngine pipe(
            mt_log,
            DurabilityPolicy::Buffered,
            [&](const Event& ev) { mt_events.push_back(ev); },
            WaitStrategy::BusySpin,
            1, 2);

        for (const auto& cmd : cmds) {
            if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                pipe.submit_add(cmd.to_order());
            } else if (cmd.kind == SimCommandKind::CancelOrder) {
                pipe.submit_cancel(cmd.id, cmd.user_id, cmd.timestamp);
            } else if (cmd.kind == SimCommandKind::ModifyOrder) {
                pipe.submit_modify(cmd.id, cmd.price, cmd.quantity, cmd.user_id, cmd.timestamp);
            }
        }
        pipe.stop();
        mt_hash = pipe.state_hash();
        mt_seq  = pipe.next_seq();
    }

    CHECK(mt_hash == st_hash);
    CHECK(mt_seq == st_seq);
    REQUIRE(mt_events.size() == st_events.size());

    for (size_t i = 0; i < st_events.size(); ++i) {
        INFO("Event index " << i);
        CHECK(std::memcmp(&mt_events[i], &st_events[i], sizeof(Event)) == 0);
    }

    std::filesystem::remove(st_log);
    std::filesystem::remove(mt_log);
}
