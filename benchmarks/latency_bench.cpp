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
#include "orderbook/market_data.hpp"
#include "orderbook/market_simulator.hpp"
#include "orderbook/pipeline_engine.hpp"
#include "orderbook/sharded_exchange.hpp"
#include "orderbook/spsc_queue.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>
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
    } else if (cfg.mode == "scan_bench") {
        // Task 8.2: Compare Linear Scan vs 1-Level Occupancy Bitset vs 2-Level Hierarchical Bitset
        // across Dense, Sparse, and One-Sided (Emptying) book shapes.
        static constexpr std::size_t L1_W = PriceLevelArray::L1_WORDS;
        static constexpr std::size_t L2_W = PriceLevelArray::L2_WORDS;

        struct ScanModels {
            std::vector<uint8_t> occupied;
            std::array<uint64_t, L1_W> l1{};
            std::array<uint64_t, L2_W> l2{};

            ScanModels() : occupied(NUM_LEVELS, 0) {}

            void clear() {
                std::fill(occupied.begin(), occupied.end(), 0);
                l1.fill(0);
                l2.fill(0);
            }

            void set(Price p) {
                std::size_t idx = static_cast<std::size_t>(p - MIN_PRICE);
                occupied[idx] = 1;
                std::size_t w1 = idx >> 6;
                l1[w1] |= (1ULL << (idx & 63));
                l2[w1 >> 6] |= (1ULL << (w1 & 63));
            }

            Price linear_up(Price from) const noexcept {
                for (std::size_t idx = static_cast<std::size_t>(from - MIN_PRICE); idx < NUM_LEVELS; ++idx) {
                    if (occupied[idx]) return static_cast<Price>(idx) + MIN_PRICE;
                }
                return MAX_PRICE + 1;
            }

            Price bitset_1l_up(Price from) const noexcept {
                std::size_t idx = static_cast<std::size_t>(from - MIN_PRICE);
                std::size_t w1 = idx >> 6;
                unsigned b1 = static_cast<unsigned>(idx & 63);
                uint64_t masked = l1[w1] & (~0ULL << b1);
                if (masked != 0) {
                    return static_cast<Price>((w1 << 6) + std::countr_zero(masked)) + MIN_PRICE;
                }
                for (std::size_t w = w1 + 1; w < L1_W; ++w) {
                    if (l1[w] != 0) {
                        return static_cast<Price>((w << 6) + std::countr_zero(l1[w])) + MIN_PRICE;
                    }
                }
                return MAX_PRICE + 1;
            }

            Price bitset_2l_up(Price from) const noexcept {
                std::size_t idx = static_cast<std::size_t>(from - MIN_PRICE);
                std::size_t w1 = idx >> 6;
                unsigned b1 = static_cast<unsigned>(idx & 63);
                uint64_t masked = l1[w1] & (~0ULL << b1);
                if (masked != 0) {
                    return static_cast<Price>((w1 << 6) + std::countr_zero(masked)) + MIN_PRICE;
                }
                std::size_t w2 = w1 >> 6;
                unsigned b2 = static_cast<unsigned>(w1 & 63);
                if (b2 < 63) {
                    uint64_t m2 = l2[w2] & (~0ULL << (b2 + 1));
                    if (m2 != 0) {
                        std::size_t nw1 = (w2 << 6) + std::countr_zero(m2);
                        return static_cast<Price>((nw1 << 6) + std::countr_zero(l1[nw1])) + MIN_PRICE;
                    }
                }
                for (std::size_t i = w2 + 1; i < L2_W; ++i) {
                    if (l2[i] != 0) {
                        std::size_t nw1 = (i << 6) + std::countr_zero(l2[i]);
                        return static_cast<Price>((nw1 << 6) + std::countr_zero(l1[nw1])) + MIN_PRICE;
                    }
                }
                return MAX_PRICE + 1;
            }
        };

        auto bench_scan = [](auto&& fn, int iters = 50000) -> std::pair<double, double> {
            // Warmup
            volatile Price sink = 0;
            for (int i = 0; i < 5000; ++i) sink = fn();

            const uint64_t c0 = read_thread_cycles();
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < iters; ++i) {
                sink = fn();
            }
            const auto t1 = std::chrono::steady_clock::now();
            const uint64_t c1 = read_thread_cycles();
            (void)sink;

            double ns_per_op = static_cast<double>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) / iters;
            double cyc_per_op = (c1 > c0) ? static_cast<double>(c1 - c0) / iters : 0.0;
            return {ns_per_op, cyc_per_op};
        };

        ScanModels m;
        std::cout << "Price-Level Scan Comparison (50,000 iters, pinned core):\n";
        std::cout << std::left << std::setw(22) << "Book Shape"
                  << std::right << std::setw(18) << "Linear (ns/cyc)"
                  << std::setw(20) << "1L Bitset (ns/cyc)"
                  << std::setw(20) << "2L Bitset (ns/cyc)" << "\n";

        auto print_shape = [&](const char* label, Price query_from) {
            auto [ln, lc]   = bench_scan([&]() { return m.linear_up(query_from); });
            auto [b1n, b1c] = bench_scan([&]() { return m.bitset_1l_up(query_from); });
            auto [b2n, b2c] = bench_scan([&]() { return m.bitset_2l_up(query_from); });

            std::ostringstream s0, s1, s2;
            s0 << std::fixed << std::setprecision(1) << ln << " / " << std::setprecision(0) << lc;
            s1 << std::fixed << std::setprecision(1) << b1n << " / " << std::setprecision(0) << b1c;
            s2 << std::fixed << std::setprecision(1) << b2n << " / " << std::setprecision(0) << b2c;

            std::cout << std::left << std::setw(22) << label
                      << std::right << std::setw(18) << s0.str()
                      << std::setw(20) << s1.str()
                      << std::setw(20) << s2.str() << "\n";
        };

        // 1. Dense: next active level is 1 tick away (5001)
        m.clear();
        for (Price p = 5000; p <= 5500; ++p) m.set(p);
        print_shape("Dense (gap=1)", 5001);

        // 2. Medium Sparse: next active level is 1000 ticks away (1100)
        m.clear();
        m.set(1100);
        print_shape("Sparse (gap=1000)", 100);

        // 3. Extreme Sparse: next active level is 9800 ticks away (9900)
        m.clear();
        m.set(9900);
        print_shape("Sparse (gap=9800)", 100);

        // 4. One-Sided / Emptying: ask side empty, scan 100..10000 -> MAX_PRICE+1
        m.clear();
        print_shape("One-Sided (empty)", 100);

        // End-to-end FastOrderBook sweep latency across book shapes
        auto make_lim = [](OrderId id, Side s, Price p, Quantity q) {
            Order o{};
            o.id = id; o.side = s; o.type = OrderType::Limit;
            o.status = OrderStatus::Accepted;
            o.price = p; o.quantity = q; o.filled = 0; o.timestamp = id;
            return o;
        };

        std::cout << "\nEnd-to-End FastOrderBook Sweep (median ns, 200 trials):\n";
        auto run_e2e_shape = [&](const char* label, auto&& setup_fn, Price buy_price, Quantity buy_qty) {
            FastOrderBook fb;
            std::vector<uint64_t> times;
            times.reserve(200);
            for (int it = 0; it < 250; ++it) {
                fb.reset();
                setup_fn(fb);
                auto t0 = std::chrono::steady_clock::now();
                auto fills = fb.add(make_lim(999999, Side::Buy, buy_price, buy_qty));
                auto t1 = std::chrono::steady_clock::now();
                if (fills.empty()) std::abort();
                if (it >= 50) {
                    times.push_back(static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
                }
            }
            std::sort(times.begin(), times.end());
            std::cout << "  " << std::left << std::setw(28) << label
                      << " p50=" << std::setw(6) << times[times.size() / 2] << " ns"
                      << " p99=" << std::setw(6) << times[(times.size() * 99) / 100] << " ns\n";
        };

        run_e2e_shape("Dense (50 levels, gap=1)", [&](FastOrderBook& fb) {
            for (int i = 0; i < 50; ++i) fb.add(make_lim(i + 1, Side::Sell, 5000 + i, 1));
        }, 5050, 50);

        run_e2e_shape("Sparse (50 levels, gap=190)", [&](FastOrderBook& fb) {
            for (int i = 0; i < 50; ++i) fb.add(make_lim(i + 1, Side::Sell, 100 + i * 190, 1));
        }, 10000, 50);

        run_e2e_shape("One-Sided (1 level -> empty)", [&](FastOrderBook& fb) {
            fb.add(make_lim(1, Side::Sell, 100, 10));
        }, 100, 10);

        return 0;
    } else if (cfg.mode == "layout_bench") {
        // Task 8.3: Inspect sizes/alignment and measure cache-heavy workloads
        std::cout << "=== Core Struct Layout & Alignment ===\n";
        std::cout << "  sizeof(Order)                     = " << sizeof(Order) << " B  (align=" << alignof(Order) << ")\n";
        std::cout << "  sizeof(OrderSlot)                 = " << sizeof(OrderSlot) << " B  (align=" << alignof(OrderSlot) << ")\n";
        std::cout << "  sizeof(PriceLevelArray::LevelHead)= " << sizeof(PriceLevelArray::LevelHead) << " B  (align=" << alignof(PriceLevelArray::LevelHead) << ")\n";
        std::cout << "  sizeof(Fill)                      = " << sizeof(Fill) << " B  (align=" << alignof(Fill) << ")\n";
        std::cout << "  sizeof(EventHeader)               = " << sizeof(EventHeader) << " B  (align=" << alignof(EventHeader) << ")\n";
        std::cout << "  sizeof(Event)                     = " << sizeof(Event) << " B  (align=" << alignof(Event) << ")\n";
        std::cout << "  sizeof(Command)                   = " << sizeof(Command) << " B  (align=" << alignof(Command) << ")\n\n";

        // 1. DeepBook 100k workload (large resting queue exceeding L1D)
        MarketSimulator sim_deep(cfg.seed, WorkloadProfile::deep_book());
        auto deep_cmds = sim_deep.generate(cfg.warmup + cfg.ops);
        FastOrderBook fb;
        LatencyHistogram th, lh, mh, ch, mdh;
        uint64_t el_ns = 0, cyc = 0;
        run_measured_loop(deep_cmds, cfg.warmup, 0.0,
            [&](const SimCommand& cmd) {
                if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                    fb.add(cmd.to_order());
                } else if (cmd.kind == SimCommandKind::CancelOrder) {
                    fb.cancel(cmd.id);
                } else if (cmd.kind == SimCommandKind::ModifyOrder) {
                    fb.modify(cmd.id, cmd.price, cmd.quantity, cmd.timestamp);
                }
            },
            th, lh, mh, ch, mdh, el_ns, cyc);

        std::cout << "=== Cache-Heavy DeepBook (n=" << cfg.ops << ", resting=" << fb.order_count() << ") ===\n";
        std::cout << std::fixed << std::setprecision(1);
        std::cout << "  Throughput   : " << (static_cast<double>(cfg.ops) / (static_cast<double>(el_ns) / 1e9)) / 1e6 << " M ops/s\n";
        std::cout << "  Cycles/op    : " << (static_cast<double>(cyc) / static_cast<double>(cfg.ops)) << "\n";
        std::cout << "  p50=" << th.percentile(50.0) << " ns  p90=" << th.percentile(90.0)
                  << " ns  p99=" << th.percentile(99.0) << " ns  p99.9=" << th.percentile(99.9)
                  << " ns  max=" << th.max() << " ns\n\n";

        // 2. Large Sweep (2,000 makers across 200 levels) — stresses OrderSlot traversal
        auto make_lim = [](OrderId id, Side s, Price p, Quantity q) {
            Order o{};
            o.id = id; o.side = s; o.type = OrderType::Limit;
            o.status = OrderStatus::Accepted;
            o.price = p; o.quantity = q; o.filled = 0; o.timestamp = id;
            return o;
        };
        std::vector<uint64_t> sweep_ns;
        sweep_ns.reserve(200);
        uint64_t sweep_cyc = 0;
        for (int it = 0; it < 250; ++it) {
            fb.reset();
            for (int i = 0; i < 2000; ++i) {
                fb.add(make_lim(i + 1, Side::Sell, 5000 + (i / 10), 1));
            }
            const uint64_t c0 = read_thread_cycles();
            const auto t0 = std::chrono::steady_clock::now();
            auto fills = fb.add(make_lim(999999, Side::Buy, 5300, 2000));
            const auto t1 = std::chrono::steady_clock::now();
            const uint64_t c1 = read_thread_cycles();
            if (fills.size() != 2000) std::abort();
            if (it >= 50) {
                sweep_ns.push_back(static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()));
                sweep_cyc += (c1 - c0);
            }
        }
        std::sort(sweep_ns.begin(), sweep_ns.end());
        std::cout << "=== 2,000-Order Sweep (200 trials) ===\n";
        std::cout << "  Cycles/sweep : " << (static_cast<double>(sweep_cyc) / 200.0) << "\n";
        std::cout << "  p50=" << sweep_ns[100] << " ns  p90=" << sweep_ns[180]
                  << " ns  p99=" << sweep_ns[198] << " ns\n";
        return 0;
    } else if (cfg.mode == "spsc_bench") {
        // Task 13.1: Empirical study of false sharing & cached opposing index
        constexpr uint64_t N = 10'000'000;

        auto run_variant = [&](const char* label, auto& q) {
            std::atomic<bool> go{false};
            std::atomic<uint64_t> checksum{0};

            std::thread prod([&]() {
                pin_thread_to_core(0);
                while (!go.load(std::memory_order_acquire)) {}
                for (uint64_t i = 1; i <= N; ++i) {
                    while (!q.try_push(i)) {}
                }
            });

            std::thread cons([&]() {
                pin_thread_to_core(2);
                while (!go.load(std::memory_order_acquire)) {}
                uint64_t sum = 0;
                uint64_t val = 0;
                for (uint64_t i = 1; i <= N; ++i) {
                    while (!q.try_pop(val)) {}
                    sum += val;
                }
                checksum.store(sum, std::memory_order_relaxed);
            });

            auto t0 = std::chrono::steady_clock::now();
            go.store(true, std::memory_order_release);
            prod.join();
            cons.join();
            auto t1 = std::chrono::steady_clock::now();

            double ns = static_cast<double>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            double mops = (static_cast<double>(N) / (ns / 1e9)) / 1e6;
            double ns_per_msg = ns / static_cast<double>(N);

            if (checksum.load() != (N * (N + 1)) / 2) std::abort();

            std::cout << "  " << std::left << std::setw(32) << label
                      << std::fixed << std::setprecision(2)
                      << std::setw(8) << mops << " M msgs/s  ("
                      << std::setw(6) << ns_per_msg << " ns/msg)\n";
        };

        std::cout << "=== SPSC Queue Empirical False-Sharing Benchmark (10M msgs, Core 0 -> Core 2) ===\n";
        {
            SpscQueue<uint64_t, 4096, false, false> q1;
            run_variant("1. Unpadded + Uncached", q1);
        }
        {
            SpscQueue<uint64_t, 4096, true, false> q2;
            run_variant("2. Padded(64B) + Uncached", q2);
        }
        {
            SpscQueue<uint64_t, 4096, true, true> q3;
            run_variant("3. Padded(64B) + CachedIdx", q3);
        }
        return 0;
    } else if (cfg.mode == "pipeline_thread_bench") {
        // Task 13.2: Compare M1 Single-Threaded Engine+Publisher vs 3-Stage PipelineEngine
        MarketSimulator sim(cfg.seed, WorkloadProfile::from_name(cfg.profile));
        auto cmds = sim.generate(cfg.warmup + cfg.ops);

        std::cout << "=== M1 Single-Threaded vs 3-Thread PipelineEngine (" << cfg.profile
                  << ", ops=" << cfg.ops << ") ===\n";

        // 1. M1 Single-Threaded (Engine + MarketDataFeed on Core 0)
        {
            const std::string log_path = "tmp_pipe_m1.log";
            std::filesystem::remove(log_path);
            {
                Engine eng(log_path, DurabilityPolicy::Buffered);
                MarketDataFeed feed;
                LatencyHistogram hist;
                hist.reserve(cfg.ops);

                auto sink = [&](const Event& ev) {
                    feed.process(ev, [](const PublicTrade&) {}, [](const BBO&) {}, [](const L2Update&) {});
                };

                for (size_t i = 0; i < cfg.warmup; ++i) {
                    const auto& c = cmds[i];
                    if (c.kind == SimCommandKind::LimitOrder || c.kind == SimCommandKind::MarketOrder) eng.add(c.to_order(), sink);
                    else if (c.kind == SimCommandKind::CancelOrder) eng.cancel(c.id, c.user_id, c.timestamp, sink);
                    else eng.modify(c.id, c.price, c.quantity, c.user_id, c.timestamp, sink);
                }

                auto t0 = std::chrono::steady_clock::now();
                for (size_t i = cfg.warmup; i < cmds.size(); ++i) {
                    auto op0 = std::chrono::steady_clock::now();
                    const auto& c = cmds[i];
                    if (c.kind == SimCommandKind::LimitOrder || c.kind == SimCommandKind::MarketOrder) eng.add(c.to_order(), sink);
                    else if (c.kind == SimCommandKind::CancelOrder) eng.cancel(c.id, c.user_id, c.timestamp, sink);
                    else eng.modify(c.id, c.price, c.quantity, c.user_id, c.timestamp, sink);
                    auto op1 = std::chrono::steady_clock::now();
                    hist.record(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(op1 - op0).count()));
                }
                auto t1 = std::chrono::steady_clock::now();
                double sec = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) / 1e9;
                std::cout << std::fixed << std::setprecision(1)
                          << "  M1 Single-Thread (Core 0)         : "
                          << (cfg.ops / sec) / 1e6 << " M ops/s  (" << static_cast<uint64_t>(cfg.ops / sec) << " ops/s)"
                          << "  p50=" << hist.percentile(50.0) << "ns p99=" << hist.percentile(99.0)
                          << "ns p99.9=" << hist.percentile(99.9) << "ns\n";
            }
            std::filesystem::remove(log_path);
        }

        // 2 & 3. 3-Thread PipelineEngine (Core 0 -> Core 1 -> Core 2)
        auto run_pipe = [&](const char* label, WaitStrategy ws) {
            const std::string log_path = "tmp_pipe_mt_bench.log";
            std::filesystem::remove(log_path);
            {
                MarketDataFeed feed;
                std::atomic<uint64_t> pub_count{0};
                PipelineEngine pipe(
                    log_path,
                    DurabilityPolicy::Buffered,
                    [&](const Event& ev) {
                        feed.process(ev, [](const PublicTrade&) {}, [](const BBO&) {}, [](const L2Update&) {});
                        pub_count.fetch_add(1, std::memory_order_relaxed);
                    },
                    ws, 1, 2);

                for (size_t i = 0; i < cfg.warmup; ++i) {
                    const auto& c = cmds[i];
                    if (c.kind == SimCommandKind::LimitOrder || c.kind == SimCommandKind::MarketOrder) pipe.submit_add(c.to_order());
                    else if (c.kind == SimCommandKind::CancelOrder) pipe.submit_cancel(c.id, c.user_id, c.timestamp);
                    else pipe.submit_modify(c.id, c.price, c.quantity, c.user_id, c.timestamp);
                }

                auto t0 = std::chrono::steady_clock::now();
                for (size_t i = cfg.warmup; i < cmds.size(); ++i) {
                    const auto& c = cmds[i];
                    if (c.kind == SimCommandKind::LimitOrder || c.kind == SimCommandKind::MarketOrder) pipe.submit_add(c.to_order());
                    else if (c.kind == SimCommandKind::CancelOrder) pipe.submit_cancel(c.id, c.user_id, c.timestamp);
                    else pipe.submit_modify(c.id, c.price, c.quantity, c.user_id, c.timestamp);
                }
                pipe.stop();
                auto t1 = std::chrono::steady_clock::now();
                double sec = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) / 1e9;
                std::cout << std::fixed << std::setprecision(1)
                          << "  " << std::left << std::setw(34) << label << ": "
                          << (cfg.ops / sec) / 1e6 << " M ops/s  (" << static_cast<uint64_t>(cfg.ops / sec) << " ops/s)"
                          << "  (events=" << pub_count.load() << ")\n";
            }
            std::filesystem::remove(log_path);
        };

        run_pipe("3-Thread Pipeline (BusySpin)", WaitStrategy::BusySpin);
        run_pipe("3-Thread Pipeline (AdaptiveYield)", WaitStrategy::AdaptiveYield);
        return 0;
    } else if (cfg.mode == "shard_bench") {
        // Task 13.3: Measure 4-symbol throughput across 1, 2, and 4 engine shards
        constexpr size_t OPS_PER_SYM = 25000; // 100,000 total ops across 4 symbols
        std::vector<std::vector<SimCommand>> sym_cmds;
        for (uint64_t s = 0; s < 4; ++s) {
            MarketSimulator sim(100 + s, WorkloadProfile::balanced());
            sym_cmds.push_back(sim.generate(OPS_PER_SYM));
        }

        std::cout << "=== Multi-Symbol Sharding Scaling (4 symbols, 100,000 total ops) ===\n";
        for (size_t shards : {1u, 2u, 4u}) {
            const std::string dir = "tmp_shard_bench_" + std::to_string(shards);
            std::filesystem::remove_all(dir);
            std::filesystem::create_directories(dir);
            {
                ShardedExchange ex(shards, dir, DurabilityPolicy::Buffered, WaitStrategy::AdaptiveYield, nullptr, true);
                uint32_t s0 = ex.register_symbol("BTC-USD");
                uint32_t s1 = ex.register_symbol("ETH-USD");
                uint32_t s2 = ex.register_symbol("SOL-USD");
                uint32_t s3 = ex.register_symbol("AVAX-USD");
                uint32_t syms[4] = {s0, s1, s2, s3};

                ex.start();
                auto t0 = std::chrono::steady_clock::now();
                for (size_t i = 0; i < OPS_PER_SYM; ++i) {
                    for (int k = 0; k < 4; ++k) {
                        const auto& c = sym_cmds[k][i];
                        if (c.kind == SimCommandKind::LimitOrder || c.kind == SimCommandKind::MarketOrder) {
                            ex.submit_add(syms[k], c.to_order());
                        } else if (c.kind == SimCommandKind::CancelOrder) {
                            ex.submit_cancel(syms[k], c.id, c.user_id, c.timestamp);
                        } else {
                            ex.submit_modify(syms[k], c.id, c.price, c.quantity, c.user_id, c.timestamp);
                        }
                    }
                }
                ex.stop();
                auto t1 = std::chrono::steady_clock::now();
                double sec = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) / 1e9;
                double ops_s = (OPS_PER_SYM * 4) / sec;
                std::cout << std::fixed << std::setprecision(1)
                          << "  " << shards << " Shard(s) : "
                          << (ops_s / 1e6) << " M ops/s  (" << static_cast<uint64_t>(ops_s) << " ops/s)\n";
            }
            std::filesystem::remove_all(dir);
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
