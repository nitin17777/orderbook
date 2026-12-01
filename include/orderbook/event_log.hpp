#pragma once

// ────────────────────────────────────────────────────────────────────────────
// event_log.hpp — Framed, Checksummed Binary Write-Ahead Log (WAL)
//
// DESIGN & DURABILITY ARCHITECTURE
// --------------------------------
// In a high-performance financial exchange or matching engine, durability and
// auditability are non-negotiable. The Write-Ahead Log (WAL) represents the
// single source of truth: every state-mutating command is persisted to disk
// before being executed against the in-memory order book.
//
// 1. Binary Framing & Endian Independence:
//    Dumping raw compiler structs (via reinterpret_cast) is brittle: it varies
//    across compiler versions, optimization flags, platform ABIs, and CPU
//    endianness, and is vulnerable to undetected torn writes or bit rot.
//    This implementation serializes every field explicitly in Little-Endian
//    byte order with strict, packed framing.
//
// 2. Data Integrity & Bit Rot Detection (CRC32C):
//    Every record is framed with a sync word (0xAA55), record version, message
//    type discriminator, sequence number, and payload length. A 32-bit CRC32C
//    (Castagnoli polynomial 0x82F63B78) checksum is computed across the entire
//    record header AND payload. A single flipped bit anywhere in the header,
//    payload, or checksum trailer is immediately detected.
//
// 3. Clean Recovery from Torn Writes:
//    Power cuts or system panics can terminate writes mid-record. The validating
//    reader parses records sequentially. If the file is truncated at ANY byte
//    offset, the reader stops cleanly at the last complete, verified record,
//    enabling zero-panic recovery.
//
// 4. Durability Policies & The Latency vs Durability Tradeoff:
//    Disk persistence involves fundamental physical tradeoffs:
//
//    Policy          | Write Latency | Throughput     | Crash Safety Guarantee
//    ----------------|---------------|----------------|----------------------------------
//    Buffered        | < 100 ns      | Millions/sec   | Flushed to OS kernel on buffer
//                    |               |                | full or explicit flush(). Process
//                    |               |                | or OS crash loses unbuffered data.
//    ----------------|---------------|----------------|----------------------------------
//    FlushOnWrite    | ~ 1 - 5 μs    | ~200k-500k/sec | Flushed to OS kernel page cache on
//                    |               |                | every write. Survives process
//                    |               |                | crashes; not power-loss safe.
//    ----------------|---------------|----------------|----------------------------------
//    SyncOnWrite     | ~ 0.1 - 2 ms  | ~1k-10k/sec    | Flushed and synced to physical
//                    | (disk/NVMe)   |                | non-volatile media via fsync/_commit.
//                    |               |                | Full ACID durability (power loss).
//    ----------------|---------------|----------------|----------------------------------
//    BatchSync       | Amortized     | ~100k-500k/sec | Buffered, and synced to disk every
//                    | ~ 2 - 10 μs   |                | N records (batch_size). Bounds
//                    |               |                | exposure window to N operations.
//
// 5. Dual Stream: Sequenced Commands vs Output Events:
//    - Sequenced Commands (WAL): Input intent logged prior to execution for
//      deterministic state-machine replication and crash recovery.
//    - Sequenced Events: Output facts emitted post-execution for downstream
//      consumers (market data feed, audit log, clearing) without needing engine
//      re-execution.
//    EventLog supports logging Commands, Events, or generic framed records, and
//    acts as an EventSink directly.
// ────────────────────────────────────────────────────────────────────────────

#include "orderbook/command.hpp"
#include "orderbook/events.hpp"
#include "orderbook/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace orderbook {

// ── CRC32C (Castagnoli) ───────────────────────────────────────────────────────
// Polynomial: 0x82F63B78 (reversed).
// Provides superior error detection properties (Hamming distance) compared to
// standard IEEE 802.3 CRC32 for network and storage blocks.
namespace detail {

constexpr uint32_t CRC32C_POLYNOMIAL = 0x82F63B78u;

constexpr auto make_crc32c_table() {
    std::array<uint32_t, 256> table{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t crc = i;
        for (uint32_t j = 0; j < 8; ++j) {
            crc = (crc >> 1) ^ ((crc & 1) ? CRC32C_POLYNOMIAL : 0);
        }
        table[i] = crc;
    }
    return table;
}

inline constexpr auto CRC32C_TABLE = make_crc32c_table();

} // namespace detail

