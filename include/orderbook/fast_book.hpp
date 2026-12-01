#pragma once

#include "orderbook/order.hpp"
#include "orderbook/fill.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_map>
#include <vector>

namespace orderbook {

inline constexpr Price MIN_PRICE = 1;
inline constexpr Price MAX_PRICE = 10'000;
inline constexpr std::size_t NUM_LEVELS =
    static_cast<std::size_t>(MAX_PRICE - MIN_PRICE + 1);

inline constexpr uint32_t INVALID_SLOT = std::numeric_limits<uint32_t>::max();

// ── Generation-Checked Handle & Dense Slot Pool ──────────────────────────────

struct OrderHandle {
    uint32_t index{INVALID_SLOT};
    uint32_t generation{0};

    bool valid() const noexcept { return index != INVALID_SLOT; }
};

struct OrderSlot {
    Order    order{};
    uint32_t prev{INVALID_SLOT};
    uint32_t next{INVALID_SLOT};
    uint32_t generation{1};
    bool     occupied{false};
};

// ── Preallocated Open-Addressed OrderId -> OrderHandle Map ──────────────────
// Zero heap allocations in steady state; linear probing with tombstones.
// Explicit capacity: pre-sized at construction, rehashes only if load > 70%.
class FlatIdMap {
public:
    static constexpr OrderId EMPTY_KEY     = 0;
    static constexpr OrderId TOMBSTONE_KEY = std::numeric_limits<OrderId>::max();

    struct Entry {
        OrderId     key{EMPTY_KEY};
        OrderHandle val{};
    };

    explicit FlatIdMap(std::size_t initial_pow2 = 65536) {
        std::size_t cap = 1024;
        while (cap < initial_pow2) cap <<= 1;
        table_.resize(cap);
        mask_ = cap - 1;
    }

    void insert(OrderId key, OrderHandle val) {
        assert(key != EMPTY_KEY && key != TOMBSTONE_KEY);
        if ((size_ + tombstones_ + 1) * 10 >= table_.size() * 7) {
            rehash(size_ * 2 >= table_.size() / 2 ? table_.size() * 2 : table_.size());
        }
        std::size_t idx = hash(key) & mask_;
        std::size_t first_tomb = INVALID_SLOT;
        while (true) {
            OrderId k = table_[idx].key;
            if (k == EMPTY_KEY) {
                std::size_t target = (first_tomb != INVALID_SLOT) ? first_tomb : idx;
                if (table_[target].key == TOMBSTONE_KEY) --tombstones_;
                table_[target].key = key;
                table_[target].val = val;
                ++size_;
                return;
            }
            if (k == key) {
                table_[idx].val = val;
                return;
            }
            if (k == TOMBSTONE_KEY && first_tomb == INVALID_SLOT) {
                first_tomb = idx;
            }
            idx = (idx + 1) & mask_;
        }
    }

    OrderHandle find(OrderId key) const noexcept {
        if (key == EMPTY_KEY || key == TOMBSTONE_KEY) return OrderHandle{};
        std::size_t idx = hash(key) & mask_;
        while (true) {
            OrderId k = table_[idx].key;
            if (k == EMPTY_KEY) return OrderHandle{};
            if (k == key) return table_[idx].val;
            idx = (idx + 1) & mask_;
        }
    }

    void erase(OrderId key) noexcept {
        if (key == EMPTY_KEY || key == TOMBSTONE_KEY) return;
        std::size_t idx = hash(key) & mask_;
        while (true) {
            OrderId k = table_[idx].key;
            if (k == EMPTY_KEY) return;
            if (k == key) {
                table_[idx].key = TOMBSTONE_KEY;
                --size_;
                ++tombstones_;
                return;
            }
            idx = (idx + 1) & mask_;
        }
    }

    void clear() noexcept {
        std::fill(table_.begin(), table_.end(), Entry{});
        size_ = 0;
        tombstones_ = 0;
    }

    std::size_t size() const noexcept { return size_; }

private:
    static std::size_t hash(OrderId k) noexcept {
        // SplitMix64 finalizer for uniform distribution on sequential OrderIds
        k ^= k >> 30;
        k *= 0xbf58476d1ce4e5b9ULL;
        k ^= k >> 27;
        k *= 0x94d049bb133111ebULL;
        k ^= k >> 31;
        return static_cast<std::size_t>(k);
    }

    void rehash(std::size_t new_cap) {
        std::vector<Entry> old = std::move(table_);
        table_.assign(new_cap, Entry{});
        mask_ = new_cap - 1;
        size_ = 0;
        tombstones_ = 0;
        for (const auto& e : old) {
            if (e.key != EMPTY_KEY && e.key != TOMBSTONE_KEY) {
                insert(e.key, e.val);
            }
        }
    }

