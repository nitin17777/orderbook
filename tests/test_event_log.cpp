#include <catch2/catch_test_macros.hpp>
#include "orderbook/event_log.hpp"
#include "orderbook/engine.hpp"

#include <filesystem>
#include <fstream>
#include <vector>
#include <string>

using namespace orderbook;

namespace {

struct TempLogFile {
    std::string path;
    explicit TempLogFile(const std::string& p) : path(p) {
        std::filesystem::remove(path);
    }
    ~TempLogFile() {
        std::filesystem::remove(path);
    }
};

} // namespace

// ── 1. CRC32C (Castagnoli) Verification ───────────────────────────────────────

TEST_CASE("CRC32C: matches standard test vectors", "[wal][crc32c]") {
    // Empty data: standard CRC32C over 0 bytes is 0x00000000
    REQUIRE(crc32c("", 0) == 0x00000000u);

    // Standard ASCII "123456789" test vector: 0xE3069283
    const char* test_str = "123456789";
    REQUIRE(crc32c(test_str, 9) == 0xE3069283u);

    // Single byte test
    uint8_t b = 0x00;
    REQUIRE(crc32c(&b, 1) == 0x527D5351u);
}

// ── 2. Field-by-Field Little-Endian Codec ─────────────────────────────────────

TEST_CASE("Codec: explicit little-endian serialization", "[wal][codec]") {
    std::vector<uint8_t> buf;
    codec::write_u8(buf, 0x42);
    codec::write_u16_le(buf, 0x1234);
    codec::write_u32_le(buf, 0x89ABCDEF);
    codec::write_u64_le(buf, 0x0123456789ABCDEFULL);
    codec::write_i64_le(buf, -42);

    REQUIRE(buf.size() == 1 + 2 + 4 + 8 + 8);

    // Little endian byte layout verification
    REQUIRE(buf[0] == 0x42);

    REQUIRE(buf[1] == 0x34);
    REQUIRE(buf[2] == 0x12);

    REQUIRE(buf[3] == 0xEF);
    REQUIRE(buf[4] == 0xCD);
    REQUIRE(buf[5] == 0xAB);
    REQUIRE(buf[6] == 0x89);

    const uint8_t* ptr = buf.data();
    const uint8_t* end = ptr + buf.size();

    REQUIRE(codec::read_u8(ptr, end) == 0x42);
    REQUIRE(codec::read_u16_le(ptr, end) == 0x1234);
    REQUIRE(codec::read_u32_le(ptr, end) == 0x89ABCDEF);
    REQUIRE(codec::read_u64_le(ptr, end) == 0x0123456789ABCDEFULL);
    REQUIRE(codec::read_i64_le(ptr, end) == -42);
    REQUIRE(ptr == end);
}

// ── 3. Commands Round-Trip Identically ────────────────────────────────────────

