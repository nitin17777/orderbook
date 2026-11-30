#pragma once

// ────────────────────────────────────────────────────────────────────────────
// market_simulator.hpp — Realistic Workload Generator & Market Microstructure
//
// DESIGN & ARCHITECTURE
// ---------------------
// Micro-benchmarks with synthetic sequential orders alone cannot measure
// realistic cache behavior, branch prediction under queue churn, or lock-free
// contention. Realistic market order flow requires:
//
// 1. Moving Mid-Price Dynamics:
//    Asset price follows a discrete random walk with mean-reversion, simulating
//    macro price discovery and drift over time.
//
// 2. Market Maker (Liquidity Provider) Behavior:
//    Maintains two-sided quotes (bids below mid, asks above mid) across multiple
//    price levels. As the mid moves, stale quotes are cancelled or modified to
//    track the new spread, producing high cancel/replace ratios characteristic
//    of electronic exchanges (90%+ quote-to-trade ratio).
//
// 3. Noise Taker (Liquidity Consumer) Behavior:
//    Aggressive market orders and crossing limit orders that sweep resting
//    liquidity, trigger matches, and generate trade executions.
//
// 4. Power-Law Order Size Distribution:
//    Financial trade volumes follow heavy-tailed / Pareto / log-normal
//    distributions: majority small retail lots, interspersed with medium orders
//    and occasional large institutional block sweeps.
//
// 5. Arrival Burstiness:
//    Order arrival is non-stationary: periods of normal activity punctuated
//    by micro-burst clusters (e.g. news arrival, economic data releases).
//
// 6. Named, Reproducible Profiles:
//    All random distributions are strictly seeded and parameterized via
//    named profiles (Balanced, MarketMakerHeavy, AggressiveTaker, BurstStress,
//    DeepBook) guaranteeing 100% deterministic reproducibility across runs.
// ────────────────────────────────────────────────────────────────────────────

#include "orderbook/book.hpp"
#include "orderbook/command.hpp"
#include "orderbook/engine.hpp"
#include "orderbook/fast_book.hpp"
#include "orderbook/order.hpp"
#include "orderbook/types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace orderbook {

// ── Command Kinds ────────────────────────────────────────────────────────────
enum class SimCommandKind : uint8_t {
    LimitOrder,
    MarketOrder,
    CancelOrder,
    ModifyOrder
};

enum class AgentRole : uint8_t {
    MarketMaker,
    NoiseTaker,
    Institutional
};

// ── Simulated Command ────────────────────────────────────────────────────────
struct SimCommand {
    SimCommandKind kind{SimCommandKind::LimitOrder};
    AgentRole      role{AgentRole::NoiseTaker};
    OrderId        id{0};
    UserId         user_id{0};
    ClientOrderId  client_order_id{0};
    Side           side{Side::Buy};
    OrderType      order_type{OrderType::Limit};
    Price          price{0};
    Quantity       quantity{0};
    Timestamp      timestamp{0};
    TimeInForce    tif{TimeInForce::GTC};

    // Convert to Engine/Book Order
    Order to_order() const {
        Order o{};
        o.id              = id;
        o.user_id         = user_id;
        o.client_order_id = client_order_id;
        o.side            = side;
        o.type            = order_type;
        o.status          = OrderStatus::Accepted;
        o.price           = price;
        o.quantity        = quantity;
        o.filled          = 0;
        o.timestamp       = timestamp;
        o.tif             = tif;
        return o;
    }

    // Convert to WAL Command
    Command to_command() const {
        if (kind == SimCommandKind::LimitOrder || kind == SimCommandKind::MarketOrder) {
            return Command::add(to_order());
        } else if (kind == SimCommandKind::CancelOrder) {
            return Command::cancel(id);
        } else {
            return Command::modify(id, price, quantity, timestamp);
        }
    }