    std::vector<Entry> table_;
    std::size_t mask_{0};
    std::size_t size_{0};
    std::size_t tombstones_{0};
};

class OrderPool {
public:
    explicit OrderPool(std::size_t initial_capacity = 16384)
        : id_to_handle_(std::max<std::size_t>(initial_capacity * 4, 65536))
    {
        slots_.reserve(initial_capacity);
        free_list_.reserve(initial_capacity / 4);
    }

    OrderHandle allocate(Order order) {
        uint32_t idx;
        if (!free_list_.empty()) {
            idx = free_list_.back();
            free_list_.pop_back();
            OrderSlot& s = slots_[idx];
            s.order    = std::move(order);
            s.prev     = INVALID_SLOT;
            s.next     = INVALID_SLOT;
            s.occupied = true;
            OrderHandle h{idx, s.generation};
            id_to_handle_.insert(s.order.id, h);
            return h;
        } else {
            idx = static_cast<uint32_t>(slots_.size());
            OrderSlot s{};
            s.order      = std::move(order);
            s.prev       = INVALID_SLOT;
            s.next       = INVALID_SLOT;
            s.generation = 1;
            s.occupied   = true;
            slots_.push_back(std::move(s));
            OrderHandle h{idx, 1};
            id_to_handle_.insert(slots_[idx].order.id, h);
            return h;
        }
    }

    void release(uint32_t idx) {
        assert(idx < slots_.size() && slots_[idx].occupied);
        OrderSlot& s = slots_[idx];
        id_to_handle_.erase(s.order.id);
        s.occupied = false;
        s.prev     = INVALID_SLOT;
        s.next     = INVALID_SLOT;
        ++s.generation; // invalidate stale handles
        free_list_.push_back(idx);
    }

    // Direct O(1) slot access (used on the matching hot path — zero hashing)
    OrderSlot&       slot(uint32_t idx)       noexcept { return slots_[idx]; }
    const OrderSlot& slot(uint32_t idx) const noexcept { return slots_[idx]; }

    const std::vector<OrderSlot>& slots() const noexcept { return slots_; }

    // Generation-checked handle lookup
    Order* get(OrderHandle h) noexcept {
        if (!h.valid() || h.index >= slots_.size()) return nullptr;
        OrderSlot& s = slots_[h.index];
        if (!s.occupied || s.generation != h.generation) return nullptr;
        return &s.order;
    }

    const Order* get(OrderHandle h) const noexcept {
        if (!h.valid() || h.index >= slots_.size()) return nullptr;
        const OrderSlot& s = slots_[h.index];
        if (!s.occupied || s.generation != h.generation) return nullptr;
        return &s.order;
    }

    // External OrderId lookup (kept off the matching hot path)
    OrderHandle find_handle(OrderId id) const noexcept {
        return id_to_handle_.find(id);
    }

    Order* get(OrderId id) noexcept {
        return get(find_handle(id));
    }

    const Order* get(OrderId id) const noexcept {
        return get(find_handle(id));
    }

    void clear() {
        slots_.clear();
        free_list_.clear();
        id_to_handle_.clear();
    }

    std::size_t size() const noexcept { return id_to_handle_.size(); }

private:
    std::vector<OrderSlot> slots_;
    std::vector<uint32_t>  free_list_;
    FlatIdMap              id_to_handle_;
};

// ── Intrusive Per-Level Queue View (for differential test compatibility) ──────

class LevelQueueView {
public:
    class Iterator {
    public:
        Iterator(uint32_t idx, const std::vector<OrderSlot>* slots) noexcept
            : idx_(idx), slots_(slots) {}

        OrderId operator*() const noexcept {
            return (*slots_)[idx_].order.id;
        }

        Iterator& operator++() noexcept {
            idx_ = (*slots_)[idx_].next;
            return *this;
        }

        bool operator!=(const Iterator& other) const noexcept {
            return idx_ != other.idx_;
        }

    private:
        uint32_t idx_;
        const std::vector<OrderSlot>* slots_;
    };

    LevelQueueView(uint32_t head, const std::vector<OrderSlot>* slots) noexcept
        : head_(head), slots_(slots) {}

    bool empty() const noexcept { return head_ == INVALID_SLOT; }