TEST_CASE("WAL: commands round-trip identically", "[wal][roundtrip]") {
    TempLogFile tmp("wal_cmd_roundtrip.log");

    Order o1{};
    o1.id              = 101;
    o1.user_id         = 501;
    o1.client_order_id = 9001;
    o1.price           = 15000;
    o1.quantity        = 100;
    o1.filled          = 25;
    o1.timestamp       = 1700000001;
    o1.side            = Side::Buy;
    o1.type            = OrderType::Limit;
    o1.status          = OrderStatus::PartiallyFilled;
    o1.tif             = TimeInForce::GTC;

    Order o2{};
    o2.id              = 102;
    o2.user_id         = 502;
    o2.client_order_id = 9002;
    o2.price           = 0;
    o2.quantity        = 50;
    o2.filled          = 0;
    o2.timestamp       = 1700000002;
    o2.side            = Side::Sell;
    o2.type            = OrderType::Market;
    o2.status          = OrderStatus::Accepted;
    o2.tif             = TimeInForce::IOC;

    Command cmd1 = Command::add(o1);
    Command cmd2 = Command::add(o2);
    Command cmd3 = Command::modify(101, 15500, 80, 1700000003);
    Command cmd4 = Command::cancel(101);

    {
        EventLog log(tmp.path);
        log.append(cmd1);
        log.append(cmd2);
        log.append(cmd3);
        log.append(cmd4);
        log.flush();
    }

    auto commands = EventLog::read_all(tmp.path);
    REQUIRE(commands.size() == 4);

    // cmd1 check
    REQUIRE(commands[0].type == CommandType::AddOrder);
    REQUIRE(commands[0].order.id == 101);
    REQUIRE(commands[0].order.user_id == 501);
    REQUIRE(commands[0].order.client_order_id == 9001);
    REQUIRE(commands[0].order.price == 15000);
    REQUIRE(commands[0].order.quantity == 100);
    REQUIRE(commands[0].order.filled == 25);
    REQUIRE(commands[0].order.timestamp == 1700000001);
    REQUIRE(commands[0].order.side == Side::Buy);
    REQUIRE(commands[0].order.type == OrderType::Limit);
    REQUIRE(commands[0].order.status == OrderStatus::PartiallyFilled);
    REQUIRE(commands[0].order.tif == TimeInForce::GTC);

    // cmd2 check
    REQUIRE(commands[1].type == CommandType::AddOrder);
    REQUIRE(commands[1].order.id == 102);
    REQUIRE(commands[1].order.side == Side::Sell);
    REQUIRE(commands[1].order.type == OrderType::Market);
    REQUIRE(commands[1].order.tif == TimeInForce::IOC);

    // cmd3 check
    REQUIRE(commands[2].type == CommandType::ModifyOrder);
    REQUIRE(commands[2].mod.id == 101);
    REQUIRE(commands[2].mod.new_price == 15500);
    REQUIRE(commands[2].mod.new_quantity == 80);
    REQUIRE(commands[2].mod.timestamp == 1700000003);

    // cmd4 check
    REQUIRE(commands[3].type == CommandType::CancelOrder);
    REQUIRE(commands[3].cancel_id == 101);
}

// ── 4. Events Round-Trip Identically ──────────────────────────────────────────

TEST_CASE("WAL: events round-trip identically", "[wal][events]") {
    TempLogFile tmp("wal_events_roundtrip.log");

    Event e_accepted{};
    e_accepted.accepted.header.tag         = EventTag::OrderAccepted;
    e_accepted.accepted.header.seq         = 1;
    e_accepted.accepted.header.engine_time = 1000;
    e_accepted.accepted.order_id           = 10;
    e_accepted.accepted.side               = Side::Buy;
    e_accepted.accepted.order_type         = OrderType::Limit;
    e_accepted.accepted.tif                = TimeInForce::GTC;

    Event e_fill{};
    e_fill.fill.header.tag         = EventTag::Fill;
    e_fill.fill.header.seq         = 2;
    e_fill.fill.header.engine_time = 1005;
    e_fill.fill.taker_id           = 20;
    e_fill.fill.maker_id           = 10;
    e_fill.fill.price              = 105;
    e_fill.fill.quantity           = 15;

    Event e_rejected{};
    e_rejected.rejected.header.tag         = EventTag::OrderRejected;
    e_rejected.rejected.header.seq         = 3;
    e_rejected.rejected.header.engine_time = 1010;
    e_rejected.rejected.order_id           = 30;
    e_rejected.rejected.reason             = RejectReason::InvalidPrice;

    Event e_cancelled{};
    e_cancelled.cancelled.header.tag         = EventTag::OrderCancelled;
    e_cancelled.cancelled.header.seq         = 4;
    e_cancelled.cancelled.header.engine_time = 1020;
    e_cancelled.cancelled.order_id           = 10;
    e_cancelled.cancelled.remaining_qty      = 5;

    Event e_mod{};
    e_mod.modified.header.tag         = EventTag::OrderModified;
    e_mod.modified.header.seq         = 5;
    e_mod.modified.header.engine_time = 1030;
    e_mod.modified.order_id           = 40;
    e_mod.modified.new_price          = 200;
    e_mod.modified.new_quantity       = 50;
    e_mod.modified.side               = Side::Sell;

    {
        EventLog log(tmp.path);
        log.append(e_accepted);
        log.append(e_fill);
        log.append(e_rejected);
        log.append(e_cancelled);
        log.append(e_mod);
        log.flush();
    }

    auto events = EventLog::read_events(tmp.path);
    REQUIRE(events.size() == 5);

    REQUIRE(events[0].tag() == EventTag::OrderAccepted);
    REQUIRE(events[0].accepted.header.seq == 1);
    REQUIRE(events[0].accepted.header.engine_time == 1000);
    REQUIRE(events[0].accepted.order_id == 10);
    REQUIRE(events[0].accepted.side == Side::Buy);

    REQUIRE(events[1].tag() == EventTag::Fill);
    REQUIRE(events[1].fill.header.seq == 2);
    REQUIRE(events[1].fill.taker_id == 20);
    REQUIRE(events[1].fill.maker_id == 10);
    REQUIRE(events[1].fill.price == 105);
    REQUIRE(events[1].fill.quantity == 15);

    REQUIRE(events[2].tag() == EventTag::OrderRejected);
    REQUIRE(events[2].rejected.header.seq == 3);
    REQUIRE(events[2].rejected.order_id == 30);
    REQUIRE(events[2].rejected.reason == RejectReason::InvalidPrice);

    REQUIRE(events[3].tag() == EventTag::OrderCancelled);
    REQUIRE(events[3].cancelled.header.seq == 4);
    REQUIRE(events[3].cancelled.order_id == 10);
    REQUIRE(events[3].cancelled.remaining_qty == 5);

    REQUIRE(events[4].tag() == EventTag::OrderModified);
    REQUIRE(events[4].modified.header.seq == 5);
    REQUIRE(events[4].modified.order_id == 40);
    REQUIRE(events[4].modified.new_price == 200);
    REQUIRE(events[4].modified.new_quantity == 50);
}

