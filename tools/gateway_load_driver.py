#!/usr/bin/env python3
"""
gateway_load_driver.py — Realistic Market Workload Driver for Gateway (Task 7.1)

Generates deterministic, profile-driven market traffic (limit orders, market orders,
cancels, modifies) directly over WebSocket to test the live Gateway server under
realistic market microstructure conditions.
docker compose --profile full up --builddocker compose --profile full up --build
Profiles supported:
  - balanced: Standard trading session
  - market_maker_heavy: High quote churn, rapid cancel/replace
  - aggressive_taker: Large sweeps, aggressive crosses, high fill rate
  - burst_stress: Clustered burst arrivals simulating volatility events
  - deep_book: Wide spread, deep resting queues

Usage:
  python tools/gateway_load_driver.py --port 9001 --profile balanced --count 500 --seed 42
"""

import argparse
import asyncio
import json
import math
import random
import sys
import time
import websockets

class SimCommand:
    def __init__(self, kind, role, oid, user_id, clord, side, order_type, price, qty, tif="gtc"):
        self.kind = kind
        self.role = role
        self.oid = oid
        self.user_id = user_id
        self.clord = clord
        self.side = side
        self.order_type = order_type
        self.price = price
        self.qty = qty
        self.tif = tif

    def to_gateway_json(self, req_id=None):
        rid = req_id if req_id else f"load-{self.oid}"
        if self.kind in ("limit", "market"):
            return json.dumps({
                "req_id": rid,
                "type": "place_order",
                "payload": {
                    "user_id": self.user_id,
                    "client_order_id": self.clord,
                    "side": self.side,
                    "order_type": self.order_type,
                    "price": self.price,
                    "quantity": self.qty,
                    "tif": self.tif
                }
            })
        elif self.kind == "cancel":
            return json.dumps({
                "req_id": rid,
                "type": "cancel_order",
                "payload": {
                    "user_id": self.user_id,
                    "client_order_id": self.clord
                }
            })
        else: # modify
            return json.dumps({
                "req_id": rid,
                "type": "modify_order",
                "payload": {
                    "user_id": self.user_id,
                    "client_order_id": self.clord,
                    "new_price": self.price,
                    "new_quantity": self.qty
                }
            })