    // Convert to WebSocket Gateway JSON message
    std::string to_gateway_json(const std::string& req_id_prefix = "req") const {
        std::ostringstream ss;
        std::string rid = req_id_prefix + "-" + std::to_string(id);

        if (kind == SimCommandKind::LimitOrder || kind == SimCommandKind::MarketOrder) {
            std::string side_str = (side == Side::Buy) ? "buy" : "sell";
            std::string type_str = (order_type == OrderType::Limit) ? "limit" : "market";
            std::string tif_str  = (tif == TimeInForce::IOC) ? "ioc" : (tif == TimeInForce::FOK ? "fok" : "gtc");

            ss << "{\"req_id\":\"" << rid << "\",\"type\":\"place_order\",\"payload\":{"
               << "\"user_id\":" << user_id << ","
               << "\"client_order_id\":" << client_order_id << ","
               << "\"side\":\"" << side_str << "\","
               << "\"order_type\":\"" << type_str << "\","
               << "\"price\":" << price << ","
               << "\"quantity\":" << quantity << ","
               << "\"tif\":\"" << tif_str << "\"}}";
        } else if (kind == SimCommandKind::CancelOrder) {
            ss << "{\"req_id\":\"" << rid << "\",\"type\":\"cancel_order\",\"payload\":{"
               << "\"user_id\":" << user_id << ","
               << "\"order_id\":" << id << "}}";
        } else {
            ss << "{\"req_id\":\"" << rid << "\",\"type\":\"modify_order\",\"payload\":{"
               << "\"user_id\":" << user_id << ","
               << "\"order_id\":" << id << ","
               << "\"price\":" << price << ","
               << "\"quantity\":" << quantity << "}}";
        }
        return ss.str();
    }
};

// ── Workload Profile Configuration ───────────────────────────────────────────
struct WorkloadProfile {
    std::string name{"Balanced"};

    // Operation mix proportions (relative weights)
    double weight_limit{50.0};
    double weight_market{15.0};
    double weight_cancel{25.0};
    double weight_modify{10.0};

    // Agent mix
    double mm_ratio{0.65};    // 65% market maker quotes/cancels, 35% taker aggressive flow

    // Price dynamics
    Price  initial_mid{5000};  // e.g. $50.00 in cents (centered within [1, 10000])
    double mid_volatility{1.5}; // std dev of mid price step
    double mean_reversion{0.02}; // mean reversion rate to initial mid
    Price  min_half_spread{1};
    Price  max_half_spread{5};
    size_t book_depth_levels{10}; // number of resting quote levels maintained
    double level_decay{0.85};     // probability decay for orders deeper in the book

    // Order size distribution (Power-law / Log-normal modeling)
    Quantity min_size{1};
    Quantity max_size{500};
    double   size_log_mean{2.0};  // exp(2.0) ~= 7.4 shares median
    double   size_log_sigma{1.1}; // heavy tail

    // Burstiness parameters
    double burst_probability{0.05}; // 5% chance of burst arrival phase
    size_t burst_min_len{10};
    size_t burst_max_len{40};

    // ── Named Standard Presets ───────────────────────────────────────────────

    // 1. Balanced Profile: Standard exchange trading session
    static WorkloadProfile balanced() {
        WorkloadProfile p;
        p.name = "Balanced";
        p.weight_limit  = 50.0;
        p.weight_market = 15.0;
        p.weight_cancel = 25.0;
        p.weight_modify = 10.0;
        p.mm_ratio      = 0.60;
        return p;
    }

    // 2. Market Maker Heavy: Ultra-high quote churn and cancellation (HFT style)
    static WorkloadProfile market_maker_heavy() {
        WorkloadProfile p;
        p.name = "MarketMakerHeavy";
        p.weight_limit  = 40.0;
        p.weight_market = 5.0;
        p.weight_cancel = 45.0;
        p.weight_modify = 10.0;
        p.mm_ratio      = 0.85;
        p.min_half_spread = 1;
        p.max_half_spread = 3;
        p.book_depth_levels = 15;
        return p;
    }

