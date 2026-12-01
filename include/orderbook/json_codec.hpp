#pragma once

// ────────────────────────────────────────────────────────────────────────────
// json_codec.hpp  —  JSON serialization / deserialization for the gateway
//
// DESIGN
// ------
// This layer sits strictly BETWEEN the network and the engine.  It converts:
//   • Inbound JSON text → validated engine Commands / subscriptions
//   • Outbound engine Events → JSON text per the wire_protocol.md spec
//
// The codec has NO dependencies on the network layer (no Boost headers).
// It depends only on nlohmann::json and the orderbook domain types.
//
// PRIVATE vs PUBLIC BOUNDARY
// --------------------------
// Encoder functions for public market data channels (encode_trade,
// encode_bbo, encode_depth_*) produce messages with NO user_id or
// order_id fields — enforced by only accepting PublicTrade/BBO/L2*
// types, which are already sanitized structs (see market_data.hpp).
//
// SEQUENCE NUMBERS
// ----------------
// The codec is stateless with respect to sequencing.  Callers pass
// the seq number directly.  The gateway owns and advances the counter.
// ────────────────────────────────────────────────────────────────────────────

#include "orderbook/engine.hpp"
#include "orderbook/market_data.hpp"
#include "orderbook/types.hpp"

#include <nlohmann/json.hpp>