class MarketSimulatorPy:
    def __init__(self, seed=42, profile="balanced"):
        self.rng = random.Random(seed)
        self.profile_name = profile
        self.configure_profile(profile)
        self.current_mid = float(self.initial_mid)
        self.next_order_id = 1
        self.timestamp = 0
        self.in_burst = False
        self.burst_remaining = 0
        self.mm_resting = []
        self.taker_resting = []

    def configure_profile(self, name):
        # Defaults: balanced
        self.w_limit = 50.0
        self.w_market = 15.0
        self.w_cancel = 25.0
        self.w_modify = 10.0
        self.mm_ratio = 0.60
        self.initial_mid = 5000
        self.volatility = 1.5
        self.mean_reversion = 0.02
        self.min_half_spread = 1
        self.max_half_spread = 5
        self.depth_levels = 10
        self.level_decay = 0.85
        self.min_size = 1
        self.max_size = 500
        self.size_mean = 2.0
        self.size_sigma = 1.1
        self.burst_prob = 0.05
        self.burst_min = 10
        self.burst_max = 40

        if name == "market_maker_heavy":
            self.w_limit = 40.0
            self.w_market = 5.0
            self.w_cancel = 45.0
            self.w_modify = 10.0
            self.mm_ratio = 0.85
            self.max_half_spread = 3
            self.depth_levels = 15
        elif name == "aggressive_taker":
            self.w_limit = 35.0
            self.w_market = 40.0
            self.w_cancel = 15.0
            self.w_modify = 10.0
            self.mm_ratio = 0.40
            self.min_size = 5
            self.max_size = 1000
            self.size_mean = 3.0
        elif name == "burst_stress":
            self.w_limit = 45.0
            self.w_market = 30.0
            self.w_cancel = 15.0
            self.w_modify = 10.0
            self.burst_prob = 0.20
            self.burst_min = 25
            self.burst_max = 80
            self.volatility = 4.0
        elif name == "deep_book":
            self.w_limit = 65.0
            self.w_market = 10.0
            self.w_cancel = 15.0
            self.w_modify = 10.0
            self.depth_levels = 30
            self.max_half_spread = 20
            self.level_decay = 0.95
            self.min_size = 10
            self.max_size = 2000

    def sample_qty(self):
        raw = math.exp(self.rng.gauss(self.size_mean, self.size_sigma))
        q = int(max(self.min_size, min(raw, self.max_size)))
        if self.in_burst:
            q = min(q * 2, self.max_size)
        return max(1, q)

    def next_command(self):
        self.timestamp += 1
        # Update mid price
        drift = -self.mean_reversion * (self.current_mid - self.initial_mid)
        step = drift + self.rng.gauss(0.0, self.volatility)
        self.current_mid = max(100.0, min(9900.0, self.current_mid + step))
        mid = int(round(self.current_mid))

        # Burst state
        if self.in_burst:
            self.burst_remaining -= 1
            if self.burst_remaining <= 0:
                self.in_burst = False
        elif self.rng.random() < self.burst_prob:
            self.in_burst = True
            self.burst_remaining = self.rng.randint(self.burst_min, self.burst_max)

        is_mm = self.rng.random() < self.mm_ratio
        if is_mm:
            mm_user = 1000
            if self.mm_resting:
                idx = self.rng.randrange(len(self.mm_resting))
                o = self.mm_resting[idx]
                if abs(o["price"] - mid) > self.max_half_spread * 3:
                    self.mm_resting.pop(idx)
                    return SimCommand("cancel", "mm", o["id"], mm_user, o["clord"], o["side"], "limit", 0, 0)
                if self.rng.random() < 0.20:
                    new_p = mid - self.min_half_spread if o["side"] == "buy" else mid + self.min_half_spread
                    new_p = max(1, min(9999, new_p))
                    new_q = self.sample_qty()
                    o["price"] = new_p
                    o["qty"] = new_q
                    return SimCommand("modify", "mm", o["id"], mm_user, o["clord"], o["side"], "limit", new_p, new_q)

            side = "buy" if self.rng.random() < 0.5 else "sell"
            # Level distance
            lvl = min(int(self.rng.expovariate(1.0 - self.level_decay)), self.depth_levels - 1)
            spread = self.rng.randint(self.min_half_spread, self.max_half_spread)
            p = mid - spread - lvl if side == "buy" else mid + spread + lvl
            p = max(1, min(9999, p))
            q = self.sample_qty()
            oid = self.next_order_id
            self.next_order_id += 1
            clord = oid * 100
            self.mm_resting.append({"id": oid, "clord": clord, "side": side, "price": p, "qty": q})
            return SimCommand("limit", "mm", oid, mm_user, clord, side, "limit", p, q, "gtc")
        else:
            taker_user = 2000 + self.rng.randint(0, 49)
            action_roll = self.rng.uniform(0, self.w_limit + self.w_market + self.w_cancel + self.w_modify)

            if action_roll < self.w_limit:
                act = 0
            elif action_roll < self.w_limit + self.w_market:
                act = 1
            elif action_roll < self.w_limit + self.w_market + self.w_cancel:
                act = 2
            else:
                act = 3

            if act == 2 and self.taker_resting:
                idx = self.rng.randrange(len(self.taker_resting))
                o = self.taker_resting.pop(idx)
                return SimCommand("cancel", "taker", o["id"], o["user"], o["clord"], o["side"], "limit", 0, 0)

            if act == 3 and self.taker_resting:
                idx = self.rng.randrange(len(self.taker_resting))
                o = self.taker_resting[idx]
                new_p = mid + 1 if o["side"] == "buy" else mid - 1
                new_p = max(1, min(9999, new_p))
                new_q = self.sample_qty()
                o["price"] = new_p
                o["qty"] = new_q
                return SimCommand("modify", "taker", o["id"], o["user"], o["clord"], o["side"], "limit", new_p, new_q)

            side = "buy" if self.rng.random() < 0.5 else "sell"
            q = self.sample_qty()
            oid = self.next_order_id
            self.next_order_id += 1
            clord = oid * 100

            if act == 1:
                return SimCommand("market", "taker", oid, taker_user, clord, side, "market", 0, q, "ioc")

            cross = self.rng.random() < 0.5
            p = mid + self.min_half_spread if cross else mid - self.min_half_spread
            if side == "sell":
                p = mid - self.min_half_spread if cross else mid + self.min_half_spread
            p = max(1, min(9999, p))

            if not cross:
                self.taker_resting.append({"id": oid, "user": taker_user, "clord": clord, "side": side, "price": p, "qty": q})
            return SimCommand("limit", "taker", oid, taker_user, clord, side, "limit", p, q, "ioc" if cross else "gtc")

async def wait_for_connection(uri, max_retries=20, delay=0.1):
    for _ in range(max_retries):
        try:
            return await websockets.connect(uri)
        except Exception:
            await asyncio.sleep(delay)
    raise RuntimeError(f"Could not connect to Gateway at {uri}")

