// ────────────────────────────────────────────────────────────────────────────
// alloc_prof.cpp — Global Allocation Counter & Hot-Path Latency Profiler (Task 12.1)
//
// Overrides global operator new / delete to count exact heap allocations,
// bytes allocated, and frees during steady-state order processing (after warmup)
// across FastOrderBook, OrderBook, and Engine.
// ────────────────────────────────────────────────────────────────────────────

#include "orderbook/book.hpp"
#include "orderbook/engine.hpp"
#include "orderbook/fast_book.hpp"
#include "orderbook/latency_histogram.hpp"
#include "orderbook/market_simulator.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <new>
#include <vector>

namespace {

thread_local bool     t_track = false;
thread_local uint64_t t_alloc_count = 0;
thread_local uint64_t t_alloc_bytes = 0;
thread_local uint64_t t_free_count  = 0;

void reset_alloc_stats() {
    t_alloc_count = 0;
    t_alloc_bytes = 0;
    t_free_count  = 0;
}

} // namespace

void* operator new(std::size_t sz) {
    if (t_track) {
        ++t_alloc_count;
        t_alloc_bytes += sz;
    }
    void* p = std::malloc(sz == 0 ? 1 : sz);
    if (!p) throw std::bad_alloc();
    return p;
}

void* operator new[](std::size_t sz) {
    return ::operator new(sz);
}

void operator delete(void* p) noexcept {
    if (t_track && p) {
        ++t_free_count;
    }
    std::free(p);
}

void operator delete(void* p, std::size_t) noexcept {
    ::operator delete(p);
}

void operator delete[](void* p) noexcept {
    ::operator delete(p);
}

void operator delete[](void* p, std::size_t) noexcept {
    ::operator delete(p);
}

using namespace orderbook;

template <typename Fn>
void profile_target(const char* name,
                    const std::vector<SimCommand>& cmds,
                    size_t warmup,
                    Fn&& fn)
{
    using clock = std::chrono::steady_clock;

    t_track = false;
    for (size_t i = 0; i < warmup; ++i) {
        fn(cmds[i]);
    }

    const size_t ops = cmds.size() - warmup;
    LatencyHistogram hist;
    hist.reserve(ops);

    reset_alloc_stats();
    const uint64_t c0 = read_thread_cycles();
    t_track = true;
    for (size_t i = warmup; i < cmds.size(); ++i) {
        auto t0 = clock::now();
        fn(cmds[i]);
        auto t1 = clock::now();
        hist.record(static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
    }
    t_track = false;
    const uint64_t c1 = read_thread_cycles();

    std::cout << std::left << std::setw(18) << name
              << " allocs=" << std::setw(8) << t_alloc_count
              << " (" << std::fixed << std::setprecision(2) << (static_cast<double>(t_alloc_count) / ops) << "/op)"
              << " bytes=" << std::setw(10) << t_alloc_bytes
              << " frees=" << std::setw(8) << t_free_count
              << " cyc/op=" << std::setprecision(1) << (static_cast<double>(c1 - c0) / ops)
              << " p50=" << hist.percentile(50.0) << "ns"
              << " p99=" << hist.percentile(99.0) << "ns"
              << " p99.9=" << hist.percentile(99.9) << "ns"
              << " max=" << hist.max() << "ns\n";
}

int main() {
    pin_thread_to_core(0);

    const size_t warmup = 10000;
    const size_t ops    = 100000;
    MarketSimulator sim(42, WorkloadProfile::balanced());
    auto cmds = sim.generate(warmup + ops);

    std::cout << "====================================================================\n";
    std::cout << " Hot-Path Allocation & Latency Profile (Balanced, n=" << ops << ")\n";
    std::cout << "====================================================================\n";

    {
        FastOrderBook fb;
        std::vector<Fill> scratch_fills;
        scratch_fills.reserve(256);
        profile_target("FastBook(0-alloc)", cmds, warmup, [&](const SimCommand& cmd) {
            if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                fb.add_into(cmd.to_order(), scratch_fills);
            } else if (cmd.kind == SimCommandKind::CancelOrder) {
                fb.cancel(cmd.id);
            } else if (cmd.kind == SimCommandKind::ModifyOrder) {
                fb.modify_into(cmd.id, cmd.price, cmd.quantity, cmd.timestamp, scratch_fills);
            }
        });
    }

    {
        FastOrderBook fb;
        profile_target("FastOrderBook", cmds, warmup, [&](const SimCommand& cmd) {
            if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                auto fills = fb.add(cmd.to_order());
                (void)fills;
            } else if (cmd.kind == SimCommandKind::CancelOrder) {
                fb.cancel(cmd.id);
            } else if (cmd.kind == SimCommandKind::ModifyOrder) {
                auto fills = fb.modify(cmd.id, cmd.price, cmd.quantity, cmd.timestamp);
                (void)fills;
            }
        });
    }

    {
        OrderBook ob;
        profile_target("OrderBook", cmds, warmup, [&](const SimCommand& cmd) {
            if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                auto fills = ob.add(cmd.to_order());
                (void)fills;
            } else if (cmd.kind == SimCommandKind::CancelOrder) {
                ob.cancel(cmd.id);
            } else if (cmd.kind == SimCommandKind::ModifyOrder) {
                auto fills = ob.modify(cmd.id, cmd.price, cmd.quantity, cmd.timestamp);
                (void)fills;
            }
        });
    }

    {
        const std::string log_path = "tmp_alloc_prof.log";
        std::filesystem::remove(log_path);
        {
            Engine eng(log_path, DurabilityPolicy::Buffered);
            profile_target("Engine(Buffered)", cmds, warmup, [&](const SimCommand& cmd) {
                if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                    eng.add(cmd.to_order());
                } else if (cmd.kind == SimCommandKind::CancelOrder) {
                    eng.cancel(cmd.id, cmd.user_id, cmd.timestamp);
                } else if (cmd.kind == SimCommandKind::ModifyOrder) {
                    eng.modify(cmd.id, cmd.price, cmd.quantity, cmd.user_id, cmd.timestamp);
                }
            });
        }
        std::filesystem::remove(log_path);
    }

    return 0;
}
