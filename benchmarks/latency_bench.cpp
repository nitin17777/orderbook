// ────────────────────────────────────────────────────────────────────────────
// latency_bench.cpp — Full-Pipeline Per-Operation Latency & Histogram Harness
//
// Measures per-operation latency distribution (p50, p90, p99, p99.9, max,
// histogram) for Engine (full pipeline), OrderBook, and FastOrderBook using
// deterministic MarketSimulator workloads from Task 7.1.
//
// Supports:
//   - Warmup phase prior to measurement
//   - CPU core affinity pinning (--pin-core)
//   - Hardware thread cycle counting (via QueryThreadCycleTime on Windows)
//   - Open-loop coordinated-omission-aware mode (--rate <ops/sec>) vs
//     closed-loop service-time measurement (--rate 0)
// ────────────────────────────────────────────────────────────────────────────

#include "orderbook/book.hpp"
#include "orderbook/engine.hpp"
#include "orderbook/fast_book.hpp"
#include "orderbook/latency_histogram.hpp"
#include "orderbook/market_simulator.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

using namespace orderbook;

namespace {

struct BenchConfig {
    std::string mode       = "engine";     // engine | book | fast_book
    std::string profile    = "Balanced";   // Balanced | MarketMakerHeavy | AggressiveTaker | BurstStress | DeepBook
    std::string durability = "buffered";   // buffered | flush
    size_t      warmup     = 10000;
    size_t      ops        = 100000;
    uint64_t    seed       = 42;
    int         pin_core   = 0;            // < 0 disables pinning
    double      rate_hz    = 0.0;          // 0 = closed-loop service time; > 0 = open-loop target arrival rate
};

BenchConfig parse_args(int argc, char* argv[]) {
    BenchConfig cfg;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto next_val = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << "\n";
                std::exit(1);
            }
            return argv[++i];
        };

        if (arg == "--mode")             cfg.mode = next_val("--mode");
        else if (arg == "--profile")     cfg.profile = next_val("--profile");
        else if (arg == "--durability")  cfg.durability = next_val("--durability");
        else if (arg == "--warmup")      cfg.warmup = std::stoull(next_val("--warmup"));
        else if (arg == "--ops")         cfg.ops = std::stoull(next_val("--ops"));
        else if (arg == "--seed")        cfg.seed = std::stoull(next_val("--seed"));
        else if (arg == "--pin-core")    cfg.pin_core = std::stoi(next_val("--pin-core"));
        else if (arg == "--rate")        cfg.rate_hz = std::stod(next_val("--rate"));
        else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: orderbook_latency [options]\n"
                      << "  --mode <engine|book|fast_book>   Target under test (default: engine)\n"
                      << "  --profile <name>                 WorkloadProfile name (default: Balanced)\n"
                      << "  --durability <buffered|flush>    Engine WAL policy (default: buffered)\n"
                      << "  --warmup <N>                     Warmup operations (default: 10000)\n"
                      << "  --ops <N>                        Measured operations (default: 100000)\n"
                      << "  --seed <S>                       PRNG seed (default: 42)\n"
                      << "  --pin-core <id>                  Pin thread to core (-1 to disable, default: 0)\n"
                      << "  --rate <ops/sec>                 Open-loop arrival rate (0=closed-loop, default: 0)\n";
            std::exit(0);
        }
    }
    return cfg;
}

template <typename Fn>
void run_measured_loop(const std::vector<SimCommand>& cmds,
                       size_t warmup_count,
                       double rate_hz,
                       Fn&& execute_op,
                       LatencyHistogram& total_hist,
                       LatencyHistogram& limit_hist,
                       LatencyHistogram& market_hist,
                       LatencyHistogram& cancel_hist,
                       LatencyHistogram& modify_hist,
                       uint64_t& out_elapsed_ns,
                       uint64_t& out_cycles)
{
    using clock = std::chrono::steady_clock;

    // 1. Warmup phase (not recorded)
    for (size_t i = 0; i < warmup_count; ++i) {
        execute_op(cmds[i]);
    }

    const size_t measured = cmds.size() - warmup_count;
    total_hist.reserve(measured);

    const bool open_loop = (rate_hz > 0.0);
    const double interval_ns = open_loop ? (1e9 / rate_hz) : 0.0;

    const uint64_t c0 = read_thread_cycles();
    const auto run_start = clock::now();

    for (size_t i = warmup_count; i < cmds.size(); ++i) {
        const auto& cmd = cmds[i];

        clock::time_point t_intended;
        if (open_loop) {
            const double offset_ns = static_cast<double>(i - warmup_count) * interval_ns;
            t_intended = run_start + std::chrono::nanoseconds(static_cast<int64_t>(offset_ns));
            // Busy-wait until scheduled arrival time (avoids OS sleep jitter)
            while (clock::now() < t_intended) {}
        }

        const auto t0 = open_loop ? t_intended : clock::now();
        execute_op(cmd);
        const auto t1 = clock::now();

        const uint64_t lat_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());

        total_hist.record(lat_ns);
        switch (cmd.kind) {
            case SimCommandKind::LimitOrder:  limit_hist.record(lat_ns);  break;
            case SimCommandKind::MarketOrder: market_hist.record(lat_ns); break;
            case SimCommandKind::CancelOrder: cancel_hist.record(lat_ns); break;
            case SimCommandKind::ModifyOrder: modify_hist.record(lat_ns); break;
        }
    }

    const auto run_end = clock::now();
    const uint64_t c1 = read_thread_cycles();

    out_elapsed_ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(run_end - run_start).count());
    out_cycles = (c1 >= c0) ? (c1 - c0) : 0;
}

} // namespace

