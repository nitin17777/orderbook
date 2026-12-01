#pragma once

#include "orderbook/book.hpp"
#include "orderbook/event_log.hpp"
#include "orderbook/events.hpp"
#include "orderbook/ledger.hpp"
#include "orderbook/snapshot.hpp"
#include "orderbook/types.hpp"

#include <chrono>
#include <vector>
#include <string>
#include <unordered_map>
#include <algorithm>
#include <utility>

namespace orderbook {

// Result of submitting an order to the Engine
struct OrderResult {
    bool              accepted{false};
    RejectReason      reason{RejectReason::None};
    std::vector<Fill> fills{};

    explicit operator bool() const { return accepted; }
};

// Result of cancelling an order in the Engine
struct CancelResult {
    bool         accepted{false};
    RejectReason reason{RejectReason::None};

    explicit operator bool() const { return accepted; }
};

// Result of modifying an order in the Engine
struct ModifyResult {
    bool              accepted{false};
    RejectReason      reason{RejectReason::None};
    std::vector<Fill> fills{};

    explicit operator bool() const { return accepted; }
};

// Engine wraps OrderBook with an EventLog, identity tracking, and input validation.
// Every command is validated prior to state mutation.
// Valid commands are logged before being applied (event-sourcing principle).
// The book can be reconstructed from the log at any time via replay().
class Engine {
public:
    explicit Engine(const std::string& log_path,
                    DurabilityPolicy policy = DurabilityPolicy::Buffered,
                    const std::string& snapshot_dir = "",
                    size_t snapshot_cadence = 0,
                    bool auto_compact = false)
        : log_(log_path, policy)
        , snapshot_dir_(snapshot_dir)
        , snapshot_cadence_(snapshot_cadence)
        , auto_compact_(auto_compact)
    {
        recover_from_snapshot_and_log();
    }

