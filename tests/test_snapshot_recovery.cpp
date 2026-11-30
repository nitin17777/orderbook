#include <catch2/catch_test_macros.hpp>
#include "orderbook/engine.hpp"
#include "orderbook/snapshot.hpp"
#include "orderbook/event_log.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <vector>

using namespace orderbook;

namespace {

struct TempDir {
    std::string path;
    explicit TempDir(const std::string& p) : path(p) {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::filesystem::remove_all(path);
    }
};

static Order make_test_order(OrderId id, Side side, Price price, Quantity qty,
                             UserId user_id = 1, ClientOrderId client_id = 0) {
    Order o{};
    o.id              = id;
    o.user_id         = user_id;
    o.client_order_id = (client_id == 0) ? id * 10 : client_id;
    o.side            = side;
    o.type            = OrderType::Limit;
    o.status          = OrderStatus::Accepted;
    o.price           = price;
    o.quantity        = qty;
    o.filled          = 0;
    o.timestamp       = id * 1000;
    o.tif             = TimeInForce::GTC;
    return o;
}

} // namespace

// ── 1. Snapshot Serialization & CRC32C Integrity ──────────────────────────────

TEST_CASE("Snapshot: atomic serialization and checksum validation", "[snapshot][integrity]") {
    TempDir tmp("tmp_snap_integrity");
    std::string snap_path = tmp.path + "/test_snapshot.bin";

    OrderBook book;
    book.add(make_test_order(1, Side::Buy,  100, 20, 10, 101));
    book.add(make_test_order(2, Side::Buy,  100, 15, 11, 102));
    book.add(make_test_order(3, Side::Buy,  99,  30, 12, 103));
    book.add(make_test_order(4, Side::Sell, 105, 10, 20, 201));
    book.add(make_test_order(5, Side::Sell, 106, 25, 21, 202));

    const uint64_t original_hash = book.state_hash();
    const uint64_t last_wal_seq = 42;
    const uint64_t last_event_seq = 80;
    const OrderId next_order_id = 6;

    // Write snapshot
    SnapshotManager::write_snapshot(snap_path, book, last_wal_seq, last_event_seq, next_order_id, 1000000);
    REQUIRE(std::filesystem::exists(snap_path));

    // Read back and verify exact state match
    auto snap_opt = SnapshotManager::read_snapshot(snap_path);
    REQUIRE(snap_opt.has_value());
    REQUIRE(snap_opt->meta.last_wal_seq == last_wal_seq);
    REQUIRE(snap_opt->meta.last_event_seq == last_event_seq);
    REQUIRE(snap_opt->meta.next_order_id == next_order_id);
    REQUIRE(snap_opt->meta.order_count == 5);
    REQUIRE(snap_opt->meta.level_count == 4);
    REQUIRE(snap_opt->book.state_hash() == original_hash);

    // Test Bit Flip Corruption Detection:
    // Read raw bytes, flip a bit in header, verify rejection
    {
        std::ifstream in(snap_path, std::ios::binary);
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                                    std::istreambuf_iterator<char>());
        in.close();

        // 1. Bit flip in magic / header
        bytes[0] ^= 0x01;
        std::ofstream out(snap_path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        out.close();

        REQUIRE_FALSE(SnapshotManager::read_snapshot(snap_path).has_value());

        // Restore and test bit flip in payload
        bytes[0] ^= 0x01;
        bytes[SNAPSHOT_HEADER_SIZE + 2] ^= 0x01;
        std::ofstream out2(snap_path, std::ios::binary | std::ios::trunc);
        out2.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        out2.close();

        REQUIRE_FALSE(SnapshotManager::read_snapshot(snap_path).has_value());
    }
}

// ── 2. Snapshot-plus-tail Recovery Yields Identical State Hash ─────────────────

