#pragma once

// ────────────────────────────────────────────────────────────────────────────
// ledger.hpp — Double-Entry Balance Ledger & Pre-Trade Risk Checks (Task 9.1)
//
// DESIGN & ACCOUNTING INVARIANTS
// ------------------------------
// 1. Per-User, Per-Asset Accounts:
//    Each user holds `available` and `locked` balances for `Asset::Base`
//    and `Asset::Quote`.
//
// 2. Lifecycle (Risk Gate -> Reserve -> Settle / Release):
//    - Pre-trade Check: `can_reserve()` verifies `available >= required` BEFORE
//      the order is accepted or reaches the OrderBook.
//    - Acceptance: `on_order_accepted()` moves `required` from `available` to
//      `locked`.
//      * Buy Limit:  locks `price * quantity` in Quote.
//      * Sell Limit: locks `quantity` in Base.
//      * Market:     locks worst-case Quote (Buy) or `quantity` Base (Sell).
//    - Fill Settlement: `on_fill(const EventFill&)` consumes fill events:
//      * Transfers `fill.quantity` Base from Seller's `locked` -> Buyer's `available`.
//      * Transfers `fill.price * fill.quantity` Quote from Buyer's `locked` -> Seller's `available`.
//      * Refunds any price improvement `(limit_price - fill.price) * fill.quantity`
//        from Buyer's `locked` -> Buyer's `available`.
//    - Cancel / Unfilled Remainder: `on_cancel(const EventOrderCancelled&)`
//      releases all remaining `locked` funds back to `available`.
//
// 3. Double-Entry Audit Journal & Conservation:
//    Every mutation emits a `LedgerEntry` with explicit `(debit_user, debit_bucket)`
//    and `(credit_user, credit_bucket)`. Total system funds are strictly conserved
//    across all trading operations:
//      sum(available + locked) == net_deposited  (for both Base and Quote).
//    The full ledger state is reconstructable by replaying the journal entries.
// ────────────────────────────────────────────────────────────────────────────

#include "orderbook/events.hpp"
#include "orderbook/order.hpp"
#include "orderbook/types.hpp"

#include <cstdint>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace orderbook {

enum class Asset : uint8_t {
    Base  = 0,
    Quote = 1
};

enum class AccountBucket : uint8_t {
    External  = 0,
    Available = 1,
    Locked    = 2
};

enum class LedgerOp : uint8_t {
    Deposit                = 0,
    Withdraw               = 1,
    Reserve                = 2,
    Release                = 3,
    SettleTrade            = 4,
    PriceImprovementRefund = 5
};

struct LedgerEntry {
    uint64_t      seq{0};
    uint64_t      event_seq{0};
    UserId        debit_user{0};
    AccountBucket debit_bucket{AccountBucket::External};
    UserId        credit_user{0};
    AccountBucket credit_bucket{AccountBucket::External};
    Asset         asset{Asset::Quote};
    uint64_t      amount{0};
    OrderId       order_id{INVALID_ORDER_ID};
    LedgerOp      op{LedgerOp::Deposit};

    bool operator==(const LedgerEntry& other) const = default;
};

struct UserBalance {
    uint64_t base_available{0};
    uint64_t base_locked{0};
    uint64_t quote_available{0};
    uint64_t quote_locked{0};

    uint64_t available(Asset a) const noexcept {
        return a == Asset::Base ? base_available : quote_available;
    }
    uint64_t locked(Asset a) const noexcept {
        return a == Asset::Base ? base_locked : quote_locked;
    }

    bool operator==(const UserBalance& other) const = default;
};

class BalanceLedger {
public:
    // ── External Funding ─────────────────────────────────────────────────────

    void deposit(UserId user, Asset asset, uint64_t amount) {
        if (amount == 0) return;
        record_entry(0, 0, AccountBucket::External, user, AccountBucket::Available,
                     asset, amount, INVALID_ORDER_ID, LedgerOp::Deposit);
    }

    bool withdraw(UserId user, Asset asset, uint64_t amount) {
        if (amount == 0) return true;
        if (balance(user).available(asset) < amount) return false;
        record_entry(0, user, AccountBucket::Available, 0, AccountBucket::External,
                     asset, amount, INVALID_ORDER_ID, LedgerOp::Withdraw);
        return true;
    }