    // ── add (with event sink) ────────────────────────────────────────────────
    //
    // Submit a new order.  Validates input before any book mutation or logging.
    // Emits events into `sink` in canonical order:
    //   OrderRejected            — on any validation failure (book unchanged)
    //   OrderAccepted [Fill…]    — on success (one Fill per matched maker)
    //
    // Sequence numbers across all engine operations are gapless and monotonic.
    template<EventSink Sink>
    OrderResult add(Order order, Sink& sink) {
        const Timestamp now = (order.timestamp != 0) ? order.timestamp : engine_clock();

        // 1. Validation phase (zero book mutation / zero log writes on rejection)
        auto reject = [&](RejectReason reason) -> OrderResult {
            Event ev{};
            ev.rejected.header = make_header(EventTag::OrderRejected, now);
            ev.rejected.order_id = order.id;
            ev.rejected.reason   = reason;
            sink(ev);
            return OrderResult{false, reason, {}};
        };

        if (order.quantity == 0)
            return reject(RejectReason::InvalidQuantity);

        if (order.type == OrderType::Limit && order.price <= 0)
            return reject(RejectReason::InvalidPrice);

        if (order.id != INVALID_ORDER_ID) {
            if (book_.find(order.id) != nullptr)
                return reject(RejectReason::DuplicateOrderId);
        }

        if (order.user_id != INVALID_USER_ID && order.client_order_id != INVALID_CLIENT_ORDER_ID) {
            UserClientKey key{order.user_id, order.client_order_id};
            if (client_to_order_id_.find(key) != client_to_order_id_.end())
                return reject(RejectReason::DuplicateClientOrderId);
        }

        // Pre-trade balance risk gate (rejects before order ID assignment, WAL, or book)
        uint64_t worst_case_quote = 0;
        if (ledger_) {
            if (order.side == Side::Buy && order.type == OrderType::Market) {
                worst_case_quote = estimate_market_buy_cost(order.quantity);
            }
            if (!ledger_->can_reserve(order, worst_case_quote))
                return reject(RejectReason::InsufficientFunds);
        }

        // 2. Order ID assignment
        if (order.id == INVALID_ORDER_ID) {
            order.id = next_order_id_++;
        } else {
            next_order_id_ = std::max(next_order_id_, order.id + 1);
        }

        // 3. Emit OrderAccepted before mutating state
        {
            Event ev{};
            ev.accepted.header     = make_header(EventTag::OrderAccepted, now);
            ev.accepted.order_id   = order.id;
            ev.accepted.side       = order.side;
            ev.accepted.order_type = order.type;
            ev.accepted.tif        = order.tif;
            if (ledger_) {
                ledger_->on_order_accepted(order, ev.accepted.header.seq, worst_case_quote);
            }
            sink(ev);
        }

        // 4. State transition: log first (source of truth), then match
        log_.append(Command::add(order));
        auto fills = book_.add(order);

        Quantity total_filled = 0;

        // 5. Emit one Fill event per matched maker
        for (const auto& f : fills) {
            total_filled += f.quantity;

            Event ev{};
            ev.fill.header   = make_header(EventTag::Fill, now);
            ev.fill.taker_id = f.taker_id;
            ev.fill.maker_id = f.maker_id;
            ev.fill.price    = f.price;
            ev.fill.quantity = f.quantity;
            if (ledger_) {
                ledger_->on_fill(ev.fill);
            }
            sink(ev);

            // Clean up fully-filled makers from client mapping
            if (book_.find(f.maker_id) == nullptr)
                cleanup_client_mapping(f.maker_id);
        }

        // 6. Handle unfilled remainder or index resting order
        bool is_ioc_or_fok = (order.tif == TimeInForce::IOC || order.tif == TimeInForce::FOK);
        bool is_market = (order.type == OrderType::Market);

        if (is_ioc_or_fok || is_market) {
            Quantity remaining = order.quantity - total_filled;
            if (remaining > 0) {
                Event ev{};
                ev.cancelled.header        = make_header(EventTag::OrderCancelled, now);
                ev.cancelled.order_id      = order.id;
                ev.cancelled.remaining_qty = remaining;
                if (ledger_) {
                    ledger_->on_cancel(ev.cancelled);
                }
                sink(ev);
            }
        } else {
            // Index the resting order's client ID mapping
            if (book_.find(order.id) != nullptr) {
                if (order.user_id != INVALID_USER_ID && order.client_order_id != INVALID_CLIENT_ORDER_ID) {
                    UserClientKey key{order.user_id, order.client_order_id};
                    client_to_order_id_[key] = order.id;
                    order_to_client_key_[order.id] = key;
                }
            } else {
                // If GTC order did not rest in book (e.g. cancelled by STP), emit cancel event for remainder
                Quantity remaining = order.quantity - total_filled;
                if (remaining > 0) {
                    Event ev{};
                    ev.cancelled.header        = make_header(EventTag::OrderCancelled, now);
                    ev.cancelled.order_id      = order.id;
                    ev.cancelled.remaining_qty = remaining;
                    if (ledger_) {
                        ledger_->on_cancel(ev.cancelled);
                    }
                    sink(ev);
                }
            }
        }

        check_cadence_snapshot();
        return OrderResult{true, RejectReason::None, std::move(fills)};
    }

    // Convenience overload — no event stream needed (e.g. existing call-sites).
    OrderResult add(Order order) {
        NullSink s;
        return add(std::move(order), s);
    }

