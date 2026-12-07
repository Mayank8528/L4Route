"""
1000 User Mixed Load Test
=========================
Tests the gateway under production-like load across BOTH service pools:

  - user-service  on port 9001  (2 backends: 10001, 10002)
  - order-service on port 9002  (2 backends: 20001, 20002)

Client IP profiles (1000 total connections):
  - 400 connections from unique IPs  → user-service  (127.1.x.x, one per user)
  - 400 connections from unique IPs  → order-service (127.2.x.x, one per user)
  - 100 connections from SHARED IPs  → user-service  (127.3.1.x repeated across users)
  - 100 connections from SHARED IPs  → order-service (127.3.1.x repeated users hitting both services)

Assertions:
  - All 500 user-service connections succeed
  - All 500 order-service connections succeed
  - Admin API reports ~500 active connections on each pool
"""

import subprocess
import asyncio
import urllib.request
import json
import sys

TARGET_GATEWAY   = "127.0.0.1"
USER_PORT        = 9001
ORDER_PORT       = 9002
ADMIN_URL        = "http://127.0.0.1:9090/admin/backends"

# ─── helpers ────────────────────────────────────────────────────────────────

async def open_conn(i, port, source_ip, label):
    try:
        reader, writer = await asyncio.open_connection(
            TARGET_GATEWAY, port,
            local_addr=(source_ip, 0)
        )
        greeting = await reader.readline()
        if b"hello-from-dummy-backend" not in greeting:
            raise Exception("Bad greeting")
        writer.write(f"msg-{label}-{i}\n".encode())
        await writer.drain()
        return (reader, writer, label, source_ip)
    except Exception as e:
        print(f"  FAILED conn {i} ({label} | {source_ip}): {e}")
        return None


def query_metrics():
    req = urllib.request.Request(ADMIN_URL)
    with urllib.request.urlopen(req) as resp:
        return json.loads(resp.read().decode())


def count_pool_active(data, pool_name):
    backends = data["pools"][pool_name]["backends"]
    return sum(b["active_connections"] for b in backends)


# ─── main ───────────────────────────────────────────────────────────────────

async def run():
    print("=== 1000 User Mixed Load Test ===\n")

    # 1. Build
    print("[1/7] Building gateway binary...")
    subprocess.run(["powershell", "-ExecutionPolicy", "Bypass", "-File", "scripts/build.ps1"], check=True)

    backend_procs = []
    gateway_proc  = None
    all_conns     = []
    exit_code     = 1

    try:
        # 2. Start 4 dummy backends
        print("[2/7] Starting 4 dummy backends...")
        for port in [10001, 10002, 20001, 20002]:
            p = subprocess.Popen(
                ["build/dummy_backend.exe", str(port)],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
            )
            backend_procs.append(p)

        # 3. Start gateway
        print("[3/7] Starting gateway (backend/gateway.yaml)...")
        gateway_proc = subprocess.Popen(
            ["build/traffic-gateway.exe",
             "--config", "backend/gateway.yaml"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
        )
        await asyncio.sleep(5.0)

        # ── Build all 1000 connection tasks ──────────────────────────────────

        print("[4/7] Building 1000 concurrent connection tasks...")
        tasks = []

        # Group A: 400 unique IPs → user-service
        for i in range(1, 401):
            ip = f"127.1.{(i-1)//255}.{((i-1)%255)+1}"
            tasks.append(open_conn(i, USER_PORT, ip, f"user-uniq-{i}"))

        # Group B: 400 unique IPs → order-service
        for i in range(1, 401):
            ip = f"127.2.{(i-1)//255}.{((i-1)%255)+1}"
            tasks.append(open_conn(i, ORDER_PORT, ip, f"order-uniq-{i}"))

        # Group C: 100 shared IPs (10 IPs × 10 conns each) → user-service
        shared_ips = [f"127.3.1.{x}" for x in range(1, 11)]
        for i in range(100):
            ip = shared_ips[i % 10]
            tasks.append(open_conn(i, USER_PORT, ip, f"user-shared-{i}"))

        # Group D: 100 shared IPs (same 10 IPs) → order-service
        for i in range(100):
            ip = shared_ips[i % 10]
            tasks.append(open_conn(i, ORDER_PORT, ip, f"order-shared-{i}"))

        # 5. Fire all 1000 at once
        print("[5/7] Blasting all 1000 connections simultaneously...\n")
        all_conns = await asyncio.gather(*tasks)

        active = [c for c in all_conns if c is not None]
        user_conns  = [c for c in active if "user"  in c[2]]
        order_conns = [c for c in active if "order" in c[2]]

        print(f"  user-service  connections: {len(user_conns)}/500")
        print(f"  order-service connections: {len(order_conns)}/500")
        print(f"  TOTAL active:              {len(active)}/1000\n")

        if len(active) < 1000:
            raise Exception(
                f"Only {len(active)}/1000 connections succeeded "
                f"(user={len(user_conns)} order={len(order_conns)})"
            )

        # 6. Metrics verification
        await asyncio.sleep(1.5)
        print("[6/7] Verifying admin metrics...")
        metrics = query_metrics()

        user_active  = count_pool_active(metrics, "user-service-pool")
        order_active = count_pool_active(metrics, "order-service-pool")

        print(f"  Gateway reports user-service-pool  active: {user_active}")
        print(f"  Gateway reports order-service-pool active: {order_active}")
        print(f"  Gateway reports TOTAL active connections:  {user_active + order_active}\n")

        # Print per-backend breakdown
        print("  Backend breakdown:")
        for pool_name, pool_data in metrics["pools"].items():
            for b in pool_data["backends"]:
                print(f"    [{pool_name}] {b['address']}: "
                      f"{b['active_connections']} active | "
                      f"status={b['status']}")

        assert user_active  == 500, f"Expected 500 on user-service-pool,  got {user_active}"
        assert order_active == 500, f"Expected 500 on order-service-pool, got {order_active}"

        print("\n[PASS] Assertion PASSED - all 1000 users served across both services.")
        print("    Test 1000-User Mixed Load: SUCCESS\n")
        exit_code = 0

    except Exception as e:
        print(f"\n[FAIL] Test FAILED: {e}\n")
        exit_code = 1

    finally:
        # 7. Cleanup
        print("[7/7] Closing sockets and processes...")
        for conn in all_conns:
            if conn:
                _, writer, _, _ = conn
                try:
                    writer.close()
                    await writer.wait_closed()
                except Exception:
                    pass

        if gateway_proc:
            gateway_proc.terminate(); gateway_proc.wait()
        for p in backend_procs:
            p.terminate(); p.wait()

    sys.exit(exit_code)


if __name__ == "__main__":
    asyncio.run(run())