    // ── Pre-Trade Risk Gate ──────────────────────────────────────────────────

    bool can_reserve(const Order& order, uint64_t worst_case_quote_cost = 0) const noexcept {
        if (order.quantity == 0) return false;
        const UserBalance bal = balance(order.user_id);

        if (order.side == Side::Sell) {
            return bal.base_available >= order.quantity;
        } else {
            uint64_t req_quote = 0;
            if (order.type == OrderType::Limit) {
                if (order.price <= 0) return false;
                // Check overflow: price * quantity
                uint64_t p = static_cast<uint64_t>(order.price);
                if (p > std::numeric_limits<uint64_t>::max() / order.quantity) return false;
                req_quote = p * order.quantity;
            } else {
                req_quote = worst_case_quote_cost;
            }
            return bal.quote_available >= req_quote;
        }
    }

    bool can_modify(OrderId id, Price new_price, Quantity new_qty) const noexcept {
        auto it = reservations_.find(id);
        if (it == reservations_.end()) return true;
        if (new_price <= 0 || new_qty == 0) return false;

        const auto& res = it->second;
        const UserBalance bal = balance(res.user_id);

        if (res.side == Side::Sell) {
            return (res.locked_remaining + bal.base_available) >= new_qty;
        } else {
            uint64_t p = static_cast<uint64_t>(new_price);
            if (p > std::numeric_limits<uint64_t>::max() / new_qty) return false;
            uint64_t new_req = p * new_qty;
            return (res.locked_remaining + bal.quote_available) >= new_req;
        }
    }

    // ── Order Lifecycle Event Consumers ──────────────────────────────────────

    void on_order_accepted(const Order& order, uint64_t event_seq, uint64_t worst_case_quote_cost = 0) {
        Asset asset = (order.side == Side::Buy) ? Asset::Quote : Asset::Base;
        uint64_t req = 0;
        if (order.side == Side::Sell) {
            req = order.quantity;
        } else if (order.type == OrderType::Limit) {
            req = static_cast<uint64_t>(order.price) * order.quantity;
        } else {
            req = worst_case_quote_cost;
        }

        if (req > 0) {
            record_entry(event_seq, order.user_id, AccountBucket::Available,
                         order.user_id, AccountBucket::Locked,
                         asset, req, order.id, LedgerOp::Reserve);
        }

        OrderReservation res{};
        res.user_id          = order.user_id;
        res.side             = order.side;
        res.is_market        = (order.type == OrderType::Market);
        res.limit_price      = order.price;
        res.remaining_qty    = order.quantity;
        res.locked_remaining = req;
        reservations_[order.id] = res;
    }