async def run_load_driver(uri, profile, count, seed, rate=0.0):
    print(f"Connecting to Gateway at {uri}...")
    sim = MarketSimulatorPy(seed=seed, profile=profile)
    latencies = []
    pending_requests = {}
    send_times = {}

    ws = await wait_for_connection(uri)

    async def rx_loop():
        try:
            async for raw in ws:
                try:
                    t_recv = time.perf_counter()
                    msg = json.loads(raw)
                    rid = msg.get("req_id")
                    if rid and rid in pending_requests:
                        fut = pending_requests[rid]
                        if not fut.done():
                            fut.set_result((msg, t_recv))
                except Exception:
                    pass
        except Exception:
            pass

    rx_task = asyncio.create_task(rx_loop())

    try:
        mode_str = f"Open-loop @ {rate:.0f} ops/s (CO-corrected)" if rate > 0 else "Closed-loop (service + RTT)"
        print(f"Connected. Running profile '{profile}' ({count} commands, seed={seed}, mode={mode_str})...")
        start_time = time.perf_counter()
        loop = asyncio.get_running_loop()

        if rate > 0:
            interval = 1.0 / rate
            futs = []
            for i in range(count):
                intended_t = start_time + i * interval
                now = time.perf_counter()
                if intended_t > now:
                    await asyncio.sleep(intended_t - now)
                rid = f"req-{i+1}"
                cmd = sim.next_command()
                payload_str = cmd.to_gateway_json(req_id=rid)
                fut = loop.create_future()
                pending_requests[rid] = fut
                send_times[rid] = intended_t
                futs.append((rid, fut))
                await ws.send(payload_str)

            for rid, fut in futs:
                try:
                    _, t_recv = await asyncio.wait_for(fut, timeout=5.0)
                    latencies.append((t_recv - send_times[rid]) * 1_000_000)
                except asyncio.TimeoutError:
                    print(f"[warn] timeout waiting for {rid}", flush=True)
                finally:
                    pending_requests.pop(rid, None)
        else:
            for i in range(count):
                rid = f"req-{i+1}"
                cmd = sim.next_command()
                payload_str = cmd.to_gateway_json(req_id=rid)

                fut = loop.create_future()
                pending_requests[rid] = fut

                t0 = time.perf_counter()
                await ws.send(payload_str)
                try:
                    _, t1 = await asyncio.wait_for(fut, timeout=2.0)
                    latencies.append((t1 - t0) * 1_000_000) # microseconds
                except asyncio.TimeoutError:
                    print(f"[warn] timeout waiting for {rid}", flush=True)
                finally:
                    pending_requests.pop(rid, None)

        total_time = time.perf_counter() - start_time
        ops_per_sec = count / total_time if total_time > 0 else 0

        if not latencies:
            print("No responses received.", flush=True)
            return

        latencies.sort()
        p50 = latencies[int(len(latencies) * 0.50)]
        p90 = latencies[int(len(latencies) * 0.90)]
        p99 = latencies[int(len(latencies) * 0.99)]
        max_lat = latencies[-1]

        print("\n" + "="*50, flush=True)
        print(f"WORKLOAD RESULTS — Profile: {profile}", flush=True)
        print("="*50, flush=True)
        print(f"Commands Sent:      {count}", flush=True)
        print(f"Total Time:         {total_time:.3f} s", flush=True)
        print(f"Throughput:         {ops_per_sec:.1f} msgs/sec", flush=True)
        print(f"Latency p50:        {p50:.1f} us", flush=True)
        print(f"Latency p90:        {p90:.1f} us", flush=True)
        print(f"Latency p99:        {p99:.1f} us", flush=True)
        print(f"Latency max:        {max_lat:.1f} us", flush=True)
        print("="*50, flush=True)
    finally:
        rx_task.cancel()
        await ws.close()

def main():
    parser = argparse.ArgumentParser(description="Realistic Gateway Load Driver")
    parser.add_argument("--host", default="127.0.0.1", help="Gateway host")
    parser.add_argument("--port", type=int, default=9001, help="Gateway port")
    parser.add_argument("--profile", default="balanced", choices=["balanced", "market_maker_heavy", "aggressive_taker", "burst_stress", "deep_book"])
    parser.add_argument("--count", type=int, default=500, help="Number of simulated operations")
    parser.add_argument("--seed", type=int, default=42, help="Deterministic PRNG seed")
    parser.add_argument("--rate", type=float, default=0.0, help="Open-loop arrival rate in ops/sec (0 = closed-loop)")
    parser.add_argument("--spawn", action="store_true", help="Spawn gateway binary automatically")
    parser.add_argument("--binary", default="build/orderbook_gateway.exe", help="Gateway binary path")
    parser.add_argument("--log", default="gateway_load.log", help="Gateway WAL log path")
    args = parser.parse_args()

    proc = None
    if args.spawn:
        import os
        import subprocess
        if os.path.exists(args.log):
            try:
                os.remove(args.log)
            except OSError:
                pass
        proc = subprocess.Popen([os.path.abspath(args.binary), str(args.port), args.log, args.host],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.3)

    uri = f"ws://{args.host}:{args.port}"
    try:
        asyncio.run(run_load_driver(uri, args.profile, args.count, args.seed, args.rate))
    finally:
        if proc:
            proc.terminate()
            proc.wait(timeout=3)
            if os.path.exists(args.log):
                try:
                    os.remove(args.log)
                except OSError:
                    pass

if __name__ == "__main__":
    main()