    // 3. Aggressive Taker: Heavy crossing flow, market sweeps, high fill rates
    static WorkloadProfile aggressive_taker() {
        WorkloadProfile p;
        p.name = "AggressiveTaker";
        p.weight_limit  = 35.0;
        p.weight_market = 40.0;
        p.weight_cancel = 15.0;
        p.weight_modify = 10.0;
        p.mm_ratio      = 0.40;
        p.min_size      = 5;
        p.max_size      = 1000;
        p.size_log_mean = 3.0; // larger aggressive lots
        return p;
    }

    // 4. Burst Stress: Clustered order arrivals simulating volatility spikes
    static WorkloadProfile burst_stress() {
        WorkloadProfile p;
        p.name = "BurstStress";
        p.weight_limit  = 45.0;
        p.weight_market = 30.0;
        p.weight_cancel = 15.0;
        p.weight_modify = 10.0;
        p.burst_probability = 0.20; // 20% burst chance
        p.burst_min_len = 25;
        p.burst_max_len = 80;
        p.mid_volatility = 4.0;
        return p;
    }

    // 5. Deep Book: Wide price distribution, deep levels, large resting queues
    static WorkloadProfile deep_book() {
        WorkloadProfile p;
        p.name = "DeepBook";
        p.weight_limit  = 65.0;
        p.weight_market = 10.0;
        p.weight_cancel = 15.0;
        p.weight_modify = 10.0;
        p.book_depth_levels = 30;
        p.max_half_spread   = 20;
        p.level_decay       = 0.95; // deep levels stay populated
        p.min_size          = 10;
        p.max_size          = 2000;
        return p;
    }

    static WorkloadProfile from_name(const std::string& name) {
        if (name == "MarketMakerHeavy") return market_maker_heavy();
        if (name == "AggressiveTaker")  return aggressive_taker();
        if (name == "BurstStress")      return burst_stress();
        if (name == "DeepBook")         return deep_book();
        return balanced();
    }
};

// ── Market Simulator ─────────────────────────────────────────────────────────
class MarketSimulator {
public:
    explicit MarketSimulator(uint64_t seed = 42,
                             WorkloadProfile profile = WorkloadProfile::balanced())
        : seed_(seed)
        , profile_(std::move(profile))
        , rng_(seed)
        , current_mid_(static_cast<double>(profile_.initial_mid))
    {
        init_distributions();
    }

    // Reset simulator state and reseed PRNG
    void reset(uint64_t seed) {
        seed_ = seed;
        rng_.seed(seed);
        current_mid_ = static_cast<double>(profile_.initial_mid);
        next_order_id_ = 1;
        current_timestamp_ = 0;
        in_burst_ = false;
        burst_remaining_ = 0;
        mm_resting_orders_.clear();
        taker_resting_orders_.clear();
        init_distributions();
    }

    // Generate the next single deterministic command
    SimCommand next() {
        ++current_timestamp_;
        update_mid_price();
        handle_burst_state();

        // Decide agent role: Market Maker vs Noise Taker
        std::bernoulli_distribution role_dist(profile_.mm_ratio);
        bool is_mm = role_dist(rng_);

        if (is_mm) {
            return generate_market_maker_op();
        } else {
            return generate_noise_taker_op();
        }
    }

