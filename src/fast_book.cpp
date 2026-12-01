#include "orderbook/fast_book.hpp"

namespace orderbook {

std::optional<Price> FastOrderBook::best_bid() const {
    if (best_bid_price_ < MIN_PRICE) return std::nullopt;
    return best_bid_price_;
}

std::optional<Price> FastOrderBook::best_ask() const {
    if (best_ask_price_ > MAX_PRICE) return std::nullopt;
    return best_ask_price_;
}

void FastOrderBook::rest(Order order) {
    const Price p        = order.price;
    const Side  s        = order.side;
    const Quantity open_qty = order.open_quantity();

    OrderHandle h = pool_.allocate(std::move(order));

    if (s == Side::Buy) {
        bids_.push_back(p, h.index, pool_);
        bids_.qty(p) += open_qty;
        if (p > best_bid_price_) best_bid_price_ = p;
    } else {
        asks_.push_back(p, h.index, pool_);
        asks_.qty(p) += open_qty;
        if (p < best_ask_price_) best_ask_price_ = p;
    }
}

void FastOrderBook::update_best_bid_after_removal() noexcept {
    best_bid_price_ = bids_.next_active_down(best_bid_price_);
}

void FastOrderBook::update_best_ask_after_removal() noexcept {
    best_ask_price_ = asks_.next_active_up(best_ask_price_);
}

void FastOrderBook::match_into(Order& incoming, std::vector<Fill>& fills) {
    fills.clear();

    if (incoming.side == Side::Buy) {
        while (incoming.status != OrderStatus::Cancelled &&
               incoming.open_quantity() > 0 &&
               best_ask_price_ <= MAX_PRICE) {

            const Price level_price = best_ask_price_;

            if (incoming.type == OrderType::Limit &&
                level_price > incoming.price) break;

            uint32_t slot_idx = asks_.front_slot(level_price);
            while (incoming.status != OrderStatus::Cancelled &&
                   incoming.open_quantity() > 0 &&
                   slot_idx != INVALID_SLOT) {

                OrderSlot& slot  = pool_.slot(slot_idx);
                Order&     maker = slot.order;
                const uint32_t next_idx = slot.next;

                // Self-Trade Prevention (STP): Cancel Newest / Cancel Taker
                if (incoming.user_id != INVALID_USER_ID && maker.user_id == incoming.user_id) {
                    incoming.status = OrderStatus::Cancelled;
                    break;
                }

                const Quantity trade_qty = std::min(incoming.open_quantity(),
                                                    maker.open_quantity());

                fills.push_back({ incoming.id, maker.id, level_price, trade_qty });

                incoming.filled += trade_qty;
                maker.filled    += trade_qty;
                asks_.qty(level_price) -= trade_qty;

                if (incoming.open_quantity() == 0)
                    incoming.status = OrderStatus::Filled;
                else
                    incoming.status = OrderStatus::PartiallyFilled;

                if (maker.open_quantity() == 0) {
                    maker.status = OrderStatus::Filled;
                    asks_.unlink(level_price, slot_idx, pool_);
                    pool_.release(slot_idx);
                }

                slot_idx = next_idx;
            }

            if (asks_.empty(level_price)) {
                update_best_ask_after_removal();
            }
        }
    } else {
        while (incoming.status != OrderStatus::Cancelled &&
               incoming.open_quantity() > 0 &&
               best_bid_price_ >= MIN_PRICE) {

            const Price level_price = best_bid_price_;

            if (incoming.type == OrderType::Limit &&
                level_price < incoming.price) break;

            uint32_t slot_idx = bids_.front_slot(level_price);
            while (incoming.status != OrderStatus::Cancelled &&
                   incoming.open_quantity() > 0 &&
                   slot_idx != INVALID_SLOT) {

                OrderSlot& slot  = pool_.slot(slot_idx);
                Order&     maker = slot.order;
                const uint32_t next_idx = slot.next;

                // Self-Trade Prevention (STP): Cancel Newest / Cancel Taker
                if (incoming.user_id != INVALID_USER_ID && maker.user_id == incoming.user_id) {
                    incoming.status = OrderStatus::Cancelled;
                    break;
                }

                const Quantity trade_qty = std::min(incoming.open_quantity(),
                                                    maker.open_quantity());

                fills.push_back({ incoming.id, maker.id, level_price, trade_qty });

                incoming.filled += trade_qty;
                maker.filled    += trade_qty;
                bids_.qty(level_price) -= trade_qty;

                if (incoming.open_quantity() == 0)
                    incoming.status = OrderStatus::Filled;
                else
                    incoming.status = OrderStatus::PartiallyFilled;

                if (maker.open_quantity() == 0) {
                    maker.status = OrderStatus::Filled;
                    bids_.unlink(level_price, slot_idx, pool_);
                    pool_.release(slot_idx);
                }

                slot_idx = next_idx;
            }

            if (bids_.empty(level_price)) {
                update_best_bid_after_removal();
            }
        }
    }
}

bool FastOrderBook::can_fully_fill(const Order& incoming) const {
    Quantity needed = incoming.quantity;
    if (needed == 0) return true;

    if (incoming.side == Side::Buy) {
        Price p = best_ask_price_;
        while (p <= MAX_PRICE && needed > 0) {
            if (incoming.type == OrderType::Limit && p > incoming.price)
                break;

            uint32_t idx = asks_.front_slot(p);
            while (idx != INVALID_SLOT) {
                const OrderSlot& s = pool_.slot(idx);
                const Order& maker = s.order;
                if (incoming.user_id != INVALID_USER_ID && maker.user_id == incoming.user_id) {
                    return false;
                }
                Quantity avail = maker.open_quantity();
                if (avail >= needed) return true;
                needed -= avail;
                idx = s.next;
            }
            p = asks_.next_active_up(p + 1);
        }
    } else {
        Price p = best_bid_price_;
        while (p >= MIN_PRICE && needed > 0) {
            if (incoming.type == OrderType::Limit && p < incoming.price)
                break;

            uint32_t idx = bids_.front_slot(p);
            while (idx != INVALID_SLOT) {
                const OrderSlot& s = pool_.slot(idx);
                const Order& maker = s.order;
                if (incoming.user_id != INVALID_USER_ID && maker.user_id == incoming.user_id) {
                    return false;
                }
                Quantity avail = maker.open_quantity();
                if (avail >= needed) return true;
                needed -= avail;
                idx = s.next;
            }
            p = bids_.next_active_down(p - 1);
        }
    }
    return false;
}

void FastOrderBook::add_into(Order order, std::vector<Fill>& out_fills) {
    out_fills.clear();
    if (order.tif == TimeInForce::FOK) {
        if (!can_fully_fill(order)) {
            order.status = OrderStatus::Cancelled;
            return;
        }
    }

    match_into(order, out_fills);

    if (order.type == OrderType::Market || order.tif == TimeInForce::IOC || order.tif == TimeInForce::FOK) {
        if (order.open_quantity() > 0)
            order.status = OrderStatus::Cancelled;
        return;
    }

    if (order.status != OrderStatus::Cancelled && order.open_quantity() > 0)
        rest(std::move(order));
}

std::vector<Fill> FastOrderBook::add(Order order) {
    std::vector<Fill> fills;
    add_into(std::move(order), fills);
    return fills;
}

bool FastOrderBook::cancel(OrderId id) {
    OrderHandle h = pool_.find_handle(id);
    Order* o = pool_.get(h);
    if (!o || o->is_terminal()) return false;

    const Side     side      = o->side;
    const Price    price     = o->price;
    const Quantity remaining = o->open_quantity();

    o->status = OrderStatus::Cancelled;

    if (side == Side::Buy) {
        bids_.qty(price) -= remaining;
        bids_.unlink(price, h.index, pool_);
        if (price == best_bid_price_ && bids_.empty(price))
            update_best_bid_after_removal();
    } else {
        asks_.qty(price) -= remaining;
        asks_.unlink(price, h.index, pool_);
        if (price == best_ask_price_ && asks_.empty(price))
            update_best_ask_after_removal();
    }

    pool_.release(h.index);
    return true;
}

void FastOrderBook::modify_into(OrderId id, Price new_price, Quantity new_qty, Timestamp ts, std::vector<Fill>& out_fills) {
    out_fills.clear();
    OrderHandle h = pool_.find_handle(id);
    Order* o = pool_.get(h);
    if (!o || o->is_terminal()) return;

    const Side     side      = o->side;
    const Price    old_price = o->price;
    const Quantity old_open  = o->open_quantity();

    // Priority-retaining case: same price and reduced quantity
    if (new_price == old_price && new_qty <= old_open) {
        Quantity reduce_by = old_open - new_qty;
        o->quantity -= reduce_by;
        if (side == Side::Buy)
            bids_.qty(old_price) -= reduce_by;
        else
            asks_.qty(old_price) -= reduce_by;
        return;
    }

    // Priority-losing case: unlink in O(1), release, re-add
    Order updated = *o;

    if (side == Side::Buy) {
        bids_.qty(old_price) -= old_open;
        bids_.unlink(old_price, h.index, pool_);
        if (old_price == best_bid_price_ && bids_.empty(old_price))
            update_best_bid_after_removal();
    } else {
        asks_.qty(old_price) -= old_open;
        asks_.unlink(old_price, h.index, pool_);
        if (old_price == best_ask_price_ && asks_.empty(old_price))
            update_best_ask_after_removal();
    }

    pool_.release(h.index);

    updated.price     = new_price;
    updated.quantity  = new_qty;
    updated.filled    = 0;
    updated.timestamp = ts;
    updated.status    = OrderStatus::Accepted;

    add_into(std::move(updated), out_fills);
}

std::vector<Fill> FastOrderBook::modify(OrderId id, Price new_price, Quantity new_qty, Timestamp ts) {
    std::vector<Fill> fills;
    modify_into(id, new_price, new_qty, ts, fills);
    return fills;
}

} // namespace orderbook
