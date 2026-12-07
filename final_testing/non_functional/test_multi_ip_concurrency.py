import subprocess
import time
import asyncio
import urllib.request
import json
import os
import sys

async def open_conn_with_source_ip(i, source_ip):
    try:
        # Bind the client socket to a unique source IP in the 127.0.0.0/8 range
        reader, writer = await asyncio.open_connection(
            "127.0.0.1", 9001,
            local_addr=(source_ip, 0)
        )
        
        # Read the greeting from dummy_backend through the gateway
        greeting = await reader.readline()
        if b"hello-from-dummy-backend" not in greeting:
            raise Exception("Invalid greeting received")
            
        # Send a unique request message
        writer.write(f"request-from-user-{i}-ip-{source_ip}\n".encode())
        await writer.drain()
        
        return (reader, writer, source_ip)
    except Exception as e:
        print(f"Connection {i} ({source_ip}) failed: {e}")
        return None

async def run_multi_ip_test():
    print("=== Running Test: High Concurrency Multi-IP Load (100 Unique IPs) ===")
    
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
        
        # 4. Open 100 concurrent connections asynchronously, each with a different source IP
        print("Blasting 100 concurrent connections from different source IPs (127.0.0.1 -> 127.0.0.100)...")
        tasks = []
        for i in range(1, 101):
            source_ip = f"127.0.0.{i}"
            tasks.append(open_conn_with_source_ip(i, source_ip))
            
        conns = await asyncio.gather(*tasks)
        
        # Filter out failed connections
        active_conns = [c for c in conns if c is not None]
        print(f"Successfully opened {len(active_conns)}/100 concurrent client connections from unique source IPs.")
        
        if len(active_conns) < 100:
            raise Exception(f"Failed to open all 100 connections. Only {len(active_conns)} succeeded.")
            
        # Give metrics time to register
        await asyncio.sleep(1.5)
        
        # 5. Query Dashboard API to assert count
        print("Verifying connection count via admin API...")
        req = urllib.request.Request("http://127.0.0.1:9090/admin/backends")
        with urllib.request.urlopen(req) as response:
            status_data = json.loads(response.read().decode())
            
        backends = status_data["pools"]["user-service-pool"]["backends"]
        active_conns_metric = backends[0]["active_connections"]
        print(f"Active connections reported by gateway: {active_conns_metric}")
        
        assert active_conns_metric == 100, f"Expected 100 active connections, got {active_conns_metric}"
        print("\nAssertion PASSED: Metric count matches multi-IP connections exactly.")
        print("Test High Concurrency Multi-IP: SUCCESS\n")
        exit_code = 0
        
    except Exception as e:
        print(f"\nTest FAILED with error: {e}\n")
        exit_code = 1
    finally:
        # 6. Close all active client connections
        print("Closing client sockets...")
        for conn in conns:
            if conn is not None:
                _, writer, _ = conn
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
    asyncio.run(run_multi_ip_test())