#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace orderbook {
namespace codec {

using json = nlohmann::json;

// ── Inbound request types ─────────────────────────────────────────────────────

struct PlaceOrderReq {
    std::string     req_id;
    UserId          user_id{INVALID_USER_ID};
    ClientOrderId   client_order_id{INVALID_CLIENT_ORDER_ID};
    Side            side{Side::Buy};
    OrderType       order_type{OrderType::Limit};
    TimeInForce     tif{TimeInForce::GTC};
    Price           price{0};
    Quantity        quantity{0};
};

struct CancelOrderReq {
    std::string     req_id;
    UserId          user_id{INVALID_USER_ID};
    // exactly one of order_id or client_order_id will be valid
    std::optional<OrderId>       order_id{};
    std::optional<ClientOrderId> client_order_id{};
};

struct ModifyOrderReq {
    std::string                  req_id;
    UserId                       user_id{INVALID_USER_ID};
    std::optional<OrderId>       order_id{};
    std::optional<ClientOrderId> client_order_id{};
    Price                        new_price{0};
    Quantity                     new_quantity{0};
};

struct SubscribeReq {
    std::string              req_id;
    std::vector<std::string> channels;
};

struct GetSnapshotReq {
    std::string req_id;
    std::string channel;
};

struct ParseError {
    std::string req_id;    // may be empty if envelope itself was malformed
    std::string code;
    std::string message;
};

using InboundMessage = std::variant<
    PlaceOrderReq,
    CancelOrderReq,
    ModifyOrderReq,
    SubscribeReq,
    GetSnapshotReq,
    ParseError
>;

// ── JSON helpers ─────────────────────────────────────────────────────────────

inline std::string side_str(Side s) {
    return s == Side::Buy ? "buy" : "sell";
}

inline std::string order_type_str(OrderType t) {
    return t == OrderType::Limit ? "limit" : "market";
}

inline std::string time_in_force_str(TimeInForce t) {
    switch (t) {
        case TimeInForce::GTC: return "gtc";
        case TimeInForce::IOC: return "ioc";
        case TimeInForce::FOK: return "fok";
    }
    return "gtc";
}

inline std::string reject_code(RejectReason r) {
    switch (r) {
        case RejectReason::InvalidPrice:           return "INVALID_PRICE";
        case RejectReason::InvalidQuantity:        return "INVALID_QUANTITY";
        case RejectReason::DuplicateOrderId:       return "DUPLICATE_ORDER_ID";
        case RejectReason::DuplicateClientOrderId: return "DUPLICATE_CLIENT_ORDER_ID";
        case RejectReason::UnknownOrder:           return "UNKNOWN_ORDER";
        case RejectReason::Unauthorized:           return "UNAUTHORIZED";
        case RejectReason::InvalidSide:            return "INVALID_SIDE";
        case RejectReason::InvalidType:            return "INVALID_ORDER_TYPE";
        case RejectReason::InvalidTimeInForce:     return "INVALID_TIME_IN_FORCE";
        case RejectReason::InsufficientFunds:      return "INSUFFICIENT_FUNDS";
        default:                                   return "UNKNOWN";
    }
}

inline std::string reject_msg(RejectReason r) {
    switch (r) {
        case RejectReason::InvalidPrice:           return "Limit price must be strictly positive";
        case RejectReason::InvalidQuantity:        return "Quantity must be > 0";
        case RejectReason::DuplicateOrderId:       return "Order ID already in use";
        case RejectReason::DuplicateClientOrderId: return "Client order ID already in use";
        case RejectReason::UnknownOrder:           return "Order ID not found or already terminal";
        case RejectReason::Unauthorized:           return "User ID does not own this order";
        case RejectReason::InvalidSide:            return "Side must be 'buy' or 'sell'";
        case RejectReason::InvalidType:            return "Order type must be 'limit' or 'market'";
        case RejectReason::InvalidTimeInForce:     return "Time-in-force must be 'gtc', 'ioc', or 'fok'";
        case RejectReason::InsufficientFunds:      return "Insufficient available balance for order";
        case RejectReason::InvalidTimeInForce:     return "Time in force must be 'gtc', 'ioc', or 'fok'";
        default:                                   return "Unknown error";
    }
}

// ── Inbound decoder ──────────────────────────────────────────────────────────

inline InboundMessage decode(std::string_view text) {
    std::string req_id;
    try {
        auto j = json::parse(text);

        req_id = j.value("req_id", "");
        std::string type = j.at("type").get<std::string>();

        // ── place_order ──────────────────────────────────────────────────────
        if (type == "place_order") {
            const auto& p = j.at("payload");
            PlaceOrderReq req;
            req.req_id = req_id;
            req.user_id         = p.at("user_id").get<UserId>();
            req.client_order_id = p.at("client_order_id").get<ClientOrderId>();

            std::string side_s = p.at("side").get<std::string>();
            if      (side_s == "buy")  req.side = Side::Buy;
            else if (side_s == "sell") req.side = Side::Sell;
            else return ParseError{req_id, "INVALID_SIDE", "Side must be 'buy' or 'sell'"};

            std::string ot = p.at("order_type").get<std::string>();
            if      (ot == "limit")  req.order_type = OrderType::Limit;
            else if (ot == "market") req.order_type = OrderType::Market;
            else return ParseError{req_id, "INVALID_ORDER_TYPE", "Order type must be 'limit' or 'market'"};

            if (p.contains("time_in_force")) {
                std::string tif_s = p.at("time_in_force").get<std::string>();
                if      (tif_s == "gtc" || tif_s == "GTC") req.tif = TimeInForce::GTC;
                else if (tif_s == "ioc" || tif_s == "IOC") req.tif = TimeInForce::IOC;
                else if (tif_s == "fok" || tif_s == "FOK") req.tif = TimeInForce::FOK;
                else return ParseError{req_id, "INVALID_TIME_IN_FORCE", "time_in_force must be 'gtc', 'ioc', or 'fok'"};
            } else if (p.contains("tif")) {
                std::string tif_s = p.at("tif").get<std::string>();
                if      (tif_s == "gtc" || tif_s == "GTC") req.tif = TimeInForce::GTC;
                else if (tif_s == "ioc" || tif_s == "IOC") req.tif = TimeInForce::IOC;
                else if (tif_s == "fok" || tif_s == "FOK") req.tif = TimeInForce::FOK;
                else return ParseError{req_id, "INVALID_TIME_IN_FORCE", "time_in_force must be 'gtc', 'ioc', or 'fok'"};
            }

            req.price    = p.value("price", Price{0});
            req.quantity = p.at("quantity").get<Quantity>();
            return req;
        }

        // ── cancel_order ─────────────────────────────────────────────────────
        if (type == "cancel_order") {
            const auto& p = j.at("payload");
            CancelOrderReq req;
            req.req_id  = req_id;
            req.user_id = p.at("user_id").get<UserId>();

            if (p.contains("order_id"))
                req.order_id = p["order_id"].get<OrderId>();
            else if (p.contains("client_order_id"))
                req.client_order_id = p["client_order_id"].get<ClientOrderId>();
            else
                return ParseError{req_id, "MALFORMED_JSON", "cancel_order requires order_id or client_order_id"};

            return req;
        }

        // ── modify_order ─────────────────────────────────────────────────────
        if (type == "modify_order") {
            const auto& p = j.at("payload");
            ModifyOrderReq req;
            req.req_id  = req_id;
            req.user_id = p.at("user_id").get<UserId>();

            if (p.contains("order_id"))
                req.order_id = p["order_id"].get<OrderId>();
            else if (p.contains("client_order_id"))
                req.client_order_id = p["client_order_id"].get<ClientOrderId>();
            else
                return ParseError{req_id, "MALFORMED_JSON", "modify_order requires order_id or client_order_id"};

            if (p.contains("new_price"))
                req.new_price = p["new_price"].get<Price>();
            else if (p.contains("price"))
                req.new_price = p["price"].get<Price>();
            else
                return ParseError{req_id, "MALFORMED_JSON", "modify_order requires new_price or price"};

            if (p.contains("new_quantity"))
                req.new_quantity = p["new_quantity"].get<Quantity>();
            else if (p.contains("quantity"))
                req.new_quantity = p["quantity"].get<Quantity>();
            else
                return ParseError{req_id, "MALFORMED_JSON", "modify_order requires new_quantity or quantity"};
            return req;
        }

        // ── subscribe ────────────────────────────────────────────────────────
        if (type == "subscribe") {
            SubscribeReq req;
            req.req_id   = req_id;
            req.channels = j.at("payload").at("channels").get<std::vector<std::string>>();
            return req;
        }

        // ── get_snapshot ─────────────────────────────────────────────────────
        if (type == "get_snapshot") {
            GetSnapshotReq req;
            req.req_id  = req_id;
            req.channel = j.at("payload").at("channel").get<std::string>();
            return req;
        }

        return ParseError{req_id, "MALFORMED_JSON", "Unknown message type: " + type};

    } catch (const json::exception& ex) {
        return ParseError{req_id, "MALFORMED_JSON", ex.what()};
    } catch (const std::exception& ex) {
        return ParseError{req_id, "MALFORMED_JSON", ex.what()};
    }
}

// ── Fast Zero-DOM Outbound JSON Writer (Task 8.4) ───────────────────────────
// Avoids nlohmann::json DOM tree heap allocations on every outbound message.
namespace detail {

struct JsonWriter {
    std::string buf;