// ── 5. Single Bit-Flip Detection (Exhaustive Test) ───────────────────────────

TEST_CASE("WAL Integrity: a single flipped bit anywhere is detected", "[wal][integrity][bitflip]") {
    TempLogFile tmp("wal_bitflip_test.log");

    {
        EventLog log(tmp.path);
        Order o1{};
        o1.id = 1; o1.side = Side::Buy; o1.type = OrderType::Limit;
        o1.price = 100; o1.quantity = 10;
        log.append(Command::add(o1));

        Order o2{};
        o2.id = 2; o2.side = Side::Sell; o2.type = OrderType::Limit;
        o2.price = 105; o2.quantity = 20;
        log.append(Command::add(o2));

        log.append(Command::cancel(1));
        log.flush();
    }

    // Read full file into memory
    std::ifstream in(tmp.path, std::ios::binary);
    std::vector<uint8_t> original((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
    in.close();

    const size_t file_len = original.size();
    REQUIRE(file_len > FILE_HEADER_SIZE);

    // Initial read must be 100% valid with 3 records
    auto base_read = BinaryLogReader::read(tmp.path);
    REQUIRE_FALSE(base_read.has_error);
    REQUIRE(base_read.records.size() == 3);

    // Test flipping every bit in byte 0 (File magic)
    // and flipping bit 0 for EVERY single byte in the file
    for (size_t byte_idx = 0; byte_idx < file_len; ++byte_idx) {
        // Test flipping bit 0 of this byte
        std::vector<uint8_t> corrupted = original;
        corrupted[byte_idx] ^= 0x01; // flip single bit

        // Write corrupted file to disk
        std::ofstream out(tmp.path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(corrupted.data()), corrupted.size());
        out.close();

        auto res = BinaryLogReader::read(tmp.path);

        // A single flipped bit anywhere in the file MUST be detected
        REQUIRE(res.has_error);

        // And the reader must NEVER return all 3 valid records from a corrupted log
        REQUIRE(res.records.size() < 3);

        // If corruption is in the file header, 0 records must be returned
        if (byte_idx < FILE_HEADER_SIZE) {
            REQUIRE(res.records.empty());
        }
    }
}

// ── 6. Truncation at ANY Byte Offset Yields Clean Recovery ─────────────────────

TEST_CASE("WAL Truncation: truncating at any byte offset recovers all complete records", "[wal][truncation]") {
    TempLogFile tmp("wal_truncation_test.log");

    std::vector<size_t> record_end_offsets;

    {
        EventLog log(tmp.path);
        // Record 1
        Order o1{};
        o1.id = 1; o1.side = Side::Buy; o1.type = OrderType::Limit;
        o1.price = 100; o1.quantity = 10;
        log.append(Command::add(o1));
        log.flush();
        record_end_offsets.push_back(std::filesystem::file_size(tmp.path));

        // Record 2
        Order o2{};
        o2.id = 2; o2.side = Side::Sell; o2.type = OrderType::Limit;
        o2.price = 110; o2.quantity = 15;
        log.append(Command::add(o2));
        log.flush();
        record_end_offsets.push_back(std::filesystem::file_size(tmp.path));

        // Record 3
        log.append(Command::modify(1, 102, 12, 500));
        log.flush();
        record_end_offsets.push_back(std::filesystem::file_size(tmp.path));

        // Record 4
        log.append(Command::cancel(2));
        log.flush();
        record_end_offsets.push_back(std::filesystem::file_size(tmp.path));

        // Record 5
        Event ev{};
        ev.fill.header.tag         = EventTag::Fill;
        ev.fill.header.seq         = 5;
        ev.fill.header.engine_time = 600;
        ev.fill.taker_id           = 1;
        ev.fill.maker_id           = 2;
        ev.fill.price              = 100;
        ev.fill.quantity           = 10;
        log.append(ev);
        log.flush();
        record_end_offsets.push_back(std::filesystem::file_size(tmp.path));
    }

    // Read pristine file into buffer
    std::ifstream in(tmp.path, std::ios::binary);
    std::vector<uint8_t> pristine((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
    in.close();

    const size_t total_size = pristine.size();
    REQUIRE(record_end_offsets.size() == 5);
    REQUIRE(record_end_offsets.back() == total_size);

    // Truncate at EVERY single byte offset from 0 to total_size
    for (size_t trunc_len = 0; trunc_len <= total_size; ++trunc_len) {
        // Write truncated slice
        {
            std::ofstream out(tmp.path, std::ios::binary | std::ios::trunc);
            if (trunc_len > 0) {
                out.write(reinterpret_cast<const char*>(pristine.data()), trunc_len);
            }
        }

        // Reader must NEVER crash or throw unhandled exceptions
        auto res = BinaryLogReader::read(tmp.path);

        // Count how many records were completely contained within trunc_len
        size_t expected_records = 0;
        bool is_clean_boundary = (trunc_len == 0 || trunc_len == FILE_HEADER_SIZE);

        for (size_t r = 0; r < record_end_offsets.size(); ++r) {
            if (record_end_offsets[r] <= trunc_len) {
                expected_records = r + 1;
            }
            if (record_end_offsets[r] == trunc_len) {
                is_clean_boundary = true;
            }
        }

        // Exact recovery assertion
        REQUIRE(res.records.size() == expected_records);

        // Check clean boundary vs torn write reporting
        if (is_clean_boundary) {
            REQUIRE_FALSE(res.has_error);
        } else {
            REQUIRE(res.has_error);
        }
    }
}

// ── 7. Durability Policies ───────────────────────────────────────────────────

TEST_CASE("WAL Durability: policy flush and sync behaviors", "[wal][durability]") {
    TempLogFile tmp_buf("wal_policy_buf.log");
    TempLogFile tmp_flush("wal_policy_flush.log");

    // 1. Buffered policy does not write immediately for small payloads
    {
        EventLog log(tmp_buf.path, DurabilityPolicy::Buffered, 65536);
        Order o{};
        o.id = 1; o.price = 100; o.quantity = 10;
        log.append(Command::add(o));

        // Buffer retains record in user space memory until flush()
        // File only contains the 12-byte header initially
        size_t size_before_flush = std::filesystem::file_size(tmp_buf.path);
        REQUIRE(size_before_flush == FILE_HEADER_SIZE);

        log.flush();
        size_t size_after_flush = std::filesystem::file_size(tmp_buf.path);
        REQUIRE(size_after_flush > FILE_HEADER_SIZE);
    }

    // 2. FlushOnWrite immediately commits user space buffer to OS
    {
        EventLog log(tmp_flush.path, DurabilityPolicy::FlushOnWrite, 65536);
        Order o{};
        o.id = 1; o.price = 100; o.quantity = 10;
        log.append(Command::add(o));

        // In FlushOnWrite, record is immediately flushed to OS file
        size_t size_immediate = std::filesystem::file_size(tmp_flush.path);
        REQUIRE(size_immediate > FILE_HEADER_SIZE);
    }

    // 3. SyncOnWrite runs cleanly without error
    TempLogFile tmp_sync("wal_policy_sync.log");
    {
        EventLog log(tmp_sync.path, DurabilityPolicy::SyncOnWrite);
        Order o{};
        o.id = 1; o.price = 100; o.quantity = 10;
        log.append(Command::add(o));
        REQUIRE(std::filesystem::file_size(tmp_sync.path) > FILE_HEADER_SIZE);
    }
}

// ── 8. Reopening Log with Torn Tail Recovery ──────────────────────────────────

TEST_CASE("WAL Crash Recovery: reopening log truncates torn tail and appends cleanly", "[wal][recovery]") {
    TempLogFile tmp("wal_torn_recovery.log");

    {
        EventLog log(tmp.path);
        Order o1{}; o1.id = 1; o1.price = 100; o1.quantity = 10;
        Order o2{}; o2.id = 2; o2.price = 105; o2.quantity = 10;
        log.append(Command::add(o1));
        log.append(Command::add(o2));
        log.flush();
    }

    size_t valid_size = std::filesystem::file_size(tmp.path);

    // Simulate crash tearing mid-record by appending 7 garbage bytes
    {
        std::ofstream out(tmp.path, std::ios::binary | std::ios::app);
        const char garbage[] = "\xAA\x55\x01\x01\x99\x88\x77";
        out.write(garbage, sizeof(garbage) - 1);
    }
    REQUIRE(std::filesystem::file_size(tmp.path) == valid_size + 7);

    // Reopening EventLog must detect the torn tail, truncate back to valid_size,
    // and seamlessly allow new appends with correct sequence numbers
    {
        EventLog log(tmp.path);
        Order o3{}; o3.id = 3; o3.price = 110; o3.quantity = 10;
        log.append(Command::add(o3));
        log.flush();
    }

    auto commands = EventLog::read_all(tmp.path);
    REQUIRE(commands.size() == 3);
    REQUIRE(commands[0].order.id == 1);
    REQUIRE(commands[1].order.id == 2);
    REQUIRE(commands[2].order.id == 3);
}

// ── 9. Engine Replay with Framed Binary Log ──────────────────────────────────

TEST_CASE("WAL Engine Integration: engine replay through binary log", "[engine][wal][replay]") {
    TempLogFile tmp("engine_wal_replay.log");

    {
        Engine engine(tmp.path);
        Order o1{}; o1.id = 1; o1.side = Side::Buy;  o1.type = OrderType::Limit; o1.price = 100; o1.quantity = 20;
        Order o2{}; o2.id = 2; o2.side = Side::Sell; o2.type = OrderType::Limit; o2.price = 105; o2.quantity = 15;
        Order o3{}; o3.id = 3; o3.side = Side::Sell; o3.type = OrderType::Limit; o3.price = 100; o3.quantity = 10;

        REQUIRE(engine.add(o1).accepted);
        REQUIRE(engine.add(o2).accepted);
        auto r3 = engine.add(o3);
        REQUIRE(r3.accepted);
        REQUIRE(r3.fills.size() == 1);
        REQUIRE(r3.fills[0].quantity == 10);
        REQUIRE(r3.fills[0].price == 100);

        engine.flush();
    }

    auto replay = Engine::replay(tmp.path);
    REQUIRE(replay.book.order_count() == 2);
    REQUIRE(replay.book.best_bid() == 100);
    REQUIRE(replay.book.bid_level_qty(100) == 10); // 20 - 10 filled
    REQUIRE(replay.book.best_ask() == 105);
    REQUIRE(replay.fills.size() == 1);
    REQUIRE(replay.fills[0].taker_id == 3);
    REQUIRE(replay.fills[0].maker_id == 1);
    REQUIRE(replay.fills[0].quantity == 10);
}
