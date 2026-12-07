import subprocess
import time
import asyncio
import urllib.request
import json
import os
import sys

async def open_conn(i):
    try:
        # Connect to Gateway port 9001
        reader, writer = await asyncio.open_connection("127.0.0.1", 9001)
        # Read the greeting message from dummy_backend through the gateway
        greeting = await reader.readline()
        if b"hello-from-dummy-backend" not in greeting:
            raise Exception("Invalid greeting received")
        return (reader, writer)
    except Exception as e:
        print(f"Connection {i} failed: {e}")
        return None

async def run_load_test():
    print("=== Running Test: High Concurrency Load (200 Users) ===")
    
    # 1. Compile gateway
    print("Building Gateway...")
    subprocess.run(["powershell", "-ExecutionPolicy", "Bypass", "-File", "scripts/build.ps1"], check=True)
    
    backend_proc = None
    gateway_proc = None
    conns = []
    
    try:
        # 2. Start Dummy Backend on 10001
        print("Starting Dummy Backend on port 10001...")
        backend_proc = subprocess.Popen(["build/dummy_backend.exe", "10001"])
        
        # 3. Start Traffic Gateway
        print("Starting Traffic Gateway...")
        gateway_proc = subprocess.Popen([
            "build/traffic-gateway.exe",
            "--config", "final_testing/non_functional/gateway_high_concurrency.yaml"
        ])
        
        # Wait 4 seconds for servers to start and bind
        await asyncio.sleep(4.0)
        
        # 4. Open 200 concurrent connections asynchronously
        print("Blasting 200 concurrent connections to Gateway port 9001...")
        tasks = [open_conn(i) for i in range(200)]
        conns = await asyncio.gather(*tasks)
        
        # Filter out any failed connections
        active_conns = [c for c in conns if c is not None]
        print(f"Successfully opened {len(active_conns)}/200 concurrent client connections.")
        
        if len(active_conns) < 200:
            raise Exception(f"Failed to open all 200 connections. Only {len(active_conns)} succeeded.")
            
        # Give the metrics endpoint a brief moment to update
        await asyncio.sleep(1.5)
        
        # 5. Query Dashboard API to assert count
        print("Verifying connection count via admin API...")
        req = urllib.request.Request("http://127.0.0.1:9090/admin/backends")
        with urllib.request.urlopen(req) as response:
            status_data = json.loads(response.read().decode())
            
        backends = status_data["pools"]["user-service-pool"]["backends"]
        active_conns_metric = backends[0]["active_connections"]
        print(f"Active connections reported by gateway: {active_conns_metric}")
        
        assert active_conns_metric == 200, f"Expected 200 active connections, got {active_conns_metric}"
        print("\nAssertion PASSED: Metric count matches active concurrent connections exactly.")
        print("Test High Concurrency (200 Users): SUCCESS\n")
        exit_code = 0
        
    except Exception as e:
        print(f"\nTest FAILED with error: {e}\n")
        exit_code = 1
    finally:
        # 6. Close all active client connections
        print("Closing client sockets...")
        for conn in conns:
            if conn is not None:
                _, writer = conn
                writer.close()
                await writer.wait_closed()
                
        # 7. Stop background processes
        print("Terminating gateway and backend processes...")
        if gateway_proc:
            gateway_proc.terminate()
            gateway_proc.wait()
        if backend_proc:
            backend_proc.terminate()
            backend_proc.wait()
            
    sys.exit(exit_code)

if __name__ == "__main__":
    asyncio.run(run_load_test())
