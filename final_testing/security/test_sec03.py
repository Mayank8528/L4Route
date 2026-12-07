"""
SEC-03: Garbage Data Injection on SNI Listener
================================================
Floods the SNI-configured gateway port with random non-TLS garbage bytes.
Expected:
  - Gateway does NOT crash
  - The SNI peeker fails to parse ClientHello and closes the connection gracefully
  - Admin API still responds after garbage flood (gateway is healthy)
"""

import subprocess
import asyncio
import random
import urllib.request
import sys
import os

GATEWAY_BIN = "build/traffic-gateway.exe"
BACKEND_BIN = "build/dummy_backend.exe"
SNI_PORT    = 9001
ADMIN_URL   = "http://127.0.0.1:9090/admin/backends"
CONFIG      = "final_testing/security/sec03_gateway.yaml"

# SNI-configured listener — gateway will try to peek TLS ClientHello bytes
CONFIG_YAML = """\
listeners:
  - name: sni-listener
    listen_addr: "0.0.0.0:9001"
    pool: user-service-pool
    max_connections: 3000
    sni_rules:
      app.example.com: user-service-pool
      api.example.com: user-service-pool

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
idle_timeout_ms: 3000
"""

async def send_garbage(i):
    """Connect and immediately blast random bytes — simulates non-TLS client."""
    try:
        reader, writer = await asyncio.wait_for(
            asyncio.open_connection("127.0.0.1", SNI_PORT),
            timeout=2.0
        )
        # Send 512 bytes of random garbage
        garbage = bytes(random.randint(0, 255) for _ in range(512))
        writer.write(garbage)
        await writer.drain()
        # Expect gateway to close the connection quickly
        try:
            await asyncio.wait_for(reader.read(1), timeout=3.0)
        except Exception:
            pass
        writer.close()
        return "closed"
    except Exception:
        return "error"

async def run():
    print("=== SEC-03: Garbage Data Injection on SNI Listener ===\n")
    os.makedirs(os.path.dirname(CONFIG), exist_ok=True)
    with open(CONFIG, "w") as f:
        f.write(CONFIG_YAML)

    subprocess.run(["powershell", "-ExecutionPolicy", "Bypass", "-File", "scripts/build.ps1"], check=True, stdout=subprocess.DEVNULL)

    backend = subprocess.Popen([BACKEND_BIN, "10001"],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    gateway = subprocess.Popen([GATEWAY_BIN, "--config", CONFIG],
                               stderr=subprocess.DEVNULL)
    await asyncio.sleep(4.0)

    exit_code = 1

    try:
        # ── Verify gateway is up ───────────────────────────────────────────────
        print("[SEC-03] Verifying gateway is up before garbage flood...")
        req = urllib.request.Request(ADMIN_URL)
        with urllib.request.urlopen(req) as resp:
            assert resp.status == 200, "Admin API not responding before flood!"
        print("  Gateway admin API is healthy.")

        # ── Send 30 garbage connections concurrently ───────────────────────────
        print("[SEC-03] Sending 30 concurrent garbage connections to SNI port...")
        tasks = [send_garbage(i) for i in range(30)]
        results = await asyncio.gather(*tasks)

        closed_count = results.count("closed")
        error_count  = results.count("error")
        print(f"  Connections cleanly closed by gateway : {closed_count}")
        print(f"  Connection errors (also acceptable)   : {error_count}")

        # ── Verify gateway is STILL running after the flood ───────────────────
        await asyncio.sleep(1.0)
        print("\n[SEC-03] Verifying gateway still alive after garbage flood...")
        assert gateway.poll() is None, "Gateway CRASHED after garbage data injection!"

        try:
            req2 = urllib.request.Request(ADMIN_URL)
            with urllib.request.urlopen(req2) as resp2:
                assert resp2.status == 200
            print("  Admin API still healthy after garbage flood.")
        except Exception as e:
            raise Exception(f"Admin API unreachable after garbage flood: {e}")

        print("\nTest SEC-03: SUCCESS\n")
        exit_code = 0

    except Exception as e:
        print(f"\n[FAIL] SEC-03 FAILED: {e}\n")
        exit_code = 1

    finally:
        gateway.terminate();  gateway.wait()
        backend.terminate();  backend.wait()
        try: os.remove(CONFIG)
        except Exception: pass

    sys.exit(exit_code)

if __name__ == "__main__":
    asyncio.run(run())
