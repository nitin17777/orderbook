#pragma once

// ────────────────────────────────────────────────────────────────────────────
// spsc_queue.hpp — Bounded Lock-Free Single-Producer Single-Consumer Queue
//
// MEMORY MODEL & SYNCHRONIZATION
// ------------------------------
// - `head_` is written exclusively by the Producer and read by the Consumer.
// - `tail_` is written exclusively by the Consumer and read by the Producer.
// - `head_.store(next, memory_order_release)` happens-after writing `buffer_[h]`,
//   and pairs with `head_.load(memory_order_acquire)` in the Consumer,
//   guaranteeing the Consumer observes the written element without data races.
// - `tail_.store(next, memory_order_release)` happens-after reading `buffer_[t]`,
//   and pairs with `tail_.load(memory_order_acquire)` in the Producer,
//   guaranteeing the Producer never overwrites an unread slot.
// - Self-index loads (`head_` in Producer, `tail_` in Consumer) use
//   `memory_order_relaxed` because only that thread ever mutates them.
//
// CACHE-LINE ISOLATION & CACHED INDICES
// -------------------------------------
// - When `CacheLinePad == true`, Producer state (`head_`, `cached_tail_`) and
//   Consumer state (`tail_`, `cached_head_`) are separated by `alignas(64)`
//   to prevent false sharing across CPU cores.
// - When `CacheRemoteIdx == true`, each side caches the last-observed remote
//   index locally, only issuing an atomic acquire load when the ring appears
//   full (Producer) or empty (Consumer).
// ────────────────────────────────────────────────────────────────────────────

#include <array>
#include <atomic>
#include <cstddef>
#include <type_traits>
#include <utility>

namespace orderbook {

template <typename T, std::size_t Capacity, bool CacheLinePad = true, bool CacheRemoteIdx = true>
class SpscQueue {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                  "SpscQueue Capacity must be a power of 2 >= 2");
    static_assert(std::is_nothrow_move_constructible_v<T> || std::is_copy_constructible_v<T>,
                  "T must be movable or copyable");

    static constexpr std::size_t MASK = Capacity - 1;
    static constexpr std::size_t ALIGN = CacheLinePad ? 64 : alignof(std::atomic<std::size_t>);

public:
    SpscQueue() = default;
    SpscQueue(const SpscQueue&) = delete;
    SpscQueue& operator=(const SpscQueue&) = delete;

    bool try_push(const T& item) noexcept(std::is_nothrow_copy_assignable_v<T>) {
        return emplace_impl(item);
    }

    bool try_push(T&& item) noexcept(std::is_nothrow_move_assignable_v<T>) {
        return emplace_impl(std::move(item));
    }

    bool try_pop(T& out) noexcept(std::is_nothrow_move_assignable_v<T>) {
        const std::size_t t = tail_.load(std::memory_order_relaxed);
        if constexpr (CacheRemoteIdx) {
            if (t == cached_head_) {
                cached_head_ = head_.load(std::memory_order_acquire);
                if (t == cached_head_) return false;
            }
        } else {
            if (t == head_.load(std::memory_order_acquire)) return false;
        }

        out = std::move(buffer_[t]);
        tail_.store((t + 1) & MASK, std::memory_order_release);
        return true;
    }

    bool empty() const noexcept {
        return head_.load(std::memory_order_acquire) == tail_.load(std::memory_order_acquire);
    }

    std::size_t size_approx() const noexcept {
        const std::size_t h = head_.load(std::memory_order_acquire);
        const std::size_t t = tail_.load(std::memory_order_acquire);
        return (h - t) & MASK;
    }

    static constexpr std::size_t capacity() noexcept { return Capacity - 1; }

private:
    template <typename U>
    bool emplace_impl(U&& item) {
        const std::size_t h = head_.load(std::memory_order_relaxed);
        const std::size_t next_h = (h + 1) & MASK;

        if constexpr (CacheRemoteIdx) {
            if (next_h == cached_tail_) {
                cached_tail_ = tail_.load(std::memory_order_acquire);
                if (next_h == cached_tail_) return false;
            }
        } else {
            if (next_h == tail_.load(std::memory_order_acquire)) return false;
        }

        buffer_[h] = std::forward<U>(item);
        head_.store(next_h, std::memory_order_release);
        return true;
    }

    // Producer-owned cache line
    alignas(ALIGN) std::atomic<std::size_t> head_{0};
    std::size_t cached_tail_{0};

    // Consumer-owned cache line
    alignas(ALIGN) std::atomic<std::size_t> tail_{0};
    std::size_t cached_head_{0};

    // Ring buffer storage (isolated from head/tail indices when padded)
    alignas(ALIGN) std::array<T, Capacity> buffer_{};
};

} // namespace orderbook
