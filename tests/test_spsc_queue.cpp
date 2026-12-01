#include <catch2/catch_test_macros.hpp>
#include "orderbook/spsc_queue.hpp"

#include <atomic>
#include <cstdint>
#include <thread>

using namespace orderbook;

TEST_CASE("SpscQueue - Single-Threaded FIFO and Full/Empty Boundaries", "[spsc]") {
    SpscQueue<uint64_t, 8> q; // usable capacity = 7
    REQUIRE(q.capacity() == 7);
    REQUIRE(q.empty());

    uint64_t val = 0;
    CHECK(!q.try_pop(val));

    for (uint64_t i = 1; i <= 7; ++i) {
        CHECK(q.try_push(i));
    }
    CHECK(!q.try_push(999)); // full

    for (uint64_t i = 1; i <= 7; ++i) {
        REQUIRE(q.try_pop(val));
        CHECK(val == i);
    }
    CHECK(q.empty());
    CHECK(!q.try_pop(val));

    // Wrap-around check
    for (uint64_t round = 0; round < 5; ++round) {
        for (uint64_t i = 0; i < 5; ++i) {
            CHECK(q.try_push(round * 100 + i));
        }
        for (uint64_t i = 0; i < 5; ++i) {
            REQUIRE(q.try_pop(val));
            CHECK(val == round * 100 + i);
        }
    }
}

TEST_CASE("SpscQueue - Multi-Threaded 5M Item Stress Test (No Loss, Dup, or Reorder)", "[spsc]") {
    struct Msg {
        uint64_t seq;
        uint64_t payload_xor;
    };

    constexpr uint64_t TOTAL_ITEMS = 5'000'000;
    SpscQueue<Msg, 1024> q;

    std::atomic<bool> start_flag{false};
    std::atomic<bool> error_detected{false};
    uint64_t received_count = 0;

    std::thread producer([&]() {
        while (!start_flag.load(std::memory_order_acquire)) {}
        for (uint64_t i = 1; i <= TOTAL_ITEMS; ++i) {
            Msg m{i, i ^ 0xA5A5A5A55A5A5A5AULL};
            while (!q.try_push(m)) {
                // spin while full
            }
        }
    });

    std::thread consumer([&]() {
        while (!start_flag.load(std::memory_order_acquire)) {}
        uint64_t expected = 1;
        Msg m{};
        while (expected <= TOTAL_ITEMS) {
            if (q.try_pop(m)) {
                if (m.seq != expected || m.payload_xor != (expected ^ 0xA5A5A5A55A5A5A5AULL)) {
                    error_detected.store(true, std::memory_order_relaxed);
                    break;
                }
                ++expected;
                ++received_count;
            }
        }
    });

    start_flag.store(true, std::memory_order_release);
    producer.join();
    consumer.join();

    CHECK(!error_detected.load());
    CHECK(received_count == TOTAL_ITEMS);
    CHECK(q.empty());
}