int main(int argc, char* argv[]) {
    const BenchConfig cfg = parse_args(argc, argv);

    bool pinned = false;
    if (cfg.pin_core >= 0) {
        pinned = pin_thread_to_core(static_cast<unsigned>(cfg.pin_core));
    }

#ifdef NDEBUG
    const char* build_mode = "Release (NDEBUG)";
#else
    const char* build_mode = "DEBUG (WARNING: timings do not reflect Release performance!)";
#endif

    std::cout << "====================================================================\n";
    std::cout << " OrderBook Latency Distribution Benchmark (Task 7.2)\n";
    std::cout << "====================================================================\n";
    std::cout << "  Build Mode   : " << build_mode << "\n";
    std::cout << "  Target       : " << cfg.mode << "\n";
    std::cout << "  Profile      : " << cfg.profile << " (seed=" << cfg.seed << ")\n";
    std::cout << "  Warmup Ops   : " << cfg.warmup << "\n";
    std::cout << "  Measured Ops : " << cfg.ops << "\n";
    std::cout << "  Core Pinning : " << (pinned ? ("Pinned to core " + std::to_string(cfg.pin_core)) : "Disabled/Unsupported") << "\n";
    std::cout << "  Load Model   : " << (cfg.rate_hz > 0.0 ? ("Open-loop @ " + std::to_string(static_cast<uint64_t>(cfg.rate_hz)) + " ops/s (CO-corrected)") : "Closed-loop (service time)") << "\n";
    std::cout << "====================================================================\n\n";

    // Pre-generate deterministic workload so RNG cost is excluded from measurement
    MarketSimulator sim(cfg.seed, WorkloadProfile::from_name(cfg.profile));
    auto cmds = sim.generate(cfg.warmup + cfg.ops);

    LatencyHistogram total_hist, limit_hist, market_hist, cancel_hist, modify_hist;
    uint64_t elapsed_ns = 0;
    uint64_t total_cycles = 0;

    if (cfg.mode == "engine") {
        const std::string log_path = "tmp_latency_bench.log";
        std::filesystem::remove(log_path);
        DurabilityPolicy pol = (cfg.durability == "flush") ? DurabilityPolicy::FlushOnWrite : DurabilityPolicy::Buffered;
        {
            Engine engine(log_path, pol);
            run_measured_loop(cmds, cfg.warmup, cfg.rate_hz,
                [&](const SimCommand& cmd) {
                    if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                        engine.add(cmd.to_order());
                    } else if (cmd.kind == SimCommandKind::CancelOrder) {
                        engine.cancel(cmd.id, cmd.user_id, cmd.timestamp);
                    } else if (cmd.kind == SimCommandKind::ModifyOrder) {
                        engine.modify(cmd.id, cmd.price, cmd.quantity, cmd.user_id, cmd.timestamp);
                    }
                },
                total_hist, limit_hist, market_hist, cancel_hist, modify_hist,
                elapsed_ns, total_cycles);
        }
        std::filesystem::remove(log_path);
    } else if (cfg.mode == "book") {
        OrderBook book;
        run_measured_loop(cmds, cfg.warmup, cfg.rate_hz,
            [&](const SimCommand& cmd) {
                if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                    book.add(cmd.to_order());
                } else if (cmd.kind == SimCommandKind::CancelOrder) {
                    book.cancel(cmd.id);
                } else if (cmd.kind == SimCommandKind::ModifyOrder) {
                    book.modify(cmd.id, cmd.price, cmd.quantity, cmd.timestamp);
                }
            },
            total_hist, limit_hist, market_hist, cancel_hist, modify_hist,
            elapsed_ns, total_cycles);
    } else if (cfg.mode == "fast_book") {
        FastOrderBook book;
        run_measured_loop(cmds, cfg.warmup, cfg.rate_hz,
            [&](const SimCommand& cmd) {
                if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                    book.add(cmd.to_order());
                } else if (cmd.kind == SimCommandKind::CancelOrder) {
                    book.cancel(cmd.id);
                } else if (cmd.kind == SimCommandKind::ModifyOrder) {
                    book.modify(cmd.id, cmd.price, cmd.quantity, cmd.timestamp);
                }
            },
            total_hist, limit_hist, market_hist, cancel_hist, modify_hist,
            elapsed_ns, total_cycles);
    } else if (cfg.mode == "match_diag") {
        auto make_lim = [](OrderId id, Side s, Price p, Quantity q) {
            Order o{};
            o.id = id; o.side = s; o.type = OrderType::Limit;
            o.status = OrderStatus::Accepted;
            o.price = p; o.quantity = q; o.filled = 0; o.timestamp = id;
            return o;
        };

        std::cout << "LimitMatch Diagnostic (median of 200 trials after 50 warmup trials, N fills):\n";
        std::cout << std::setw(6) << "N"
                  << std::setw(16) << "OrderBook(ns)"
                  << std::setw(16) << "FastBook(ns)"
                  << std::setw(18) << "Fast+Dummy101(ns)"
                  << std::setw(18) << "ScanCost(ns)"
                  << std::setw(18) << "PoolCost(ns)" << "\n";

        for (int n : {10, 100, 1000}) {
            auto measure_med = [&](auto&& fn) -> double {
                std::vector<uint64_t> times;
                times.reserve(200);
                for (int it = 0; it < 250; ++it) {
                    uint64_t ns = fn();
                    if (it >= 50) times.push_back(ns);
                }
                std::sort(times.begin(), times.end());
                return static_cast<double>(times[times.size() / 2]);
            };

            double naive_ns = measure_med([&]() -> uint64_t {
                OrderBook b;
                OrderId id = 1;
                for (int i = 0; i < n; ++i) b.add(make_lim(id++, Side::Sell, 100, 1));
                auto t0 = std::chrono::steady_clock::now();
                auto fills = b.add(make_lim(id++, Side::Buy, 100, static_cast<Quantity>(n)));
                auto t1 = std::chrono::steady_clock::now();
                if (fills.size() != static_cast<size_t>(n)) std::abort();
                return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            });

            FastOrderBook fb;
            double fast_ns = measure_med([&]() -> uint64_t {
                fb.reset();
                OrderId id = 1;
                for (int i = 0; i < n; ++i) fb.add(make_lim(id++, Side::Sell, 100, 1));
                auto t0 = std::chrono::steady_clock::now();
                auto fills = fb.add(make_lim(id++, Side::Buy, 100, static_cast<Quantity>(n)));
                auto t1 = std::chrono::steady_clock::now();
                if (fills.size() != static_cast<size_t>(n)) std::abort();
                return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            });

            double fast_dummy_ns = measure_med([&]() -> uint64_t {
                fb.reset();
                OrderId id = 1;
                for (int i = 0; i < n; ++i) fb.add(make_lim(id++, Side::Sell, 100, 1));
                fb.add(make_lim(id++, Side::Sell, 101, 1));
                auto t0 = std::chrono::steady_clock::now();
                auto fills = fb.add(make_lim(id++, Side::Buy, 100, static_cast<Quantity>(n)));
                auto t1 = std::chrono::steady_clock::now();
                if (fills.size() != static_cast<size_t>(n)) std::abort();
                return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            });

            std::cout << std::fixed << std::setprecision(0)
                      << std::setw(6) << n
                      << std::setw(16) << naive_ns
                      << std::setw(16) << fast_ns
                      << std::setw(18) << fast_dummy_ns
                      << std::setw(18) << (fast_ns - fast_dummy_ns)
                      << std::setw(18) << (fast_dummy_ns - naive_ns) << "\n";
        }
        return 0;
    } else {
        std::cerr << "Unknown mode: " << cfg.mode << "\n";
        return 1;
    }

    const double elapsed_s = static_cast<double>(elapsed_ns) / 1e9;
    const double throughput = elapsed_s > 0.0 ? (static_cast<double>(cfg.ops) / elapsed_s) : 0.0;
    const double avg_cycles = total_cycles > 0 ? (static_cast<double>(total_cycles) / static_cast<double>(cfg.ops)) : 0.0;

    std::cout << std::fixed << std::setprecision(1);
    std::cout << "Throughput     : " << (throughput / 1e6) << " M ops/sec  ("
              << static_cast<uint64_t>(throughput) << " ops/sec)\n";
    if (total_cycles > 0) {
        std::cout << "CPU Cycles/op  : " << avg_cycles << " cycles (thread total: " << total_cycles << ")\n";
    }
    std::cout << "\n";

    std::cout << total_hist.format_report("All Operations (" + cfg.mode + " / " + cfg.profile + ")") << "\n";

    std::cout << "--- Per-Operation-Type Percentiles (ns) ---\n";
    auto print_row = [](const char* name, const LatencyHistogram& h) {
        if (h.empty()) return;
        std::cout << "  " << std::left << std::setw(12) << name
                  << " n=" << std::setw(7) << h.count()
                  << " p50=" << std::setw(6) << h.percentile(50.0)
                  << " p90=" << std::setw(6) << h.percentile(90.0)
                  << " p99=" << std::setw(7) << h.percentile(99.0)
                  << " p99.9=" << std::setw(7) << h.percentile(99.9)
                  << " max=" << h.max() << "\n";
    };
    print_row("LimitOrder",  limit_hist);
    print_row("MarketOrder", market_hist);
    print_row("CancelOrder", cancel_hist);
    print_row("ModifyOrder", modify_hist);

    return 0;
}
