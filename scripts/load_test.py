#!/usr/bin/env python3
import asyncio
import time
import urllib.request
import argparse
import sys

# ---------------------------------------------------------------------------
# Metrics Collector
# ---------------------------------------------------------------------------
def fetch_metrics():
    """Scrapes the gateway's Prometheus endpoint and parses metric values."""
    url = "http://127.0.0.1:9090/metrics"
    try:
        req = urllib.request.Request(url)
        with urllib.request.urlopen(req, timeout=2.0) as response:
            content = response.read().decode('utf-8')
            metrics = {}
            for line in content.splitlines():
                if line.startswith('#') or not line.strip():
                    continue
                parts = line.split()
                if len(parts) >= 2:
                    name_part = parts[0]
                    val_part = parts[1]
                    try:
                        val = float(val_part)
                        # Strip label attributes (e.g. metric{label="val"} -> metric)
                        base_name = name_part.split('{')[0]
                        metrics[base_name] = metrics.get(base_name, 0.0) + val
                    except ValueError:
                        pass
            return metrics
    except Exception as e:
        return None

# ---------------------------------------------------------------------------
# Async Load Worker
# ---------------------------------------------------------------------------
async def send_single_request(port, message, client_ip=None):
    """Sends a connection request to the gateway, measures response latency, and closes immediately."""
    start = time.perf_counter()
    try:
        kwargs = {}
        if client_ip:
            kwargs['local_addr'] = (client_ip, 0)

        reader, writer = await asyncio.open_connection(
            host="127.0.0.1",
            port=port,
            **kwargs
        )
        
        # Send initial payload
        writer.write(message.encode('utf-8'))
        await writer.drain()
        
        # Read the backend greeting (this is the response)
        # We record the response latency immediately when the read completes!
        response_received = False
        try:
            greeting = await asyncio.wait_for(reader.read(1024), timeout=5.0)
            if greeting:
                response_received = True
        except Exception:
            pass
            
        # Stop the timer immediately when the response is received
        latency = time.perf_counter() - start
        
        writer.close()
        await writer.wait_closed()
        
        if response_received:
            return {"success": True, "latency": latency}
        else:
            return {"success": False, "latency": latency, "error": "No response from backend"}
    except Exception as e:
        latency = time.perf_counter() - start
        return {"success": False, "latency": latency, "error": str(e)}

async def worker(queue, ports, message, results, client_ips=None):
    """Worker task that consumes from the queue, sends request, and closes socket."""
    while True:
        idx = await queue.get()
        if idx is None:
            queue.task_done()
            break
            
        port = ports[idx % len(ports)]
        ip = client_ips[idx % len(client_ips)] if client_ips else None
        res = await send_single_request(port, message, ip)
        results.append(res)
        queue.task_done()