    Iterator begin() const noexcept { return Iterator(head_, slots_); }
    Iterator end()   const noexcept { return Iterator(INVALID_SLOT, slots_); }

private:
    uint32_t head_;
    const std::vector<OrderSlot>* slots_;
};

// ── Price Level Array with Intrusive Lists & 2-Level Active Bitset ───────────

class PriceLevelArray {
public:
    static constexpr std::size_t L1_WORDS = (NUM_LEVELS + 63) / 64;   // 157
    static constexpr std::size_t L2_WORDS = (L1_WORDS + 63) / 64;     // 3

    struct LevelHead {
        uint32_t head{INVALID_SLOT};
        uint32_t tail{INVALID_SLOT};
        Quantity qty{0};
    };

    PriceLevelArray() : levels_(NUM_LEVELS) {
        l1_.fill(0);
        l2_.fill(0);
    }

    void push_back(Price price, uint32_t slot_idx, OrderPool& pool) noexcept {
        const std::size_t lvl = index(price);
        LevelHead& lh = levels_[lvl];
        OrderSlot& s  = pool.slot(slot_idx);
        s.prev = lh.tail;
        s.next = INVALID_SLOT;

        if (lh.tail != INVALID_SLOT) {
            pool.slot(lh.tail).next = slot_idx;
        } else {
            lh.head = slot_idx;
            set_bit(lvl);
        }
        lh.tail = slot_idx;
    }

    void unlink(Price price, uint32_t slot_idx, OrderPool& pool) noexcept {
        const std::size_t lvl = index(price);
        LevelHead& lh = levels_[lvl];
        OrderSlot& s  = pool.slot(slot_idx);

        if (s.prev != INVALID_SLOT) {
            pool.slot(s.prev).next = s.next;
        } else {
            lh.head = s.next;
        }

        if (s.next != INVALID_SLOT) {
            pool.slot(s.next).prev = s.prev;
        } else {
            lh.tail = s.prev;
        }

        s.prev = INVALID_SLOT;
        s.next = INVALID_SLOT;

        if (lh.head == INVALID_SLOT) {
            clear_bit(lvl);
        }
    }

    uint32_t front_slot(Price price) const noexcept {
        return levels_[index(price)].head;
    }

    bool empty(Price price) const noexcept {
        return levels_[index(price)].head == INVALID_SLOT;
    }

    LevelQueueView queue(Price price, const OrderPool& pool) const noexcept {
        return LevelQueueView(levels_[index(price)].head, &pool.slots());
    }

    // O(1) lowest active price >= from_price (for asks)
    Price next_active_up(Price from_price) const noexcept {
        if (from_price < MIN_PRICE) from_price = MIN_PRICE;
        if (from_price > MAX_PRICE) return MAX_PRICE + 1;

        std::size_t idx = index(from_price);
        std::size_t w1  = idx >> 6;
        unsigned    b1  = static_cast<unsigned>(idx & 63);

        uint64_t masked = l1_[w1] & (~0ULL << b1);
        if (masked != 0) {
            return static_cast<Price>((w1 << 6) + std::countr_zero(masked)) + MIN_PRICE;
        }

        // Check remaining L1 words via L2 summary bitset
        std::size_t w2 = w1 >> 6;
        unsigned    b2 = static_cast<unsigned>(w1 & 63);
        if (b2 < 63) {
            uint64_t m2 = l2_[w2] & (~0ULL << (b2 + 1));
            if (m2 != 0) {
                std::size_t next_w1 = (w2 << 6) + std::countr_zero(m2);
                return static_cast<Price>((next_w1 << 6) + std::countr_zero(l1_[next_w1])) + MIN_PRICE;
            }
        }
        for (std::size_t i = w2 + 1; i < L2_WORDS; ++i) {
            if (l2_[i] != 0) {
                std::size_t next_w1 = (i << 6) + std::countr_zero(l2_[i]);
                return static_cast<Price>((next_w1 << 6) + std::countr_zero(l1_[next_w1])) + MIN_PRICE;
            }
        }
        return MAX_PRICE + 1;
    }

