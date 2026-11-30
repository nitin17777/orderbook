#pragma once

// ────────────────────────────────────────────────────────────────────────────
// snapshot.hpp — Checkpointing & Log Compaction for Order Book
//
// DESIGN & ARCHITECTURE
// ---------------------
// Replaying a Write-Ahead Log from inception grows without bound (O(N) in
// historical commands). Checkpoints bound recovery time to O(resting orders)
// plus O(tail commands since last checkpoint).
//
// 1. Snapshot Format:
//    - Header (60 bytes): Magic ("OBSN"), version, flags, last_wal_seq,
//      last_event_seq, next_order_id, creation timestamp, order_count,
//      level_count, and a 32-bit CRC32C over the 56 header bytes.
//    - Payload: Canonical price levels (Bids descending, Asks ascending).
//      Each level contains level side, price, queue size, and all resting
//      Order structs in exact FIFO queue priority order.
//    - Trailer: 32-bit CRC32C checksum over all payload bytes.
//
// 2. Atomic Writing:
//    Snapshots are written to a temporary file (".tmp") and synced to physical
//    storage before being atomically renamed to the target filename. Crashes
//    during a snapshot write leave the previous valid snapshot untouched.
//
// 3. Cadence & Segment Retirement:
//    Snapshots can be triggered periodically (every N operations) or on demand.
//    Once a snapshot at WAL sequence S is committed, earlier WAL records
//    (wal_seq <= S) can be safely retired via log compaction.
// ────────────────────────────────────────────────────────────────────────────

#include "orderbook/book.hpp"
#include "orderbook/event_log.hpp"
#include "orderbook/order.hpp"
#include "orderbook/types.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>
#include <algorithm>

namespace orderbook {

inline constexpr uint32_t SNAPSHOT_MAGIC          = 0x4E53424Fu; // "OBSN" in little-endian
inline constexpr uint16_t SNAPSHOT_FORMAT_VERSION = 1;
inline constexpr size_t   SNAPSHOT_HEADER_SIZE    = 60; // 56 bytes fields + 4 bytes CRC

struct SnapshotMeta {
    uint64_t  last_wal_seq{0};
    uint64_t  last_event_seq{0};
    OrderId   next_order_id{1};
    Timestamp timestamp{0};
    uint64_t  order_count{0};
    uint64_t  level_count{0};
};

struct SnapshotData {
    SnapshotMeta meta;
    OrderBook    book;
};

class SnapshotManager {
public:
    // ── Write Snapshot Atomically ────────────────────────────────────────────
    static void write_snapshot(const std::string& path,
                               const OrderBook& book,
                               uint64_t last_wal_seq,
                               uint64_t last_event_seq,
                               OrderId next_order_id,
                               Timestamp ts = 0)
    {
        if (ts == 0) {
            ts = static_cast<Timestamp>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count());
        }

        const uint64_t order_count = book.order_count();
        const uint64_t level_count = book.bids().size() + book.asks().size();

        // 1. Build Header
        std::vector<uint8_t> header;
        header.reserve(SNAPSHOT_HEADER_SIZE);

        codec::write_u32_le(header, SNAPSHOT_MAGIC);
        codec::write_u16_le(header, SNAPSHOT_FORMAT_VERSION);
        codec::write_u16_le(header, 0); // flags
        codec::write_u64_le(header, last_wal_seq);
        codec::write_u64_le(header, last_event_seq);
        codec::write_u64_le(header, next_order_id);
        codec::write_u64_le(header, ts);
        codec::write_u64_le(header, order_count);
        codec::write_u64_le(header, level_count);

        uint32_t header_crc = crc32c(header.data(), header.size());
        codec::write_u32_le(header, header_crc);

        // 2. Build Payload
        std::vector<uint8_t> payload;
        payload.reserve(level_count * 16 + order_count * 60);

