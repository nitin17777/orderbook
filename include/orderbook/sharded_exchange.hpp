#pragma once

// ────────────────────────────────────────────────────────────────────────────
// sharded_exchange.hpp — Multi-Symbol Shared-Nothing Sharded Engine (Task 13.3)
//
// ARCHITECTURE
// ------------
// - Each listed symbol (e.g. "BTC-USD", "ETH-USD") owns an independent
//   `Engine` (OrderBook + EventLog + gapless per-symbol sequence numbers).
// - Symbols are partitioned across `N` shard worker threads (`EngineShard`).
// - A single Gateway/Router thread routes commands deterministically by symbol
//   to the owning shard's `SpscQueue`, preserving lock-free 1-to-N fan-out.
//
// CROSS-SYMBOL COORDINATION TRADEOFFS
// -----------------------------------
// - Matching, WAL logging, and market data publishing scale linearly across
//   independent symbol shards (shared-nothing).
// - However, shared user balances (e.g. USD quote balance used for both
//   BTC-USD and ETH-USD) and portfolio margin introduce cross-shard state:
//     1. Centralized Pre-Trade Risk Gate: Gateway/Risk thread reserves funds
//        before routing to shards; async settlement returns released funds.
//     2. Partitioned Sub-Accounts: Users allocate budgets per shard for
//        zero-coordination speed at the cost of capital fragmentation.
//     3. Cross-Shard Locks / 2PC: Avoided due to tail-latency spikes.
// ────────────────────────────────────────────────────────────────────────────

#include "orderbook/engine.hpp"
#include "orderbook/events.hpp"
#include "orderbook/latency_histogram.hpp"
#include "orderbook/pipeline_engine.hpp"
#include "orderbook/spsc_queue.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace orderbook {

struct ShardCommand {
    enum class Kind : uint8_t { Add = 0, Cancel = 1, Modify = 2, Shutdown = 3 };

    Kind      kind{Kind::Add};
    uint32_t  symbol_idx{0};
    Order     order{};
    OrderId   order_id{INVALID_ORDER_ID};
    UserId    user_id{INVALID_USER_ID};
    Price     new_price{0};
    Quantity  new_qty{0};
    Timestamp timestamp{0};
};

class ShardedExchange {
public:
    using SymbolEventCallback = std::function<void(const std::string& symbol, const Event&)>;

    explicit ShardedExchange(size_t num_shards,
                             std::string log_dir = ".",
                             DurabilityPolicy policy = DurabilityPolicy::Buffered,
                             WaitStrategy wait_strategy = WaitStrategy::AdaptiveYield,
                             SymbolEventCallback on_event = nullptr,
                             bool pin_cores = false)
        : log_dir_(std::move(log_dir))
        , policy_(policy)
        , wait_strategy_(wait_strategy)
        , on_event_(std::move(on_event))
        , pin_cores_(pin_cores)
    {
        if (num_shards == 0) num_shards = 1;
        shards_.reserve(num_shards);
        for (size_t i = 0; i < num_shards; ++i) {
            shards_.push_back(std::make_unique<Shard>(i, wait_strategy_));
        }
    }

    ~ShardedExchange() {
        stop();
    }

    ShardedExchange(const ShardedExchange&) = delete;
    ShardedExchange& operator=(const ShardedExchange&) = delete;

    // Must be called before start()
    uint32_t register_symbol(const std::string& symbol, size_t explicit_shard = SIZE_MAX) {
        if (started_) throw std::runtime_error("Cannot register symbol after start()");
        if (auto it = symbol_to_idx_.find(symbol); it != symbol_to_idx_.end()) {
            return it->second;
        }
        uint32_t sym_idx = static_cast<uint32_t>(symbols_.size());
        size_t shard_idx = (explicit_shard < shards_.size())
            ? explicit_shard
            : (sym_idx % shards_.size());

        std::string log_path = log_dir_ + "/shard_" + std::to_string(shard_idx) + "_" + symbol + ".log";
        symbols_.push_back(SymbolEntry{symbol, shard_idx, std::make_unique<Engine>(log_path, policy_)});
        symbol_to_idx_[symbol] = sym_idx;
        return sym_idx;
    }

    void start() {
        if (started_.exchange(true)) return;
        for (size_t i = 0; i < shards_.size(); ++i) {
            Shard* sh = shards_[i].get();
            sh->thread = std::thread([this, sh, i]() {
                if (pin_cores_) {
                    // Spread across even/separate cores when available
                    pin_thread_to_core(static_cast<unsigned>((i * 2) % 12));
                }
                shard_loop(*sh);
            });
        }
    }

    void submit_add(const std::string& symbol, const Order& order) {
        submit_add(symbol_index(symbol), order);
    }