    // O(1) highest active price <= from_price (for bids)
    Price next_active_down(Price from_price) const noexcept {
        if (from_price > MAX_PRICE) from_price = MAX_PRICE;
        if (from_price < MIN_PRICE) return MIN_PRICE - 1;

        std::size_t idx = index(from_price);
        std::size_t w1  = idx >> 6;
        unsigned    b1  = static_cast<unsigned>(idx & 63);

        uint64_t mask = (b1 == 63) ? ~0ULL : ((1ULL << (b1 + 1)) - 1ULL);
        uint64_t masked = l1_[w1] & mask;
        if (masked != 0) {
            std::size_t bit = 63 - static_cast<std::size_t>(std::countl_zero(masked));
            return static_cast<Price>((w1 << 6) + bit) + MIN_PRICE;
        }

        std::size_t w2 = w1 >> 6;
        unsigned    b2 = static_cast<unsigned>(w1 & 63);
        if (b2 > 0) {
            uint64_t m2 = l2_[w2] & ((1ULL << b2) - 1ULL);
            if (m2 != 0) {
                std::size_t prev_w1 = (w2 << 6) + (63 - static_cast<std::size_t>(std::countl_zero(m2)));
                std::size_t bit = 63 - static_cast<std::size_t>(std::countl_zero(l1_[prev_w1]));
                return static_cast<Price>((prev_w1 << 6) + bit) + MIN_PRICE;
            }
        }
        for (std::size_t i = w2; i > 0; --i) {
            std::size_t wi = i - 1;
            if (l2_[wi] != 0) {
                std::size_t prev_w1 = (wi << 6) + (63 - static_cast<std::size_t>(std::countl_zero(l2_[wi])));
                std::size_t bit = 63 - static_cast<std::size_t>(std::countl_zero(l1_[prev_w1]));
                return static_cast<Price>((prev_w1 << 6) + bit) + MIN_PRICE;
            }
        }
        return MIN_PRICE - 1;
    }

    Quantity& qty(Price price)       noexcept { return levels_[index(price)].qty; }
    Quantity  qty(Price price) const noexcept { return levels_[index(price)].qty; }

    void clear() noexcept {
        for (auto& lvl : levels_) {
            lvl.head = INVALID_SLOT;
            lvl.tail = INVALID_SLOT;
            lvl.qty  = 0;
        }
        l1_.fill(0);
        l2_.fill(0);
    }

private:
    std::vector<LevelHead>            levels_;
    std::array<uint64_t, L1_WORDS>    l1_{};
    std::array<uint64_t, L2_WORDS>    l2_{};

    void set_bit(std::size_t lvl) noexcept {
        const std::size_t w1 = lvl >> 6;
        l1_[w1] |= (1ULL << (lvl & 63));
        l2_[w1 >> 6] |= (1ULL << (w1 & 63));
    }

    void clear_bit(std::size_t lvl) noexcept {
        const std::size_t w1 = lvl >> 6;
        l1_[w1] &= ~(1ULL << (lvl & 63));
        if (l1_[w1] == 0) {
            l2_[w1 >> 6] &= ~(1ULL << (w1 & 63));
        }
    }

    static std::size_t index(Price price) noexcept {
        assert(price >= MIN_PRICE && price <= MAX_PRICE);
        return static_cast<std::size_t>(price - MIN_PRICE);
    }
};

// ── FastOrderBook ─────────────────────────────────────────────────────────────

class FastOrderBook {
public:
    std::vector<Fill> add(Order order);
    void add_into(Order order, std::vector<Fill>& out_fills);
    bool cancel(OrderId id);
    std::vector<Fill> modify(OrderId id, Price new_price, Quantity new_qty, Timestamp ts = 0);
    void modify_into(OrderId id, Price new_price, Quantity new_qty, Timestamp ts, std::vector<Fill>& out_fills);

    std::optional<Price> best_bid() const;
    std::optional<Price> best_ask() const;

    const Order* find(OrderId id) const { return pool_.get(id); }
    std::size_t  order_count()    const { return pool_.size(); }

    const PriceLevelArray& bids() const { return bids_; }
    const PriceLevelArray& asks() const { return asks_; }
    const OrderPool&       pool() const { return pool_; }

    LevelQueueView bid_queue(Price price) const noexcept { return bids_.queue(price, pool_); }
    LevelQueueView ask_queue(Price price) const noexcept { return asks_.queue(price, pool_); }

    Quantity bid_level_qty(Price price) const { return bids_.qty(price); }
    Quantity ask_level_qty(Price price) const { return asks_.qty(price); }

    void reset() {
        bids_.clear();
        asks_.clear();
        pool_.clear();
        best_bid_price_ = MIN_PRICE - 1;
        best_ask_price_ = MAX_PRICE + 1;
    }

private:
    PriceLevelArray bids_;
    PriceLevelArray asks_;
    OrderPool       pool_;

    Price best_bid_price_ = MIN_PRICE - 1;
    Price best_ask_price_ = MAX_PRICE + 1;

    void match_into(Order& incoming, std::vector<Fill>& fills);
    bool can_fully_fill(const Order& incoming) const;
    void rest(Order order);
    void update_best_bid_after_removal() noexcept;
    void update_best_ask_after_removal() noexcept;
};

} // namespace orderbook
