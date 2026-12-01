# Benchmark & Profiling Methodology & Results

## 1. Machine & Build Environment

- **CPU:** 12 logical processors @ 2611 MHz (6 physical cores / 12 threads)
- **Caches:** L1 Data 48 KiB (x6), L1 Instruction 32 KiB (x6), L2 Unified 1280 KiB (x6), L3 Unified 12288 KiB (x1)
- **OS:** Windows (10.0.26100)
- **Compiler:** MinGW-w64 GCC 15.2.0 (`-std=gnu++20 -Wall -Wextra -Wpedantic`)
- **Build Configuration (Mandatory for Measurements):** `CMAKE_BUILD_TYPE=Release` (`-O3 -DNDEBUG`).
  Never benchmark `build/` when configured as `Debug` — Debug disables inlining and bounds-checks iterators, distorting relative ratios (e.g., `FastOrderBook` vs `OrderBook` flips from 0.53x in Debug to >1.2x in Release).

```powershell
# Configure offline Release build reusing local FetchContent dependencies
cmake -B build_release -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DFETCHCONTENT_SOURCE_DIR_CATCH2=E:/orderbook/build/_deps/catch2-src `
  -DFETCHCONTENT_SOURCE_DIR_BENCHMARK=E:/orderbook/build/_deps/benchmark-src

