#pragma once

// ────────────────────────────────────────────────────────────────────────────
// pipeline_engine.hpp — 3-Stage Thread-Isolated Matching Pipeline (Task 13.2)
//
// ARCHITECTURE
// ------------
//   [Gateway / Producer Thread] (Core A)
//          │  SpscQueue<PipelineCommand, 8192>
//          ▼
//   [Engine / Matching Thread]  (Core B) — single-writer, deterministic
//          │  SpscQueue<Event, 16384>
//          ▼
//   [Publisher / Logger Thread] (Core C) — MarketDataFeed + downstream sinks
//
// POLLING VS BLOCKING STRATEGY
// ----------------------------
// - `WaitStrategy::BusySpin`: Tightly polls SPSC queues with zero OS syscalls.
//   Achieves minimum tail latency (~sub-microsecond hop) at the cost of 100%
//   utilization on the dedicated Engine & Publisher cores.
// - `WaitStrategy::AdaptiveYield`: Spins for 256 empty polls before calling
//   `std::this_thread::yield()`, reducing idle CPU usage at the cost of
//   OS scheduler wakeup jitter on burst transitions.
// ────────────────────────────────────────────────────────────────────────────

#include "orderbook/engine.hpp"
#include "orderbook/events.hpp"
#include "orderbook/latency_histogram.hpp"
#include "orderbook/spsc_queue.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>

namespace orderbook {

enum class WaitStrategy : uint8_t {
    BusySpin      = 0,
    AdaptiveYield = 1
};

struct PipelineCommand {
    enum class Kind : uint8_t {
        Add      = 0,
        Cancel   = 1,
        Modify   = 2,
        Shutdown = 3
    };

    Kind      kind{Kind::Add};
    Order     order{};
    OrderId   order_id{INVALID_ORDER_ID};
    UserId    user_id{INVALID_USER_ID};
    Price     new_price{0};
    Quantity  new_qty{0};
    Timestamp timestamp{0};
};

class PipelineEngine {
public:
    using EventCallback = std::function<void(const Event&)>;

    PipelineEngine(const std::string& log_path,
                   DurabilityPolicy policy,
                   EventCallback publisher_cb,
                   WaitStrategy wait_strategy = WaitStrategy::BusySpin,
                   int engine_core = 1,
                   int publisher_core = 2)
        : engine_(log_path, policy)
        , publisher_cb_(std::move(publisher_cb))
        , wait_strategy_(wait_strategy)
        , engine_core_(engine_core)
        , publisher_core_(publisher_core)
    {
        publisher_thread_ = std::thread(&PipelineEngine::publisher_loop, this);
        engine_thread_    = std::thread(&PipelineEngine::engine_loop, this);
    }

    ~PipelineEngine() {
        stop();
    }

    PipelineEngine(const PipelineEngine&) = delete;
    PipelineEngine& operator=(const PipelineEngine&) = delete;

    // Called exclusively by the Gateway / Producer thread
    void submit_add(const Order& o) {
        PipelineCommand cmd{};
        cmd.kind  = PipelineCommand::Kind::Add;
        cmd.order = o;
        push_inbound(cmd);
    }

    void submit_cancel(OrderId id, UserId uid, Timestamp ts = 0) {
        PipelineCommand cmd{};
        cmd.kind      = PipelineCommand::Kind::Cancel;
        cmd.order_id  = id;
        cmd.user_id   = uid;
        cmd.timestamp = ts;
        push_inbound(cmd);
    }

    void submit_modify(OrderId id, Price np, Quantity nq, UserId uid, Timestamp ts = 0) {
        PipelineCommand cmd{};
        cmd.kind      = PipelineCommand::Kind::Modify;
        cmd.order_id  = id;
        cmd.new_price = np;
        cmd.new_qty   = nq;
        cmd.user_id   = uid;
        cmd.timestamp = ts;
        push_inbound(cmd);
    }

    // Drain all queued commands and events cleanly and stop worker threads
    void stop() {
        if (stopped_.exchange(true)) return;
        PipelineCommand shutdown{};
        shutdown.kind = PipelineCommand::Kind::Shutdown;
        push_inbound(shutdown);

        if (engine_thread_.joinable()) engine_thread_.join();
        if (publisher_thread_.joinable()) publisher_thread_.join();
    }

    // Only safe to call after stop()
    uint64_t state_hash() const { return engine_.state_hash(); }
    uint64_t next_seq()   const { return engine_.next_seq(); }
    const Engine& engine() const { return engine_; }

private:
    void push_inbound(const PipelineCommand& cmd) {
        uint32_t spins = 0;
        while (!inbound_q_.try_push(cmd)) {
            wait_step(spins);
        }
    }

    void push_outbound(const Event& ev) {
        uint32_t spins = 0;
        while (!outbound_q_.try_push(ev)) {
            wait_step(spins);
        }
    }

    void wait_step(uint32_t& spins) const noexcept {
        if (wait_strategy_ == WaitStrategy::AdaptiveYield) {
            if (++spins >= 256) {
                spins = 0;
                std::this_thread::yield();
            }
        }
    }

    void engine_loop() {
        if (engine_core_ >= 0) {
            pin_thread_to_core(static_cast<unsigned>(engine_core_));
        }

        auto sink = [this](const Event& ev) {
            push_outbound(ev);
        };

        PipelineCommand cmd{};
        uint32_t spins = 0;
        while (true) {
            if (!inbound_q_.try_pop(cmd)) {
                wait_step(spins);
                continue;
            }
            spins = 0;

            if (cmd.kind == PipelineCommand::Kind::Shutdown) {
                // Push sentinel event (seq == 0) to shut down publisher cleanly
                Event sentinel{};
                sentinel.header.seq = 0;
                push_outbound(sentinel);
                break;
            } else if (cmd.kind == PipelineCommand::Kind::Add) {
                engine_.add(cmd.order, sink);
            } else if (cmd.kind == PipelineCommand::Kind::Cancel) {
                engine_.cancel(cmd.order_id, cmd.user_id, cmd.timestamp, sink);
            } else if (cmd.kind == PipelineCommand::Kind::Modify) {
                engine_.modify(cmd.order_id, cmd.new_price, cmd.new_qty, cmd.user_id, cmd.timestamp, sink);
            }
        }
    }

    void publisher_loop() {
        if (publisher_core_ >= 0) {
            pin_thread_to_core(static_cast<unsigned>(publisher_core_));
        }

        Event ev{};
        uint32_t spins = 0;
        while (true) {
            if (!outbound_q_.try_pop(ev)) {
                wait_step(spins);
                continue;
            }
            spins = 0;

            if (ev.header.seq == 0) {
                break;
            }
            if (publisher_cb_) {
                publisher_cb_(ev);
            }
        }
    }

    Engine        engine_;
    EventCallback publisher_cb_;
    WaitStrategy  wait_strategy_;
    int           engine_core_;
    int           publisher_core_;

    SpscQueue<PipelineCommand, 8192> inbound_q_;
    SpscQueue<Event, 16384>          outbound_q_;

    std::atomic<bool> stopped_{false};
    std::thread       engine_thread_;
    std::thread       publisher_thread_;
};

} // namespace orderbook