    explicit JsonWriter(size_t reserve_bytes = 256) {
        buf.reserve(reserve_bytes);
    }

    void raw(std::string_view sv) { buf.append(sv); }

    void str(std::string_view sv) {
        buf.push_back('"');
        for (char c : sv) {
            if (c == '"' || c == '\\') {
                buf.push_back('\\');
                buf.push_back(c);
            } else if (static_cast<unsigned char>(c) < 0x20) {
                // Escape control characters minimally
                buf.append("\\u00");
                static constexpr char hex[] = "0123456789abcdef";
                buf.push_back(hex[(static_cast<unsigned char>(c) >> 4) & 0xF]);
                buf.push_back(hex[static_cast<unsigned char>(c) & 0xF]);
            } else {
                buf.push_back(c);
            }
        }
        buf.push_back('"');
    }

    void u64(uint64_t v) {
        char tmp[24];
        auto [ptr, ec] = std::to_chars(tmp, tmp + sizeof(tmp), v);
        buf.append(tmp, static_cast<size_t>(ptr - tmp));
    }

    void i64(int64_t v) {
        char tmp[24];
        auto [ptr, ec] = std::to_chars(tmp, tmp + sizeof(tmp), v);
        buf.append(tmp, static_cast<size_t>(ptr - tmp));
    }

