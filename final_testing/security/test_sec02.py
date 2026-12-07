"""
SEC-02: Noisy Neighbor Attack / Listener Isolation
====================================================
Uses dedicated ports (9021/9022) to avoid conflicts with other tests.
Captures gateway stderr for diagnostics.
"""

import subprocess
import asyncio
import urllib.request
import json
import sys
import os
import time

GATEWAY_BIN  = "build/traffic-gateway.exe"
BACKEND_BIN  = "build/dummy_backend.exe"
USER_PORT    = 9021
ORDER_PORT   = 9022
ADMIN_URL    = "http://127.0.0.1:9090/admin/backends"
CONFIG       = "final_testing/security/sec02_gateway.yaml"
LOG_FILE     = "final_testing/security/sec02_gateway.log"

CONFIG_YAML  = f"""\
listeners:
  - name: user-service-listener
    listen_addr: "0.0.0.0:{USER_PORT}"
    pool: user-service-pool
    max_connections: 10

  - name: order-service-listener
    listen_addr: "0.0.0.0:{ORDER_PORT}"
    pool: order-service-pool
    max_connections: 10

pools:
  user-service-pool:
    strategy: round_robin
    backends:
      - "127.0.0.1:10011"
    interval_ms: 10000
    failure_threshold: 3
    recovery_threshold: 2
    dial_timeout_ms: 500

  order-service-pool:
    strategy: round_robin
    backends:
      - "127.0.0.1:20011"
    interval_ms: 10000
    failure_threshold: 3
    recovery_threshold: 2
    dial_timeout_ms: 500

max_connections_global: 5000
idle_timeout_ms: 60000
"""

async def open_and_hold(port):
    """Open connection and hold it open. Returns (writer, ok_bool)."""
    try:
        reader, writer = await asyncio.wait_for(
            asyncio.open_connection("127.0.0.1", port),
            timeout=3.0
        )
        greeting = await asyncio.wait_for(reader.readline(), timeout=3.0)
        if b"hello-from-dummy-backend" in greeting:
            return writer, True
        return None, False
    except Exception:
        return None, False

async def wait_for_gateway(port, retries=10):
    """Poll until gateway is accepting connections on given port."""
    for _ in range(retries):
        try:
            r, w = await asyncio.open_connection("127.0.0.1", port)
            w.close()
            await w.wait_closed()
            return True
        except Exception:
            await asyncio.sleep(0.5)
    return False

async def run():
    print("=== SEC-02: Noisy Neighbor Attack / Listener Isolation ===\n")
    os.makedirs(os.path.dirname(CONFIG), exist_ok=True)
    with open(CONFIG, "w") as f:
        f.write(CONFIG_YAML)

    subprocess.run(["powershell", "-ExecutionPolicy", "Bypass", "-File", "scripts/build.ps1"], check=True, stdout=subprocess.DEVNULL)

    log_fh   = open(LOG_FILE, "w")
    backend1 = subprocess.Popen([BACKEND_BIN, "10011"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    backend2 = subprocess.Popen([BACKEND_BIN, "20011"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    gateway  = subprocess.Popen([GATEWAY_BIN, "--config", CONFIG], stderr=log_fh)

    # Wait until gateway is accepting connections
    print("[SEC-02] Waiting for gateway to start...")
    up = await wait_for_gateway(USER_PORT, retries=20)
    if not up:
        log_fh.flush()
        with open(LOG_FILE) as lf:
            print(f"Gateway log:\n{lf.read()}")
        raise RuntimeError("Gateway failed to start!")
    print(f"  Gateway is up on ports {USER_PORT} and {ORDER_PORT}.")

    exit_code = 1
    all_writers = []
    USER_CAP = 10

    try:
        # Phase 1: Fill user-service to cap (10)
        print(f"\n[SEC-02] Filling user-service (port {USER_PORT}) to cap of {USER_CAP}...")
        fill_tasks = [open_and_hold(USER_PORT) for _ in range(USER_CAP)]
        fill_results = await asyncio.gather(*fill_tasks)
        held = [w for w, ok in fill_results if ok]
        all_writers += held
        print(f"  Held open: {len(held)}/{USER_CAP}")
        assert len(held) == USER_CAP, f"Could not fill to cap! Only {len(held)} accepted."

        # Phase 2: Try 5 more — expect all rejected
        print(f"[SEC-02] Trying 5 more connections beyond cap...")
        over_tasks   = [open_and_hold(USER_PORT) for _ in range(5)]
        over_results = await asyncio.gather(*over_tasks)
        over_ok  = sum(1 for _, ok in over_results if ok)
        over_rej = sum(1 for _, ok in over_results if not ok)
        print(f"  Beyond-cap accepted: {over_ok} (expected 0)")
        print(f"  Beyond-cap rejected: {over_rej} (expected 5)")
        assert over_ok == 0, f"Accepted {over_ok} connections beyond cap!"

        # Phase 3: order-service must still accept connections
        print(f"\n[SEC-02] Connecting 5 clients to order-service (port {ORDER_PORT})...")
        order_tasks   = [open_and_hold(ORDER_PORT) for _ in range(5)]
        order_results = await asyncio.gather(*order_tasks)
        order_ok  = sum(1 for _, ok in order_results if ok)
        order_rej = sum(1 for _, ok in order_results if not ok)
        all_writers += [w for w, ok in order_results if ok]
        print(f"  order-service accepted: {order_ok} (expected 5)")
        print(f"  order-service rejected: {order_rej} (expected 0)")
        assert order_ok == 5, f"Order service starved! Only {order_ok}/5 accepted."
        print("  Listener isolation confirmed — order service unaffected by user flood.")

        # Phase 4: Admin metrics cross-check
        await asyncio.sleep(0.5)
        req = urllib.request.Request(ADMIN_URL)
        with urllib.request.urlopen(req) as resp:
            data = json.loads(resp.read().decode())
        user_active  = sum(b["active_connections"]
                           for b in data["pools"]["user-service-pool"]["backends"])
        order_active = sum(b["active_connections"]
                           for b in data["pools"]["order-service-pool"]["backends"])
        print(f"\n  Metrics: user-pool={user_active} active, order-pool={order_active} active")
        assert user_active  == USER_CAP, f"Expected {USER_CAP} on user pool, got {user_active}"
        assert order_active == 5,        f"Expected 5 on order pool, got {order_active}"

        print("\nTest SEC-02: SUCCESS\n")
        exit_code = 0

    except Exception as e:
        print(f"\n[FAIL] SEC-02 FAILED: {e}\n")
        log_fh.flush()
        with open(LOG_FILE) as lf:
            print(f"Gateway log:\n{lf.read()[:2000]}")
        exit_code = 1

    finally:
        for w in all_writers:
            try: w.close(); await w.wait_closed()
            except Exception: pass
        log_fh.close()
        gateway.terminate();  gateway.wait()
        backend1.terminate(); backend1.wait()
        backend2.terminate(); backend2.wait()
        for p in [CONFIG, LOG_FILE]:
            try: os.remove(p)
            except Exception: pass

    sys.exit(exit_code)

if __name__ == "__main__":
    asyncio.run(run())