TEST_CASE("Snapshot: snapshot-plus-tail recovery matches full replay identically", "[snapshot][replay]") {
    TempDir tmp("tmp_snap_tail_recovery");
    std::string wal_path = tmp.path + "/engine.log";
    std::string snap_dir = tmp.path + "/snapshots";

    uint64_t live_hash = 0;
    uint64_t live_seq  = 0;
    size_t   live_orders = 0;

    {
        Engine engine(wal_path, DurabilityPolicy::Buffered, snap_dir);

        // Phase 1: 300 orders with fills, cancels, and price modifications
        for (OrderId id = 1; id <= 300; ++id) {
            Side s = (id % 2 == 0) ? Side::Buy : Side::Sell;
            Price p = (s == Side::Buy) ? (100 - (id % 10)) : (105 + (id % 10));
            Quantity q = 10 + (id % 20);
            engine.add(make_test_order(id, s, p, q, id % 5 + 1));

            if (id % 15 == 0 && id > 10) {
                engine.cancel(id - 5);
            }
            if (id % 25 == 0 && id > 10) {
                engine.modify(id - 8, p, 5);
            }
        }

        // Take snapshot at sequence S
        std::string snap_file = engine.take_snapshot();
        REQUIRE(std::filesystem::exists(snap_file));

        // Phase 2: 200 more tail commands
        for (OrderId id = 301; id <= 500; ++id) {
            Side s = (id % 2 == 0) ? Side::Buy : Side::Sell;
            Price p = (s == Side::Buy) ? (100 - (id % 10)) : (105 + (id % 10));
            Quantity q = 10 + (id % 20);
            engine.add(make_test_order(id, s, p, q, id % 5 + 1));

            if (id % 20 == 0) {
                engine.cancel(id - 10);
            }
        }

        engine.flush();

        live_hash   = engine.state_hash();
        live_seq    = engine.next_seq();
        live_orders = engine.book().order_count();
    }

    // Recovery Method A: Full Replay from WAL (no snapshots)
    {
        Engine full_replay(wal_path, DurabilityPolicy::Buffered, tmp.path + "/empty_snapshots");
        REQUIRE(full_replay.state_hash() == live_hash);
        REQUIRE(full_replay.next_seq() == live_seq);
        REQUIRE(full_replay.book().order_count() == live_orders);
    }

    // Recovery Method B: Snapshot + Tail Replay
    {
        Engine snap_replay(wal_path, DurabilityPolicy::Buffered, snap_dir);

        // Snapshot + tail recovery MUST yield IDENTICAL state hash and sequence number!
        REQUIRE(snap_replay.state_hash() == live_hash);
        REQUIRE(snap_replay.next_seq() == live_seq);
        REQUIRE(snap_replay.book().order_count() == live_orders);
        REQUIRE(snap_replay.last_snapshot_seq() > 0);
    }
}

// ── 3. Log Truncation / Compaction & Obsolete Segment Retirement ──────────────

TEST_CASE("Snapshot: log compaction retires obsolete WAL records cleanly", "[snapshot][compaction]") {
    TempDir tmp("tmp_snap_compaction");
    std::string wal_path = tmp.path + "/compact.log";
    std::string snap_dir = tmp.path + "/snapshots";

    uint64_t live_hash = 0;
    uint64_t live_seq  = 0;
    size_t   live_orders = 0;

    size_t size_before_compaction = 0;
    size_t size_after_compaction  = 0;

    {
        Engine engine(wal_path, DurabilityPolicy::Buffered, snap_dir);

        // Run 500 operations
        for (OrderId id = 1; id <= 500; ++id) {
            Side s = (id % 2 == 0) ? Side::Buy : Side::Sell;
            Price p = (s == Side::Buy) ? (100 - (id % 15)) : (110 + (id % 15));
            engine.add(make_test_order(id, s, p, 10, id % 10 + 1));
        }

        engine.flush();
        size_before_compaction = std::filesystem::file_size(wal_path);
        REQUIRE(size_before_compaction > 0);

        // Take snapshot and compact WAL log up to this snapshot
        std::string snap_file = engine.take_snapshot("", true /* compact_wal */);
        REQUIRE(std::filesystem::exists(snap_file));

        size_after_compaction = std::filesystem::file_size(wal_path);
        // Entire pre-snapshot WAL was retired; only surviving records (or 12-byte header) remain
        REQUIRE(size_after_compaction == FILE_HEADER_SIZE);

        // Append 50 more tail commands to the compacted WAL
        for (OrderId id = 501; id <= 550; ++id) {
            Side s = (id % 2 == 0) ? Side::Buy : Side::Sell;
            Price p = (s == Side::Buy) ? (100 - (id % 15)) : (110 + (id % 15));
            engine.add(make_test_order(id, s, p, 15, id % 10 + 1));
        }
        engine.flush();

        live_hash   = engine.state_hash();
        live_seq    = engine.next_seq();
        live_orders = engine.book().order_count();
    }

    // Recover from compacted WAL + snapshot
    {
        Engine recovered(wal_path, DurabilityPolicy::Buffered, snap_dir);
        REQUIRE(recovered.state_hash() == live_hash);
        REQUIRE(recovered.next_seq() == live_seq);
        REQUIRE(recovered.book().order_count() == live_orders);
    }
}

// ── 4. Automatic Snapshot Cadence & Pruning ───────────────────────────────────