    // Settle a trade by consuming an EventFill
    void on_fill(const EventFill& ev) {
        auto taker_it = reservations_.find(ev.taker_id);
        auto maker_it = reservations_.find(ev.maker_id);
        if (taker_it == reservations_.end() || maker_it == reservations_.end()) {
            throw std::runtime_error("BalanceLedger::on_fill: missing order reservation");
        }

        OrderReservation& taker = taker_it->second;
        OrderReservation& maker = maker_it->second;

        OrderReservation& buyer  = (taker.side == Side::Buy) ? taker : maker;
        OrderReservation& seller = (taker.side == Side::Sell) ? taker : maker;
        OrderId buyer_id  = (taker.side == Side::Buy) ? ev.taker_id : ev.maker_id;
        OrderId seller_id = (taker.side == Side::Sell) ? ev.taker_id : ev.maker_id;

        const uint64_t base_amt  = ev.quantity;
        const uint64_t quote_amt = static_cast<uint64_t>(ev.price) * ev.quantity;

        // 1. Transfer Base: seller Locked -> buyer Available
        record_entry(ev.header.seq, seller.user_id, AccountBucket::Locked,
                     buyer.user_id, AccountBucket::Available,
                     Asset::Base, base_amt, seller_id, LedgerOp::SettleTrade);
        seller.locked_remaining -= base_amt;
        seller.remaining_qty    -= base_amt;

        // 2. Transfer Quote: buyer Locked -> seller Available
        record_entry(ev.header.seq, buyer.user_id, AccountBucket::Locked,
                     seller.user_id, AccountBucket::Available,
                     Asset::Quote, quote_amt, buyer_id, LedgerOp::SettleTrade);
        buyer.locked_remaining -= quote_amt;
        buyer.remaining_qty    -= base_amt;

        // 3. Price-improvement refund if buyer was a Limit order with limit_price > fill.price
        if (!buyer.is_market && buyer.limit_price > ev.price) {
            uint64_t refund = static_cast<uint64_t>(buyer.limit_price - ev.price) * ev.quantity;
            if (refund > 0 && buyer.locked_remaining >= refund) {
                record_entry(ev.header.seq, buyer.user_id, AccountBucket::Locked,
                             buyer.user_id, AccountBucket::Available,
                             Asset::Quote, refund, buyer_id, LedgerOp::PriceImprovementRefund);
                buyer.locked_remaining -= refund;
            }
        }

        if (taker.remaining_qty == 0) {
            // Release any residual market-order quote reserve
            if (taker.locked_remaining > 0) {
                Asset a = (taker.side == Side::Buy) ? Asset::Quote : Asset::Base;
                record_entry(ev.header.seq, taker.user_id, AccountBucket::Locked,
                             taker.user_id, AccountBucket::Available,
                             a, taker.locked_remaining, ev.taker_id, LedgerOp::Release);
                taker.locked_remaining = 0;
            }
            reservations_.erase(ev.taker_id);
        }
        if (maker.remaining_qty == 0) {
            if (maker.locked_remaining > 0) {
                Asset a = (maker.side == Side::Buy) ? Asset::Quote : Asset::Base;
                record_entry(ev.header.seq, maker.user_id, AccountBucket::Locked,
                             maker.user_id, AccountBucket::Available,
                             a, maker.locked_remaining, ev.maker_id, LedgerOp::Release);
                maker.locked_remaining = 0;
            }
            reservations_.erase(ev.maker_id);
        }
    }

    // Release remaining locked funds by consuming an EventOrderCancelled
    void on_cancel(const EventOrderCancelled& ev) {
        auto it = reservations_.find(ev.order_id);
        if (it == reservations_.end()) return;

        const auto& res = it->second;
        if (res.locked_remaining > 0) {
            Asset a = (res.side == Side::Buy) ? Asset::Quote : Asset::Base;
            record_entry(ev.header.seq, res.user_id, AccountBucket::Locked,
                         res.user_id, AccountBucket::Available,
                         a, res.locked_remaining, ev.order_id, LedgerOp::Release);
        }
        reservations_.erase(it);
    }

    void on_modify(OrderId id, Price new_price, Quantity new_qty, uint64_t event_seq) {
        auto it = reservations_.find(id);
        if (it == reservations_.end()) return;

        auto& res = it->second;
        Asset a = (res.side == Side::Buy) ? Asset::Quote : Asset::Base;
        uint64_t new_req = (res.side == Side::Buy)
            ? (static_cast<uint64_t>(new_price) * new_qty)
            : new_qty;

        if (new_req > res.locked_remaining) {
            uint64_t diff = new_req - res.locked_remaining;
            record_entry(event_seq, res.user_id, AccountBucket::Available,
                         res.user_id, AccountBucket::Locked,
                         a, diff, id, LedgerOp::Reserve);
        } else if (new_req < res.locked_remaining) {
            uint64_t diff = res.locked_remaining - new_req;
            record_entry(event_seq, res.user_id, AccountBucket::Locked,
                         res.user_id, AccountBucket::Available,
                         a, diff, id, LedgerOp::Release);
        }

        res.limit_price      = new_price;
        res.remaining_qty    = new_qty;
        res.locked_remaining = new_req;
    }

    // ── Queries & Audit ──────────────────────────────────────────────────────

    UserBalance balance(UserId user) const noexcept {
        auto it = balances_.find(user);
        return it == balances_.end() ? UserBalance{} : it->second;
    }

    const std::unordered_map<UserId, UserBalance>& all_balances() const noexcept { return balances_; }
    const std::vector<LedgerEntry>& entries() const noexcept { return entries_; }

    uint64_t net_deposited(Asset a) const noexcept {
        return a == Asset::Base ? net_deposited_base_ : net_deposited_quote_;
    }

    uint64_t total_available(Asset a) const noexcept {
        uint64_t sum = 0;
        for (const auto& [_, b] : balances_) sum += b.available(a);
        return sum;
    }

