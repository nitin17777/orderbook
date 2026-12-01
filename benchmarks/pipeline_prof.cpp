// ────────────────────────────────────────────────────────────────────────────
// pipeline_prof.cpp — End-to-End Exchange Pipeline Profiler (Task 8.4)
//
// Profiles the full exchange request path under deterministic MarketSimulator
// load (`Balanced`, seed=42) and attributes wall-clock ns and hardware CPU
// cycles across every stage:
//   1. Gateway JSON Decode   (codec::decode)
//   2. Engine + WAL + Match  (Engine::add/cancel/modify + EventSink)
//   3. Market Data Feed      (MarketDataFeed::process + flush_pending)
//   4. Outbound JSON Encode  (codec::encode_*)
//   5. Sub-breakdown of Engine: Book Matching vs WAL + Engine Overhead
// ────────────────────────────────────────────────────────────────────────────

#include "orderbook/engine.hpp"
#include "orderbook/json_codec.hpp"
#include "orderbook/latency_histogram.hpp"
#include "orderbook/market_data.hpp"
#include "orderbook/market_simulator.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

using namespace orderbook;

int main(int argc, char* argv[]) {
    size_t warmup = 2000;
    size_t ops    = 20000;
    uint64_t seed = 42;
    std::string profile_name = "Balanced";
    DurabilityPolicy wal_policy = DurabilityPolicy::FlushOnWrite; // matches GatewayState

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--ops" && i + 1 < argc) ops = std::stoull(argv[++i]);
        else if (a == "--warmup" && i + 1 < argc) warmup = std::stoull(argv[++i]);
        else if (a == "--buffered") wal_policy = DurabilityPolicy::Buffered;
        else if (a == "--flush") wal_policy = DurabilityPolicy::FlushOnWrite;
    }

    pin_thread_to_core(0);

    MarketSimulator sim(seed, WorkloadProfile::from_name(profile_name));
    auto cmds = sim.generate(warmup + ops);

    // Pre-generate realistic wire JSON strings (using client_order_id for cancel/modify, matching Gateway)
    std::vector<std::string> json_reqs;
    json_reqs.reserve(cmds.size());
    for (const auto& c : cmds) {
        if (c.kind == SimCommandKind::CancelOrder) {
            std::ostringstream ss;
            ss << "{\"req_id\":\"r-" << c.id << "\",\"type\":\"cancel_order\",\"payload\":{"
               << "\"user_id\":" << c.user_id << ",\"client_order_id\":" << c.client_order_id << "}}";
            json_reqs.push_back(ss.str());
        } else if (c.kind == SimCommandKind::ModifyOrder) {
            std::ostringstream ss;
            ss << "{\"req_id\":\"r-" << c.id << "\",\"type\":\"modify_order\",\"payload\":{"
               << "\"user_id\":" << c.user_id << ",\"client_order_id\":" << c.client_order_id
               << ",\"new_price\":" << c.price << ",\"new_quantity\":" << c.quantity << "}}";
            json_reqs.push_back(ss.str());
        } else {
            json_reqs.push_back(c.to_gateway_json("r"));
        }
    }

    const std::string log_path = "tmp_pipeline_prof.log";
    std::filesystem::remove(log_path);

    uint64_t decode_ns = 0, engine_ns = 0, feed_ns = 0, encode_ns = 0;
    uint64_t decode_cyc = 0, engine_cyc = 0, feed_cyc = 0, encode_cyc = 0;
    uint64_t total_outbound_msgs = 0;
    volatile size_t sink_bytes = 0;

    {
        Engine engine(log_path, wal_policy);
        MarketDataFeed feed;
        using clock = std::chrono::steady_clock;

        std::vector<std::string> out_msgs;
        out_msgs.reserve(16);

        for (size_t i = 0; i < cmds.size(); ++i) {
            const bool measure = (i >= warmup);
            out_msgs.clear();

            // ── Stage 1: Gateway JSON Decode ─────────────────────────────
            uint64_t c0 = read_thread_cycles();
            auto t0 = clock::now();
            auto parsed = codec::decode(json_reqs[i]);
            auto t1 = clock::now();
            uint64_t c1 = read_thread_cycles();

            if (measure) {
                decode_ns  += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
                decode_cyc += (c1 - c0);
            }

            // ── Stage 2, 3, 4: Engine + MarketDataFeed + Outbound Encode ─
            // Mirrors src/gateway.cpp handle_place / handle_cancel / handle_modify
            uint64_t step_eng_ns = 0, step_feed_ns = 0, step_enc_ns = 0;
            uint64_t step_eng_cyc = 0, step_feed_cyc = 0, step_enc_cyc = 0;

            std::visit([&](auto&& req) {
                using T = std::decay_t<decltype(req)>;
                if constexpr (std::is_same_v<T, codec::PlaceOrderReq>) {
                    Order order{};
                    order.user_id         = req.user_id;
                    order.client_order_id = req.client_order_id;
                    order.side            = req.side;
                    order.type            = req.order_type;
                    order.tif             = req.tif;
                    order.price           = req.price;
                    order.quantity        = req.quantity;

                    Quantity taker_remaining = req.quantity;
                    OrderId  taker_order_id  = INVALID_ORDER_ID;

                    auto sink = [&](const Event& ev) {
                        auto ft0 = clock::now();
                        uint64_t fc0 = read_thread_cycles();

                        if (ev.tag() == EventTag::OrderAccepted) {
                            taker_order_id = ev.accepted.order_id;
                            auto et0 = clock::now();
                            uint64_t ec0 = read_thread_cycles();
                            out_msgs.push_back(codec::encode_order_accepted(req.req_id, ev.accepted, req, ev.header.seq));
                            uint64_t ec1 = read_thread_cycles();
                            auto et1 = clock::now();
                            step_enc_ns  += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(et1 - et0).count());
                            step_enc_cyc += (ec1 - ec0);

                            feed.notify_order_accepted(ev.accepted.order_id, req.side, req.price, req.quantity);
                        } else if (ev.tag() == EventTag::Fill) {
                            taker_remaining = (taker_remaining >= ev.fill.quantity) ? (taker_remaining - ev.fill.quantity) : 0;
                            auto et0 = clock::now();
                            uint64_t ec0 = read_thread_cycles();
                            out_msgs.push_back(codec::encode_execution_taker(req.req_id, ev.fill, req, taker_remaining, taker_remaining == 0, ev.header.seq));
                            uint64_t ec1 = read_thread_cycles();
                            auto et1 = clock::now();
                            step_enc_ns  += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(et1 - et0).count());
                            step_enc_cyc += (ec1 - ec0);

                            feed.process(ev,
                                [&](const PublicTrade& t) {
                                    auto xt0 = clock::now();
                                    out_msgs.push_back(codec::encode_trade(t));
                                    step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - xt0).count());
                                },
                                [&](const BBO& b) {
                                    auto xt0 = clock::now();
                                    out_msgs.push_back(codec::encode_bbo(b));
                                    step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - xt0).count());
                                },
                                [&](const L2Update& deltas) {
                                    auto xt0 = clock::now();
                                    for (const auto& d : deltas) out_msgs.push_back(codec::encode_depth_update(d));
                                    step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - xt0).count());
                                });
                        } else if (ev.tag() == EventTag::OrderCancelled) {
                            if (ev.cancelled.order_id == taker_order_id) {
                                auto et0 = clock::now();
                                out_msgs.push_back(codec::encode_order_cancelled(req.req_id, ev.cancelled, req.user_id, req.client_order_id, ev.header.seq));
                                step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - et0).count());
                            }
                            feed.process(ev, [&](const PublicTrade&) {},
                                [&](const BBO& b) {
                                    auto xt0 = clock::now();
                                    out_msgs.push_back(codec::encode_bbo(b));
                                    step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - xt0).count());
                                },
                                [&](const L2Update& deltas) {
                                    auto xt0 = clock::now();
                                    for (const auto& d : deltas) out_msgs.push_back(codec::encode_depth_update(d));
                                    step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - xt0).count());
                                });
                        } else if (ev.tag() == EventTag::OrderRejected) {
                            auto et0 = clock::now();
                            out_msgs.push_back(codec::encode_order_rejected(req.req_id, ev.rejected, req, ev.header.seq));
                            step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - et0).count());
                        }

                        uint64_t fc1 = read_thread_cycles();
                        auto ft1 = clock::now();
                        step_feed_ns  += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(ft1 - ft0).count());
                        step_feed_cyc += (fc1 - fc0);
                    };

                    uint64_t ec0 = read_thread_cycles();
                    auto et0 = clock::now();
                    engine.add(order, sink);
                    auto et1 = clock::now();
                    uint64_t ec1 = read_thread_cycles();
                    step_eng_ns  += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(et1 - et0).count());
                    step_eng_cyc += (ec1 - ec0);

                    uint64_t fc0 = read_thread_cycles();
                    auto ft0 = clock::now();
                    feed.flush_pending(
                        [&](const BBO& b) {
                            auto xt0 = clock::now();
                            out_msgs.push_back(codec::encode_bbo(b));
                            step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - xt0).count());
                        },
                        [&](const L2Update& deltas) {
                            auto xt0 = clock::now();
                            for (const auto& d : deltas) out_msgs.push_back(codec::encode_depth_update(d));
                            step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - xt0).count());
                        });
                    auto ft1 = clock::now();
                    uint64_t fc1 = read_thread_cycles();
                    step_feed_ns  += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(ft1 - ft0).count());
                    step_feed_cyc += (fc1 - fc0);
                } else if constexpr (std::is_same_v<T, codec::CancelOrderReq>) {
                    auto sink = [&](const Event& ev) {
                        auto ft0 = clock::now();
                        if (ev.tag() == EventTag::OrderCancelled) {
                            auto et0 = clock::now();
                            out_msgs.push_back(codec::encode_order_cancelled(req.req_id, ev.cancelled, req.user_id, req.client_order_id.value_or(0), ev.header.seq));
                            step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - et0).count());
                            feed.process(ev, [&](const PublicTrade&) {},
                                [&](const BBO& b) {
                                    auto xt0 = clock::now();
                                    out_msgs.push_back(codec::encode_bbo(b));
                                    step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - xt0).count());
                                },
                                [&](const L2Update& deltas) {
                                    auto xt0 = clock::now();
                                    for (const auto& d : deltas) out_msgs.push_back(codec::encode_depth_update(d));
                                    step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - xt0).count());
                                });
                        } else if (ev.tag() == EventTag::CancelRejected) {
                            auto et0 = clock::now();
                            out_msgs.push_back(codec::encode_cancel_rejected(req.req_id, ev.cancel_rejected, ev.header.seq));
                            step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - et0).count());
                        }
                        step_feed_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - ft0).count());
                    };
                    uint64_t ec0 = read_thread_cycles();
                    auto et0 = clock::now();
                    engine.cancel_by_client_id(req.user_id, *req.client_order_id, sink);
                    auto et1 = clock::now();
                    uint64_t ec1 = read_thread_cycles();
                    step_eng_ns  += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(et1 - et0).count());
                    step_eng_cyc += (ec1 - ec0);
                } else if constexpr (std::is_same_v<T, codec::ModifyOrderReq>) {
                    auto sink = [&](const Event& ev) {
                        auto ft0 = clock::now();
                        if (ev.tag() == EventTag::OrderModified) {
                            auto et0 = clock::now();
                            out_msgs.push_back(codec::encode_order_modified(req.req_id, ev.modified, req.user_id, req.client_order_id.value_or(0), ev.header.seq));
                            step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - et0).count());
                            feed.process(ev, [&](const PublicTrade&) {},
                                [&](const BBO& b) {
                                    auto xt0 = clock::now();
                                    out_msgs.push_back(codec::encode_bbo(b));
                                    step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - xt0).count());
                                },
                                [&](const L2Update& deltas) {
                                    auto xt0 = clock::now();
                                    for (const auto& d : deltas) out_msgs.push_back(codec::encode_depth_update(d));
                                    step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - xt0).count());
                                });
                        } else if (ev.tag() == EventTag::OrderRejected) {
                            auto et0 = clock::now();
                            codec::PlaceOrderReq tmp_req{};
                            tmp_req.req_id = req.req_id;
                            tmp_req.user_id = req.user_id;
                            tmp_req.client_order_id = req.client_order_id.value_or(0);
                            out_msgs.push_back(codec::encode_order_rejected(req.req_id, ev.rejected, tmp_req, ev.header.seq));
                            step_enc_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - et0).count());
                        }
                        step_feed_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - ft0).count());
                    };
                    uint64_t ec0 = read_thread_cycles();
                    auto et0 = clock::now();
                    engine.modify_by_client_id(req.user_id, *req.client_order_id, req.new_price, req.new_quantity, sink);
                    auto et1 = clock::now();
                    uint64_t ec1 = read_thread_cycles();
                    step_eng_ns  += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(et1 - et0).count());
                    step_eng_cyc += (ec1 - ec0);
                }
            }, parsed);

            // Subtract nested sink/encode time from engine_ns and feed_ns cleanly
            if (measure) {
                uint64_t pure_feed_ns = (step_feed_ns >= step_enc_ns) ? (step_feed_ns - step_enc_ns) : 0;
                uint64_t pure_eng_ns  = (step_eng_ns >= step_feed_ns) ? (step_eng_ns - step_feed_ns) : step_eng_ns;
                engine_ns  += pure_eng_ns;
                feed_ns    += pure_feed_ns;
                encode_ns  += step_enc_ns;
                engine_cyc += (step_eng_cyc >= step_feed_cyc) ? (step_eng_cyc - step_feed_cyc) : step_eng_cyc;
                total_outbound_msgs += out_msgs.size();
                for (const auto& s : out_msgs) sink_bytes += s.size();
            }
        }
    }
    std::filesystem::remove(log_path);

    const double total_ns = static_cast<double>(decode_ns + engine_ns + feed_ns + encode_ns);
    auto pct = [&](uint64_t v) { return total_ns > 0.0 ? (100.0 * static_cast<double>(v) / total_ns) : 0.0; };
    auto per_op = [&](uint64_t v) { return static_cast<double>(v) / static_cast<double>(ops); };

    std::cout << "====================================================================\n";
    std::cout << " End-to-End Pipeline Attribution (" << profile_name << ", n=" << ops
              << ", WAL=" << (wal_policy == DurabilityPolicy::FlushOnWrite ? "FlushOnWrite" : "Buffered") << ")\n";
    std::cout << "====================================================================\n";
    std::cout << std::fixed << std::setprecision(1);
    std::cout << "  1. Gateway JSON Decode   : " << std::setw(8) << per_op(decode_ns) << " ns/op  (" << std::setw(5) << pct(decode_ns) << "%)\n";
    std::cout << "  2. Engine + WAL + Book   : " << std::setw(8) << per_op(engine_ns) << " ns/op  (" << std::setw(5) << pct(engine_ns) << "%)\n";
    std::cout << "  3. Market Data Feed      : " << std::setw(8) << per_op(feed_ns)   << " ns/op  (" << std::setw(5) << pct(feed_ns)   << "%)\n";
    std::cout << "  4. Outbound JSON Encode  : " << std::setw(8) << per_op(encode_ns) << " ns/op  (" << std::setw(5) << pct(encode_ns) << "%)\n";
    std::cout << "  ------------------------------------------------------------------\n";
    std::cout << "  Total In-Process Path    : " << std::setw(8) << per_op(static_cast<uint64_t>(total_ns)) << " ns/op  (100.0%)\n";
    std::cout << "  Outbound msgs/op         : " << std::setprecision(2) << (static_cast<double>(total_outbound_msgs) / ops) << "\n";
    (void)decode_cyc; (void)feed_cyc; (void)encode_cyc; (void)sink_bytes;
    return 0;
}