    // ── cancel (with event sink) ─────────────────────────────────────────────
    //
    // Cancel a resting order by internal OrderId.  Validates existence and
    // ownership, then emits either CancelRejected or OrderCancelled.
    template<EventSink Sink>
    CancelResult cancel(OrderId id, UserId user_id, Timestamp ts, Sink& sink) {
        const Timestamp now = (ts != 0) ? ts : engine_clock();
        const Order* existing = book_.find(id);

        auto reject = [&](RejectReason reason) -> CancelResult {
            Event ev{};
            ev.cancel_rejected.header   = make_header(EventTag::CancelRejected, now);
            ev.cancel_rejected.order_id = id;
            ev.cancel_rejected.reason   = reason;
            sink(ev);
            return CancelResult{false, reason};
        };

        if (existing == nullptr)
            return reject(RejectReason::UnknownOrder);

        if (user_id != INVALID_USER_ID && existing->user_id != INVALID_USER_ID && existing->user_id != user_id)
            return reject(RejectReason::Unauthorized);

        const Quantity remaining = existing->open_quantity();

        // Log before mutating book (event-sourcing invariant)
        log_.append(Command::cancel(id));
        book_.cancel(id);
        cleanup_client_mapping(id);

        Event ev{};
        ev.cancelled.header        = make_header(EventTag::OrderCancelled, now);
        ev.cancelled.order_id      = id;
        ev.cancelled.remaining_qty = remaining;
        if (ledger_) {
            ledger_->on_cancel(ev.cancelled);
        }
        sink(ev);

        check_cadence_snapshot();
        return CancelResult{true, RejectReason::None};
    }

    template<EventSink Sink>
    CancelResult cancel(OrderId id, UserId user_id, Sink& sink) {
        return cancel(id, user_id, 0, sink);
    }

    // Convenience overload — original signature, no event stream.
    CancelResult cancel(OrderId id, UserId user_id = INVALID_USER_ID, Timestamp ts = 0) {
        NullSink s;
        return cancel(id, user_id, ts, s);
    }

    // Cancel an order by user_id and client_order_id (with optional sink)
    template<EventSink Sink>
    CancelResult cancel_by_client_id(UserId user_id, ClientOrderId client_order_id, Sink& sink) {
        if (user_id == INVALID_USER_ID || client_order_id == INVALID_CLIENT_ORDER_ID) {
            // Emit CancelRejected even for the client-id path
            const Timestamp now = engine_clock();
            Event ev{};
            ev.cancel_rejected.header   = make_header(EventTag::CancelRejected, now);
            ev.cancel_rejected.order_id = INVALID_ORDER_ID;
            ev.cancel_rejected.reason   = RejectReason::UnknownOrder;
            sink(ev);
            return CancelResult{false, RejectReason::UnknownOrder};
        }

        UserClientKey key{user_id, client_order_id};
        auto it = client_to_order_id_.find(key);
        if (it == client_to_order_id_.end()) {
            const Timestamp now = engine_clock();
            Event ev{};
            ev.cancel_rejected.header   = make_header(EventTag::CancelRejected, now);
            ev.cancel_rejected.order_id = INVALID_ORDER_ID;
            ev.cancel_rejected.reason   = RejectReason::UnknownOrder;
            sink(ev);
            return CancelResult{false, RejectReason::UnknownOrder};
        }

        return cancel(it->second, user_id, sink);
    }

    CancelResult cancel_by_client_id(UserId user_id, ClientOrderId client_order_id) {
        NullSink s;
        return cancel_by_client_id(user_id, client_order_id, s);
    }