        auto encode_levels = [&](const auto& levels, Side side) {
            for (const auto& [price, queue] : levels) {
                codec::write_u8(payload, static_cast<uint8_t>(side));
                codec::write_i64_le(payload, price);
                codec::write_u32_le(payload, static_cast<uint32_t>(queue.size()));

                for (const auto& o : queue) {
                    codec::write_u64_le(payload, o.id);
                    codec::write_u64_le(payload, o.user_id);
                    codec::write_u64_le(payload, o.client_order_id);
                    codec::write_i64_le(payload, o.price);
                    codec::write_u64_le(payload, o.quantity);
                    codec::write_u64_le(payload, o.filled);
                    codec::write_u64_le(payload, o.timestamp);
                    codec::write_u8(payload, static_cast<uint8_t>(o.side));
                    codec::write_u8(payload, static_cast<uint8_t>(o.type));
                    codec::write_u8(payload, static_cast<uint8_t>(o.status));
                    codec::write_u8(payload, static_cast<uint8_t>(o.tif));
                }
            }
        };

        encode_levels(book.bids(), Side::Buy);
        encode_levels(book.asks(), Side::Sell);

        // 3. Compute Payload Checksum
        uint32_t payload_crc = crc32c(payload.data(), payload.size());
        codec::write_u32_le(payload, payload_crc);

        // 4. Atomic Write: write to .tmp file, sync, then rename
        std::string tmp_path = path + ".tmp";
        {
            FILE* fp = std::fopen(tmp_path.c_str(), "wb");
            if (!fp)
                throw std::runtime_error("SnapshotManager: cannot create temp file: " + tmp_path);

            if (std::fwrite(header.data(), 1, header.size(), fp) != header.size() ||
                std::fwrite(payload.data(), 1, payload.size(), fp) != payload.size()) {
                std::fclose(fp);
                std::filesystem::remove(tmp_path);
                throw std::runtime_error("SnapshotManager: write failed: " + tmp_path);
            }

            std::fflush(fp);
#if defined(_WIN32)
            int fd = _fileno(fp);
            if (fd >= 0) _commit(fd);
#else
            int fd = fileno(fp);
            if (fd >= 0) fsync(fd);
#endif
            std::fclose(fp);
        }

        // Atomic replace
        std::filesystem::rename(tmp_path, path);
    }

    // ── Read & Validate Snapshot ─────────────────────────────────────────────
    static std::optional<SnapshotData> read_snapshot(const std::string& path) {
        if (!std::filesystem::exists(path)) return std::nullopt;

        const size_t file_size = std::filesystem::file_size(path);
        if (file_size < SNAPSHOT_HEADER_SIZE + 4) return std::nullopt;

        std::ifstream file(path, std::ios::binary);
        if (!file.is_open()) return std::nullopt;

        std::vector<uint8_t> buffer(file_size);
        file.read(reinterpret_cast<char*>(buffer.data()), file_size);
        if (!file.good() && !file.eof()) return std::nullopt;

        const uint8_t* ptr = buffer.data();
        const uint8_t* end = ptr + file_size;

        // Validate Header
        uint32_t magic = codec::read_u32_le(ptr, end);
        if (magic != SNAPSHOT_MAGIC) return std::nullopt;

        uint16_t version = codec::read_u16_le(ptr, end);
        if (version != SNAPSHOT_FORMAT_VERSION) return std::nullopt;

        uint16_t flags = codec::read_u16_le(ptr, end);
        (void)flags;

        SnapshotMeta meta;
        meta.last_wal_seq   = codec::read_u64_le(ptr, end);
        meta.last_event_seq = codec::read_u64_le(ptr, end);
        meta.next_order_id  = codec::read_u64_le(ptr, end);
        meta.timestamp      = codec::read_u64_le(ptr, end);
        meta.order_count    = codec::read_u64_le(ptr, end);
        meta.level_count    = codec::read_u64_le(ptr, end);

        uint32_t stored_header_crc = codec::read_u32_le(ptr, end);
        uint32_t calc_header_crc = crc32c(buffer.data(), 56);
        if (stored_header_crc != calc_header_crc) return std::nullopt;

        // Validate Payload CRC
        const size_t payload_len = file_size - SNAPSHOT_HEADER_SIZE - 4;
        const uint8_t* payload_start = buffer.data() + SNAPSHOT_HEADER_SIZE;
        uint32_t calc_payload_crc = crc32c(payload_start, payload_len);

        const uint8_t* trailer_ptr = buffer.data() + file_size - 4;
        uint32_t stored_payload_crc = codec::read_u32_le(trailer_ptr, end);
        if (calc_payload_crc != stored_payload_crc) return std::nullopt;

        // Reconstruct Book
        SnapshotData data;
        data.meta = meta;

        const uint8_t* p_ptr = payload_start;
        const uint8_t* p_end = payload_start + payload_len;

        for (uint64_t l = 0; l < meta.level_count; ++l) {
            Side side = static_cast<Side>(codec::read_u8(p_ptr, p_end));
            Price price = codec::read_i64_le(p_ptr, p_end);
            uint32_t count = codec::read_u32_le(p_ptr, p_end);
            (void)side;
            (void)price;

            for (uint32_t i = 0; i < count; ++i) {
                Order o{};
                o.id              = codec::read_u64_le(p_ptr, p_end);
                o.user_id         = codec::read_u64_le(p_ptr, p_end);
                o.client_order_id = codec::read_u64_le(p_ptr, p_end);
                o.price           = codec::read_i64_le(p_ptr, p_end);
                o.quantity        = codec::read_u64_le(p_ptr, p_end);
                o.filled          = codec::read_u64_le(p_ptr, p_end);
                o.timestamp       = codec::read_u64_le(p_ptr, p_end);
                o.side            = static_cast<Side>(codec::read_u8(p_ptr, p_end));
                o.type            = static_cast<OrderType>(codec::read_u8(p_ptr, p_end));
                o.status          = static_cast<OrderStatus>(codec::read_u8(p_ptr, p_end));
                o.tif             = static_cast<TimeInForce>(codec::read_u8(p_ptr, p_end));

                data.book.add(o);
            }
        }

        return data;
    }