# ---------------------------------------------------------------------------
# Load Test Orchestrator
# ---------------------------------------------------------------------------
async def run_load_test(ports, concurrency, total, use_unique_ips=False):
    # Set high worker threads count for getaddrinfo to prevent queuing delays in Python's loop
    from concurrent.futures import ThreadPoolExecutor
    loop = asyncio.get_running_loop()
    loop.set_default_executor(ThreadPoolExecutor(max_workers=max(1000, total)))

    # Prepare unique loopback client IPs if requested (127.0.x.y)
    client_ips = None
    if use_unique_ips:
        client_ips = []
        for i in range(total):
            a = (i // 250)
            b = (i % 250) + 1
            client_ips.append(f"127.0.{a}.{b}")

    queue = asyncio.Queue()
    for i in range(total):
        await queue.put(i)
    for _ in range(concurrency):
        await queue.put(None)  # Sentinel shutdown tasks

    results = []
    
    start_time = time.perf_counter()
    tasks = []
    for _ in range(concurrency):
        task = asyncio.create_task(worker(queue, ports, "loadtest_request\n", results, client_ips))
        tasks.append(task)
        
    await queue.join()
    await asyncio.gather(*tasks)
    end_time = time.perf_counter()
    
    duration = end_time - start_time
    return results, duration

# ---------------------------------------------------------------------------
# Main Executive
# ---------------------------------------------------------------------------
def main():
    parser = argparse.ArgumentParser(description="L4Route Automated Load Testing Script")
    parser.add_argument("-p", "--ports", type=str, default="9001,9002", help="Comma-separated target gateway ports (default: 9001,9002)")
    parser.add_argument("-c", "--concurrency", type=int, default=100, help="Number of concurrent client workers (default: 100)")
    parser.add_argument("-n", "--total", type=int, default=1000, help="Total connections to process (default: 1000)")
    parser.add_argument("--bypass-rate-limit", action="store_true", help="Use unique loopback IPs (127.0.x.y) to bypass rate limiter")
    args = parser.parse_args()

    # Parse ports
    try:
        ports = [int(p.strip()) for p in args.ports.split(",")]
    except ValueError:
        print("ERROR: Ports must be a comma-separated list of integers.")
        sys.exit(1)

    print("=" * 60)
    print("               L4ROUTE AUTOMATED BENCHMARK TOOL")
    print("=" * 60)
    print(f"Target Gateway Ports: {ports}")
    print(f"Concurrency:          {args.concurrency}")
    print(f"Total Connections:    {args.total}")
    print(f"Bypass RateLimit:     {'YES (Unique Loopback IPs)' if args.bypass_rate_limit else 'NO (Single IP)'}")
    print("=" * 60)
    print("Fetching system status before load test...")
    
    metrics_before = fetch_metrics()
    if not metrics_before:
        print("\nERROR: Could not fetch metrics from http://127.0.0.1:9090/metrics")
        print("Please ensure the Gateway is running ('.\\build\\traffic-gateway.exe') before launching the test.")
        sys.exit(1)
        
    print("Running load test...")
    
    # Run Async load test
    results, duration = asyncio.run(run_load_test(ports, args.concurrency, args.total, args.bypass_rate_limit))
    
    print("Fetching system status after load test...")
    metrics_after = fetch_metrics()
    
    # Analyze Latencies
    latencies = [r["latency"] * 1000 for r in results if r["success"]] # convert to ms
    success_count = sum(1 for r in results if r["success"])
    fail_count = len(results) - success_count
    
    avg_latency = sum(latencies) / len(latencies) if latencies else 0.0
    min_latency = min(latencies) if latencies else 0.0
    max_latency = max(latencies) if latencies else 0.0
    latencies.sort()
    p95_latency = latencies[int(len(latencies) * 0.95)] if latencies else 0.0
    p99_latency = latencies[int(len(latencies) * 0.99)] if latencies else 0.0
    
    throughput = len(results) / duration if duration > 0 else 0.0
    
    # Parse metrics delta
    def get_diff(metric_name):
        before = metrics_before.get(metric_name, 0.0)
        after = metrics_after.get(metric_name, 0.0) if metrics_after else before
        return after - before

    bytes_routed = get_diff("gateway_bytes_routed_total")
    connect_errors = get_diff("gateway_connect_errors_total")
    rate_limited = get_diff("gateway_rejected_connections_total")

    print("\n" + "=" * 60)
    print("                           BENCHMARK RESULTS")
    print("=" * 60)
    print(f"Total Test Duration: {duration:.3f} seconds")
    print(f"Success Rate:        {success_count}/{len(results)} ({success_count/len(results)*100:.1f}%)")
    print(f"Throughput:          {throughput:.2f} requests/sec")
    print(f"Average Latency:     {avg_latency:.2f} ms")
    print(f"Min / Max Latency:   {min_latency:.2f} ms / {max_latency:.2f} ms")
    print(f"p95 / p99 Latency:   {p95_latency:.2f} ms / {p99_latency:.2f} ms")
    
    print("\n" + "=" * 60)
    print("                     SYSTEM METRICS DELTA (PROM)")
    print("=" * 60)
    print(f"Bytes Routed:        {bytes_routed / 1024:.2f} KB")
    print(f"Connect Errors:      {int(connect_errors)}")
    print(f"Connections Blocked: {int(rate_limited)}")
    print("=" * 60 + "\n")

if __name__ == "__main__":
    main()
