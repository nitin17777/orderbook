#pragma once

// ────────────────────────────────────────────────────────────────────────────
// history_store.hpp — Asynchronous CQRS History Store (Task 10.1)
//
// ARCHITECTURE & ISOLATION GUARANTEES
// -----------------------------------
// 1. CQRS Separation:
//    The matching Engine emits Events synchronously on the hot path into a
//    non-blocking bounded queue (`AsyncHistorySink`). A dedicated background
//    worker thread drains batches and persists them to `IHistoryBackend`
//    (PostgreSQL SQL batch writer or indexed relational store).
//
// 2. Engine Isolation (Slow / Down Database Policy):
//    - The Engine NEVER waits for database I/O.
//    - If the bounded queue is full (DB is slow), `enqueue()` drops the new
//      event immediately (`try_push` non-blocking), increments `dropped_events`,
//      and returns so matching latency is unaffected.
//    - If the DB is down or disabled (`backend == nullptr` or `write_batch()`
//      fails), the worker catches failures, increments `failed_batches`, and
//      backs off without crashing or blocking the Engine.
//
// 3. Indexed Query Support:
//    Supports time-range and per-user queries for orders, trades, and
//    double-entry ledger records matching `docs/history_schema.sql`.
// ────────────────────────────────────────────────────────────────────────────

#include "orderbook/events.hpp"
#include "orderbook/ledger.hpp"
#include "orderbook/order.hpp"
#include "orderbook/types.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace orderbook {

// ── Relational Record Types (mirroring docs/history_schema.sql) ──────────────

struct OrderRecord {
    OrderId       order_id{INVALID_ORDER_ID};
    UserId        user_id{INVALID_USER_ID};
    ClientOrderId client_order_id{INVALID_CLIENT_ORDER_ID};
    Side          side{Side::Buy};
    OrderType     order_type{OrderType::Limit};
    TimeInForce   tif{TimeInForce::GTC};
    Price         price{0};
    Quantity      quantity{0};
    Quantity      filled_qty{0};
    OrderStatus   status{OrderStatus::Accepted};
    Timestamp     created_at_ns{0};
    Timestamp     updated_at_ns{0};
    uint64_t      last_seq{0};
};

struct TradeRecord {
    uint64_t  seq{0};
    OrderId   taker_order_id{INVALID_ORDER_ID};
    OrderId   maker_order_id{INVALID_ORDER_ID};
    UserId    taker_user_id{INVALID_USER_ID};
    UserId    maker_user_id{INVALID_USER_ID};
    Price     price{0};
    Quantity  quantity{0};
    Timestamp executed_at_ns{0};
};

struct HistoryLedgerRecord {
    LedgerEntry entry{};
    Timestamp   created_at_ns{0};
};

struct HistoryQueueItem {
    enum class Kind : uint8_t { OrderMeta, EngineEvent, Ledger };
    Kind kind{Kind::EngineEvent};

    // Order metadata snapshot (captured at order submission)
    Order               order_meta{};
    Event               event{};
    HistoryLedgerRecord ledger_rec{};
};

struct HistoryBatch {
    std::vector<HistoryQueueItem> items;
};

// ── Pluggable Relational Backend Interface ───────────────────────────────────

class IHistoryBackend {
public:
    virtual ~IHistoryBackend() = default;

    // Returns false if DB is unavailable / write failed (never throws across boundary)
    virtual bool write_batch(const HistoryBatch& batch) noexcept = 0;
};

// ── SQL Batch Formatter (for PostgreSQL COPY / Multi-Row INSERT) ─────────────

inline std::string format_postgres_batch_sql(const std::vector<TradeRecord>& trades) {
    if (trades.empty()) return {};
    std::ostringstream ss;
    ss << "INSERT INTO trades (seq, taker_order_id, maker_order_id, taker_user_id, maker_user_id, price, quantity, executed_at_ns) VALUES ";
    for (size_t i = 0; i < trades.size(); ++i) {
        if (i > 0) ss << ", ";
        const auto& t = trades[i];
        ss << "(" << t.seq << "," << t.taker_order_id << "," << t.maker_order_id
           << "," << t.taker_user_id << "," << t.maker_user_id
           << "," << t.price << "," << t.quantity << "," << t.executed_at_ns << ")";
    }
    ss << " ON CONFLICT (seq) DO NOTHING;";
    return ss.str();
}

// ── Indexed In-Memory Relational Backend (with Fault Injection) ──────────────

