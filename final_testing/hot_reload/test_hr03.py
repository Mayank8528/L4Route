"""
HR-03: Hot-Reload — Malformed Config
======================================
Scenario:
  1. Start gateway with a valid config (port 9001 → 10001).
  2. Verify connections work on the good config.
  3. Overwrite the config file with broken YAML (syntax error).
  4. Wait for the file-watcher to detect and attempt reload.
  5. Assert the gateway logs an error but keeps running.
  6. Verify new connections still route correctly on the OLD config.
"""

import subprocess
import asyncio
import urllib.request
import json
import sys
import os

GATEWAY_BIN   = "build/traffic-gateway.exe"
BACKEND_BIN   = "build/dummy_backend.exe"
ADMIN_URL     = "http://127.0.0.1:9090/admin/backends"
USER_PORT     = 9001
LIVE_CONFIG   = "final_testing/hot_reload/hr03_live.yaml"
LOG_FILE      = "final_testing/hot_reload/hr03_gateway.log"

GOOD_CONFIG = """\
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

# Malformed: broken YAML indentation + unknown pool reference
BAD_CONFIG = """\
listeners:
  - name: user-service-listener
    listen_addr: "0.0.0.0:9001"
    pool: NONEXISTENT_POOL_THAT_DOES_NOT_EXIST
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

THIS IS GARBAGE YAML :::::: {{{{
"""

def write_config(path, content):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(content)

async def quick_connect():
    reader, writer = await asyncio.open_connection("127.0.0.1", USER_PORT)
    greeting = (await reader.readline()).decode().strip()
    return writer, greeting

async def run():
    print("=== HR-03: Hot-Reload — Malformed Config Rejection ===\n")

    subprocess.run(["powershell", "-ExecutionPolicy", "Bypass", "-File", "scripts/build.ps1"], check=True)

    write_config(LIVE_CONFIG, GOOD_CONFIG)

    backend1 = subprocess.Popen([BACKEND_BIN, "10001"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    # Gateway stderr → log file so we can grep for the error message
    log_fh = open(LOG_FILE, "w")
    gateway = subprocess.Popen(
        [GATEWAY_BIN, "--config", LIVE_CONFIG],
        stderr=log_fh
    )

    await asyncio.sleep(4.0)

    exit_code = 1
    open_writers = []

    try:
        # 1. Confirm gateway works on good config
        print("[HR-03] Verifying gateway routes on good config...")
        w, greeting = await quick_connect()
        open_writers.append(w)
        assert "10001" in greeting, f"Expected 10001, got: {greeting}"
        print(f"  Connection OK: {greeting}")

        # 2. Write bad config to disk
        print("\n[HR-03] Writing malformed config to disk...")
        write_config(LIVE_CONFIG, BAD_CONFIG)
        print("  Waiting 3 seconds for watcher to detect change...")
        await asyncio.sleep(3.0)

        # 3. Read the gateway log — should contain a validation/parse error
        log_fh.flush()
        with open(LOG_FILE, "r", errors="replace") as f:
            log_content = f.read()

        print("  Scanning gateway log for error message...")
        # Find and print any ERROR lines
        for line in log_content.splitlines():
            if "ERROR" in line or "error" in line.lower():
                print(f"  LOG: {line.strip()}")

        has_error = (
            "Failed to validate new config" in log_content
            or "failed to parse" in log_content.lower()
            or "validation error" in log_content.lower()
            or "parse" in log_content.lower()
        )
        assert has_error, "Expected parse/validation error in gateway log — not found!"
        print("  Error correctly logged by gateway.")

        # 4. Verify gateway is still running
        assert gateway.poll() is None, "Gateway crashed after bad config — should have stayed up!"
        print("  Gateway still running (did not crash).")

        # 5. Verify connections still work on the OLD (last good) config
        print("\n[HR-03] Verifying gateway still routes on last good config...")
        w2, greeting2 = await quick_connect()
        open_writers.append(w2)
        assert "10001" in greeting2, f"Expected 10001 on last good config, got: {greeting2}"
        print(f"  Connection still OK: {greeting2}")

        print("\nTest HR-03: SUCCESS\n")
        exit_code = 0

    except Exception as e:
        print(f"\n[FAIL] Test HR-03 FAILED: {e}\n")
        exit_code = 1

    finally:
        for w in open_writers:
            try:
                w.close()
                await w.wait_closed()
            except Exception:
                pass
        log_fh.close()
        gateway.terminate();  gateway.wait()
        backend1.terminate(); backend1.wait()
        for p in [LIVE_CONFIG, LOG_FILE]:
            try:
                os.remove(p)
            except Exception:
                pass

    sys.exit(exit_code)

if __name__ == "__main__":
    asyncio.run(run())
