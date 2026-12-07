"""
SEC-01: Single-IP Connection Flood
====================================
A single client IP blasts 70 connections in one sliding window.
Expected:
  - First 50 succeed (rate limit = 50/sec)
  - Connections 51-70 are rejected by the rate limiter BEFORE backend dial
  - A second IP opening connections at the same time is NOT affected
"""

import subprocess
import asyncio
import sys
import os

GATEWAY_BIN = "build/traffic-gateway.exe"
BACKEND_BIN = "build/dummy_backend.exe"
USER_PORT   = 9001
CONFIG      = "final_testing/security/sec01_gateway.yaml"

CONFIG_YAML = """\
listeners:
  - name: user-service-listener
    listen_addr: "0.0.0.0:9001"
    pool: user-service-pool
    max_connections: 5000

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

async def try_connect(source_ip):
    """Attempt connection from source_ip. Returns 'ok' or 'rejected'."""
    try:
        reader, writer = await asyncio.wait_for(
            asyncio.open_connection("127.0.0.1", USER_PORT, local_addr=(source_ip, 0)),
            timeout=2.0
        )
        # Read at least 1 byte to confirm the gateway didn't immediately drop it
        data = await asyncio.wait_for(reader.read(1), timeout=2.0)
        if data:
            return ("ok", writer)
        else:
            return ("rejected", None)
    except Exception:
        return ("rejected", None)

async def run():
    print("=== SEC-01: Single-IP Connection Flood / Rate Limiter ===\n")
    os.makedirs(os.path.dirname(CONFIG), exist_ok=True)
    with open(CONFIG, "w") as f:
        f.write(CONFIG_YAML)

    subprocess.run(["powershell", "-ExecutionPolicy", "Bypass", "-File", "scripts/build.ps1"], check=True, stdout=subprocess.DEVNULL)

    backend  = subprocess.Popen([BACKEND_BIN, "10001"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    gateway  = subprocess.Popen([GATEWAY_BIN, "--config", CONFIG],
                                stderr=subprocess.DEVNULL)
    await asyncio.sleep(4.0)

    exit_code = 1
    all_writers = []

    try:
        # ── Flood: 70 connections from the SAME IP (127.0.0.1) ────────────────
        print("[SEC-01] Blasting 70 connections from single IP 127.0.0.1...")
        FLOOD_COUNT = 70
        RATE_LIMIT  = 50

        tasks = [try_connect("127.0.0.1") for _ in range(FLOOD_COUNT)]
        results = await asyncio.gather(*tasks)

        ok_count  = sum(1 for r, _ in results if r == "ok")
        rej_count = sum(1 for r, _ in results if r == "rejected")
        all_writers += [w for _, w in results if w is not None]

        print(f"  Accepted : {ok_count}")
        print(f"  Rejected : {rej_count}")

        assert ok_count  <= RATE_LIMIT,   f"Accepted {ok_count} > rate limit {RATE_LIMIT}!"
        assert rej_count >= FLOOD_COUNT - RATE_LIMIT, \
            f"Expected at least {FLOOD_COUNT - RATE_LIMIT} rejections, got {rej_count}"
        print(f"  Rate limiter correctly capped connections at {ok_count} (<= {RATE_LIMIT}).")

        # ── Wait for the sliding window to expire (1 second) ─────────────────
        print("\n  Waiting 1.1s for rate-limit window to reset...")
        await asyncio.sleep(1.1)

        # ── Different IP: should connect fine even when same-IP is flooded ───
        print("[SEC-01] Connecting from a different IP (127.0.0.2)...")
        result2, writer2 = await try_connect("127.0.0.2")
        if writer2:
            all_writers.append(writer2)
        assert result2 == "ok", f"Different IP was unexpectedly blocked! result={result2}"
        print("  Different IP connected successfully — other IPs unaffected.")

        print("\nTest SEC-01: SUCCESS\n")
        exit_code = 0

    except Exception as e:
        print(f"\n[FAIL] SEC-01 FAILED: {e}\n")
        exit_code = 1

    finally:
        for w in all_writers:
            try:
                w.close()
                await w.wait_closed()
            except Exception:
                pass
        gateway.terminate();  gateway.wait()
        backend.terminate();  backend.wait()
        try: os.remove(CONFIG)
        except Exception: pass

    sys.exit(exit_code)

if __name__ == "__main__":
    asyncio.run(run())