    // ── modify (with event sink) ─────────────────────────────────────────────
    template<EventSink Sink>
    ModifyResult modify(OrderId id, Price new_price, Quantity new_qty, UserId user_id, Timestamp ts, Sink& sink) {
        const Timestamp now = (ts != 0) ? ts : engine_clock();
        const Order* existing = book_.find(id);

        auto reject = [&](RejectReason reason) -> ModifyResult {
            Event ev{};
            ev.rejected.header   = make_header(EventTag::OrderRejected, now);
            ev.rejected.order_id = id;
            ev.rejected.reason   = reason;
            sink(ev);
            return ModifyResult{false, reason, {}};
        };

        if (existing == nullptr)
            return reject(RejectReason::UnknownOrder);

        if (user_id != INVALID_USER_ID && existing->user_id != INVALID_USER_ID && existing->user_id != user_id)
            return reject(RejectReason::Unauthorized);

        if (new_qty == 0)
            return reject(RejectReason::InvalidQuantity);

        if (new_price <= 0)
            return reject(RejectReason::InvalidPrice);

        if (ledger_ && !ledger_->can_modify(id, new_price, new_qty))
            return reject(RejectReason::InsufficientFunds);

        Side side = existing->side;

        // 1. Emit EventOrderModified before state change
        {
            Event ev{};
            ev.modified.header       = make_header(EventTag::OrderModified, now);
            ev.modified.order_id     = id;
            ev.modified.new_price    = new_price;
            ev.modified.new_quantity = new_qty;
            ev.modified.side         = side;
            if (ledger_) {
                ledger_->on_modify(id, new_price, new_qty, ev.modified.header.seq);
            }
            sink(ev);
        }

        // 2. Log before mutating book (source of truth)
        log_.append(Command::modify(id, new_price, new_qty, now));

        // 3. Execute modification in book
        auto fills = book_.modify(id, new_price, new_qty, now);

        Quantity total_filled = 0;

        // 4. Emit Fill events if matched
        for (const auto& f : fills) {
            total_filled += f.quantity;

            Event ev{};
            ev.fill.header   = make_header(EventTag::Fill, now);
            ev.fill.taker_id = f.taker_id;
            ev.fill.maker_id = f.maker_id;
            ev.fill.price    = f.price;
            ev.fill.quantity = f.quantity;
            if (ledger_) {
                ledger_->on_fill(ev.fill);
            }
            sink(ev);

            if (book_.find(f.maker_id) == nullptr)
                cleanup_client_mapping(f.maker_id);
        }

        // 5. Clean up client mapping if modified order was fully filled or cancelled by STP
        if (book_.find(id) == nullptr) {
            cleanup_client_mapping(id);
            Quantity remaining = (new_qty > total_filled) ? (new_qty - total_filled) : 0;
            if (remaining > 0) {
                Event ev{};
                ev.cancelled.header        = make_header(EventTag::OrderCancelled, now);
                ev.cancelled.order_id      = id;
                ev.cancelled.remaining_qty = remaining;
                if (ledger_) {
                    ledger_->on_cancel(ev.cancelled);
                }
                sink(ev);
            }
        }

        check_cadence_snapshot();
        return ModifyResult{true, RejectReason::None, std::move(fills)};
    }

    template<EventSink Sink>
    ModifyResult modify(OrderId id, Price new_price, Quantity new_qty, UserId user_id, Sink& sink) {
        return modify(id, new_price, new_qty, user_id, 0, sink);
    }

    ModifyResult modify(OrderId id, Price new_price, Quantity new_qty, UserId user_id = INVALID_USER_ID, Timestamp ts = 0) {
        NullSink s;
        return modify(id, new_price, new_qty, user_id, ts, s);
    }

    template<EventSink Sink>
    ModifyResult modify_by_client_id(UserId user_id, ClientOrderId client_order_id, Price new_price, Quantity new_qty, Sink& sink) {
        if (user_id == INVALID_USER_ID || client_order_id == INVALID_CLIENT_ORDER_ID) {
            const Timestamp now = engine_clock();
            Event ev{};
            ev.rejected.header   = make_header(EventTag::OrderRejected, now);
            ev.rejected.order_id = INVALID_ORDER_ID;
            ev.rejected.reason   = RejectReason::UnknownOrder;
            sink(ev);
            return ModifyResult{false, RejectReason::UnknownOrder, {}};
        }

        UserClientKey key{user_id, client_order_id};
        auto it = client_to_order_id_.find(key);
        if (it == client_to_order_id_.end()) {
            const Timestamp now = engine_clock();
            Event ev{};
            ev.rejected.header   = make_header(EventTag::OrderRejected, now);
            ev.rejected.order_id = INVALID_ORDER_ID;
            ev.rejected.reason   = RejectReason::UnknownOrder;
            sink(ev);
            return ModifyResult{false, RejectReason::UnknownOrder, {}};
        }

        return modify(it->second, new_price, new_qty, user_id, sink);
    }