cmake --build build_release --target orderbook_tests orderbook_bench orderbook_latency
```

---

## 2. Written Benchmarking Protocol

Every performance claim in this repository must follow this protocol so results are reproducible and distinguishable from noise:

1. **Build Hygiene:** Always build and run from `build_release/` (`Release`, `-O3 -DNDEBUG`). Verify `orderbook_latency` prints `Build Mode : Release (NDEBUG)` and `orderbook_bench` does **not** print `***WARNING*** Library was built as DEBUG`.
2. **Warmup:**
   - `orderbook_bench`: Google Benchmark automatically runs warmup iterations before timing.
   - `orderbook_latency`: Runs `--warmup 10000` (10,000 unmeasured operations) prior to recording to warm the instruction cache, branch predictors, and pre-allocated containers/pools.
3. **Repetitions & Variance Reporting:**
   - Run Google Benchmark with `--benchmark_repetitions=5 --benchmark_report_aggregates_only=true` (minimum 3 repetitions for quick checks) to report `mean`, `median`, `stddev`, and coefficient of variation (`cv`).
   - Any optimization whose delta falls within $\pm 2 \times \text{stddev}$ (or $< 5\%$ when `cv > 3\%`) is treated as noise and rejected or re-measured under tighter isolation.
4. **Noise Control:**
   - **Power Settings:** Run on AC power with Windows Power Mode set to *Best Performance* to avoid P-state frequency scaling mid-run.
   - **Background Load:** Close browsers, heavy IDEs/indexers, and exclude `build_release/` from real-time AV scanning during measurement.
   - **Core Affinity:** Pin the benchmark thread to a single core (`--pin-core 0` in `orderbook_latency`, backed by `SetThreadAffinityMask` on Windows / `pthread_setaffinity_np` on Linux) to eliminate cross-core L1/L2 cache migration and OS scheduler jitter.
5. **Percentiles & Max Over Averages:**
   - Averages conceal tail spikes caused by cache misses, hash table rehashes, and WAL OS page-cache flushes.
   - All latency benchmarks (`LatencyHistogram` in [latency_histogram.hpp](file:///e:/orderbook/include/orderbook/latency_histogram.hpp)) report `min`, `p50`, `p90`, `p95`, `p99`, `p99.9`, `p99.99`, `max`, `mean`, `stddev`, and a bucketed ASCII histogram.
6. **Coordinated Omission Awareness:**
   - **Closed-loop (`--rate 0`)** measures raw service time (`t_end - t_start` around each operation). If a stall occurs (e.g., a WAL flush takes 1.8 ms), the next request is not issued until the stall finishes, hiding queueing delay that real clients experience.
   - **Open-loop (`--rate <ops/sec>`)** in both [latency_bench.cpp](file:///e:/orderbook/benchmarks/latency_bench.cpp) and [gateway_load_driver.py](file:///e:/orderbook/tools/gateway_load_driver.py) schedules requests at fixed target arrival timestamps `t_intended = t_0 + i / rate` and measures `t_complete - t_intended`, capturing queueing delay across stalls without coordinated omission.

---

## 3. Profiling & Hardware-Counter Methodology

### Available Tools & Platform Limits (Windows / MinGW-w64)

| Tool / Mechanism | What It Measures | Platform Status & Limits |
| :--- | :--- | :--- |
| **`QueryThreadCycleTime`** (integrated in `orderbook_latency`) | Exact hardware CPU cycles consumed by the benchmark thread (`cycles/op`) | **Works unprivileged.** Provides cycle-accurate cost per operation without admin rights. |
| **Component Isolation (`book` vs `fast_book` vs `engine`)** | Separates matching engine cost from Engine validation, `steady_clock`, and WAL/CRC32C overhead | **Works unprivileged.** Reproducible via `orderbook_latency --mode <target>`. |
| **Windows Performance Recorder (`wpr -start CPU`)** | ETW kernel CPU sampling, context switches, hardware PMU counters (L1/LLC misses, branch misses) | **Requires Administrator (`SeSystemProfilePrivilege`).** Unprivileged runs fail with `0xc5585011` (*Failed to enable the policy to profile system performance*). |
| **GNU `gprof` (`-O2 -g -pg`)** | Call-graph instrumentation & PC-sampling flat profile | **Limited on 64-bit Windows MinGW.** `gmon.out` call counts record, but Windows 64-bit `profil()` timer sampling yields 0.00s in short/ASLR processes. |

### Workaround Used on This Platform

Because hardware PMU counters (`wpr -start CPU`) require elevation (`0xc5585011` when unprivileged) and `gprof` timer sampling is non-functional on 64-bit MinGW Windows:
1. We use **`QueryThreadCycleTime`** in [latency_histogram.hpp](file:///e:/orderbook/include/orderbook/latency_histogram.hpp) to measure exact per-operation hardware CPU cycles alongside wall-clock nanosecond histograms.
2. We perform **stage/component differential profiling** on identical deterministic `MarketSimulator` workloads (`seed=42`, `warmup=10000`, `ops=100000`, `pin-core=0`) to attribute exact cycle & latency budgets to each subsystem (`OrderBook` vs `FastOrderBook` vs full `Engine` pipeline).
3. When running locally with an Administrator shell on Windows (or `perf stat -e instructions,cache-misses,branch-misses` on Linux), run:
   ```powershell
   # Elevated Windows ETW CPU trace
   wpr -start CPU -filemode
   .\build_release\orderbook_latency.exe --mode engine --profile Balanced --ops 500000
   wpr -stop engine_cpu.etl
   ```

---

## 4. Full-Pipeline Latency Histogram & Engine Profile (Baseline)

Reproduce with:
```powershell
.\build_release\orderbook_latency.exe --mode engine --profile Balanced --warmup 10000 --ops 100000 --pin-core 0
```

### Full `Engine` Pipeline (`Balanced`, `seed=42`, `DurabilityPolicy::Buffered`)

- **Throughput:** `698,526 ops/sec` (`0.7 M ops/sec`)
- **Hardware CPU Cycles / op:** `3,443.8 cycles` (total: `344,382,020` cycles)
- **Percentiles:** `min = 0 ns`, `p50 = 1,200 ns`, `p90 = 1,900 ns`, `p95 = 2,200 ns`, `p99 = 3,400 ns`, `p99.9 = 52,500 ns`, `p99.99 = 265,400 ns`, `max = 1,841,100 ns`
- **Mean / Stddev:** `1,388.8 ns` (stddev: `8,615.2 ns` — 6.2x the mean, illustrating tail skew)

```text
  Histogram (Engine / Balanced, n=100000):
    [   0 ns,  100 ns) |     5953 ( 5.95%) | ###
    [ 100 ns,  200 ns) |     9346 ( 9.35%) | #####
    [ 200 ns,  500 ns) |     3025 ( 3.02%) | #
    [ 500 ns,    1 us) |     6588 ( 6.59%) | ###
    [   1 us,    2 us) |    66178 (66.18%) | ################################
    [   2 us,    5 us) |     8358 ( 8.36%) | ####
    [   5 us,   10 us) |      252 ( 0.25%) | #
    [  10 us,   20 us) |       98 ( 0.10%) | #
    [  20 us,   50 us) |       97 ( 0.10%) | #
    [  50 us,  100 us) |       65 ( 0.07%) | #
    [ 100 us,  250 us) |       23 ( 0.02%) | #
    [ 250 us,  500 us) |       15 ( 0.01%) | #
    [   1 ms,    +inf) |        2 ( 0.00%) | #

  Per-Operation-Type Percentiles (ns):
    LimitOrder   n=58879   p50=1400   p90=1900   p99=3600    p99.9=60300   max=1841100
    MarketOrder  n=6057    p50=1300   p90=2300   p99=5600    p99.9=63700   max=345200
    CancelOrder  n=21347   p50=700    p90=1700   p99=2800    p99.9=18500   max=898000
    ModifyOrder  n=13717   p50=100    p90=1700   p99=3000    p99.9=12300   max=296500