TEST_CASE("Snapshot: automatic cadence checkpointing and snapshot pruning", "[snapshot][cadence]") {
    TempDir tmp("tmp_snap_cadence");
    std::string wal_path = tmp.path + "/cadence.log";
    std::string snap_dir = tmp.path + "/snapshots";

    uint64_t live_hash = 0;
    uint64_t live_seq  = 0;

    {
        // Snapshot every 50 commands, auto-compact WAL
        Engine engine(wal_path, DurabilityPolicy::Buffered, snap_dir, 50, true);

        for (OrderId id = 1; id <= 220; ++id) {
            Side s = (id % 2 == 0) ? Side::Buy : Side::Sell;
            Price p = (s == Side::Buy) ? 100 : 105;
            engine.add(make_test_order(id, s, p, 10));
        }

        engine.flush();
        live_hash = engine.state_hash();
        live_seq  = engine.next_seq();

        // Snapshots directory should contain pruned snapshots (at most 3)
        size_t snap_count = 0;
        for (const auto& entry : std::filesystem::directory_iterator(snap_dir)) {
            if (entry.path().extension() == ".bin") ++snap_count;
        }
        REQUIRE(snap_count > 0);
        REQUIRE(snap_count <= 3);
    }

    // Recover from latest cadence snapshot + remaining 20 tail commands
    {
        Engine recovered(wal_path, DurabilityPolicy::Buffered, snap_dir);
        REQUIRE(recovered.state_hash() == live_hash);
        REQUIRE(recovered.next_seq() == live_seq);
    }
}

// ── 5. Recovery Cost Measurement: Full Replay vs Snapshot + Tail ──────────────

TEST_CASE("Snapshot Benchmark: recovery cost measurably drops relative to full replay", "[snapshot][benchmark]") {
    TempDir tmp("tmp_snap_perf");
    std::string wal_path  = tmp.path + "/perf.log";
    std::string snap_dir  = tmp.path + "/snapshots";
    std::string empty_dir = tmp.path + "/empty_snapshots";

    constexpr size_t TOTAL_OPS = 10000;
    constexpr size_t SNAPSHOT_AT = 9000;

    std::mt19937_64 rng(42);
    std::uniform_int_distribution<Price> price_dist(90, 110);
    std::uniform_int_distribution<Quantity> qty_dist(1, 20);

    uint64_t target_hash = 0;
    uint64_t target_seq  = 0;

    // Build workload of 10,000 operations
    {
        Engine engine(wal_path, DurabilityPolicy::Buffered, snap_dir);

        for (OrderId id = 1; id <= TOTAL_OPS; ++id) {
            Side s = (id % 2 == 0) ? Side::Buy : Side::Sell;
            Price p = price_dist(rng);
            Quantity q = qty_dist(rng);

            engine.add(make_test_order(id, s, p, q, id % 20 + 1));

            if (id == SNAPSHOT_AT) {
                engine.take_snapshot();
            }
        }

        engine.flush();
        target_hash = engine.state_hash();
        target_seq  = engine.next_seq();
    }

    // Benchmark A: Full Replay (all 10,000 commands)
    using namespace std::chrono;
    auto t0 = high_resolution_clock::now();
    {
        Engine full_replay(wal_path, DurabilityPolicy::Buffered, empty_dir);
        REQUIRE(full_replay.state_hash() == target_hash);
        REQUIRE(full_replay.next_seq() == target_seq);
    }
    auto t1 = high_resolution_clock::now();
    auto full_replay_us = duration_cast<microseconds>(t1 - t0).count();

    // Benchmark B: Snapshot + Tail Replay (load snapshot at 9,000 + replay 1,000 tail commands)
    auto t2 = high_resolution_clock::now();
    {
        Engine snap_replay(wal_path, DurabilityPolicy::Buffered, snap_dir);
        REQUIRE(snap_replay.state_hash() == target_hash);
        REQUIRE(snap_replay.next_seq() == target_seq);
        REQUIRE(snap_replay.last_snapshot_seq() > 0);
    }
    auto t3 = high_resolution_clock::now();
    auto snap_replay_us = duration_cast<microseconds>(t3 - t2).count();

    double speedup = static_cast<double>(full_replay_us) / static_cast<double>(snap_replay_us > 0 ? snap_replay_us : 1);

    std::cout << "\n=======================================================\n"
              << " Task 6.3 Recovery Benchmark Results (10,000 Operations)\n"
              << "=======================================================\n"
              << " Full Replay (10,000 records)   : " << full_replay_us << " us\n"
              << " Snapshot + Tail Replay (1,000) : " << snap_replay_us << " us\n"
              << " Recovery Speedup Ratio         : " << speedup << "x\n"
              << " State Hash Match               : IDENTICAL (" << std::hex << target_hash << std::dec << ")\n"
              << "=======================================================\n\n";

    // Recovery with snapshot MUST be faster than full replay
    REQUIRE(snap_replay_us < full_replay_us);
}
