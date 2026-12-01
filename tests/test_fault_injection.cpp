#include <catch2/catch_test_macros.hpp>
#include "orderbook/engine.hpp"
#include "orderbook/market_simulator.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
#endif

using namespace orderbook;

namespace {

// Build an independent reference OrderBook from the newest valid snapshot + valid WAL prefix
uint64_t compute_reference_state_hash(const std::string& log_path, const std::string& snap_dir) {
    OrderBook ref_book;
    uint64_t snap_wal_seq = 0;

    auto snap_opt = SnapshotManager::find_newest_snapshot(snap_dir);
    if (snap_opt.has_value()) {
        auto snap_data = SnapshotManager::read_snapshot(*snap_opt);
        if (snap_data.has_value()) {
            ref_book = std::move(snap_data->book);
            snap_wal_seq = snap_data->meta.last_wal_seq;
        }
    }

    auto read_res = BinaryLogReader::read(log_path);
    for (const auto& rec : read_res.records) {
        if (rec.sequence_number <= snap_wal_seq) continue;
        if (rec.is_command()) {
            Command cmd = rec.as_command();
            if (cmd.type == CommandType::AddOrder) {
                ref_book.add(cmd.order);
            } else if (cmd.type == CommandType::CancelOrder) {
                ref_book.cancel(cmd.cancel_id);
            } else if (cmd.type == CommandType::ModifyOrder) {
                ref_book.modify(cmd.mod.id, cmd.mod.new_price, cmd.mod.new_quantity, cmd.mod.timestamp);
            }
        }
    }
    return ref_book.state_hash();
}

} // namespace

TEST_CASE("Fault Injection - 100 Seeded Crash Cycles with Torn Writes & Snapshots", "[chaos][fault]") {
    const std::string log_path = "tmp_chaos_torn.log";
    const std::string snap_dir = "tmp_chaos_torn_snaps";

    for (uint64_t seed = 1; seed <= 100; ++seed) {
        std::filesystem::remove(log_path);
        std::filesystem::remove_all(snap_dir);

        std::mt19937_64 rng(seed * 7919ULL);
        const size_t ops_count = 200 + (rng() % 350);

        {
            Engine engine(log_path, DurabilityPolicy::FlushOnWrite, snap_dir, 150, true);
            MarketSimulator sim(seed, WorkloadProfile::balanced());
            for (size_t i = 0; i < ops_count; ++i) {
                SimCommand cmd = sim.next();
                if (cmd.kind == SimCommandKind::LimitOrder || cmd.kind == SimCommandKind::MarketOrder) {
                    engine.add(cmd.to_order());
                } else if (cmd.kind == SimCommandKind::CancelOrder) {
                    engine.cancel(cmd.id, cmd.user_id, cmd.timestamp);
                } else {
                    engine.modify(cmd.id, cmd.price, cmd.quantity, cmd.user_id, cmd.timestamp);
                }
            }
            engine.flush();
        }

        // Inject a torn write at an arbitrary byte offset in the trailing WAL records
        // (when WAL has tail records beyond the 12-byte header after compaction)
        const size_t file_sz = std::filesystem::file_size(log_path);
        REQUIRE(file_sz >= FILE_HEADER_SIZE);
        const size_t cut_bytes = 1 + (rng() % 64);
        if (file_sz > FILE_HEADER_SIZE + cut_bytes) {
            std::filesystem::resize_file(log_path, file_sz - cut_bytes);
        } else if (file_sz > FILE_HEADER_SIZE) {
            std::filesystem::resize_file(log_path, FILE_HEADER_SIZE + 1);
        }

        // Compute independent reference from newest valid snapshot + valid WAL prefix
        uint64_t ref_hash = compute_reference_state_hash(log_path, snap_dir);

        // Recover Engine and compare state hash
        Engine recovered(log_path, DurabilityPolicy::FlushOnWrite, snap_dir, 150, true);
        INFO("Crash cycle seed=" << seed << " cut_bytes=" << cut_bytes);
        REQUIRE(recovered.state_hash() == ref_hash);

        // Verify post-crash trading continues cleanly
        Order post{};
        post.user_id  = 999;
        post.side     = Side::Buy;
        post.type     = OrderType::Limit;
        post.price    = 5000;
        post.quantity = 5;
        post.tif      = TimeInForce::GTC;
        REQUIRE(recovered.add(post).accepted);
    }

    std::filesystem::remove(log_path);
    std::filesystem::remove_all(snap_dir);
}