class InMemoryHistoryBackend : public IHistoryBackend {
public:
    void set_available(bool avail) noexcept { available_.store(avail, std::memory_order_relaxed); }
    bool is_available() const noexcept { return available_.load(std::memory_order_relaxed); }

    void set_artificial_delay_ms(uint32_t ms) noexcept { delay_ms_.store(ms, std::memory_order_relaxed); }

    bool write_batch(const HistoryBatch& batch) noexcept override {
        if (!available_.load(std::memory_order_relaxed)) {
            return false;
        }
        uint32_t delay = delay_ms_.load(std::memory_order_relaxed);
        if (delay > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        }

        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& item : batch.items) {
            if (item.kind == HistoryQueueItem::Kind::OrderMeta) {
                const auto& o = item.order_meta;
                auto& rec = orders_[o.id];
                rec.order_id        = o.id;
                rec.user_id         = o.user_id;
                rec.client_order_id = o.client_order_id;
                rec.side            = o.side;
                rec.order_type      = o.type;
                rec.tif             = o.tif;
                rec.price           = o.price;
                rec.quantity        = o.quantity;
                rec.status          = OrderStatus::Accepted;
                rec.created_at_ns   = o.timestamp;
                rec.updated_at_ns   = o.timestamp;
                orders_by_user_[o.user_id].push_back(o.id);
                orders_by_time_.emplace(o.timestamp, o.id);
            } else if (item.kind == HistoryQueueItem::Kind::EngineEvent) {
                apply_event_locked(item.event);
            } else if (item.kind == HistoryQueueItem::Kind::Ledger) {
                ledger_entries_.push_back(item.ledger_rec);
            }
        }
        return true;
    }

    // ── Indexed Queries ──────────────────────────────────────────────────────

    std::vector<OrderRecord> query_orders_by_user(UserId uid, Timestamp from_ns = 0, Timestamp to_ns = UINT64_MAX) const {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<OrderRecord> out;
        auto it = orders_by_user_.find(uid);
        if (it == orders_by_user_.end()) return out;
        for (OrderId oid : it->second) {
            const auto& r = orders_.at(oid);
            if (r.created_at_ns >= from_ns && r.created_at_ns <= to_ns) {
                out.push_back(r);
            }
        }
        return out;
    }

    std::vector<OrderRecord> query_orders_by_time(Timestamp from_ns, Timestamp to_ns) const {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<OrderRecord> out;
        auto lo = orders_by_time_.lower_bound(from_ns);
        auto hi = orders_by_time_.upper_bound(to_ns);
        for (auto it = lo; it != hi; ++it) {
            out.push_back(orders_.at(it->second));
        }
        return out;
    }

    std::vector<TradeRecord> query_trades_by_time(Timestamp from_ns, Timestamp to_ns) const {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<TradeRecord> out;
        auto lo = trades_by_time_.lower_bound(from_ns);
        auto hi = trades_by_time_.upper_bound(to_ns);
        for (auto it = lo; it != hi; ++it) {
            out.push_back(trades_[it->second]);
        }
        return out;
    }

    std::vector<TradeRecord> query_trades_by_user(UserId uid, Timestamp from_ns = 0, Timestamp to_ns = UINT64_MAX) const {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<TradeRecord> out;
        auto it = trades_by_user_.find(uid);
        if (it == trades_by_user_.end()) return out;
        for (size_t idx : it->second) {
            const auto& t = trades_[idx];
            if (t.executed_at_ns >= from_ns && t.executed_at_ns <= to_ns) {
                out.push_back(t);
            }
        }
        return out;
    }

    std::vector<HistoryLedgerRecord> query_ledger_by_user(UserId uid) const {
        std::lock_guard<std::mutex> lock(mu_);
        std::vector<HistoryLedgerRecord> out;
        for (const auto& lr : ledger_entries_) {
            if (lr.entry.debit_user == uid || lr.entry.credit_user == uid) {
                out.push_back(lr);
            }
        }
        return out;
    }

    size_t total_orders() const { std::lock_guard<std::mutex> lock(mu_); return orders_.size(); }
    size_t total_trades() const { std::lock_guard<std::mutex> lock(mu_); return trades_.size(); }
    size_t total_ledger_entries() const { std::lock_guard<std::mutex> lock(mu_); return ledger_entries_.size(); }