    ModifyResult modify_by_client_id(UserId user_id, ClientOrderId client_order_id, Price new_price, Quantity new_qty) {
        NullSink s;
        return modify_by_client_id(user_id, client_order_id, new_price, new_qty, s);
    }

    // Lookup internal OrderId from UserId and ClientOrderId
    OrderId lookup_client_order(UserId user_id, ClientOrderId client_order_id) const {
        UserClientKey key{user_id, client_order_id};
        auto it = client_to_order_id_.find(key);
        return it != client_to_order_id_.end() ? it->second : INVALID_ORDER_ID;
    }

    void flush() { log_.flush(); }
    void sync()  { log_.sync(); }

    EventLog&       log()       { return log_; }
    const EventLog& log() const { return log_; }

    const OrderBook& book()       const { return book_; }
    const std::string& log_path() const { return log_.path(); }
    uint64_t state_hash()         const { return book_.state_hash(); }
    uint64_t next_seq()           const { return next_seq_; }
    OrderId  next_order_id()      const { return next_order_id_; }
    uint64_t last_snapshot_seq()  const { return last_snapshot_wal_seq_; }
    const std::string& snapshot_dir() const { return snapshot_dir_; }

    // Take an atomic snapshot of current book state
    std::string take_snapshot(const std::string& custom_path = "", bool compact_wal = false) {
        log_.flush();

        std::string dir = snapshot_dir_.empty() ? (log_.path() + ".snapshots") : snapshot_dir_;
        std::filesystem::create_directories(dir);

        uint64_t last_wal_seq = log_.last_appended_seq();
        uint64_t last_event_seq = next_seq_ > 1 ? (next_seq_ - 1) : 0;
        std::string target_path = custom_path;
        if (target_path.empty()) {
            target_path = dir + "/snapshot_" + std::to_string(last_wal_seq) + ".bin";
        }

        SnapshotManager::write_snapshot(target_path, book_, last_wal_seq, last_event_seq, next_order_id_);
        last_snapshot_wal_seq_ = last_wal_seq;

        if (compact_wal) {
            log_.compact_up_to(last_wal_seq);
        }

        SnapshotManager::prune_snapshots(dir, "snapshot_", 3);
        return target_path;
    }

    void set_snapshot_cadence(size_t cadence, bool auto_compact = false) {
        snapshot_cadence_ = cadence;
        auto_compact_ = auto_compact;
    }

    void attach_ledger(BalanceLedger* ledger) noexcept { ledger_ = ledger; }
    BalanceLedger* ledger() const noexcept { return ledger_; }

    // Replay a log file into a fresh OrderBook.
    // Returns the reconstructed book and the fill history.
    struct ReplayResult {
        OrderBook          book;
        std::vector<Fill>  fills;
    };

    static ReplayResult replay(const std::string& log_path) {
        auto commands = EventLog::read_all(log_path);

        ReplayResult result;
        for (const auto& cmd : commands) {
            if (cmd.type == CommandType::AddOrder) {
                auto fills = result.book.add(cmd.order);
                result.fills.insert(result.fills.end(),
                                    fills.begin(), fills.end());
            } else if (cmd.type == CommandType::CancelOrder) {
                result.book.cancel(cmd.cancel_id);
            } else if (cmd.type == CommandType::ModifyOrder) {
                auto fills = result.book.modify(cmd.mod.id, cmd.mod.new_price, cmd.mod.new_quantity, cmd.mod.timestamp);
                result.fills.insert(result.fills.end(),
                                    fills.begin(), fills.end());
            }
        }
        return result;
    }

private:
    struct UserClientKey {
        UserId        user_id;
        ClientOrderId client_order_id;

        bool operator==(const UserClientKey& other) const = default;
    };

