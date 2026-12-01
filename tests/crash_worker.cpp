// ────────────────────────────────────────────────────────────────────────────
// crash_worker.cpp — Continuous Traffic Worker for Real OS Crash Testing
//
// Recovers Engine from <log_path> and <snap_dir>, then streams deterministic
// MarketSimulator traffic continuously until killed externally by the test
// harness (TerminateProcess / SIGKILL) or until <count> operations complete.
// ────────────────────────────────────────────────────────────────────────────

#include "orderbook/engine.hpp"
#include "orderbook/market_simulator.hpp"

#include <iostream>
#include <string>

using namespace orderbook;

int main(int argc, char* argv[]) {
    if (argc < 6) {
        std::cerr << "Usage: orderbook_crash_worker <log_path> <snap_dir> <seed> <count> <cadence>\n";
        return 1;
    }

    const std::string log_path = argv[1];
    const std::string snap_dir = argv[2];
    const uint64_t    seed     = std::stoull(argv[3]);
    const size_t      count    = std::stoull(argv[4]);
    const size_t      cadence  = std::stoull(argv[5]);

    Engine engine(log_path, DurabilityPolicy::FlushOnWrite, snap_dir, cadence, true);

    MarketSimulator sim(seed, WorkloadProfile::balanced());
    for (size_t i = 0; i < count; ++i) {
        SimCommand cmd = sim.next();
        if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
            Order o = cmd.to_order();
            o.id = INVALID_ORDER_ID; // let Engine assign monotonic IDs across restarts
            engine.add(o);
        } else if (cmd.kind == SimCommandKind::CancelOrder) {
            engine.cancel(cmd.id, cmd.user_id, cmd.timestamp);
        } else if (cmd.kind == SimCommandKind::ModifyOrder) {
            engine.modify(cmd.id, cmd.price, cmd.quantity, cmd.user_id, cmd.timestamp);
        }
    }

    engine.flush();
    return 0;
}
