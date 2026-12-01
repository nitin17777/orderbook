#!/usr/bin/env python3
"""
test_gateway_recovery.py — Integration test for Gateway restart & recovery (Task 6.2)

Flow:
  1. Start orderbook_gateway.exe on port 9099 with a temporary log file.
  2. Connect via WebSocket, place a resting sell order (15 @ 105).
  3. Verify order accepted and snapshot contains 15 @ 105.
  4. Terminate gateway process (simulating restart).
  5. Restart orderbook_gateway.exe using the exact same log file.
  6. Connect to the restarted gateway, request depth snapshot.
     Verify depth snapshot immediately reflects the recovered resting order (15 @ 105).
  7. Submit a crossing buy order (5 @ 105) into the restarted gateway.
     Verify match against the recovered maker order (fill received for 5 @ 105).
  8. Clean shutdown.
"""

import asyncio
import json
import os
import subprocess
import time
import websockets

PORT = 9099
LOG_PATH = "gateway_recovery_integration.log"
URI = f"ws://127.0.0.1:{PORT}"
BINARY = os.path.abspath("build/orderbook_gateway.exe")

async def wait_for_connection(max_retries=30, delay=0.2):
    for _ in range(max_retries):
        try:
            ws = await websockets.connect(URI)
            return ws
        except Exception:
            await asyncio.sleep(delay)
    raise RuntimeError(f"Could not connect to gateway at {URI}")

async def run_scenario():
    if os.path.exists(LOG_PATH):
        try:
            os.remove(LOG_PATH)
        except OSError:
            pass

    print("[Phase 1] Starting gateway...")
    proc1 = subprocess.Popen([BINARY, str(PORT), LOG_PATH, "127.0.0.1"],
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        ws = await wait_for_connection()
        print("[Phase 1] Connected to gateway.")

        # Subscribe to public channels
        await ws.send(json.dumps({
            "req_id": "sub-1",
            "type": "subscribe",
            "payload": {"channels": ["public.bbo", "public.trades", "public.depth_l2"]}
        }))

        sub_ack = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
        assert sub_ack["type"] == "subscribed"
        initial_snap = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
        assert initial_snap["type"] == "depth_snapshot"

        # Authenticate session as user 100
        await ws.send(json.dumps({
            "req_id": "auth-1",
            "type": "authenticate",
            "payload": {"token": "tok-100"}
        }))
        auth_ack = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
        assert auth_ack["type"] == "authenticated"
        assert auth_ack["payload"]["user_id"] == 100

        # Place resting sell order: 15 @ 105
        await ws.send(json.dumps({
            "req_id": "order-1",
            "type": "place_order",
            "payload": {
                "user_id": 100,
                "client_order_id": 501,
                "side": "sell",
                "order_type": "limit",
                "price": 105,
                "quantity": 15
            }
        }))

        order_ack = json.loads(await asyncio.wait_for(ws.recv(), timeout=3.0))
        assert order_ack["type"] == "order_accepted"
        assert order_ack["payload"]["client_order_id"] == 501
        print(f"[Phase 1] Placed maker order 15 @ 105, accepted (order_id={order_ack['payload']['order_id']}).")

        await ws.close()
    finally:
        proc1.terminate()
        proc1.wait(timeout=5)
        print("[Phase 1] Gateway stopped.")

    time.sleep(0.5)

    print("\n[Phase 2] Restarting gateway on existing log file...")
    proc2 = subprocess.Popen([BINARY, str(PORT), LOG_PATH, "127.0.0.1"],
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        ws2 = await wait_for_connection()
        print("[Phase 2] Connected to restarted gateway.")

        # Subscribe to channels and inspect depth snapshot
        await ws2.send(json.dumps({
            "req_id": "sub-2",
            "type": "subscribe",
            "payload": {"channels": ["public.bbo", "public.trades", "public.depth_l2"]}
        }))

        sub_ack2 = json.loads(await asyncio.wait_for(ws2.recv(), timeout=3.0))
        assert sub_ack2["type"] == "subscribed"

        snap2 = json.loads(await asyncio.wait_for(ws2.recv(), timeout=3.0))
        assert snap2["type"] == "depth_snapshot"
        asks = snap2["payload"]["asks"]
        print(f"[Phase 2] Recovered depth snapshot asks: {asks}")
        assert len(asks) == 1, f"Expected 1 ask level, got {len(asks)}"
        assert asks[0]["price"] == 105
        assert asks[0]["qty"] == 15
        print("[Phase 2] Snapshot correctly reflects recovered resting order (15 @ 105)!")

        # Authenticate session as user 200
        await ws2.send(json.dumps({
            "req_id": "auth-2",
            "type": "authenticate",
            "payload": {"token": "tok-200"}
        }))
        auth_ack2 = json.loads(await asyncio.wait_for(ws2.recv(), timeout=3.0))
        assert auth_ack2["type"] == "authenticated"
        assert auth_ack2["payload"]["user_id"] == 200

        # Place crossing buy order: 5 @ 105
        await ws2.send(json.dumps({
            "req_id": "order-2",
            "type": "place_order",
            "payload": {
                "user_id": 200,
                "client_order_id": 777,
                "side": "buy",
                "order_type": "limit",
                "price": 105,
                "quantity": 5
            }
        }))

        # Read responses: order_accepted, execution/fill
        matched = False
        start_t = time.time()
        while time.time() - start_t < 3.0:
            msg = json.loads(await asyncio.wait_for(ws2.recv(), timeout=2.0))
            if msg["type"] == "execution":
                print(f"[Phase 2] Received execution fill: match_price={msg['payload']['match_price']}, filled_qty={msg['payload']['filled_qty']}")
                assert msg["payload"]["match_price"] == 105
                assert msg["payload"]["filled_qty"] == 5
                matched = True
                break

        assert matched, "Expected fill execution against recovered resting order"
        print("[Phase 2] Successfully matched against recovered maker order!")

        await ws2.close()
    finally:
        proc2.terminate()
        proc2.wait(timeout=5)
        print("[Phase 2] Gateway cleanly stopped.")
        if os.path.exists(LOG_PATH):
            try:
                os.remove(LOG_PATH)
            except OSError:
                pass

    print("\nSUCCESS: Gateway restart and state recovery verified end-to-end!")

if __name__ == "__main__":
    asyncio.run(run_scenario())