    struct UserClientKeyHash {
        std::size_t operator()(const UserClientKey& k) const noexcept {
            std::size_t h1 = std::hash<uint64_t>{}(k.user_id);
            std::size_t h2 = std::hash<uint64_t>{}(k.client_order_id);
            return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
        }
    };

    void cleanup_client_mapping(OrderId id) {
        auto it = order_to_client_key_.find(id);
        if (it != order_to_client_key_.end()) {
            client_to_order_id_.erase(it->second);
            order_to_client_key_.erase(it);
        }
    }

    // ── Private helpers ──────────────────────────────────────────────────────

    // Logical clock: nanoseconds since engine construction (monotonically
    // increasing). Uses std::chrono::steady_clock — not wall time.
    Timestamp engine_clock() const {
        using namespace std::chrono;
        return static_cast<Timestamp>(
            duration_cast<nanoseconds>(steady_clock::now() - epoch_).count());
    }

    // Build an EventHeader, advancing the gapless sequence number.
    EventHeader make_header(EventTag tag, Timestamp ts) {
        EventHeader h{};
        h.seq         = next_seq_++;
        h.engine_time = ts;
        h.tag         = tag;
        return h;
    }

    void check_cadence_snapshot() {
        if (snapshot_cadence_ > 0) {
            ++ops_since_snapshot_;
            if (ops_since_snapshot_ >= snapshot_cadence_) {
                take_snapshot("", auto_compact_);
                ops_since_snapshot_ = 0;
            }
        }
    }

    void rebuild_client_mappings_from_book() {
        client_to_order_id_.clear();
        order_to_client_key_.clear();

        auto index_levels = [&](const auto& levels) {
            for (const auto& [price, queue] : levels) {
                for (const auto& o : queue) {
                    if (o.user_id != INVALID_USER_ID && o.client_order_id != INVALID_CLIENT_ORDER_ID) {
                        UserClientKey key{o.user_id, o.client_order_id};
                        client_to_order_id_[key] = o.id;
                        order_to_client_key_[o.id] = key;
                    }
                }
            }
        };

        index_levels(book_.bids());
        index_levels(book_.asks());
    }