    void submit_add(uint32_t sym_idx, const Order& order) {
        ShardCommand cmd{};
        cmd.kind       = ShardCommand::Kind::Add;
        cmd.symbol_idx = sym_idx;
        cmd.order      = order;
        push_to_shard(symbols_[sym_idx].shard_idx, cmd);
    }

    void submit_cancel(uint32_t sym_idx, OrderId id, UserId uid, Timestamp ts = 0) {
        ShardCommand cmd{};
        cmd.kind       = ShardCommand::Kind::Cancel;
        cmd.symbol_idx = sym_idx;
        cmd.order_id   = id;
        cmd.user_id    = uid;
        cmd.timestamp  = ts;
        push_to_shard(symbols_[sym_idx].shard_idx, cmd);
    }

    void submit_modify(uint32_t sym_idx, OrderId id, Price np, Quantity nq, UserId uid, Timestamp ts = 0) {
        ShardCommand cmd{};
        cmd.kind       = ShardCommand::Kind::Modify;
        cmd.symbol_idx = sym_idx;
        cmd.order_id   = id;
        cmd.new_price  = np;
        cmd.new_qty    = nq;
        cmd.user_id    = uid;
        cmd.timestamp  = ts;
        push_to_shard(symbols_[sym_idx].shard_idx, cmd);
    }

    void stop() {
        if (stopped_.exchange(true)) return;
        if (!started_.load()) return;

        for (auto& sh : shards_) {
            ShardCommand shutdown{};
            shutdown.kind = ShardCommand::Kind::Shutdown;
            push_to_shard(sh->id, shutdown);
        }
        for (auto& sh : shards_) {
            if (sh->thread.joinable()) sh->thread.join();
        }
    }

    uint32_t symbol_index(const std::string& symbol) const {
        return symbol_to_idx_.at(symbol);
    }

    size_t shard_for(const std::string& symbol) const {
        return symbols_.at(symbol_index(symbol)).shard_idx;
    }

    // Only safe after stop()
    const Engine& engine_for(const std::string& symbol) const {
        return *symbols_.at(symbol_index(symbol)).engine;
    }

    size_t num_shards() const noexcept { return shards_.size(); }

private:
    struct SymbolEntry {
        std::string             name;
        size_t                  shard_idx;
        std::unique_ptr<Engine> engine;
    };

    struct alignas(64) Shard {
        size_t                        id;
        WaitStrategy                  wait_strategy;
        SpscQueue<ShardCommand, 8192> queue;
        std::thread                   thread;

        Shard(size_t i, WaitStrategy ws) : id(i), wait_strategy(ws) {}
    };

    void push_to_shard(size_t shard_idx, const ShardCommand& cmd) {
        Shard& sh = *shards_[shard_idx];
        uint32_t spins = 0;
        while (!sh.queue.try_push(cmd)) {
            if (wait_strategy_ == WaitStrategy::AdaptiveYield && ++spins >= 256) {
                spins = 0;
                std::this_thread::yield();
            }
        }
    }

    void shard_loop(Shard& sh) {
        ShardCommand cmd{};
        uint32_t spins = 0;
        while (true) {
            if (!sh.queue.try_pop(cmd)) {
                if (sh.wait_strategy == WaitStrategy::AdaptiveYield && ++spins >= 256) {
                    spins = 0;
                    std::this_thread::yield();
                }
                continue;
            }
            spins = 0;
            if (cmd.kind == ShardCommand::Kind::Shutdown) break;

            auto& sym = symbols_[cmd.symbol_idx];
            auto sink = [&](const Event& ev) {
                if (on_event_) on_event_(sym.name, ev);
            };

            if (cmd.kind == ShardCommand::Kind::Add) {
                sym.engine->add(cmd.order, sink);
            } else if (cmd.kind == ShardCommand::Kind::Cancel) {
                sym.engine->cancel(cmd.order_id, cmd.user_id, cmd.timestamp, sink);
            } else if (cmd.kind == ShardCommand::Kind::Modify) {
                sym.engine->modify(cmd.order_id, cmd.new_price, cmd.new_qty, cmd.user_id, cmd.timestamp, sink);
            }
        }
    }

    std::string          log_dir_;
    DurabilityPolicy     policy_;
    WaitStrategy         wait_strategy_;
    SymbolEventCallback  on_event_;
    bool                 pin_cores_{false};

    std::vector<SymbolEntry>                 symbols_;
    std::unordered_map<std::string, uint32_t> symbol_to_idx_;
    std::vector<std::unique_ptr<Shard>>      shards_;

    std::atomic<bool> started_{false};
    std::atomic<bool> stopped_{false};
};

} // namespace orderbook