    void dbl(double v) {
        char tmp[32];
        auto [ptr, ec] = std::to_chars(tmp, tmp + sizeof(tmp), v);
        buf.append(tmp, static_cast<size_t>(ptr - tmp));
    }
};

} // namespace detail

// ── Outbound encoders (private execution reports) ─────────────────────────────

inline std::string encode_parse_error(const ParseError& e) {
    detail::JsonWriter w(192);
    w.raw("{\"type\":\"error\",\"channel\":\"system\",\"status\":\"error\",\"error\":{\"code\":");
    w.str(e.code);
    w.raw(",\"message\":");
    w.str(e.message);
    w.raw("}");
    if (!e.req_id.empty()) {
        w.raw(",\"req_id\":");
        w.str(e.req_id);
    }
    w.raw("}");
    return std::move(w.buf);
}

// Called after engine emits OrderAccepted event.
// We need the original PlaceOrderReq to echo back user & client order id.
inline std::string encode_order_accepted(
    const std::string& req_id,
    const EventOrderAccepted& ev,
    const PlaceOrderReq& req,
    uint64_t seq)
{
    detail::JsonWriter w(320);
    w.raw("{\"req_id\":"); w.str(req_id);
    w.raw(",\"type\":\"order_accepted\",\"channel\":\"private.orders\",\"seq\":"); w.u64(seq);
    w.raw(",\"timestamp\":"); w.u64(ev.header.engine_time);
    w.raw(",\"status\":\"ok\",\"payload\":{\"order_id\":"); w.u64(ev.order_id);
    w.raw(",\"client_order_id\":"); w.u64(req.client_order_id);
    w.raw(",\"user_id\":"); w.u64(req.user_id);
    w.raw(",\"side\":\""); w.raw(side_str(ev.side));
    w.raw("\",\"order_type\":\""); w.raw(order_type_str(ev.order_type));
    w.raw("\",\"time_in_force\":\""); w.raw(time_in_force_str(ev.tif));
    w.raw("\",\"price\":"); w.i64(req.price);
    w.raw(",\"quantity\":"); w.u64(req.quantity);
    w.raw(",\"status\":\"accepted\"}}");
    return std::move(w.buf);
}

inline std::string encode_order_rejected(
    const std::string& req_id,
    const EventOrderRejected& ev,
    const PlaceOrderReq& req,
    uint64_t seq)
{
    detail::JsonWriter w(288);
    w.raw("{\"req_id\":"); w.str(req_id);
    w.raw(",\"type\":\"order_rejected\",\"channel\":\"private.orders\",\"seq\":"); w.u64(seq);
    w.raw(",\"timestamp\":"); w.u64(ev.header.engine_time);
    w.raw(",\"status\":\"error\",\"error\":{\"code\":\""); w.raw(reject_code(ev.reason));
    w.raw("\",\"message\":"); w.str(reject_msg(ev.reason));
    w.raw("},\"payload\":{\"client_order_id\":"); w.u64(req.client_order_id);
    w.raw(",\"user_id\":"); w.u64(req.user_id);
    w.raw("}}");
    return std::move(w.buf);
}

// Per-fill execution report for the TAKER (the submitting user).
inline std::string encode_execution_taker(
    const std::string& req_id,
    const EventFill& ev,
    const PlaceOrderReq& req,
    Quantity remaining_qty,
    bool fully_filled,
    uint64_t seq)
{
    detail::JsonWriter w(320);
    w.raw("{\"req_id\":"); w.str(req_id);
    w.raw(",\"type\":\"execution\",\"channel\":\"private.fills\",\"seq\":"); w.u64(seq);
    w.raw(",\"timestamp\":"); w.u64(ev.header.engine_time);
    w.raw(",\"status\":\"ok\",\"payload\":{\"order_id\":"); w.u64(ev.taker_id);
    w.raw(",\"client_order_id\":"); w.u64(req.client_order_id);
    w.raw(",\"user_id\":"); w.u64(req.user_id);
    w.raw(",\"side\":\""); w.raw(side_str(req.side));
    w.raw("\",\"role\":\"taker\",\"match_price\":"); w.i64(ev.price);
    w.raw(",\"filled_qty\":"); w.u64(ev.quantity);
    w.raw(",\"remaining_qty\":"); w.u64(remaining_qty);
    w.raw(",\"order_status\":\""); w.raw(fully_filled ? "filled" : "partially_filled");
    w.raw("\"}}");
    return std::move(w.buf);
}

inline std::string encode_order_cancelled(
    const std::string& req_id,
    const EventOrderCancelled& ev,
    UserId user_id,
    ClientOrderId clord_id,
    uint64_t seq)
{
    detail::JsonWriter w(256);
    w.raw("{\"req_id\":"); w.str(req_id);
    w.raw(",\"type\":\"order_cancelled\",\"channel\":\"private.orders\",\"seq\":"); w.u64(seq);
    w.raw(",\"timestamp\":"); w.u64(ev.header.engine_time);
    w.raw(",\"status\":\"ok\",\"payload\":{\"order_id\":"); w.u64(ev.order_id);
    w.raw(",\"client_order_id\":"); w.u64(clord_id);
    w.raw(",\"user_id\":"); w.u64(user_id);
    w.raw(",\"remaining_qty\":"); w.u64(ev.remaining_qty);
    w.raw(",\"status\":\"cancelled\"}}");
    return std::move(w.buf);
}

inline std::string encode_order_modified(
    const std::string& req_id,
    const EventOrderModified& ev,
    UserId user_id,
    ClientOrderId clord_id,
    uint64_t seq)
{
    detail::JsonWriter w(288);
    w.raw("{\"req_id\":"); w.str(req_id);
    w.raw(",\"type\":\"order_modified\",\"channel\":\"private.orders\",\"seq\":"); w.u64(seq);
    w.raw(",\"timestamp\":"); w.u64(ev.header.engine_time);
    w.raw(",\"status\":\"ok\",\"payload\":{\"order_id\":"); w.u64(ev.order_id);
    w.raw(",\"client_order_id\":"); w.u64(clord_id);
    w.raw(",\"user_id\":"); w.u64(user_id);
    w.raw(",\"side\":\""); w.raw(side_str(ev.side));
    w.raw("\",\"new_price\":"); w.i64(ev.new_price);
    w.raw(",\"new_quantity\":"); w.u64(ev.new_quantity);
    w.raw(",\"status\":\"modified\"}}");
    return std::move(w.buf);
}

inline std::string encode_cancel_rejected(
    const std::string& req_id,
    const EventCancelRejected& ev,
    uint64_t seq)
{
    detail::JsonWriter w(224);
    w.raw("{\"req_id\":"); w.str(req_id);
    w.raw(",\"type\":\"cancel_rejected\",\"channel\":\"private.orders\",\"seq\":"); w.u64(seq);
    w.raw(",\"timestamp\":"); w.u64(ev.header.engine_time);
    w.raw(",\"status\":\"error\",\"error\":{\"code\":\""); w.raw(reject_code(ev.reason));
    w.raw("\",\"message\":"); w.str(reject_msg(ev.reason));
    w.raw("}}");
    return std::move(w.buf);
}

// ── Outbound encoders (public market data) ────────────────────────────────────
// These functions accept ONLY sanitized public types — no user/order IDs leak.

inline std::string encode_trade(const PublicTrade& t) {
    detail::JsonWriter w(192);
    w.raw("{\"type\":\"trade\",\"channel\":\"public.trades\",\"seq\":"); w.u64(t.seq);
    w.raw(",\"timestamp\":"); w.u64(t.timestamp);
    w.raw(",\"status\":\"ok\",\"payload\":{\"price\":"); w.i64(t.price);
    w.raw(",\"quantity\":"); w.u64(t.quantity);
    w.raw(",\"aggressor_side\":\""); w.raw(side_str(t.aggressor_side));
    w.raw("\"}}");
    return std::move(w.buf);
}

inline std::string encode_bbo(const BBO& b) {
    detail::JsonWriter w(224);
    w.raw("{\"type\":\"bbo\",\"channel\":\"public.bbo\",\"seq\":"); w.u64(b.seq);
    w.raw(",\"status\":\"ok\",\"payload\":{\"bid_price\":");
    if (b.has_bid()) { w.i64(*b.bid_price); } else { w.raw("null"); }
    w.raw(",\"bid_qty\":"); w.u64(b.has_bid() ? b.bid_qty : 0);
    w.raw(",\"ask_price\":");
    if (b.has_ask()) { w.i64(*b.ask_price); } else { w.raw("null"); }
    w.raw(",\"ask_qty\":"); w.u64(b.has_ask() ? b.ask_qty : 0);
    w.raw(",\"spread\":");
    if (auto sp = b.spread()) { w.i64(*sp); } else { w.raw("null"); }
    w.raw(",\"mid_price\":");
    if (auto mp = b.mid_price()) { w.dbl(*mp); } else { w.raw("null"); }
    w.raw("}}");
    return std::move(w.buf);
}

inline std::string encode_depth_snapshot(const L2Snapshot& snap, const std::string& req_id = "") {
    json bids = json::array();
    json asks = json::array();
    for (const auto& lvl : snap.bids) bids.push_back({{"price", lvl.price}, {"qty", lvl.qty}});
    for (const auto& lvl : snap.asks) asks.push_back({{"price", lvl.price}, {"qty", lvl.qty}});

    json j = {
        {"type",    "depth_snapshot"},
        {"channel", "public.depth_l2"},
        {"seq",     snap.seq},
        {"status",  "ok"},
        {"payload", {{"bids", bids}, {"asks", asks}}}
    };
    if (!req_id.empty()) j["req_id"] = req_id;
    return j.dump();
}

inline std::string encode_depth_update(const L2Delta& d) {
    detail::JsonWriter w(192);
    w.raw("{\"type\":\"depth_update\",\"channel\":\"public.depth_l2\",\"seq\":"); w.u64(d.seq);
    w.raw(",\"prev_seq\":"); w.u64(d.prev_seq);
    w.raw(",\"status\":\"ok\",\"payload\":{\"side\":\""); w.raw(side_str(d.side));
    w.raw("\",\"price\":"); w.i64(d.price);
    w.raw(",\"new_qty\":"); w.u64(d.new_qty);
    w.raw("}}");
    return std::move(w.buf);
}

} // namespace codec
} // namespace orderbook
