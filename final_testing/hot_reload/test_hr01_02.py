"""
HR-01: Hot-Reload — Add Backend
================================
Scenario:
  1. Start gateway with one backend (10001) on port 9001.
  2. Verify only 10001 is in the pool and routes work.
  3. Edit gateway.yaml on disk to add backend 10002.
  4. Wait for file-watcher to detect the change and hot-reload.
  5. Send 4 consecutive connections and verify both 10001 and 10002
     are now receiving traffic (round-robin across both).

HR-02: Hot-Reload — Remove Backend
=====================================
Scenario (continued from HR-01):
  6. Edit gateway.yaml to remove 10002.
  7. Wait for hot-reload.
  8. Send new connections and verify only 10001 receives traffic.
  9. (Existing connections to 10002 are unaffected — but since
      our dummy backend closes after greeting, this is implicitly tested.)
"""

import subprocess
import asyncio
import shutil
import urllib.request
import json
import sys
import os

GATEWAY_BIN   = "build/traffic-gateway.exe"
BACKEND_BIN   = "build/dummy_backend.exe"
ADMIN_URL     = "http://127.0.0.1:9090/admin/backends"
USER_PORT     = 9001

# ── working config that is written to disk so the watcher picks it up ────────
BASE_CONFIG = """\
listeners:
  - name: user-service-listener
    listen_addr: "0.0.0.0:9001"
    pool: user-service-pool
    max_connections: 3000

pools:
  user-service-pool:
    strategy: round_robin
    backends:
      - "127.0.0.1:10001"
    interval_ms: 10000
    failure_threshold: 3
    recovery_threshold: 2
    dial_timeout_ms: 500

max_connections_global: 5000
idle_timeout_ms: 60000
"""

TWO_BACKEND_CONFIG = """\
listeners:
  - name: user-service-listener
    listen_addr: "0.0.0.0:9001"
    pool: user-service-pool
    max_connections: 3000

pools:
  user-service-pool:
    strategy: round_robin
    backends:
      - "127.0.0.1:10001"
      - "127.0.0.1:10002"
    interval_ms: 10000
    failure_threshold: 3
    recovery_threshold: 2
    dial_timeout_ms: 500

max_connections_global: 5000
idle_timeout_ms: 60000
"""

LIVE_CONFIG = "final_testing/hot_reload/hr_live.yaml"

# ─── helpers ────────────────────────────────────────────────────────────────

def write_config(content):
    os.makedirs(os.path.dirname(LIVE_CONFIG), exist_ok=True)
    with open(LIVE_CONFIG, "w") as f:
        f.write(content)

async def quick_connect():
    """Open a connection, read greeting, return (writer, greeting_port)."""
    reader, writer = await asyncio.open_connection("127.0.0.1", USER_PORT)
    greeting = (await reader.readline()).decode().strip()
    return writer, greeting

def get_backends():
    req = urllib.request.Request(ADMIN_URL)
    with urllib.request.urlopen(req) as resp:
        data = json.loads(resp.read().decode())
    return data["pools"]["user-service-pool"]["backends"]

# ─── main ───────────────────────────────────────────────────────────────────

async def run():
    print("=== HR-01 / HR-02: Hot-Reload Add and Remove Backend ===\n")

    subprocess.run(["powershell", "-ExecutionPolicy", "Bypass", "-File", "scripts/build.ps1"], check=True)

    write_config(BASE_CONFIG)

    backend1 = subprocess.Popen([BACKEND_BIN, "10001"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    backend2 = subprocess.Popen([BACKEND_BIN, "10002"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    gateway  = subprocess.Popen([GATEWAY_BIN, "--config", LIVE_CONFIG],
                                stderr=subprocess.DEVNULL)

    await asyncio.sleep(4.0)

    exit_code = 1
    open_writers = []

    try:
        # ── Initial state: only 10001 in pool ───────────────────────────────
        print("[HR-01] Checking initial state (1 backend only)...")
        backends = get_backends()
        addrs = [b["address"] for b in backends]
        print(f"  Initial backends: {addrs}")
        assert addrs == ["127.0.0.1:10001"], f"Expected only 10001, got {addrs}"

        # Confirm connections go to 10001
        for _ in range(2):
            w, greeting = await quick_connect()
            open_writers.append(w)
            assert "10001" in greeting, f"Expected 10001, got: {greeting}"
        print("  Connections confirmed routing to 10001.")

        # ── HR-01: Write new config with 10002 added ─────────────────────────
        print("\n[HR-01] Writing updated config with 10002 added...")
        write_config(TWO_BACKEND_CONFIG)
        print("  Waiting 3 seconds for file-watcher hot-reload...")
        await asyncio.sleep(3.0)

        backends_after_add = get_backends()
        addrs_after_add = sorted([b["address"] for b in backends_after_add])
        print(f"  Backends after reload: {addrs_after_add}")
        assert "127.0.0.1:10002" in addrs_after_add, \
            f"10002 not present after hot-reload! Got: {addrs_after_add}"
        print("  HR-01 PASSED: 10002 successfully added via hot-reload.")

        # Send 4 connections — round-robin should hit both
        seen = set()
        for _ in range(4):
            w, greeting = await quick_connect()
            open_writers.append(w)
            if "10001" in greeting:
                seen.add("10001")
            elif "10002" in greeting:
                seen.add("10002")
        print(f"  Traffic distribution seen: {seen}")
        assert "10001" in seen and "10002" in seen, \
            f"Expected traffic to both backends after add, got: {seen}"
        print("  Round-robin across both backends confirmed.")

        # ── HR-02: Remove 10002 from config ──────────────────────────────────
        print("\n[HR-02] Writing config with 10002 removed...")
        write_config(BASE_CONFIG)
        print("  Waiting 3 seconds for file-watcher hot-reload...")
        await asyncio.sleep(3.0)

        backends_after_remove = get_backends()
        addrs_after_remove = [b["address"] for b in backends_after_remove if b.get("status") != "draining"]
        print(f"  Backends after remove reload: {addrs_after_remove}")
        assert "127.0.0.1:10002" not in addrs_after_remove, \
            f"10002 still present after removal reload! Got: {addrs_after_remove}"
        print("  HR-02 PASSED: 10002 successfully removed via hot-reload.")

        # New connections should only go to 10001
        for _ in range(3):
            w, greeting = await quick_connect()
            open_writers.append(w)
            assert "10001" in greeting, \
                f"Expected 10001 only after removal, got: {greeting}"
        print("  All new connections confirmed routing to 10001 only.")

        print("\nTest HR-01/02: SUCCESS\n")
        exit_code = 0

    except Exception as e:
        print(f"\n[FAIL] Test HR-01/02 FAILED: {e}\n")
        exit_code = 1

    finally:
        for w in open_writers:
            try:
                w.close()
                await w.wait_closed()
            except Exception:
                pass
        gateway.terminate();  gateway.wait()
        backend1.terminate(); backend1.wait()
        backend2.terminate(); backend2.wait()
        try:
            os.remove(LIVE_CONFIG)
        except Exception:
            pass

    sys.exit(exit_code)

if __name__ == "__main__":
    asyncio.run(run())