    void recover_from_snapshot_and_log() {
        std::string dir = snapshot_dir_.empty() ? (log_.path() + ".snapshots") : snapshot_dir_;
        auto newest_snap = SnapshotManager::find_newest_snapshot(dir);

        if (newest_snap.has_value()) {
            auto snap_data = SnapshotManager::read_snapshot(*newest_snap);
            if (snap_data.has_value()) {
                book_ = std::move(snap_data->book);
                next_order_id_ = snap_data->meta.next_order_id;
                next_seq_ = snap_data->meta.last_event_seq + 1;
                last_snapshot_wal_seq_ = snap_data->meta.last_wal_seq;
                rebuild_client_mappings_from_book();
            }
        }

        auto res = BinaryLogReader::read(log_.path());
        if (res.records.empty()) {
            return;
        }

        bool has_events_in_log = false;
        for (const auto& rec : res.records) {
            if (rec.is_event()) {
                has_events_in_log = true;
                if (rec.sequence_number > last_snapshot_wal_seq_) {
                    next_seq_ = std::max(next_seq_, rec.sequence_number + 1);
                }
            }
        }

        for (const auto& rec : res.records) {
            if (rec.sequence_number <= last_snapshot_wal_seq_) {
                continue; // Skip records already captured in the snapshot
            }

            if (rec.is_command()) {
                Command cmd = rec.as_command();
                if (cmd.type == CommandType::AddOrder) {
                    if (cmd.order.id != INVALID_ORDER_ID) {
                        next_order_id_ = std::max(next_order_id_, cmd.order.id + 1);
                    }

                    if (!has_events_in_log) {
                        ++next_seq_; // EventTag::OrderAccepted
                    }

                    auto fills = book_.add(cmd.order);

                    Quantity total_filled = 0;
                    for (const auto& f : fills) {
                        total_filled += f.quantity;
                        if (!has_events_in_log) {
                            ++next_seq_; // EventTag::Fill
                        }
                        if (book_.find(f.maker_id) == nullptr) {
                            cleanup_client_mapping(f.maker_id);
                        }
                    }

                    bool is_ioc_or_fok = (cmd.order.tif == TimeInForce::IOC || cmd.order.tif == TimeInForce::FOK);
                    bool is_market = (cmd.order.type == OrderType::Market);

                    if (is_ioc_or_fok || is_market) {
                        Quantity remaining = cmd.order.quantity - total_filled;
                        if (remaining > 0 && !has_events_in_log) {
                            ++next_seq_; // EventTag::OrderCancelled
                        }
                    } else {
                        if (book_.find(cmd.order.id) != nullptr) {
                            if (cmd.order.user_id != INVALID_USER_ID &&
                                cmd.order.client_order_id != INVALID_CLIENT_ORDER_ID) {
                                UserClientKey key{cmd.order.user_id, cmd.order.client_order_id};
                                client_to_order_id_[key] = cmd.order.id;
                                order_to_client_key_[cmd.order.id] = key;
                            }
                        } else {
                            cleanup_client_mapping(cmd.order.id);
                            Quantity remaining = cmd.order.quantity - total_filled;
                            if (remaining > 0 && !has_events_in_log) {
                                ++next_seq_; // EventTag::OrderCancelled
                            }
                        }
                    }
                } else if (cmd.type == CommandType::CancelOrder) {
                    if (!has_events_in_log) {
                        ++next_seq_; // EventTag::OrderCancelled
                    }
                    book_.cancel(cmd.cancel_id);
                    cleanup_client_mapping(cmd.cancel_id);
                } else if (cmd.type == CommandType::ModifyOrder) {
                    if (!has_events_in_log) {
                        ++next_seq_; // EventTag::OrderModified
                    }
                    auto fills = book_.modify(cmd.mod.id, cmd.mod.new_price, cmd.mod.new_quantity, cmd.mod.timestamp);

                    Quantity total_filled = 0;
                    for (const auto& f : fills) {
                        total_filled += f.quantity;
                        if (!has_events_in_log) {
                            ++next_seq_; // EventTag::Fill
                        }
                        if (book_.find(f.maker_id) == nullptr) {
                            cleanup_client_mapping(f.maker_id);
                        }
                    }

                    if (book_.find(cmd.mod.id) == nullptr) {
                        cleanup_client_mapping(cmd.mod.id);
                        Quantity remaining = (cmd.mod.new_quantity > total_filled) ? (cmd.mod.new_quantity - total_filled) : 0;
                        if (remaining > 0 && !has_events_in_log) {
                            ++next_seq_; // EventTag::OrderCancelled
                        }
                    }
                }
            }
        }
    }

    uint64_t estimate_market_buy_cost(Quantity qty) const {
        uint64_t cost = 0;
        Quantity remaining = qty;
        for (const auto& [price, queue] : book_.asks()) {
            for (const auto& o : queue) {
                Quantity take = std::min(remaining, o.open_quantity());
                cost += static_cast<uint64_t>(price) * take;
                remaining -= take;
                if (remaining == 0) return cost;
            }
        }
        return cost;
    }

    EventLog  log_;
    OrderBook book_;
    BalanceLedger* ledger_{nullptr};
    OrderId   next_order_id_{1};
    uint64_t  next_seq_{1};  // gapless event sequence number; first event = 1
    std::string snapshot_dir_{};
    size_t      snapshot_cadence_{0};
    size_t      ops_since_snapshot_{0};
    bool        auto_compact_{false};
    uint64_t    last_snapshot_wal_seq_{0};

    // Epoch for the logical clock — set at engine construction
    std::chrono::steady_clock::time_point epoch_{std::chrono::steady_clock::now()};

    std::unordered_map<UserClientKey, OrderId, UserClientKeyHash> client_to_order_id_;
    std::unordered_map<OrderId, UserClientKey> order_to_client_key_;
};

} // namespace orderbook