private:
    void apply_event_locked(const Event& ev) {
        switch (ev.tag()) {
        case EventTag::OrderAccepted: {
            auto& rec = orders_[ev.accepted.order_id];
            rec.order_id      = ev.accepted.order_id;
            rec.side          = ev.accepted.side;
            rec.order_type    = ev.accepted.order_type;
            rec.tif           = ev.accepted.tif;
            rec.status        = OrderStatus::Accepted;
            if (rec.created_at_ns == 0) rec.created_at_ns = ev.accepted.header.engine_time;
            rec.updated_at_ns = ev.accepted.header.engine_time;
            rec.last_seq      = ev.accepted.header.seq;
            break;
        }
        case EventTag::Fill: {
            UserId taker_uid = INVALID_USER_ID;
            UserId maker_uid = INVALID_USER_ID;

            if (auto it = orders_.find(ev.fill.taker_id); it != orders_.end()) {
                taker_uid = it->second.user_id;
                it->second.filled_qty += ev.fill.quantity;
                it->second.status = (it->second.filled_qty >= it->second.quantity)
                    ? OrderStatus::Filled : OrderStatus::PartiallyFilled;
                it->second.updated_at_ns = ev.fill.header.engine_time;
                it->second.last_seq      = ev.fill.header.seq;
            }
            if (auto it = orders_.find(ev.fill.maker_id); it != orders_.end()) {
                maker_uid = it->second.user_id;
                it->second.filled_qty += ev.fill.quantity;
                it->second.status = (it->second.filled_qty >= it->second.quantity)
                    ? OrderStatus::Filled : OrderStatus::PartiallyFilled;
                it->second.updated_at_ns = ev.fill.header.engine_time;
                it->second.last_seq      = ev.fill.header.seq;
            }

            TradeRecord tr{};
            tr.seq            = ev.fill.header.seq;
            tr.taker_order_id = ev.fill.taker_id;
            tr.maker_order_id = ev.fill.maker_id;
            tr.taker_user_id  = taker_uid;
            tr.maker_user_id  = maker_uid;
            tr.price          = ev.fill.price;
            tr.quantity       = ev.fill.quantity;
            tr.executed_at_ns = ev.fill.header.engine_time;

            size_t tidx = trades_.size();
            trades_.push_back(tr);
            trades_by_time_.emplace(tr.executed_at_ns, tidx);
            if (taker_uid != INVALID_USER_ID) trades_by_user_[taker_uid].push_back(tidx);
            if (maker_uid != INVALID_USER_ID && maker_uid != taker_uid) trades_by_user_[maker_uid].push_back(tidx);
            break;
        }
        case EventTag::OrderCancelled: {
            if (auto it = orders_.find(ev.cancelled.order_id); it != orders_.end()) {
                it->second.status        = OrderStatus::Cancelled;
                it->second.updated_at_ns = ev.cancelled.header.engine_time;
                it->second.last_seq      = ev.cancelled.header.seq;
            }
            break;
        }
        case EventTag::OrderModified: {
            if (auto it = orders_.find(ev.modified.order_id); it != orders_.end()) {
                it->second.price         = ev.modified.new_price;
                it->second.quantity      = ev.modified.new_quantity;
                it->second.updated_at_ns = ev.modified.header.engine_time;
                it->second.last_seq      = ev.modified.header.seq;
            }
            break;
        }
        default:
            break;
        }
    }

    mutable std::mutex mu_;
    std::atomic<bool>     available_{true};
    std::atomic<uint32_t> delay_ms_{0};

    std::unordered_map<OrderId, OrderRecord>         orders_;
    std::unordered_map<UserId, std::vector<OrderId>> orders_by_user_;
    std::multimap<Timestamp, OrderId>                orders_by_time_;

    std::vector<TradeRecord>                         trades_;
    std::multimap<Timestamp, size_t>                 trades_by_time_;
    std::unordered_map<UserId, std::vector<size_t>>  trades_by_user_;

    std::vector<HistoryLedgerRecord>                 ledger_entries_;
};

// ── Asynchronous History Store (Background Batch Consumer) ───────────────────

class AsyncHistoryStore {
public:
    explicit AsyncHistoryStore(std::shared_ptr<IHistoryBackend> backend,
                               size_t max_queue_capacity = 65536,
                               size_t batch_size = 256,
                               uint32_t flush_interval_ms = 5)
        : backend_(std::move(backend))
        , max_queue_capacity_(max_queue_capacity)
        , batch_size_(batch_size > 0 ? batch_size : 1)
        , flush_interval_ms_(flush_interval_ms)
    {
        if (backend_) {
            worker_ = std::thread(&AsyncHistoryStore::worker_loop, this);
        }
    }