```

### Component Profile Breakdown (`Balanced`, `n=100000`, `pin-core=0`)

| Target | Throughput | CPU Cycles/op | p50 | p90 | p99 | p99.9 | max |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`fast_book`** (`FastOrderBook`) | 3.31 M ops/s | **651.3** | 100 ns | 400 ns | 1,100 ns | **3,500 ns** | 562,700 ns |
| **`book`** (`OrderBook`) | 3.25 M ops/s | **708.2** | 100 ns | 500 ns | 1,100 ns | 6,600 ns | 284,700 ns |
| **`engine`** (Full Pipeline + WAL) | 0.70 M ops/s | **3,443.8** | 1,200 ns | 1,900 ns | 3,400 ns | 52,500 ns | 1,841,100 ns |

**Profile Finding:** Out of `3,443.8` CPU cycles/op in the full `Engine` pipeline, `OrderBook` matching accounts for `708.2` cycles (`20.6%`), while the remaining `~2,735.6` cycles (`79.4%`) are spent in `Engine` overhead: `EventLog::append` (endian serialization + software CRC32C + `std::ofstream` buffering), `steady_clock::now()`, and client-ID hash map updates. The `1.84 ms` max spike occurs on OS page-cache writeback when the WAL buffer flushes.

---

## 5. Google Benchmark Suite (Release, 3 Repetitions)

Reproduce with:
```powershell
.\build_release\orderbook_bench.exe --benchmark_filter=BM_SimulatedProfile --benchmark_repetitions=3 --benchmark_report_aggregates_only=true
```

| Profile (1,000 ops/iter) | `OrderBook` Median | `OrderBook` Throughput (CV) | `FastOrderBook` Median | `FastOrderBook` Throughput (CV) |
| :--- | :--- | :--- | :--- | :--- |
| `0: Balanced` | 102.0 us | 9.99 M/s (2.7%) | 88.0 us | **11.75 M/s** (6.6%) |
| `1: MarketMakerHeavy` | 131.8 us | 7.96 M/s (24.0%) | 84.1 us | **12.95 M/s** (9.7%) |
| `2: AggressiveTaker` | 176.0 us | 5.79 M/s (3.7%) | 143.8 us | **7.63 M/s** (9.8%) |
| `3: BurstStress` | 156.6 us | 6.37 M/s (0.0%) | 139.5 us | **7.31 M/s** (7.0%) |
| `4: DeepBook` | 240.9 us | 4.17 M/s (3.6%) | 118.2 us | **8.53 M/s** (7.5%) |

---

## 6. Optimization Results Log

All future optimizations (Phase 8+) must be recorded in the following format:

```markdown
### [YYYY-MM-DD] <Short Title>
- **Hypothesis:** What bottleneck we expect to remove and why it should improve metric X.
- **Baseline:** Exact command, build flags, and baseline numbers (p50, p99, p99.9, max, cycles/op, CV).
- **Change:** Summary of code/data-structure change and commit/files touched.
- **Result:** Post-change numbers using the exact same command and protocol.
- **Explanation:** Why the change succeeded, regressed, or fell within noise.
```

### [2026-12-01] Baseline Measurement — Task 7.2 Protocol Establishment
- **Hypothesis:** Measuring `OrderBook`, `FastOrderBook`, and `Engine` in Release (`-O3 -DNDEBUG`) with core affinity and per-operation histograms will reveal the true cost breakdown between matching and WAL/Engine overhead, and eliminate Debug-build distortions.
- **Baseline:** Debug build (`build/orderbook_bench.exe`) showed `FastOrderBook` slower than `OrderBook` on `AggressiveTaker` (0.65x) and `BurstStress` (0.53x).
- **Change:** Configured Release build (`build_release/`), built [latency_histogram.hpp](file:///e:/orderbook/include/orderbook/latency_histogram.hpp) and [latency_bench.cpp](file:///e:/orderbook/benchmarks/latency_bench.cpp) with warmup, core pinning, and `QueryThreadCycleTime`.
- **Result:** In Release, `FastOrderBook` outperforms `OrderBook` across all 5 simulated profiles (`7.31–12.95 M/s` vs `4.17–9.99 M/s`) and achieves `3,500 ns` p99.9 vs `6,600 ns`. Full `Engine` pipeline runs at `698.5k ops/sec` (`3,443.8` cycles/op, `p50=1200 ns`, `p99=3400 ns`, `max=1.84 ms`).
- **Explanation:** Release inlining removes `std::deque`/`std::unordered_map` iterator overhead in `FastOrderBook`. Component profiling identifies `EventLog` CRC32C/serialization + `steady_clock` (~79% of Engine cycles) as the primary optimization target for the full pipeline.

### [2026-12-01] Task 8.1 — Fix `FastOrderBook` `LimitMatch` Regression (SlotPool + Intrusive Queues + Active Bitset)
- **Hypothesis:** Diagnostic profiling (`orderbook_latency --mode match_diag --pin-core 0`) revealed two root causes behind the `BM_LimitMatch_Fast` regression (`10,482 ns` vs `1,020 ns` at `N=10`):
  1. **O(NUM_LEVELS) Linear Best-Price Scan (`~4.8–6.4 us` fixed cost):** When a level empties and the book has gaps or becomes empty, `update_best_ask_after_removal()` / `update_best_bid_after_removal()` linearly scanned up to `9,900` empty `std::deque` slots.
  2. **Per-Fill `unordered_map` Pool Lookup & `std::deque` Tombstones:** Every fill in `match()` hashed into `std::unordered_map<OrderId, Order>` (`pool_.get()` + `pool_.erase()`) and popped `std::deque` tombstones.
- **Baseline (`build_release`, Release `-O3 -DNDEBUG`, 5 repetitions):**
  - `BM_LimitMatch_Fast/10_median`: `10,482 ns` (`885k/s`) vs `Naive` `1,020 ns` (`10.2M/s`)
  - `BM_LimitMatch_Fast/100_median`: `13,291 ns` (`7.72M/s`) vs `Naive` `4,911 ns` (`18.3M/s`)
  - `BM_LimitMatch_Fast/1000_median`: `50,148 ns` (`18.8M/s`) vs `Naive` `36,513 ns` (`29.0M/s`)
  - `orderbook_latency --mode fast_book --profile Balanced --ops 100000 --pin-core 0`: `3.31 M ops/s`, `651.3 cycles/op`, `p99=1,100 ns`, `p99.9=3,500 ns`, `p99.99=248,300 ns`
- **Change:** Refactored [fast_book.hpp](file:///e:/orderbook/include/orderbook/fast_book.hpp) and [fast_book.cpp](file:///e:/orderbook/src/fast_book.cpp):
  1. Replaced `std::unordered_map<OrderId, Order>` + `std::deque<OrderId>` with a dense pre-reserved `OrderPool` (`std::vector<OrderSlot>` + LIFO `free_list_` + `generation`-checked `OrderHandle`).
  2. Replaced per-level `std::deque` with index-based intrusive doubly-linked lists (`prev`/`next` slot indices) so `cancel()` unlinks in O(1) with zero tombstones and `match()` walks contiguous `slots_[idx]` directly with zero hashing on the read path (`id_to_handle_` kept off the matching hot path).
  3. Added a 2-level hierarchical bitset (`L1`: 157x `uint64_t`, `L2`: 3x `uint64_t`) with `std::countr_zero`/`std::countl_zero` for O(1) `best_ask`/`best_bid` updates.
- **Result (`build_release`, identical protocol):**
  - `BM_LimitMatch_Fast/10_median`: **`1,024 ns`** (**10.2x faster**, parity with `Naive` `983 ns`)
  - `BM_LimitMatch_Fast/100_median`: **`4,190 ns`** (**3.17x faster**, beats `Naive`)
  - `BM_LimitMatch_Fast/1000_median`: **`32,860 ns`** (**1.53x faster**, `35.3 M/s`, beats `Naive`)
  - `BM_SimulatedProfile_Fast`: `Balanced` `12.9 M/s`, `MarketMakerHeavy` `15.9 M/s`, `AggressiveTaker` `10.2 M/s` (+42%), `BurstStress` `13.7 M/s` (**1.98x faster**)
  - `orderbook_latency --mode fast_book --profile Balanced --ops 100000 --pin-core 0`: **`5.74 M ops/s`** (+73%), **`433.1 cycles/op`** (-33.5%), `p99=600 ns`, `p99.9=1,800 ns` (1.94x tighter), `p99.99=18,800 ns` (13.2x tighter)
  - Correctness: All 145 Catch2 tests (34,174 assertions) and 50-seed x 5,000-op differential fuzzing (250,000 ops) pass.
- **Explanation:** Eliminating the O(NUM_LEVELS) empty-level scan via the 2-level bitset removed the ~5–6 us constant floor on `LimitMatch`, while dense slot-index intrusive queues eliminated per-fill hash lookups, deque allocations, and tombstones.

### [2026-12-01] Task 8.2 — Price-Level Scanning Across Book Shapes (Linear vs 1-Level vs 2-Level Bitset)
- **Hypothesis:** Under sparse or one-sided books, linear scanning across 10,000 ticks degrades to $O(\text{NUM\_LEVELS})$ (~3 us per empty level). A 1-level occupancy bitset (157 `uint64_t` words) reduces this by 64x, and adding a 2nd-level summary layer (3 `uint64_t` words = 24 bytes) with `std::countr_zero`/`std::countl_zero` bounds worst-case scanning to $O(1)$ (~1–2 ns) across all book shapes without hurting the dense fast path.
- **Baseline & Comparison (`orderbook_latency.exe --mode scan_bench --pin-core 0`, 50,000 iters):**

| Book Shape | Linear Scan (ns / cycles) | 1L Bitset (ns / cycles) | 2L Hierarchical Bitset (ns / cycles) | Winner |
| :--- | :--- | :--- | :--- | :--- |
| **Dense (gap = 1)** | 0.5 ns / 2 cyc | **0.1 ns / 0 cyc** | **0.1 ns / 0 cyc** | Tie (1L = 2L fast path) |
| **Sparse (gap = 1,000)** | 332.2 ns / 863 cyc | 5.0 ns / 13 cyc | **1.0 ns / 3 cyc** | **2L Bitset (332x vs Linear, 5x vs 1L)** |
| **Sparse (gap = 9,800)** | 2,720.4 ns / 6,935 cyc | 47.1 ns / 123 cyc | **1.6 ns / 4 cyc** | **2L Bitset (1,700x vs Linear, 29.4x vs 1L)** |
| **One-Sided (empty)** | 3,103.5 ns / 7,842 cyc | 47.4 ns / 124 cyc | **0.9 ns / 2 cyc** | **2L Bitset (3,448x vs Linear, 52.7x vs 1L)** |

- **End-to-End `FastOrderBook` Sweep (200 trials, median / p99):**
  - `Dense (50 levels, gap=1)`: `p50 = 2,400 ns`, `p99 = 6,100 ns`
  - `Sparse (50 levels, gap=190)`: `p50 = 2,700 ns`, `p99 = 4,000 ns` (sparse gap adds only ~300 ns across 50 level transitions)
  - `One-Sided (1 level -> empty)`: `p50 = 200 ns`, `p99 = 200 ns`
- **Change & Decision:** Kept the **2-Level Hierarchical Bitset** (`L1` 157 words + `L2` 3 words) in [fast_book.hpp](file:///e:/orderbook/include/orderbook/fast_book.hpp).
- **Explanation:** On dense books, both 1L and 2L bitsets hit the exact same single-word `l1_[w1] & mask` fast path in 0–1 cycles (zero penalty for having L2). On sparse and one-sided books, 1L still loops over up to 157 words (124 cycles), whereas 2L skips empty 64-word blocks in a single 3-word L2 check (2–4 cycles), making `best_bid`/`best_ask` updates $O(1)$ regardless of book sparsity.

### [2026-12-01] Task 8.3 — Memory Layout, Alignment, AoS vs SoA, & False-Sharing Audit
- **Struct Layout & Alignment Inspection (`orderbook_latency.exe --mode layout_bench`):**
  - `Order`: **64 B** (`align=8`) — 56B 8-byte fields + 4B enums + 4B `reserved[4]` (exact 1 cache line).
  - `OrderSlot` (AoS): **80 B** (`align=8`) — 64B `Order` + 12B (`prev`, `next`, `generation`) + 1B `occupied` + 3B tail pad.
  - `PriceLevelArray::LevelHead`: **16 B** (`align=8`) — `head` (4B) + `tail` (4B) + `qty` (8B); 4 level heads fit per 64B cache line (`10,000 * 16B = 160 KB`, fits inside L2).
  - `Fill`: **32 B** (`align=8`) — 2 fills per 64B cache line.
  - `EventHeader`: **24 B**, `Event` union: **56 B** (`align=8`), `Command`: **72 B** (`align=8`).
- **Hypothesis (AoS vs SoA Experiment):** Splitting `OrderSlot` (80B AoS, where 4/5 `Order`s straddle 2 cache lines) into SoA (`std::vector<Order>` 64B aligned per element + `std::vector<SlotMeta>` 16B) might reduce cache-line splits during `Order` reads and pack 4 `SlotMeta`s per cache line.
- **Baseline (AoS 80B `OrderSlot`, `build_release`, `--pin-core 0`):**
  - `DeepBook` (100k ops, 43,098 resting): `2.6 M ops/s`, **`831.2 cycles/op`**, `p99=1,000 ns`, `p99.9=6,000 ns`
  - `2,000-Order Sweep` (200 trials): **`176,380.9 cycles/sweep`**, `p50=62,300 ns`, `p90=89,600 ns`, `p99=568,500 ns`
  - `Balanced` (100k ops): **`5.74 M ops/s`**, **`433.1 cycles/op`**, `p50=100 ns`, `p99=600 ns`
- **Change Tested (Reverted):** Split `OrderPool` into `std::vector<Order>` (64B) + `std::vector<SlotMeta>` (16B).
- **Result (SoA Negative Result — Reverted):**
  - `DeepBook`: `2.4 M ops/s`, **`938.3 cycles/op`** (**+12.9% slower**), `p99=1,200 ns`, `p99.9=10,700 ns`
  - `2,000-Order Sweep`: **`214,454.5 cycles/sweep`** (**+21.6% slower**), `p50=68,200 ns`, `p99=682,700 ns`
  - `Balanced`: **`0.90 M ops/s`**, **`1,098.7 cycles/op`** (**2.5x slower**), `p50=200 ns`, `p99=2,000 ns`
- **Explanation:** In `match()`, `cancel()`, `modify()`, and `rest()`, every operation accesses **both** `Order` fields (`id`, `user_id`, `quantity`, `filled`, `status`) **and** intrusive link metadata (`prev`, `next`, `generation`, `occupied`). Splitting them into two separate vectors doubled the number of independent memory streams / cache-line misses per random slot lookup and doubled vector growth checks. Keeping **AoS `OrderSlot` (80B)** co-locates `Order` and its intrusive links in one contiguous fetch and was kept as the winner.
- **False-Sharing Audit (Ahead of Milestone 5 Concurrency):**
  - Single-writer `FastOrderBook`, `PriceLevelArray`, and `Engine` are free of intra-thread false sharing.
  - Ahead of Milestone 5 concurrency (SPSC gateway-to-engine ring buffers and sharded engines), producer-owned indices (`write_idx_`) and consumer-owned indices (`read_idx_`), as well as adjacent shard instances, must be separated with `alignas(64)` to prevent cross-core 64-byte cache-line bouncing.

### [2026-12-01] Task 8.4 — End-to-End Pipeline Profiling & Outbound JSON Optimization
- **Hypothesis:** Matching (`OrderBook` ~265 ns) is a tiny fraction of the full Gateway request path (`decode -> engine + WAL -> MarketDataFeed -> encode -> network`). Profiling every stage will identify the true Amdahl's-Law bottleneck.
- **Baseline (`orderbook_pipeline_prof.exe`, Release `-O3 -DNDEBUG`, `Balanced`, `n=20,000`, `pin-core 0`):**

| Stage | `WAL=Buffered` (ns/op / %) | `WAL=FlushOnWrite` (ns/op / %) |
| :--- | :--- | :--- |
| 1. Gateway JSON Decode (`nlohmann::json::parse`) | 3,794.2 ns (12.8%) | 3,707.2 ns (11.9%) |
| 2. Engine + WAL + OrderBook | 4,809.3 ns (16.2%) | 6,819.9 ns (21.9%) |
| 3. Market Data Feed (`process` + `flush_pending`) | 880.4 ns (3.0%) | 809.6 ns (2.6%) |
| **4. Outbound JSON Encode (`nlohmann::json` DOM + `.dump()`)** | **20,157.4 ns (68.0%)** | **19,788.4 ns (63.6%)** |
| **Total In-Process Pipeline** (`3.72` outbound msgs/op) | **29,641.3 ns/op** | **31,125.1 ns/op** |

- **Change:** Replaced `nlohmann::json` DOM tree construction + `.dump()` in all 9 hot outbound encoders in [json_codec.hpp](file:///e:/orderbook/include/orderbook/json_codec.hpp) (`encode_order_accepted`, `encode_order_rejected`, `encode_execution_taker`, `encode_order_cancelled`, `encode_order_modified`, `encode_cancel_rejected`, `encode_trade`, `encode_bbo`, `encode_depth_update`) with a zero-DOM `detail::JsonWriter` using a single pre-reserved `std::string` and `std::to_chars`.
- **Result (`orderbook_pipeline_prof.exe`, identical protocol):**

| Stage | Before (`FlushOnWrite`) | After (`FlushOnWrite`) | After (`Buffered`) | Speedup |
| :--- | :--- | :--- | :--- | :--- |
| 1. Gateway JSON Decode | 3,707.2 ns (11.9%) | 4,263.6 ns (42.4%) | 3,995.2 ns (55.2%) | — |
| 2. Engine + WAL + Book | 6,819.9 ns (21.9%) | 3,425.6 ns (34.0%) | 1,147.6 ns (15.8%) | — |
| 3. Market Data Feed | 809.6 ns (2.6%) | 905.6 ns (9.0%) | 780.1 ns (10.8%) | — |
| **4. Outbound JSON Encode** | **19,788.4 ns (63.6%)** | **1,466.9 ns (14.6%)** | **1,321.1 ns (18.2%)** | **13.5x–15.3x faster** |
| **Total In-Process Pipeline** | **31,125.1 ns/op** | **10,061.7 ns/op** | **7,243.9 ns/op** | **3.09x–4.09x faster** |

- **Explanation:** Each command emits an average of `3.72` outbound JSON messages (`order_accepted`, `execution`, `trade`, `bbo`, `depth_update`). Constructing a `nlohmann::json` DOM tree caused ~20–40 heap allocations per message (~100+ allocations/op), dominating 64–68% of the entire in-process pipeline. Direct `std::to_chars` serialization into a single pre-reserved string cut outbound encoding by **13.5x–15.3x** and accelerated the full in-process pipeline by **3.09x–4.09x**. Under Amdahl's Law, the new dominant in-process cost is inbound `nlohmann::json::parse` (`42%–55%`), followed by `WAL` `FlushOnWrite` (`~2.3 us` over `Buffered`).

### [2026-12-01] Task 12.1 — Pool & Arena Allocation; Allocation-Free Hot Path
- **Hypothesis:** Global `operator new`/`delete` instrumentation will show node-based `std::unordered_map` allocations in `FastOrderBook`, per-fill `std::vector<Fill>` returns, and per-append `std::vector<uint8_t>` buffers in `EventLog` causing hundreds of thousands of heap allocations and p99 latency variance.
- **Baseline (`orderbook_alloc_prof.exe`, `Balanced`, `n=100,000` steady-state ops after 10k warmup, `--pin-core 0`):**
  - `FastOrderBook`: **`70,314` allocs** (`0.70/op`, `3.01 MB`), `p50=100 ns`, `p99=1,000 ns`, `p99.9=4,500 ns`
  - `OrderBook`: `94,784` allocs (`0.95/op`, `9.35 MB`), `p50=200 ns`, `p99=1,500 ns`, `p99.9=5,900 ns`
  - `Engine(Buffered)`: **`786,141` allocs** (`7.86/op`, `26.98 MB`), `p50=1,900 ns`, `p99=5,500 ns`
- **Change:**
  1. Replaced `std::unordered_map<OrderId, OrderHandle>` in `OrderPool` ([fast_book.hpp](file:///e:/orderbook/include/orderbook/fast_book.hpp)) with a pre-sized open-addressed `FlatIdMap` (65,536-slot initial capacity, linear probing, SplitMix64 hash, explicit 70% rehash policy).
  2. Added allocation-free `FastOrderBook::add_into()` and `modify_into()` writing into a caller-owned reusable `std::vector<Fill>&` scratch buffer.
  3. Replaced per-append `std::vector<uint8_t> payload` and `frame` heap allocations in `EventLog` ([event_log.hpp](file:///e:/orderbook/include/orderbook/event_log.hpp)) with pre-reserved reusable `scratch_payload_` and `scratch_frame_` buffers.
- **Result (`orderbook_alloc_prof.exe`, identical protocol):**
  - `FastBook(0-alloc)` (`add_into`/`modify_into`): **`0` allocs (`0.00/op`, `0 B`, `0` frees)** across 100,000 ops, `p50=100 ns`, **`p99=600 ns`** (`-40%` vs `1,000 ns`)
  - `FastOrderBook` (by-value `std::vector<Fill>`): **`26,691` allocs** (`0.27/op`, `-62%` from `FlatIdMap`)
  - `Engine(Buffered)`: **`175,192` allocs** (`1.75/op`, **`-77.7%`**, `12.50 MB`), `p50=1,300 ns` (`-31.6%` vs `1,900 ns`)
  - Correctness: All 154 Catch2 tests (35,905 assertions) and 50-seed x 5,000-op differential fuzzing (250,000 ops) pass.
- **Explanation:** Preallocated pools (`OrderPool` + `FlatIdMap`) combined with a reusable `Fill` scratch buffer completely eliminate dynamic memory allocation on the `FastOrderBook` steady-state hot path, tightening `p99` from `1,000 ns` to `600 ns`. Reusing `EventLog` framing buffers eliminated ~611,000 WAL allocations per 100k `Engine` ops.

### [2026-12-01] Task 13.1 — Bounded Lock-Free SPSC Queue (Memory Ordering, Padding, & Cached Indices)
- **Hypothesis:** Separating producer (`head_`, `cached_tail_`) and consumer (`tail_`, `cached_head_`) onto distinct 64-byte cache lines eliminates false-sharing cache-line bouncing across cores, and caching the opposing index eliminates cross-core atomic `acquire` loads on the common path.
- **Baseline & Comparison (`orderbook_latency.exe --mode spsc_bench`, 10,000,000 msgs, Core 0 $\rightarrow$ Core 2, Release `-O3 -DNDEBUG`):**

| Variant | Throughput | Latency / msg | Speedup vs Unpadded |
| :--- | :--- | :--- | :--- |
| `1. Unpadded + Uncached` | 69.35 M msgs/s | 14.42 ns/msg | 1.00x (baseline) |
| `2. Padded(64B) + Uncached` | 96.39 M msgs/s | 10.37 ns/msg | **1.39x** (+39%) |
| **`3. Padded(64B) + CachedIdx`** | **255.11 M msgs/s** | **3.92 ns/msg** | **3.68x** |

- **Change:** Implemented `SpscQueue<T, Capacity, CacheLinePad, CacheRemoteIdx>` in [spsc_queue.hpp](file:///e:/orderbook/include/orderbook/spsc_queue.hpp) using `memory_order_relaxed` for self-index loads and `memory_order_release`/`memory_order_acquire` pairs for cross-thread publication, with `alignas(64)` isolation and cached opposing indices enabled by default.
- **Result:** Multi-threaded 5,000,000-item stress test ([test_spsc_queue.cpp](file:///e:/orderbook/tests/test_spsc_queue.cpp)) passed with zero lost, duplicated, or reordered items; all **156 Catch2 test cases (36,010 assertions)** pass.
- **Explanation:** Without `alignas(64)` padding, `head_` and `tail_` share one 64B cache line, causing continuous MESI invalidations between Core 0 and Core 2. Adding `alignas(64)` removes write-invalidation traffic (`+39%`), and caching the opposing index locally reduces cross-core cache-line reads from once per message to once per ring wrap/batch, achieving **255.11 M msgs/s (`3.92 ns/msg`)**. *(Note: `-fsanitize=thread` is unsupported on MinGW-w64 Windows; verified with 5M-item multi-core stress testing + XOR checksums.)*

### [2026-12-01] Task 13.2 — Engine Thread Isolation & Core Affinity (M1 Single-Threaded vs 3-Stage Pipeline)
- **Hypothesis:** Decoupling Gateway/Producer (Core 0) $\rightarrow$ `Engine` (Core 1) $\rightarrow$ `MarketDataFeed`/Publisher (Core 2) via lock-free `SpscQueue`s overlaps matching/WAL work with downstream market-data publishing, improving throughput while preserving byte-identical event streams.
- **Baseline & Comparison (`orderbook_latency.exe --mode pipeline_thread_bench`, `Balanced`, `n=100,000`, Release `-O3 -DNDEBUG`):**

| Architecture | Throughput | Speedup vs M1 | Notes |
| :--- | :--- | :--- | :--- |
| `M1 Single-Thread (Core 0)` | 589,349 ops/s | 1.00x | `p50=900 ns`, `p99=6,100 ns`, `p99.9=82,600 ns` |
| `3-Thread Pipeline (BusySpin)` | 552,303 ops/s | 0.94x (-6.3%) | Core 0 & Core 1 are SMT siblings; spin-wait contends for execution units |
| **`3-Thread Pipeline (AdaptiveYield)`** | **785,707 ops/s** | **1.33x (+33.3%)** | `154,555` events published concurrently on Core 2 |

- **Change:** Implemented `PipelineEngine` ([pipeline_engine.hpp](file:///e:/orderbook/include/orderbook/pipeline_engine.hpp)) with dedicated pinned Engine and Publisher threads connected by `SpscQueue`, supporting `WaitStrategy::BusySpin` and `WaitStrategy::AdaptiveYield`.
- **Result:**
  - Determinism: [test_pipeline_engine.cpp](file:///e:/orderbook/tests/test_pipeline_engine.cpp) verified **byte-identical `Event` streams** (`memcmp == 0` for every event across 3,000 commands) and identical `state_hash()` vs M1 single-threaded `Engine`; all **157 Catch2 tests (40,198 assertions)** pass.
  - Performance: `AdaptiveYield` improved throughput by **+33.3%** (`785.7k ops/s` vs `589.3k ops/s`), while `BusySpin` regressed `-6.3%` when pinned to SMT siblings (Core 0 / Core 1).
- **Explanation:** Pipelining `Engine` + WAL away from `MarketDataFeed` publishing yields real multi-core overlap (+33.3% throughput). However, on SMT CPUs where logical cores `0` and `1` share physical execution resources, `BusySpin` burns sibling execution slots, making `AdaptiveYield` (or pinning across distinct physical cores `0, 2, 4`) the superior default.

### [2026-12-01] Task 13.3 — Multi-Symbol Support & Shared-Nothing Sharding
- **Hypothesis:** Partitioning independent symbol `Engine`s across dedicated shard threads with `alignas(64)`-isolated `SpscQueue`s will scale throughput linearly with core count while keeping each symbol's event stream and state hash 100% isolated.
- **Scaling Measurement (`orderbook_latency.exe --mode shard_bench`, 4 symbols, 100,000 total ops, Release `-O3 -DNDEBUG`):**

| Shards | Throughput | Scaling Speedup |
| :--- | :--- | :--- |
| `1 Shard` (4 symbols on 1 thread) | 844,243 ops/s | 1.00x |
| `2 Shards` (2 symbols/thread) | 1,701,658 ops/s | **2.02x** |
| **`4 Shards`** (1 symbol/thread, Cores 0,2,4,6) | **3,364,092 ops/s** | **3.98x** |

- **Change:** Implemented `ShardedExchange` ([sharded_exchange.hpp](file:///e:/orderbook/include/orderbook/sharded_exchange.hpp)) and isolation tests ([test_sharded_exchange.cpp](file:///e:/orderbook/tests/test_sharded_exchange.cpp)).
- **Result:** All **158 Catch2 tests (43,224 assertions)** pass; interleaved multi-symbol submissions produce byte-identical per-symbol `Event` streams (`memcmp == 0`) and identical `state_hash()` vs isolated single-symbol runs.
- **Cross-Symbol Coordination Tradeoffs:**
  - **Shared Balances & Margin:** Matching and WAL persistence are embarrassingly parallel across symbols, *but* a user's Quote (`USD`) balance is shared across `BTC-USD` and `ETH-USD`. Naive sharded engines cannot enforce a shared balance concurrently without coordination.
  - **Design Options:** (1) **Centralized Pre-Trade Risk Gate** on the Gateway/Router thread reserves funds before dispatching to shards and settles asynchronously (preserves lock-free shards, caps risk checks to 1 thread); (2) **Partitioned Sub-Accounts** per shard (preserves 3.98x linear scaling, fragments user capital); (3) **Cross-Shard Locks / 2PC** (avoided due to tail-latency spikes).








