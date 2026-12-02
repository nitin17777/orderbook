# Order Book Matching Engine & Trading Gateway

A low-latency **C++20 price-time priority matching engine** with event-sourced crash recovery, a **Boost.Beast/Asio WebSocket gateway**, and a **real-time web trading dashboard**.

---

## Key Features

- **Price-Time Priority Matching Engine**
  - Supports **limit orders**, **market orders**, and **cancellations** with deterministic `int64_t` integer tick pricing and maker-price fill semantics.
  - Emits canonical binary **fill events**, **L2 market depth updates**, **Best Bid/Offer (BBO)**, and **public trade feeds**.
- **Two Book Implementations + Benchmarks**
  - `OrderBook` (`std::map` price levels) as a clean correctness reference.
  - `FastOrderBook` (flat tick-indexed level array + central order pool + $O(1)$ lazy cancel) optimized for cancel-heavy workloads (**2.7x cancel speedup**, up to **35.7M ops/sec**).
- **Event Sourcing, WAL & Snapshots**
  - Append-only binary Write-Ahead Log (`EventLog`) + periodic binary snapshots (`snapshot.hpp`) for deterministic state reconstruction and crash recovery.
- **Lock-Free Pipeline & Sharding Primitives**
  - SPSC ring buffer (`spsc_queue.hpp`), pipelined engine (`pipeline_engine.hpp`), sharded exchange (`sharded_exchange.hpp`), token auth (`auth.hpp`), and account ledger (`ledger.hpp`).
- **Real-Time WebSocket Gateway & Live Dashboard**
  - `orderbook_gateway` serves JSON-over-WebSocket (`ws://localhost:9001`) with token authentication (`tok-1000` / `tok-200`).
  - Live trading UI (`dashboard/`) displaying real-time L2 order book depth, BBO spread, recent trades, and interactive order entry (`http://localhost:8080`).
- **Verification & Tooling**
  - **162 Catch2 unit & chaos test cases** covering matching, WAL replay, snapshots, fault injection, auth, ledger, and SPSC/pipeline concurrency.
  - **Differential fuzzer** (`orderbook_fuzz`) verifying `FastOrderBook` against `OrderBook` across hundreds of thousands of randomized operations.
  - **Docker Compose stack** with optional PostgreSQL history schema (`docs/history_schema.sql`) and Python WebSocket load simulator (`tools/gateway_load_driver.py`).

---

## Architecture

```text
  Web Dashboard (nginx :8080) ──┐
  Load Simulator (Python)    ───┼──▶ WebSocket Gateway (orderbook_gateway :9001)
  CLI / Tests / Benchmarks   ───┘           │
                                            ▼
                                      Engine (validation + auth/ledger)
                                        ├── EventLog (append-only binary WAL)
                                        ├── Snapshot (binary checkpointing)
                                        ├── MarketData (L2 depth, BBO, trades)
                                        └── OrderBook / FastOrderBook
```

### Naive vs. Optimized Book

| | `OrderBook` (Reference) | `FastOrderBook` (Optimized) |
|---|---|---|
| **Price levels** | `std::map` ($O(\log n)$) | Flat array indexed by tick ($O(1)$) |
| **Order storage** | Inside level queues | Central order pool, queues hold IDs |
| **Cancel** | Linear scan ($O(n)$) | Lazy $O(1)$ — mark in pool, skip on match |
| **Best for** | Differential oracle & correctness reference | Cancel-heavy low-latency workloads |

---

## Performance

Benchmarked on 12-core 2611 MHz, GCC 15.2.0, Release build (`-O3`). Full results and analysis in [BENCHMARKS.md](BENCHMARKS.md).

| Operation | `OrderBook` | `FastOrderBook` | Speedup |
|---|---|---|---|
| Insert/1000 | 11.2 M/s | 10.4 M/s | 1.0x |
| Cancel/1000 | 13.3 M/s | 35.7 M/s | **2.7x** |
| Match/1000 | 19.4 M/s | 17.9 M/s | 0.9x |
| Mixed/500 | 17.9 M/s | 20.0 M/s | 1.1x |

---

## Quick Start (Docker Compose)

Start the **WebSocket Gateway** (`ws://localhost:9001`) and **Web Trading Dashboard** (`http://localhost:8080`):

```bash
docker compose up --build
```

Start the **full stack** (Gateway + Dashboard + PostgreSQL history DB on `:5432` + Python load simulator):

```bash
docker compose --profile full up --build
```

After the first build, subsequent runs start in seconds without `--build`:

```bash
docker compose --profile full up
```

---

## Build & Run Locally (C++20)