    ~AsyncHistoryStore() {
        stop();
    }

    AsyncHistoryStore(const AsyncHistoryStore&) = delete;
    AsyncHistoryStore& operator=(const AsyncHistoryStore&) = delete;

    // Non-blocking EventSink hook — never blocks the matching engine
    void operator()(const Event& ev) noexcept {
        HistoryQueueItem item;
        item.kind  = HistoryQueueItem::Kind::EngineEvent;
        item.event = ev;
        try_enqueue(std::move(item));
    }

    void record_order_submitted(const Order& order) noexcept {
        HistoryQueueItem item;
        item.kind       = HistoryQueueItem::Kind::OrderMeta;
        item.order_meta = order;
        try_enqueue(std::move(item));
    }

    void record_ledger_entry(const LedgerEntry& entry, Timestamp ts) noexcept {
        HistoryQueueItem item;
        item.kind                    = HistoryQueueItem::Kind::Ledger;
        item.ledger_rec.entry        = entry;
        item.ledger_rec.created_at_ns = ts;
        try_enqueue(std::move(item));
    }

    // Waits until all currently queued items have been drained by the worker
    void flush() {
        if (!backend_ || !worker_.joinable()) return;
        std::unique_lock<std::mutex> lock(mu_);
        flush_cv_.wait(lock, [this]() {
            return queue_.empty() && !in_flight_;
        });
    }

    void stop() {
        if (stopped_.exchange(true)) return;
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    uint64_t dropped_events()  const noexcept { return dropped_events_.load(std::memory_order_relaxed); }
    uint64_t failed_batches()  const noexcept { return failed_batches_.load(std::memory_order_relaxed); }
    uint64_t written_batches() const noexcept { return written_batches_.load(std::memory_order_relaxed); }
    bool     is_degraded()     const noexcept { return degraded_.load(std::memory_order_relaxed); }

private:
    void try_enqueue(HistoryQueueItem item) noexcept {
        if (!backend_ || stopped_.load(std::memory_order_relaxed)) return;

        {
            std::lock_guard<std::mutex> lock(mu_);
            if (queue_.size() >= max_queue_capacity_) {
                // Non-blocking drop policy: never stall the matching engine
                dropped_events_.fetch_add(1, std::memory_order_relaxed);
                degraded_.store(true, std::memory_order_relaxed);
                return;
            }
            queue_.push_back(std::move(item));
        }
        cv_.notify_one();
    }

    void worker_loop() {
        while (true) {
            HistoryBatch batch;
            {
                std::unique_lock<std::mutex> lock(mu_);
                cv_.wait_for(lock, std::chrono::milliseconds(flush_interval_ms_), [this]() {
                    return stopped_.load(std::memory_order_relaxed) || queue_.size() >= batch_size_ || !queue_.empty();
                });

                if (queue_.empty()) {
                    if (stopped_.load(std::memory_order_relaxed)) break;
                    continue;
                }

                in_flight_ = true;
                size_t take = std::min(batch_size_, queue_.size());
                batch.items.reserve(take);
                for (size_t i = 0; i < take; ++i) {
                    batch.items.push_back(std::move(queue_.front()));
                    queue_.pop_front();
                }
            }

            bool ok = backend_->write_batch(batch);
            if (ok) {
                written_batches_.fetch_add(1, std::memory_order_relaxed);
                degraded_.store(false, std::memory_order_relaxed);
            } else {
                failed_batches_.fetch_add(1, std::memory_order_relaxed);
                degraded_.store(true, std::memory_order_relaxed);
            }

            {
                std::lock_guard<std::mutex> lock(mu_);
                in_flight_ = false;
            }
            flush_cv_.notify_all();
        }
    }

    std::shared_ptr<IHistoryBackend> backend_;
    size_t   max_queue_capacity_;
    size_t   batch_size_;
    uint32_t flush_interval_ms_;

    std::mutex              mu_;
    std::condition_variable cv_;
    std::condition_variable flush_cv_;
    std::deque<HistoryQueueItem> queue_;
    bool                    in_flight_{false};
    std::atomic<bool>       stopped_{false};

    std::atomic<uint64_t>   dropped_events_{0};
    std::atomic<uint64_t>   failed_batches_{0};
    std::atomic<uint64_t>   written_batches_{0};
    std::atomic<bool>       degraded_{false};

    std::thread worker_;
};

} // namespace orderbook