    // Generate a vector batch of N commands
    std::vector<SimCommand> generate(size_t count) {
        std::vector<SimCommand> commands;
        commands.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            commands.push_back(next());
        }
        return commands;
    }

    // Drive an Engine in-process directly with N operations
    void run(Engine& engine, size_t count) {
        for (size_t i = 0; i < count; ++i) {
            SimCommand cmd = next();
            if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                engine.add(cmd.to_order());
            } else if (cmd.kind == SimCommandKind::CancelOrder) {
                engine.cancel(cmd.id, cmd.user_id, cmd.timestamp);
            } else if (cmd.kind == SimCommandKind::ModifyOrder) {
                engine.modify(cmd.id, cmd.price, cmd.quantity, cmd.user_id, cmd.timestamp);
            }
        }
    }

    // Drive an OrderBook in-process directly with N operations
    void run(OrderBook& book, size_t count) {
        for (size_t i = 0; i < count; ++i) {
            SimCommand cmd = next();
            if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                book.add(cmd.to_order());
            } else if (cmd.kind == SimCommandKind::CancelOrder) {
                book.cancel(cmd.id);
            } else if (cmd.kind == SimCommandKind::ModifyOrder) {
                book.modify(cmd.id, cmd.price, cmd.quantity, cmd.timestamp);
            }
        }
    }

    // Drive a FastOrderBook in-process directly with N operations
    void run(FastOrderBook& book, size_t count) {
        for (size_t i = 0; i < count; ++i) {
            SimCommand cmd = next();
            if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                book.add(cmd.to_order());
            } else if (cmd.kind == SimCommandKind::CancelOrder) {
                book.cancel(cmd.id);
            } else if (cmd.kind == SimCommandKind::ModifyOrder) {
                book.modify(cmd.id, cmd.price, cmd.quantity, cmd.timestamp);
            }
        }
    }

    Price current_mid() const { return static_cast<Price>(std::round(current_mid_)); }
    uint64_t seed() const { return seed_; }
    const WorkloadProfile& profile() const { return profile_; }