**Requirements:** CMake 3.20+, C++20 compiler, Ninja (optional).  
Optional for `orderbook_gateway`: Boost headers (`>= 1.80`, Asio + Beast) and `nlohmann_json`.  
`Catch2` and `Google Benchmark` are fetched automatically via CMake `FetchContent`.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

### Run Tests, Differential Fuzzer & Benchmarks

```bash
# Catch2 unit, recovery, fault-injection & market-data tests
./build/orderbook_tests

# Differential fuzzing (OrderBook vs FastOrderBook)
./build/orderbook_fuzz

# Google Benchmark suite
./build/orderbook_bench
```

### Interactive CLI

```bash
./build/orderbook_cli
```

Example session:
```text
add buy 100 10       # limit buy 10 @ 100
add sell 105 5       # limit sell 5 @ 105
book                 # display book
add sell 100 8       # crosses spread — fills against bid
mkt buy 3            # market order
cancel 1             # cancel by id
quit                 # saves log and exits
```

---

## Project Structure

```text
orderbook/
├── include/orderbook/
│   ├── types.hpp              # Price, Quantity, OrderId, Side, enums
│   ├── order.hpp              # Order struct
│   ├── fill.hpp               # Fill event
│   ├── events.hpp             # Canonical binary event model
│   ├── market_data.hpp        # L2 depth publisher, BBO, and public trade feed
│   ├── book.hpp               # Reference OrderBook (std::map)
│   ├── fast_book.hpp          # Optimized FastOrderBook (flat tick array + pool)
│   ├── command.hpp            # Command type for WAL
│   ├── event_log.hpp          # Append-only binary event log
│   ├── snapshot.hpp           # Binary state snapshots
│   ├── engine.hpp             # Engine: validation + WAL + matching book
│   ├── spsc_queue.hpp         # Lock-free SPSC ring buffer
│   ├── pipeline_engine.hpp    # Pipelined matching engine
│   ├── sharded_exchange.hpp   # Multi-symbol sharded exchange
│   ├── auth.hpp               # Token authentication
│   ├── ledger.hpp             # Account balance & reservation ledger
│   ├── history_store.hpp      # Trade/order history persistence interface
│   ├── json_codec.hpp         # JSON serialization for WebSocket gateway
│   ├── latency_histogram.hpp  # Latency percentile tracking
│   └── market_simulator.hpp   # Synthetic order flow generator
├── src/
│   ├── book.cpp
│   ├── fast_book.cpp
│   ├── engine.cpp
│   ├── order.cpp
│   ├── gateway.cpp            # Boost.Beast/Asio WebSocket gateway
│   └── main.cpp               # Interactive CLI
├── dashboard/
│   ├── index.html             # Live trading dashboard UI
│   ├── styles.css
│   └── app.js                 # WebSocket client & order book visualizer
├── tools/
│   └── gateway_load_driver.py # Python WebSocket load & market simulator
├── tests/
│   ├── test_*.cpp             # Unit, WAL, snapshot, auth, ledger & fault tests
│   └── differential/          # Differential fuzzing, L2 & BBO tests
├── benchmarks/
│   ├── bench_order.cpp        # Google Benchmark suite
│   ├── latency_bench.cpp      # Latency benchmark
│   ├── alloc_prof.cpp         # Allocation profiler
│   └── pipeline_prof.cpp      # Pipeline throughput profiler
├── docs/
│   ├── wire_protocol.md       # Gateway WebSocket wire protocol
│   ├── history_schema.sql     # PostgreSQL schema for trade/order history
│   └── demo_walkthrough.md    # End-to-end demo guide
├── Dockerfile
├── docker-compose.yml
├── CMakeLists.txt
├── SPEC.md                    # Initial design specification
└── BENCHMARKS.md              # Benchmark results and analysis
```

---

## Design Decisions

- **Integer tick prices:** All prices use `int64_t` ticks rather than `double` to guarantee deterministic arithmetic across platforms.
- **Maker-price fills:** Crossing orders always fill at the resting (maker) order's price, giving the incoming (taker) order price improvement.
- **Market orders never rest:** Unfilled market order remainders are immediately cancelled rather than resting on the book.
- **Event sourcing:** Every command is appended to the binary WAL before application, making book state a deterministic function of the log.
- **Lazy cancel in `FastOrderBook`:** Cancels mark the order inactive in the central pool in $O(1)$ and skip cancelled entries during matching sweeps.

---

## Known Limitations / Future Work

- `FastOrderBook` uses a fixed tick range (`1–10,000` ticks)
- No order modification (cancel-replace) or IOC / FOK time-in-force flags
- Event log does not yet include header versioning or CRC32 checksums