    // ── Find Newest Valid Snapshot in Directory ──────────────────────────────
    static std::optional<std::string> find_newest_snapshot(const std::string& directory,
                                                           const std::string& prefix = "snapshot_")
    {
        if (!std::filesystem::exists(directory)) return std::nullopt;

        std::string best_path;
        uint64_t highest_seq = 0;
        bool found = false;

        for (const auto& entry : std::filesystem::directory_iterator(directory)) {
            if (!entry.is_regular_file()) continue;
            std::string filename = entry.path().filename().string();
            if (filename.rfind(prefix, 0) == 0 && filename.ends_with(".bin")) {
                auto snap = read_snapshot(entry.path().string());
                if (snap.has_value()) {
                    if (!found || snap->meta.last_wal_seq >= highest_seq) {
                        highest_seq = snap->meta.last_wal_seq;
                        best_path = entry.path().string();
                        found = true;
                    }
                }
            }
        }

        return found ? std::optional<std::string>(best_path) : std::nullopt;
    }

    // ── Prune Obsolete Snapshots ─────────────────────────────────────────────
    static size_t prune_snapshots(const std::string& directory,
                                  const std::string& prefix = "snapshot_",
                                  size_t keep_count = 2)
    {
        if (!std::filesystem::exists(directory)) return 0;

        struct SnapshotEntry {
            std::string path;
            uint64_t    seq;
        };

        std::vector<SnapshotEntry> snapshots;
        for (const auto& entry : std::filesystem::directory_iterator(directory)) {
            if (!entry.is_regular_file()) continue;
            std::string filename = entry.path().filename().string();
            if (filename.rfind(prefix, 0) == 0 && filename.ends_with(".bin")) {
                auto snap = read_snapshot(entry.path().string());
                if (snap.has_value()) {
                    snapshots.push_back({entry.path().string(), snap->meta.last_wal_seq});
                }
            }
        }

        if (snapshots.size() <= keep_count) return 0;

        // Sort ascending by sequence number
        std::sort(snapshots.begin(), snapshots.end(),
                  [](const auto& a, const auto& b) { return a.seq < b.seq; });

        size_t to_delete = snapshots.size() - keep_count;
        size_t deleted_count = 0;

        for (size_t i = 0; i < to_delete; ++i) {
            std::error_code ec;
            if (std::filesystem::remove(snapshots[i].path, ec)) {
                ++deleted_count;
            }
        }

        return deleted_count;
    }
};

} // namespace orderbook