private:
    struct TrackedOrder {
        OrderId       id;
        UserId        user_id;
        ClientOrderId client_id;
        Side          side;
        Price         price;
        Quantity      qty;
    };

    void init_distributions() {
        action_dist_ = std::discrete_distribution<int>({
            profile_.weight_limit,
            profile_.weight_market,
            profile_.weight_cancel,
            profile_.weight_modify
        });

        size_dist_ = std::lognormal_distribution<double>(profile_.size_log_mean, profile_.size_log_sigma);
        norm_dist_ = std::normal_distribution<double>(0.0, profile_.mid_volatility);
    }

    void update_mid_price() {
        // Discrete random walk with mean reversion:
        // delta_mid = -reversion * (current - initial) + noise
        double drift = -profile_.mean_reversion * (current_mid_ - static_cast<double>(profile_.initial_mid));
        double step = drift + norm_dist_(rng_);
        current_mid_ += step;

        if (current_mid_ < 100.0) current_mid_ = 100.0;
        if (current_mid_ > 9900.0) current_mid_ = 9900.0;
    }

    void handle_burst_state() {
        if (in_burst_) {
            if (--burst_remaining_ == 0) in_burst_ = false;
        } else {
            std::bernoulli_distribution burst_dist(profile_.burst_probability);
            if (burst_dist(rng_)) {
                in_burst_ = true;
                std::uniform_int_distribution<size_t> len_dist(profile_.burst_min_len, profile_.burst_max_len);
                burst_remaining_ = len_dist(rng_);
            }
        }
    }

    Quantity sample_quantity() {
        double raw = size_dist_(rng_);
        Quantity q = static_cast<Quantity>(std::clamp(raw, static_cast<double>(profile_.min_size), static_cast<double>(profile_.max_size)));
        if (in_burst_) q = std::min(q * 2, profile_.max_size);
        return q > 0 ? q : 1;
    }

    // ── Market Maker Operations ──────────────────────────────────────────────
    // Maintains two-sided quotes around current mid, cancelling stale ones.
    SimCommand generate_market_maker_op() {
        const UserId mm_user = 1000;
        const Price mid = current_mid();

        // If MM has orders that are too far from current mid, cancel or modify them
        if (!mm_resting_orders_.empty()) {
            std::uniform_int_distribution<size_t> pick(0, mm_resting_orders_.size() - 1);
            size_t idx = pick(rng_);
            const auto& o = mm_resting_orders_[idx];

            Price dist = std::abs(o.price - mid);
            // Cancel if stale (> 3 * max_half_spread away)
            if (dist > static_cast<Price>(profile_.max_half_spread * 3)) {
                SimCommand cmd;
                cmd.kind            = SimCommandKind::CancelOrder;
                cmd.role            = AgentRole::MarketMaker;
                cmd.id              = o.id;
                cmd.user_id         = mm_user;
                cmd.client_order_id = o.client_id;
                cmd.timestamp       = current_timestamp_;

                mm_resting_orders_.erase(mm_resting_orders_.begin() + idx);
                return cmd;
            }

            // Or modify quantity / tighten price
            std::bernoulli_distribution modify_dist(0.20);
            if (modify_dist(rng_)) {
                Price new_p = (o.side == Side::Buy) ? (mid - profile_.min_half_spread) : (mid + profile_.min_half_spread);
                new_p = std::clamp(new_p, Price{1}, Price{9999});
                Quantity new_q = sample_quantity();

                SimCommand cmd;
                cmd.kind            = SimCommandKind::ModifyOrder;
                cmd.role            = AgentRole::MarketMaker;
                cmd.id              = o.id;
                cmd.user_id         = mm_user;
                cmd.client_order_id = o.client_id;
                cmd.price           = new_p;
                cmd.quantity        = new_q;
                cmd.timestamp       = current_timestamp_;

                mm_resting_orders_[idx].price = new_p;
                mm_resting_orders_[idx].qty   = new_q;
                return cmd;
            }
        }

        // Otherwise place new two-sided resting limit quote
        std::bernoulli_distribution side_dist(0.5);
        Side s = side_dist(rng_) ? Side::Buy : Side::Sell;

        // Exponential level distance from mid
        std::geometric_distribution<int> level_dist(1.0 - profile_.level_decay);
        int lvl = std::min(static_cast<size_t>(level_dist(rng_)), profile_.book_depth_levels - 1);

        std::uniform_int_distribution<Price> spread_dist(profile_.min_half_spread, profile_.max_half_spread);
        Price half_spread = spread_dist(rng_);

        Price p = (s == Side::Buy) ? (mid - half_spread - lvl) : (mid + half_spread + lvl);
        p = std::clamp(p, Price{1}, Price{9999});

        Quantity q = sample_quantity();
        OrderId oid = next_order_id_++;
        ClientOrderId clord = oid * 100;

        SimCommand cmd;
        cmd.kind            = SimCommandKind::LimitOrder;
        cmd.role            = AgentRole::MarketMaker;
        cmd.id              = oid;
        cmd.user_id         = mm_user;
        cmd.client_order_id = clord;
        cmd.side            = s;
        cmd.order_type      = OrderType::Limit;
        cmd.price           = p;
        cmd.quantity        = q;
        cmd.timestamp       = current_timestamp_;
        cmd.tif             = TimeInForce::GTC;

        mm_resting_orders_.push_back({oid, mm_user, clord, s, p, q});
        return cmd;
    }

    // ── Noise Taker Operations ───────────────────────────────────────────────
    // Submits crossing limit orders, market sweeps, or opportunistic liquidity.
    SimCommand generate_noise_taker_op() {
        const UserId taker_user = 2000 + static_cast<UserId>(rng_() % 50); // multiple taker participants
        const Price mid = current_mid();

        int action = action_dist_(rng_);

        // 1. Cancel taker order
        if (action == 2 && !taker_resting_orders_.empty()) {
            size_t idx = static_cast<size_t>(rng_() % taker_resting_orders_.size());
            auto o = taker_resting_orders_[idx];
            taker_resting_orders_.erase(taker_resting_orders_.begin() + idx);

            SimCommand cmd;
            cmd.kind            = SimCommandKind::CancelOrder;
            cmd.role            = AgentRole::NoiseTaker;
            cmd.id              = o.id;
            cmd.user_id         = o.user_id;
            cmd.client_order_id = o.client_id;
            cmd.timestamp       = current_timestamp_;
            return cmd;
        }

        // 2. Modify taker order
        if (action == 3 && !taker_resting_orders_.empty()) {
            size_t idx = static_cast<size_t>(rng_() % taker_resting_orders_.size());
            auto& o = taker_resting_orders_[idx];
            Price new_p = (o.side == Side::Buy) ? (mid + 1) : (mid - 1); // cross
            new_p = std::clamp(new_p, Price{1}, Price{9999});
            Quantity new_q = sample_quantity();

            SimCommand cmd;
            cmd.kind            = SimCommandKind::ModifyOrder;
            cmd.role            = AgentRole::NoiseTaker;
            cmd.id              = o.id;
            cmd.user_id         = o.user_id;
            cmd.client_order_id = o.client_id;
            cmd.price           = new_p;
            cmd.quantity        = new_q;
            cmd.timestamp       = current_timestamp_;

            o.price = new_p;
            o.qty   = new_q;
            return cmd;
        }

        std::bernoulli_distribution side_dist(0.5);
        Side s = side_dist(rng_) ? Side::Buy : Side::Sell;
        Quantity q = sample_quantity();
        OrderId oid = next_order_id_++;
        ClientOrderId clord = oid * 100;

        // 3. Market Order
        if (action == 1) {
            SimCommand cmd;
            cmd.kind            = SimCommandKind::MarketOrder;
            cmd.role            = AgentRole::NoiseTaker;
            cmd.id              = oid;
            cmd.user_id         = taker_user;
            cmd.client_order_id = clord;
            cmd.side            = s;
            cmd.order_type      = OrderType::Market;
            cmd.price           = 0;
            cmd.quantity        = q;
            cmd.timestamp       = current_timestamp_;
            cmd.tif             = TimeInForce::IOC;
            return cmd;
        }

        // 4. Crossing or aggressive Limit Order
        // 50% crossing (taker), 50% passive (resting near BBO)
        std::bernoulli_distribution cross_dist(0.5);
        bool cross = cross_dist(rng_);

        Price p = 0;
        if (cross) {
            // Aggressive price that crosses mid
            p = (s == Side::Buy) ? (mid + profile_.min_half_spread) : (mid - profile_.min_half_spread);
        } else {
            // Near BBO passive limit
            p = (s == Side::Buy) ? (mid - profile_.min_half_spread) : (mid + profile_.min_half_spread);
        }
        p = std::clamp(p, Price{1}, Price{9999});

        SimCommand cmd;
        cmd.kind            = SimCommandKind::LimitOrder;
        cmd.role            = AgentRole::NoiseTaker;
        cmd.id              = oid;
        cmd.user_id         = taker_user;
        cmd.client_order_id = clord;
        cmd.side            = s;
        cmd.order_type      = OrderType::Limit;
        cmd.price           = p;
        cmd.quantity        = q;
        cmd.timestamp       = current_timestamp_;
        cmd.tif             = cross ? TimeInForce::IOC : TimeInForce::GTC;

        if (!cross) {
            taker_resting_orders_.push_back({oid, taker_user, clord, s, p, q});
        }
        return cmd;
    }

    uint64_t seed_{42};
    WorkloadProfile profile_;
    std::mt19937_64 rng_;

    double    current_mid_{10000.0};
    OrderId   next_order_id_{1};
    Timestamp current_timestamp_{0};

    bool   in_burst_{false};
    size_t burst_remaining_{0};

    std::vector<TrackedOrder> mm_resting_orders_;
    std::vector<TrackedOrder> taker_resting_orders_;

    std::discrete_distribution<int>       action_dist_;
    std::lognormal_distribution<double>   size_dist_;
    std::normal_distribution<double>      norm_dist_;
};

} // namespace orderbook