TEST_CASE("Fault Injection - 50 Seeded Bit-Flips in WAL and Snapshot Fallback", "[chaos][fault]") {
    const std::string log_path = "tmp_chaos_bitflip.log";
    const std::string snap_dir = "tmp_chaos_bitflip_snaps";

    for (uint64_t seed = 1; seed <= 50; ++seed) {
        std::filesystem::remove(log_path);
        std::filesystem::remove_all(snap_dir);

        {
            Engine engine(log_path, DurabilityPolicy::FlushOnWrite, snap_dir, 100, false);
            MarketSimulator sim(seed + 5000, WorkloadProfile::balanced());
            sim.run(engine, 320); // produces 3 snapshots (100, 200, 300) + 20 tail ops
            engine.flush();
        }

        std::mt19937_64 rng(seed * 104729ULL);

        // Corrupt newest snapshot on even seeds to test fallback to previous valid snapshot
        if (seed % 2 == 0) {
            auto latest = SnapshotManager::find_newest_snapshot(snap_dir);
            if (latest.has_value()) {
                std::fstream sf(*latest, std::ios::in | std::ios::out | std::ios::binary);
                sf.seekg(0, std::ios::end);
                size_t ssz = static_cast<size_t>(sf.tellg());
                if (ssz > 32) {
                    size_t flip_pos = 16 + (rng() % (ssz - 16));
                    sf.seekg(static_cast<std::streamoff>(flip_pos));
                    char b = 0;
                    sf.read(&b, 1);
                    b ^= static_cast<char>(1u << (rng() % 8));
                    sf.seekp(static_cast<std::streamoff>(flip_pos));
                    sf.write(&b, 1);
                }
            }
        }

        // Flip 1 bit in the WAL tail
        size_t wsz = std::filesystem::file_size(log_path);
        if (wsz > FILE_HEADER_SIZE + 32) {
            size_t flip_pos = FILE_HEADER_SIZE + (rng() % (wsz - FILE_HEADER_SIZE));
            std::fstream wf(log_path, std::ios::in | std::ios::out | std::ios::binary);
            wf.seekg(static_cast<std::streamoff>(flip_pos));
            char b = 0;
            wf.read(&b, 1);
            b ^= static_cast<char>(1u << (rng() % 8));
            wf.seekp(static_cast<std::streamoff>(flip_pos));
            wf.write(&b, 1);
        }

        uint64_t ref_hash = compute_reference_state_hash(log_path, snap_dir);
        Engine recovered(log_path, DurabilityPolicy::FlushOnWrite, snap_dir, 100, false);
        INFO("Bit-flip cycle seed=" << seed);
        REQUIRE(recovered.state_hash() == ref_hash);
    }

    std::filesystem::remove(log_path);
    std::filesystem::remove_all(snap_dir);
}

TEST_CASE("Fault Injection - Deterministic Disk-Full (ENOSPC) Isolation", "[chaos][fault]") {
    const std::string log_path = "tmp_chaos_enospc.log";
    const std::string snap_dir = "tmp_chaos_enospc_snaps";
    std::filesystem::remove(log_path);
    std::filesystem::remove_all(snap_dir);

    uint64_t pre_fail_hash = 0;
    size_t   pre_fail_orders = 0;

    {
        Engine engine(log_path, DurabilityPolicy::FlushOnWrite);
        MarketSimulator sim(42, WorkloadProfile::balanced());
        sim.run(engine, 100);
        engine.flush();

        pre_fail_hash   = engine.state_hash();
        pre_fail_orders = engine.book().order_count();

        // Inject disk-full right at current written byte count
        engine.log().set_write_byte_limit(engine.log().bytes_written());

        Order fail_ord{};
        fail_ord.user_id  = 77;
        fail_ord.side     = Side::Buy;
        fail_ord.type     = OrderType::Limit;
        fail_ord.price    = 5000;
        fail_ord.quantity = 10;
        fail_ord.tif      = TimeInForce::GTC;

        // Must throw ENOSPC and leave book 100% untouched
        CHECK_THROWS_AS(engine.add(fail_ord), std::runtime_error);
        CHECK(engine.state_hash() == pre_fail_hash);
        CHECK(engine.book().order_count() == pre_fail_orders);
    }

    // Recovery from disk-full WAL must succeed with zero torn records and exact pre-failure state
    auto read_res = BinaryLogReader::read(log_path);
    CHECK(!read_res.has_error);

    {
        Engine recovered(log_path, DurabilityPolicy::FlushOnWrite);
        CHECK(recovered.state_hash() == pre_fail_hash);
        CHECK(recovered.book().order_count() == pre_fail_orders);
    }

    std::filesystem::remove(log_path);
    std::filesystem::remove_all(snap_dir);
}

#ifdef _WIN32
TEST_CASE("Fault Injection - Real OS Process Kill & Recovery Cycles", "[chaos][process]") {
    const std::string worker_exe = "build_release/orderbook_crash_worker.exe";
    if (!std::filesystem::exists(worker_exe)) {
        SUCCEED("Skipping process-kill test because orderbook_crash_worker.exe is not in CWD");
        return;
    }

    const std::string log_path = "tmp_proc_chaos.log";
    const std::string snap_dir = "tmp_proc_chaos_snaps";
    std::filesystem::remove(log_path);
    std::filesystem::remove_all(snap_dir);

    for (int cycle = 1; cycle <= 5; ++cycle) {
        std::string cmd_line = worker_exe + " " + log_path + " " + snap_dir + " "
                             + std::to_string(1000 + cycle) + " 50000 200";

        STARTUPINFOA si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::vector<char> cmd_buf(cmd_line.begin(), cmd_line.end());
        cmd_buf.push_back('\0');

        BOOL ok = CreateProcessA(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE,
                                 CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        REQUIRE(ok == TRUE);

        // Let worker run briefly then hard-kill via TerminateProcess
        std::this_thread::sleep_for(std::chrono::milliseconds(40 + cycle * 15));
        TerminateProcess(pi.hProcess, 137);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);

        uint64_t ref_hash = compute_reference_state_hash(log_path, snap_dir);
        Engine recovered(log_path, DurabilityPolicy::FlushOnWrite, snap_dir, 200, true);
        INFO("Process kill cycle=" << cycle);
        REQUIRE(recovered.state_hash() == ref_hash);
    }

    std::filesystem::remove(log_path);
    std::filesystem::remove_all(snap_dir);
}
#endif