    uint64_t total_locked(Asset a) const noexcept {
        uint64_t sum = 0;
        for (const auto& [_, b] : balances_) sum += b.locked(a);
        return sum;
    }

    // Verifies:
    //  1. sum(available + locked) == net_deposited for Base & Quote
    //  2. sum(locked) == sum(active order reservations)
    //  3. Replaying the double-entry journal produces identical balances
    bool verify_conservation() const {
        if (total_available(Asset::Base) + total_locked(Asset::Base) != net_deposited_base_)
            return false;
        if (total_available(Asset::Quote) + total_locked(Asset::Quote) != net_deposited_quote_)
            return false;

        uint64_t res_base = 0, res_quote = 0;
        for (const auto& [_, r] : reservations_) {
            if (r.side == Side::Sell) res_base += r.locked_remaining;
            else                      res_quote += r.locked_remaining;
        }
        if (res_base != total_locked(Asset::Base) || res_quote != total_locked(Asset::Quote))
            return false;

        auto replayed = reconstruct_from_journal(entries_);
        if (replayed.balances_ != balances_) return false;
        if (replayed.net_deposited_base_ != net_deposited_base_) return false;
        if (replayed.net_deposited_quote_ != net_deposited_quote_) return false;
        return true;
    }

    static BalanceLedger reconstruct_from_journal(const std::vector<LedgerEntry>& journal) {
        BalanceLedger l;
        for (const auto& e : journal) {
            l.apply_entry(e);
            l.entries_.push_back(e);
        }
        l.next_seq_ = journal.empty() ? 1 : (journal.back().seq + 1);
        return l;
    }

private:
    struct OrderReservation {
        UserId   user_id{INVALID_USER_ID};
        Side     side{Side::Buy};
        bool     is_market{false};
        Price    limit_price{0};
        Quantity remaining_qty{0};
        uint64_t locked_remaining{0};
    };

    void record_entry(uint64_t event_seq,
                      UserId debit_user, AccountBucket debit_bucket,
                      UserId credit_user, AccountBucket credit_bucket,
                      Asset asset, uint64_t amount, OrderId order_id, LedgerOp op)
    {
        LedgerEntry e{};
        e.seq           = next_seq_++;
        e.event_seq     = event_seq;
        e.debit_user    = debit_user;
        e.debit_bucket  = debit_bucket;
        e.credit_user   = credit_user;
        e.credit_bucket = credit_bucket;
        e.asset         = asset;
        e.amount        = amount;
        e.order_id      = order_id;
        e.op            = op;
        apply_entry(e);
        entries_.push_back(e);
    }

    void apply_entry(const LedgerEntry& e) {
        if (e.debit_bucket == AccountBucket::External) {
            if (e.asset == Asset::Base) net_deposited_base_ += e.amount;
            else                        net_deposited_quote_ += e.amount;
        } else {
            UserBalance& db = balances_[e.debit_user];
            uint64_t& slot = bucket_ref(db, e.debit_bucket, e.asset);
            if (slot < e.amount) {
                throw std::runtime_error("BalanceLedger: negative balance on debit");
            }
            slot -= e.amount;
        }

        if (e.credit_bucket == AccountBucket::External) {
            if (e.asset == Asset::Base) net_deposited_base_ -= e.amount;
            else                        net_deposited_quote_ -= e.amount;
        } else {
            UserBalance& cb = balances_[e.credit_user];
            uint64_t& slot = bucket_ref(cb, e.credit_bucket, e.asset);
            slot += e.amount;
        }
    }

    static uint64_t& bucket_ref(UserBalance& b, AccountBucket bucket, Asset asset) {
        if (asset == Asset::Base) {
            return (bucket == AccountBucket::Available) ? b.base_available : b.base_locked;
        } else {
            return (bucket == AccountBucket::Available) ? b.quote_available : b.quote_locked;
        }
    }

    std::unordered_map<UserId, UserBalance>       balances_;
    std::unordered_map<OrderId, OrderReservation> reservations_;
    std::vector<LedgerEntry>                      entries_;
    uint64_t next_seq_{1};
    uint64_t net_deposited_base_{0};
    uint64_t net_deposited_quote_{0};
};

} // namespace orderbook