inline uint32_t crc32c(const void* data, size_t length, uint32_t initial_crc = 0xFFFFFFFFu) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t crc = initial_crc;
    for (size_t i = 0; i < length; ++i) {
        crc = detail::CRC32C_TABLE[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

// ── Durability Policy ────────────────────────────────────────────────────────
enum class DurabilityPolicy {
    Buffered,     // In-memory buffer; flush to OS only when full or flush() called
    FlushOnWrite, // Flush user-space buffer to OS page cache after every record
    SyncOnWrite,  // Flush to OS and commit to non-volatile disk after every record
    BatchSync     // Buffer records, committing to hardware disk every batch_size records
};

// ── File & Record Framing Constants ──────────────────────────────────────────
inline constexpr uint32_t FILE_MAGIC            = 0x474C424Fu; // "OBLG" in little-endian
inline constexpr uint16_t FILE_FORMAT_VERSION   = 1;
inline constexpr size_t   FILE_HEADER_SIZE      = 12; // Magic(4) + Ver(2) + Flags(2) + CRC(4)

inline constexpr uint16_t RECORD_MAGIC          = 0xAA55u;
inline constexpr uint8_t  RECORD_FORMAT_VERSION = 1;
inline constexpr size_t   RECORD_HEADER_SIZE    = 16; // Magic(2) + Ver(1) + MsgType(1) + Len(4) + Seq(8)
inline constexpr size_t   RECORD_TRAILER_SIZE   = 4;  // CRC32C(4)
inline constexpr size_t   RECORD_OVERHEAD       = RECORD_HEADER_SIZE + RECORD_TRAILER_SIZE; // 20 bytes
inline constexpr uint32_t MAX_PAYLOAD_SIZE      = 16 * 1024 * 1024; // 16 MB sanity guard

// ── Message Types ────────────────────────────────────────────────────────────
enum class RecordType : uint8_t {
    // Commands (0x01 - 0x0F)
    CommandAddOrder        = 0x01,
    CommandCancelOrder     = 0x02,
    CommandModifyOrder     = 0x03,

    // Events (0x10 - 0x2F)
    EventOrderAccepted     = 0x10,
    EventOrderRejected     = 0x11,
    EventFill              = 0x12,
    EventOrderCancelled    = 0x13,
    EventCancelRejected    = 0x14,
    EventOrderModified     = 0x15,

    // Generic / Custom
    CustomPayload          = 0xFF
};

// ── Field-by-Field Little-Endian Codec ────────────────────────────────────────
namespace codec {

inline void write_u8(std::vector<uint8_t>& buf, uint8_t val) {
    buf.push_back(val);
}

inline void write_u16_le(std::vector<uint8_t>& buf, uint16_t val) {
    buf.push_back(static_cast<uint8_t>(val & 0xFF));
    buf.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
}

inline void write_u32_le(std::vector<uint8_t>& buf, uint32_t val) {
    buf.push_back(static_cast<uint8_t>(val & 0xFF));
    buf.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
    buf.push_back(static_cast<uint8_t>((val >> 16) & 0xFF));
    buf.push_back(static_cast<uint8_t>((val >> 24) & 0xFF));
}

inline void write_u64_le(std::vector<uint8_t>& buf, uint64_t val) {
    for (int i = 0; i < 8; ++i) {
        buf.push_back(static_cast<uint8_t>((val >> (i * 8)) & 0xFF));
    }
}

inline void write_i64_le(std::vector<uint8_t>& buf, int64_t val) {
    write_u64_le(buf, static_cast<uint64_t>(val));
}

inline uint8_t read_u8(const uint8_t*& ptr, const uint8_t* end) {
    if (ptr >= end) throw std::runtime_error("Unexpected end of payload reading uint8");
    return *ptr++;
}

inline uint16_t read_u16_le(const uint8_t*& ptr, const uint8_t* end) {
    if (ptr + 2 > end) throw std::runtime_error("Unexpected end of payload reading uint16");
    uint16_t val = static_cast<uint16_t>(ptr[0]) |
                  (static_cast<uint16_t>(ptr[1]) << 8);
    ptr += 2;
    return val;
}

inline uint32_t read_u32_le(const uint8_t*& ptr, const uint8_t* end) {
    if (ptr + 4 > end) throw std::runtime_error("Unexpected end of payload reading uint32");
    uint32_t val = static_cast<uint32_t>(ptr[0]) |
                  (static_cast<uint32_t>(ptr[1]) << 8) |
                  (static_cast<uint32_t>(ptr[2]) << 16) |
                  (static_cast<uint32_t>(ptr[3]) << 24);
    ptr += 4;
    return val;
}

inline uint64_t read_u64_le(const uint8_t*& ptr, const uint8_t* end) {
    if (ptr + 8 > end) throw std::runtime_error("Unexpected end of payload reading uint64");
    uint64_t val = 0;
    for (int i = 0; i < 8; ++i) {
        val |= (static_cast<uint64_t>(ptr[i]) << (i * 8));
    }
    ptr += 8;
    return val;
}

inline int64_t read_i64_le(const uint8_t*& ptr, const uint8_t* end) {
    return static_cast<int64_t>(read_u64_le(ptr, end));
}

} // namespace codec

// ── Record Representation ────────────────────────────────────────────────────
struct LogRecord {
    uint8_t              msg_type{0};
    uint64_t             sequence_number{0};
    std::vector<uint8_t> payload;

    bool is_command() const {
        return msg_type >= static_cast<uint8_t>(RecordType::CommandAddOrder) &&
               msg_type <= static_cast<uint8_t>(RecordType::CommandModifyOrder);
    }

    bool is_event() const {
        return msg_type >= static_cast<uint8_t>(RecordType::EventOrderAccepted) &&
               msg_type <= static_cast<uint8_t>(RecordType::EventOrderModified);
    }

    // Convert payload to Command struct
    Command as_command() const {
        const uint8_t* ptr = payload.data();
        const uint8_t* end = ptr + payload.size();

        if (msg_type == static_cast<uint8_t>(RecordType::CommandAddOrder)) {
            Order o{};
            o.id              = codec::read_u64_le(ptr, end);
            o.user_id         = codec::read_u64_le(ptr, end);
            o.client_order_id = codec::read_u64_le(ptr, end);
            o.price           = codec::read_i64_le(ptr, end);
            o.quantity        = codec::read_u64_le(ptr, end);
            o.filled          = codec::read_u64_le(ptr, end);
            o.timestamp       = codec::read_u64_le(ptr, end);
            o.side            = static_cast<Side>(codec::read_u8(ptr, end));
            o.type            = static_cast<OrderType>(codec::read_u8(ptr, end));
            o.status          = static_cast<OrderStatus>(codec::read_u8(ptr, end));
            o.tif             = static_cast<TimeInForce>(codec::read_u8(ptr, end));
            return Command::add(o);
        } else if (msg_type == static_cast<uint8_t>(RecordType::CommandCancelOrder)) {
            OrderId cancel_id = codec::read_u64_le(ptr, end);
            return Command::cancel(cancel_id);
        } else if (msg_type == static_cast<uint8_t>(RecordType::CommandModifyOrder)) {
            OrderId   id        = codec::read_u64_le(ptr, end);
            Price     new_price = codec::read_i64_le(ptr, end);
            Quantity  new_qty   = codec::read_u64_le(ptr, end);
            Timestamp ts        = codec::read_u64_le(ptr, end);
            return Command::modify(id, new_price, new_qty, ts);
        }

        throw std::runtime_error("Record is not a valid Command type: " + std::to_string(msg_type));
    }

    // Convert payload to Event union
    Event as_event() const {
        const uint8_t* ptr = payload.data();
        const uint8_t* end = ptr + payload.size();

        Event ev{};
        if (msg_type == static_cast<uint8_t>(RecordType::EventOrderAccepted)) {
            ev.accepted.header.tag         = EventTag::OrderAccepted;
            ev.accepted.header.seq         = codec::read_u64_le(ptr, end);
            ev.accepted.header.engine_time = codec::read_u64_le(ptr, end);
            ev.accepted.order_id           = codec::read_u64_le(ptr, end);
            ev.accepted.side               = static_cast<Side>(codec::read_u8(ptr, end));
            ev.accepted.order_type         = static_cast<OrderType>(codec::read_u8(ptr, end));
            ev.accepted.tif                = static_cast<TimeInForce>(codec::read_u8(ptr, end));
            return ev;
        } else if (msg_type == static_cast<uint8_t>(RecordType::EventOrderRejected)) {
            ev.rejected.header.tag         = EventTag::OrderRejected;
            ev.rejected.header.seq         = codec::read_u64_le(ptr, end);
            ev.rejected.header.engine_time = codec::read_u64_le(ptr, end);
            ev.rejected.order_id           = codec::read_u64_le(ptr, end);
            ev.rejected.reason             = static_cast<RejectReason>(codec::read_u8(ptr, end));
            return ev;
        } else if (msg_type == static_cast<uint8_t>(RecordType::EventFill)) {
            ev.fill.header.tag         = EventTag::Fill;
            ev.fill.header.seq         = codec::read_u64_le(ptr, end);
            ev.fill.header.engine_time = codec::read_u64_le(ptr, end);
            ev.fill.taker_id           = codec::read_u64_le(ptr, end);
            ev.fill.maker_id           = codec::read_u64_le(ptr, end);
            ev.fill.price              = codec::read_i64_le(ptr, end);
            ev.fill.quantity           = codec::read_u64_le(ptr, end);
            return ev;
        } else if (msg_type == static_cast<uint8_t>(RecordType::EventOrderCancelled)) {
            ev.cancelled.header.tag         = EventTag::OrderCancelled;
            ev.cancelled.header.seq         = codec::read_u64_le(ptr, end);
            ev.cancelled.header.engine_time = codec::read_u64_le(ptr, end);
            ev.cancelled.order_id           = codec::read_u64_le(ptr, end);
            ev.cancelled.remaining_qty      = codec::read_u64_le(ptr, end);
            return ev;
        } else if (msg_type == static_cast<uint8_t>(RecordType::EventCancelRejected)) {
            ev.cancel_rejected.header.tag         = EventTag::CancelRejected;
            ev.cancel_rejected.header.seq         = codec::read_u64_le(ptr, end);
            ev.cancel_rejected.header.engine_time = codec::read_u64_le(ptr, end);
            ev.cancel_rejected.order_id           = codec::read_u64_le(ptr, end);
            ev.cancel_rejected.reason             = static_cast<RejectReason>(codec::read_u8(ptr, end));
            return ev;
        } else if (msg_type == static_cast<uint8_t>(RecordType::EventOrderModified)) {
            ev.modified.header.tag         = EventTag::OrderModified;
            ev.modified.header.seq         = codec::read_u64_le(ptr, end);
            ev.modified.header.engine_time = codec::read_u64_le(ptr, end);
            ev.modified.order_id           = codec::read_u64_le(ptr, end);
            ev.modified.new_price          = codec::read_i64_le(ptr, end);
            ev.modified.new_quantity       = codec::read_u64_le(ptr, end);
            ev.modified.side               = static_cast<Side>(codec::read_u8(ptr, end));
            return ev;
        }

        throw std::runtime_error("Record is not a valid Event type: " + std::to_string(msg_type));
    }
};

// ── Reader Diagnostic Result ─────────────────────────────────────────────────
struct LogReadResult {
    std::vector<LogRecord> records;
    size_t                 valid_bytes_read{0};
    bool                   has_error{false};
    std::string            error_message{};
    size_t                 error_offset{0};
};

// ── Binary Log Reader ────────────────────────────────────────────────────────
class BinaryLogReader {
public:
    static LogReadResult read(const std::string& path) {
        LogReadResult result;

        if (!std::filesystem::exists(path)) {
            result.has_error = true;
            result.error_message = "File does not exist: " + path;
            return result;
        }

        const size_t file_size = std::filesystem::file_size(path);
        if (file_size == 0) {
            // Clean empty file
            return result;
        }

        if (file_size < FILE_HEADER_SIZE) {
            result.has_error = true;
            result.error_message = "Incomplete file header (file size < " + std::to_string(FILE_HEADER_SIZE) + " bytes)";
            result.error_offset = file_size;
            return result;
        }

        std::ifstream file(path, std::ios::binary);
        if (!file.is_open()) {
            result.has_error = true;
            result.error_message = "Cannot open file for reading: " + path;
            return result;
        }

        std::vector<uint8_t> buffer(file_size);
        file.read(reinterpret_cast<char*>(buffer.data()), file_size);
        if (!file.good() && !file.eof()) {
            result.has_error = true;
            result.error_message = "I/O error reading file contents";
            return result;
        }

        // Validate File Header
        const uint8_t* ptr = buffer.data();
        const uint8_t* file_end = ptr + file_size;

        uint32_t magic = codec::read_u32_le(ptr, file_end);
        if (magic != FILE_MAGIC) {
            result.has_error = true;
            result.error_message = "Invalid file magic header";
            result.error_offset = 0;
            return result;
        }

        uint16_t version = codec::read_u16_le(ptr, file_end);
        if (version != FILE_FORMAT_VERSION) {
            result.has_error = true;
            result.error_message = "Unsupported file format version: " + std::to_string(version);
            result.error_offset = 4;
            return result;
        }

        uint16_t flags = codec::read_u16_le(ptr, file_end);
        (void)flags;

        uint32_t stored_header_crc = codec::read_u32_le(ptr, file_end);
        uint32_t calc_header_crc = crc32c(buffer.data(), 8);
        if (stored_header_crc != calc_header_crc) {
            result.has_error = true;
            result.error_message = "Corrupted file header CRC32C checksum";
            result.error_offset = 8;
            return result;
        }

        result.valid_bytes_read = FILE_HEADER_SIZE;
        size_t offset = FILE_HEADER_SIZE;

        // Iterate Records
        while (offset < file_size) {
            if (offset + RECORD_HEADER_SIZE > file_size) {
                result.has_error = true;
                result.error_message = "Incomplete record header (torn write)";
                result.error_offset = offset;
                break;
            }

            const uint8_t* rec_header = buffer.data() + offset;
            const uint8_t* h_ptr = rec_header;
            const uint8_t* h_end = rec_header + RECORD_HEADER_SIZE;

            uint16_t rec_magic   = codec::read_u16_le(h_ptr, h_end);
            uint8_t  rec_ver     = codec::read_u8(h_ptr, h_end);
            uint8_t  msg_type    = codec::read_u8(h_ptr, h_end);
            uint32_t payload_len = codec::read_u32_le(h_ptr, h_end);
            uint64_t seq         = codec::read_u64_le(h_ptr, h_end);

            if (rec_magic != RECORD_MAGIC) {
                result.has_error = true;
                result.error_message = "Invalid record magic marker";
                result.error_offset = offset;
                break;
            }

            if (rec_ver != RECORD_FORMAT_VERSION) {
                result.has_error = true;
                result.error_message = "Unsupported record format version: " + std::to_string(rec_ver);
                result.error_offset = offset + 2;
                break;
            }

            if (payload_len > MAX_PAYLOAD_SIZE) {
                result.has_error = true;
                result.error_message = "Record payload length exceeds maximum allowable limit: " + std::to_string(payload_len);
                result.error_offset = offset + 4;
                break;
            }

            const size_t total_rec_size = RECORD_HEADER_SIZE + payload_len + RECORD_TRAILER_SIZE;
            if (offset + total_rec_size > file_size) {
                result.has_error = true;
                result.error_message = "Incomplete record payload or checksum trailer (torn write)";
                result.error_offset = offset;
                break;
            }

            // Checksum check: covers RECORD_HEADER_SIZE + payload_len
            uint32_t expected_crc = crc32c(buffer.data() + offset, RECORD_HEADER_SIZE + payload_len);

            const uint8_t* trailer_ptr = buffer.data() + offset + RECORD_HEADER_SIZE + payload_len;
            const uint8_t* trailer_end = trailer_ptr + RECORD_TRAILER_SIZE;
            uint32_t stored_crc = codec::read_u32_le(trailer_ptr, trailer_end);

            if (expected_crc != stored_crc) {
                result.has_error = true;
                result.error_message = "CRC32C checksum mismatch (corrupted record)";
                result.error_offset = offset;
                break;
            }

            // Valid record verified
            LogRecord rec;
            rec.msg_type = msg_type;
            rec.sequence_number = seq;
            rec.payload.assign(buffer.data() + offset + RECORD_HEADER_SIZE,
                               buffer.data() + offset + RECORD_HEADER_SIZE + payload_len);

            result.records.push_back(std::move(rec));
            offset += total_rec_size;
            result.valid_bytes_read = offset;
        }

        return result;
    }
};

// ── EventLog (Write-Ahead Log) ───────────────────────────────────────────────
class EventLog {
public:
    explicit EventLog(const std::string& path,
                      DurabilityPolicy policy = DurabilityPolicy::Buffered,
                      size_t buffer_capacity = 65536)
        : path_(path)
        , policy_(policy)
        , buffer_capacity_(buffer_capacity)
    {
        scratch_payload_.reserve(256);
        scratch_frame_.reserve(256);
        init_file();
    }

    ~EventLog() {
        close();
    }

    // Non-copyable, movable
    EventLog(const EventLog&) = delete;
    EventLog& operator=(const EventLog&) = delete;

    EventLog(EventLog&& other) noexcept {
        *this = std::move(other);
    }

    EventLog& operator=(EventLog&& other) noexcept {
        if (this != &other) {
            close();
            path_                 = std::move(other.path_);
            policy_               = other.policy_;
            buffer_capacity_      = other.buffer_capacity_;
            batch_size_           = other.batch_size_;
            uncommitted_records_  = other.uncommitted_records_;
            next_seq_             = other.next_seq_;
            fp_                   = other.fp_;
            buffer_               = std::move(other.buffer_);
            other.fp_             = nullptr;
        }
        return *this;
    }

    // Set batch size for DurabilityPolicy::BatchSync
    void set_batch_size(size_t n) { batch_size_ = n > 0 ? n : 1; }

    // Deterministic fault-injection hook: simulate ENOSPC once total bytes exceed limit
    void set_write_byte_limit(size_t max_bytes) noexcept { max_bytes_limit_ = max_bytes; }
    size_t bytes_written() const noexcept { return bytes_written_total_; }

    // ── Append Command (for Engine state machine replication WAL) ────────────
    void append(const Command& cmd) {
        scratch_payload_.clear();
        auto& payload = scratch_payload_;
        uint8_t msg_type = 0;

        if (cmd.type == CommandType::AddOrder) {
            msg_type = static_cast<uint8_t>(RecordType::CommandAddOrder);
            codec::write_u64_le(payload, cmd.order.id);
            codec::write_u64_le(payload, cmd.order.user_id);
            codec::write_u64_le(payload, cmd.order.client_order_id);
            codec::write_i64_le(payload, cmd.order.price);
            codec::write_u64_le(payload, cmd.order.quantity);
            codec::write_u64_le(payload, cmd.order.filled);
            codec::write_u64_le(payload, cmd.order.timestamp);
            codec::write_u8(payload, static_cast<uint8_t>(cmd.order.side));
            codec::write_u8(payload, static_cast<uint8_t>(cmd.order.type));
            codec::write_u8(payload, static_cast<uint8_t>(cmd.order.status));
            codec::write_u8(payload, static_cast<uint8_t>(cmd.order.tif));
        } else if (cmd.type == CommandType::CancelOrder) {
            msg_type = static_cast<uint8_t>(RecordType::CommandCancelOrder);
            codec::write_u64_le(payload, cmd.cancel_id);
        } else if (cmd.type == CommandType::ModifyOrder) {
            msg_type = static_cast<uint8_t>(RecordType::CommandModifyOrder);
            codec::write_u64_le(payload, cmd.mod.id);
            codec::write_i64_le(payload, cmd.mod.new_price);
            codec::write_u64_le(payload, cmd.mod.new_quantity);
            codec::write_u64_le(payload, cmd.mod.timestamp);
        } else {
            throw std::runtime_error("Unknown command type in EventLog::append");
        }

        append_raw(msg_type, next_seq_, payload.data(), payload.size());
        ++next_seq_;
    }

    // ── Append Event (for downstream consumers and audit logging) ───────────
    void append(const Event& ev) {
        scratch_payload_.clear();
        auto& payload = scratch_payload_;
        uint8_t msg_type = 0;

        switch (ev.header.tag) {
            case EventTag::OrderAccepted:
                msg_type = static_cast<uint8_t>(RecordType::EventOrderAccepted);
                codec::write_u64_le(payload, ev.accepted.header.seq);
                codec::write_u64_le(payload, ev.accepted.header.engine_time);
                codec::write_u64_le(payload, ev.accepted.order_id);
                codec::write_u8(payload, static_cast<uint8_t>(ev.accepted.side));
                codec::write_u8(payload, static_cast<uint8_t>(ev.accepted.order_type));
                codec::write_u8(payload, static_cast<uint8_t>(ev.accepted.tif));
                break;
            case EventTag::OrderRejected:
                msg_type = static_cast<uint8_t>(RecordType::EventOrderRejected);
                codec::write_u64_le(payload, ev.rejected.header.seq);
                codec::write_u64_le(payload, ev.rejected.header.engine_time);
                codec::write_u64_le(payload, ev.rejected.order_id);
                codec::write_u8(payload, static_cast<uint8_t>(ev.rejected.reason));
                break;
            case EventTag::Fill:
                msg_type = static_cast<uint8_t>(RecordType::EventFill);
                codec::write_u64_le(payload, ev.fill.header.seq);
                codec::write_u64_le(payload, ev.fill.header.engine_time);
                codec::write_u64_le(payload, ev.fill.taker_id);
                codec::write_u64_le(payload, ev.fill.maker_id);
                codec::write_i64_le(payload, ev.fill.price);
                codec::write_u64_le(payload, ev.fill.quantity);
                break;
            case EventTag::OrderCancelled:
                msg_type = static_cast<uint8_t>(RecordType::EventOrderCancelled);
                codec::write_u64_le(payload, ev.cancelled.header.seq);
                codec::write_u64_le(payload, ev.cancelled.header.engine_time);
                codec::write_u64_le(payload, ev.cancelled.order_id);
                codec::write_u64_le(payload, ev.cancelled.remaining_qty);
                break;
            case EventTag::CancelRejected:
                msg_type = static_cast<uint8_t>(RecordType::EventCancelRejected);
                codec::write_u64_le(payload, ev.cancel_rejected.header.seq);
                codec::write_u64_le(payload, ev.cancel_rejected.header.engine_time);
                codec::write_u64_le(payload, ev.cancel_rejected.order_id);
                codec::write_u8(payload, static_cast<uint8_t>(ev.cancel_rejected.reason));
                break;
            case EventTag::OrderModified:
                msg_type = static_cast<uint8_t>(RecordType::EventOrderModified);
                codec::write_u64_le(payload, ev.modified.header.seq);
                codec::write_u64_le(payload, ev.modified.header.engine_time);
                codec::write_u64_le(payload, ev.modified.order_id);
                codec::write_i64_le(payload, ev.modified.new_price);
                codec::write_u64_le(payload, ev.modified.new_quantity);
                codec::write_u8(payload, static_cast<uint8_t>(ev.modified.side));
                break;
        }

        append_raw(msg_type, ev.header.seq, payload.data(), payload.size());
    }

    // Allows EventLog to satisfy the EventSink concept directly:
    //   engine.add(order, log);
    void operator()(const Event& ev) {
        append(ev);
    }

    // ── Low-Level Framed Append ──────────────────────────────────────────────
    void append_raw(uint8_t msg_type, uint64_t seq, const uint8_t* payload, size_t payload_len) {
        if (!fp_)
            throw std::runtime_error("EventLog: file is not open for writing: " + path_);

        if (payload_len > MAX_PAYLOAD_SIZE)
            throw std::runtime_error("EventLog: payload size exceeds maximum limit");

        const size_t frame_size = RECORD_OVERHEAD + payload_len;
        if (bytes_written_total_ + frame_size > max_bytes_limit_) {
            throw std::runtime_error("EventLog: simulated disk full (ENOSPC)");
        }
        scratch_frame_.clear();
        if (scratch_frame_.capacity() < frame_size) {
            scratch_frame_.reserve(frame_size);
        }
        auto& frame = scratch_frame_;

        // 1. Record Header (16 bytes)
        codec::write_u16_le(frame, RECORD_MAGIC);
        codec::write_u8(frame, RECORD_FORMAT_VERSION);
        codec::write_u8(frame, msg_type);
        codec::write_u32_le(frame, static_cast<uint32_t>(payload_len));
        codec::write_u64_le(frame, seq);

        // 2. Payload bytes
        if (payload_len > 0 && payload != nullptr) {
            frame.insert(frame.end(), payload, payload + payload_len);
        }

        // 3. Compute CRC32C over Header + Payload
        uint32_t checksum = crc32c(frame.data(), frame.size());
        codec::write_u32_le(frame, checksum);

        // 4. Buffer write
        if (buffer_.size() + frame.size() > buffer_capacity_) {
            flush_internal_buffer();
        }
        bytes_written_total_ += frame.size();

        if (frame.size() >= buffer_capacity_) {
            // Write directly to file
            size_t written = std::fwrite(frame.data(), 1, frame.size(), fp_);
            if (written != frame.size()) {
                throw std::runtime_error("EventLog: disk write failure in: " + path_);
            }
        } else {
            buffer_.insert(buffer_.end(), frame.begin(), frame.end());
        }

        // 5. Apply Durability Policy
        switch (policy_) {
            case DurabilityPolicy::Buffered:
                break;
            case DurabilityPolicy::FlushOnWrite:
                flush();
                break;
            case DurabilityPolicy::SyncOnWrite:
                sync();
                break;
            case DurabilityPolicy::BatchSync:
                ++uncommitted_records_;
                if (uncommitted_records_ >= batch_size_) {
                    sync();
                    uncommitted_records_ = 0;
                }
                break;
        }
    }

    // Flush in-memory buffer to OS page cache
    void flush() {
        if (!fp_) return;
        flush_internal_buffer();
        std::fflush(fp_);
    }

    // Flush in-memory buffer to OS AND sync to physical storage hardware
    void sync() {
        if (!fp_) return;
        flush();
#if defined(_WIN32)
        int fd = _fileno(fp_);
        if (fd >= 0) {
            _commit(fd);
        }
#else
        int fd = fileno(fp_);
        if (fd >= 0) {
            fsync(fd);
        }
#endif
    }

    // ── Log Compaction & Segment Retirement ──────────────────────────────────
    // Rewrites the WAL file keeping only records with sequence_number > max_seq.
    // Earlier records are retired because they are already captured in a snapshot.
    // Atomically replaces the log file and returns the count of retired records.
    size_t compact_up_to(uint64_t max_seq) {
        if (!fp_) return 0;
        flush();

        auto res = BinaryLogReader::read(path_);
        if (res.records.empty()) return 0;

        std::vector<LogRecord> surviving;
        surviving.reserve(res.records.size());
        size_t retired_count = 0;

        for (auto& rec : res.records) {
            if (rec.sequence_number <= max_seq) {
                ++retired_count;
            } else {
                surviving.push_back(std::move(rec));
            }
        }

        if (retired_count == 0) return 0;

        // Close current file before replacing
        std::fclose(fp_);
        fp_ = nullptr;

        std::string tmp_path = path_ + ".compact.tmp";
        {
            FILE* tmp_fp = std::fopen(tmp_path.c_str(), "wb");
            if (!tmp_fp) {
                // Reopen original file on error
                fp_ = std::fopen(path_.c_str(), "a+b");
                throw std::runtime_error("EventLog: cannot create compaction temp file: " + tmp_path);
            }

            // Write File Header
            std::vector<uint8_t> header;
            header.reserve(FILE_HEADER_SIZE);
            codec::write_u32_le(header, FILE_MAGIC);
            codec::write_u16_le(header, FILE_FORMAT_VERSION);
            codec::write_u16_le(header, 0);
            uint32_t header_crc = crc32c(header.data(), header.size());
            codec::write_u32_le(header, header_crc);

            std::fwrite(header.data(), 1, header.size(), tmp_fp);

            // Write surviving records
            for (const auto& rec : surviving) {
                std::vector<uint8_t> frame;
                frame.reserve(RECORD_OVERHEAD + rec.payload.size());
                codec::write_u16_le(frame, RECORD_MAGIC);
                codec::write_u8(frame, RECORD_FORMAT_VERSION);
                codec::write_u8(frame, rec.msg_type);
                codec::write_u32_le(frame, static_cast<uint32_t>(rec.payload.size()));
                codec::write_u64_le(frame, rec.sequence_number);
                if (!rec.payload.empty()) {
                    frame.insert(frame.end(), rec.payload.begin(), rec.payload.end());
                }
                uint32_t chk = crc32c(frame.data(), frame.size());
                codec::write_u32_le(frame, chk);
                std::fwrite(frame.data(), 1, frame.size(), tmp_fp);
            }

            std::fflush(tmp_fp);
#if defined(_WIN32)
            int fd = _fileno(tmp_fp);
            if (fd >= 0) _commit(fd);
#else
            int fd = fileno(tmp_fp);
            if (fd >= 0) fsync(fd);
#endif
            std::fclose(tmp_fp);
        }

        // Atomically replace original file
        std::filesystem::rename(tmp_path, path_);

        // Reopen log file in append mode
        fp_ = std::fopen(path_.c_str(), "a+b");
        if (!fp_) {
            throw std::runtime_error("EventLog: cannot reopen compacted file: " + path_);
        }

        return retired_count;
    }

    // ── Static Reader Methods ────────────────────────────────────────────────

    // Read all commands from log file (stops at first invalid or incomplete record)
    static std::vector<Command> read_all(const std::string& path) {
        auto res = BinaryLogReader::read(path);
        std::vector<Command> commands;
        for (const auto& rec : res.records) {
            if (rec.is_command()) {
                commands.push_back(rec.as_command());
            }
        }
        return commands;
    }

    // Read all events from log file (stops at first invalid or incomplete record)
    static std::vector<Event> read_events(const std::string& path) {
        auto res = BinaryLogReader::read(path);
        std::vector<Event> events;
        for (const auto& rec : res.records) {
            if (rec.is_event()) {
                events.push_back(rec.as_event());
            }
        }
        return events;
    }

    // Read all generic records with full detail
    static LogReadResult read_detailed(const std::string& path) {
        return BinaryLogReader::read(path);
    }

    const std::string& path() const { return path_; }
    uint64_t next_seq() const { return next_seq_; }
    uint64_t last_appended_seq() const { return next_seq_ > 1 ? next_seq_ - 1 : 0; }
    DurabilityPolicy policy() const { return policy_; }

private:
    void flush_internal_buffer() {
        if (!fp_ || buffer_.empty()) return;
        size_t written = std::fwrite(buffer_.data(), 1, buffer_.size(), fp_);
        if (written != buffer_.size()) {
            throw std::runtime_error("EventLog: write failed in flush_internal_buffer: " + path_);
        }
        buffer_.clear();
    }

    void init_file() {
        buffer_.reserve(buffer_capacity_);

        bool file_exists = std::filesystem::exists(path_);
        size_t existing_size = file_exists ? std::filesystem::file_size(path_) : 0;

        if (!file_exists || existing_size == 0) {
            // Create fresh log file and write File Header
            fp_ = std::fopen(path_.c_str(), "w+b");
            if (!fp_)
                throw std::runtime_error("EventLog: cannot create file: " + path_);

            std::vector<uint8_t> header;
            header.reserve(FILE_HEADER_SIZE);
            codec::write_u32_le(header, FILE_MAGIC);
            codec::write_u16_le(header, FILE_FORMAT_VERSION);
            codec::write_u16_le(header, 0); // reserved flags

            uint32_t header_crc = crc32c(header.data(), header.size());
            codec::write_u32_le(header, header_crc);

            size_t written = std::fwrite(header.data(), 1, header.size(), fp_);
            if (written != header.size())
                throw std::runtime_error("EventLog: failed to write file header in: " + path_);

            std::fflush(fp_);
            next_seq_ = 1;
        } else {
            // Existing file: validate and recover cleanly
            auto res = BinaryLogReader::read(path_);
            if (res.has_error && res.valid_bytes_read < FILE_HEADER_SIZE) {
                throw std::runtime_error("EventLog: existing file has corrupted header: " + res.error_message);
            }

            // If file had a torn trailing write, truncate to last valid complete record
            if (res.valid_bytes_read < existing_size) {
                std::filesystem::resize_file(path_, res.valid_bytes_read);
            }

            // Find next sequence number
            for (const auto& rec : res.records) {
                if (rec.sequence_number >= next_seq_) {
                    next_seq_ = rec.sequence_number + 1;
                }
            }
            if (next_seq_ == 0) next_seq_ = 1;

            fp_ = std::fopen(path_.c_str(), "a+b");
            if (!fp_)
                throw std::runtime_error("EventLog: cannot open file for append: " + path_);
        }
    }

    void close() {
        if (fp_) {
            try {
                flush();
            } catch (...) {}
            std::fclose(fp_);
            fp_ = nullptr;
        }
    }

    std::string          path_;
    DurabilityPolicy     policy_{DurabilityPolicy::Buffered};
    size_t               buffer_capacity_{65536};
    size_t               batch_size_{100};
    size_t               uncommitted_records_{0};
    uint64_t             next_seq_{1};
    FILE*                fp_{nullptr};
    std::vector<uint8_t> buffer_;
    std::vector<uint8_t> scratch_payload_;
    std::vector<uint8_t> scratch_frame_;
    size_t               bytes_written_total_{0};
    size_t               max_bytes_limit_{std::numeric_limits<size_t>::max()};
};

static_assert(EventSink<EventLog>, "EventLog must satisfy EventSink concept");

} // namespace orderbook
