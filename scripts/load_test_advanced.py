#!/usr/bin/env python3
"""
Advanced Load Testing Script for L4Route
Generates realistic TCP/UDP traffic patterns and monitors gateway performance
"""

import socket
import time
import threading
import argparse
import json
import sys
from datetime import datetime
from collections import defaultdict
import statistics

# Ensure UTF-8 output on Windows consoles
if hasattr(sys.stdout, 'reconfigure'):
    try:
        sys.stdout.reconfigure(encoding='utf-8')
        sys.stderr.reconfigure(encoding='utf-8')
    except Exception:
        pass

class LoadTester:
    def __init__(self, gateway_host, gateway_port, protocol='tcp', 
                 num_clients=100, duration=60, ramp_up=10):
        self.gateway_host = gateway_host
        self.gateway_port = gateway_port
        self.protocol = protocol.lower()
        self.num_clients = num_clients
        self.duration = duration
        self.ramp_up = ramp_up
        
        # Metrics
        self.successful_connections = 0
        self.failed_connections = 0
        self.total_requests = 0
        self.total_bytes_sent = 0
        self.total_bytes_received = 0
        self.response_times = []
        self.errors = defaultdict(int)
        self.active_connections = 0
        self.lock = threading.Lock()
        self.stop_flag = threading.Event()
        
        # Real-time metrics for graphing
        self.metrics_timeline = []
        self.start_time = None

    def tcp_client_worker(self, client_id):
        """Single TCP client worker thread with auto-reconnect to maintain persistent active load"""
        # Ramp-up delay
        delay = (self.ramp_up * client_id) / max(1, self.num_clients)
        time.sleep(delay)

        while not self.stop_flag.is_set():
            connection = None
            try:
                connection = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                connection.settimeout(3.0)

                # Bind to unique loopback IP (127.0.0.2 to 127.0.0.250) to simulate distinct client IPs
                source_ip = f"127.0.0.{(client_id % 248) + 2}"
                try:
                    connection.bind((source_ip, 0))
                except Exception:
                    pass
                
                start_conn = time.time()
                connection.connect((self.gateway_host, self.gateway_port))
                conn_time = time.time() - start_conn
                
                with self.lock:
                    self.successful_connections += 1
                    self.active_connections += 1
                    self.response_times.append(conn_time)
                
                # Send HTTP requests over connection until closed or stopped
                while not self.stop_flag.is_set():
                    try:
                        request = f"GET / HTTP/1.1\r\nHost: {self.gateway_host}\r\nConnection: keep-alive\r\nX-Client-ID: {client_id}\r\n\r\n".encode()
                        
                        start_req = time.time()
                        connection.sendall(request)
                        
                        with self.lock:
                            self.total_bytes_sent += len(request)
                            self.total_requests += 1
                        
                        connection.settimeout(2.0)
                        try:
                            response = connection.recv(4096)
                            if not response:
                                break # Server closed connection, break to reconnect
                            
                            req_time = time.time() - start_req
                            with self.lock:
                                self.total_bytes_received += len(response)
                                self.response_times.append(req_time)
                        except socket.timeout:
                            pass
                        
                        time.sleep(0.5)
                        
                    except (socket.error, OSError):
                        break # Socket error, break inner loop to reconnect

            except (socket.error, OSError) as e:
                with self.lock:
                    self.failed_connections += 1
                    self.errors[str(type(e).__name__)] += 1
                time.sleep(0.5)
            finally:
                if connection:
                    try:
                        connection.close()
                    except Exception:
                        pass
                    with self.lock:
                        if self.active_connections > 0:
                            self.active_connections -= 1

    def udp_client_worker(self, client_id):
        """Single UDP client worker thread"""
        sock = None
        try:
            # Ramp-up delay
            delay = (self.ramp_up * client_id) / self.num_clients
            time.sleep(delay)
            
            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            sock.settimeout(2.0)
            
            with self.lock:
                self.successful_connections += 1
                self.active_connections += 1
            
            end_time = time.time() + self.duration
            request_count = 0
            
            while time.time() < end_time and not self.stop_flag.is_set():
                try:
                    # Send UDP packet
                    message = f"LOADTEST-{client_id}-{request_count}-{int(time.time())}".encode()
                    
                    start_req = time.time()
                    sock.sendto(message, (self.gateway_host, self.gateway_port))
                    
                    with self.lock:
                        self.total_bytes_sent += len(message)
                        self.total_requests += 1
                    
                    # Try to receive response
                    try:
                        response, _ = sock.recvfrom(4096)
                        req_time = time.time() - start_req
                        
                        with self.lock:
                            self.total_bytes_received += len(response)
                            self.response_times.append(req_time)
                    except socket.timeout:
                        # No response is OK
                        pass
                    
                    request_count += 1
                    time.sleep(0.1)
                    
                except socket.error as e:
                    with self.lock:
                        self.errors[str(e)] += 1
                
        except Exception as e:
            with self.lock:
                self.failed_connections += 1
                self.errors[str(type(e).__name__)] += 1
        finally:
            if sock:
                sock.close()
            with self.lock:
                if self.active_connections > 0:
                    self.active_connections -= 1

    def metrics_collector(self):
        """Collect metrics every second for graphing"""
        while not self.stop_flag.is_set():
            elapsed = time.time() - self.start_time
            
            with self.lock:
                metric = {
                    'timestamp': elapsed,
                    'active_connections': self.active_connections,
                    'total_requests': self.total_requests,
                    'successful_connections': self.successful_connections,
                    'failed_connections': self.failed_connections,
                    'bytes_sent': self.total_bytes_sent,
                    'bytes_received': self.total_bytes_received,
                }
                self.metrics_timeline.append(metric)
            
            time.sleep(1)

    def run(self):
        """Execute load test"""
        print(f"\n{'='*60}")
        print(f"L4Route Load Test")
        print(f"{'='*60}")
        print(f"Target: {self.gateway_host}:{self.gateway_port}")
        print(f"Protocol: {self.protocol.upper()}")
        print(f"Clients: {self.num_clients}")
        print(f"Duration: {self.duration}s")
        print(f"Ramp-up: {self.ramp_up}s")
        print(f"{'='*60}\n")
        
        self.start_time = time.time()
        threads = []
        
        # Start metrics collector
        metrics_thread = threading.Thread(target=self.metrics_collector, daemon=True)
        metrics_thread.start()
        
        # Spawn client workers
        worker_func = self.tcp_client_worker if self.protocol == 'tcp' else self.udp_client_worker
        
        print("Starting clients...")
        for i in range(self.num_clients):
            t = threading.Thread(target=worker_func, args=(i,))
            t.start()
            threads.append(t)
            
            if (i + 1) % 10 == 0:
                print(f"  {i + 1}/{self.num_clients} clients started")
        
        print(f"\n✓ All {self.num_clients} clients started")
        print(f"Running test for {self.duration} seconds...\n")
        
        # Progress indicator
        test_start = time.time()
        try:
            while time.time() - test_start < self.duration:
                elapsed = time.time() - test_start
                remaining = self.duration - elapsed
                
                with self.lock:
                    active = self.active_connections
                    requests = self.total_requests
                    rps = requests / elapsed if elapsed > 0 else 0
                
                progress = int((elapsed / self.duration) * 40)
                bar = '█' * progress + '░' * (40 - progress)
                
                print(f"\r[{bar}] {elapsed:.0f}s/{self.duration}s | Active: {active} | Requests: {requests} | RPS: {rps:.1f}", end='', flush=True)
                
                time.sleep(1)
        except KeyboardInterrupt:
            print("\n\n⚠ Test interrupted by user")
            self.stop_flag.set()
        
        print("\n\nWaiting for clients to finish...")
        self.stop_flag.set()
        
        for t in threads:
            t.join(timeout=5)
        
        print("✓ All clients finished\n")
        
        # Print results
        self.print_results()
        
        # Export results
        self.export_results()

    def print_results(self):
        """Print test results"""
        total_time = time.time() - self.start_time
        
        print(f"\n{'='*60}")
        print(f"LOAD TEST RESULTS")
        print(f"{'='*60}")
        
        print(f"\n📊 Connection Statistics:")
        print(f"  ✓ Successful connections: {self.successful_connections}")
        print(f"  ✗ Failed connections: {self.failed_connections}")
        print(f"  📈 Success rate: {(self.successful_connections / self.num_clients * 100):.1f}%")
        
        print(f"\n📈 Request Statistics:")
        print(f"  Total requests: {self.total_requests:,}")
        print(f"  Requests/second: {(self.total_requests / total_time):.2f}")
        print(f"  Bytes sent: {self.total_bytes_sent:,} ({self.total_bytes_sent / 1024 / 1024:.2f} MB)")
        print(f"  Bytes received: {self.total_bytes_received:,} ({self.total_bytes_received / 1024 / 1024:.2f} MB)")
        
        if self.response_times:
            print(f"\n⏱️  Response Time Statistics:")
            print(f"  Average: {statistics.mean(self.response_times)*1000:.2f}ms")
            print(f"  Median: {statistics.median(self.response_times)*1000:.2f}ms")
            print(f"  Min: {min(self.response_times)*1000:.2f}ms")
            print(f"  Max: {max(self.response_times)*1000:.2f}ms")
            if len(self.response_times) > 10:
                print(f"  95th percentile: {sorted(self.response_times)[int(len(self.response_times)*0.95)]*1000:.2f}ms")
                print(f"  99th percentile: {sorted(self.response_times)[int(len(self.response_times)*0.99)]*1000:.2f}ms")
        
        if self.errors:
            print(f"\n⚠️  Errors:")
            for error, count in sorted(self.errors.items(), key=lambda x: x[1], reverse=True):
                print(f"  {error}: {count}")
        
        print(f"\n{'='*60}\n")

    def export_results(self):
        """Export results to JSON"""
        filename = f"loadtest_{self.protocol}_{int(time.time())}.json"
        
        results = {
            'test_config': {
                'gateway_host': self.gateway_host,
                'gateway_port': self.gateway_port,
                'protocol': self.protocol,
                'num_clients': self.num_clients,
                'duration': self.duration,
                'ramp_up': self.ramp_up,
            },
            'summary': {
                'successful_connections': self.successful_connections,
                'failed_connections': self.failed_connections,
                'total_requests': self.total_requests,
                'total_bytes_sent': self.total_bytes_sent,
                'total_bytes_received': self.total_bytes_received,
                'avg_response_time_ms': statistics.mean(self.response_times) * 1000 if self.response_times else 0,
                'requests_per_second': self.total_requests / (time.time() - self.start_time),
            },
            'response_times': self.response_times,
            'errors': dict(self.errors),
            'timeline': self.metrics_timeline,
        }
        
        with open(filename, 'w') as f:
            json.dump(results, f, indent=2)
        
        print(f"📁 Results exported to: {filename}")


def main():
    parser = argparse.ArgumentParser(description='L4Route Load Tester')
    parser.add_argument('--host', default='127.0.0.1', help='Gateway host (default: 127.0.0.1)')
    parser.add_argument('--port', type=int, default=8080, help='Gateway port (default: 8080)')
    parser.add_argument('--protocol', choices=['tcp', 'udp'], default='tcp', help='Protocol (default: tcp)')
    parser.add_argument('--clients', type=int, default=100, help='Number of concurrent clients (default: 100)')
    parser.add_argument('--duration', type=int, default=60, help='Test duration in seconds (default: 60)')
    parser.add_argument('--ramp-up', type=int, default=10, help='Ramp-up time in seconds (default: 10)')
    
    args = parser.parse_args()
    
    tester = LoadTester(
        gateway_host=args.host,
        gateway_port=args.port,
        protocol=args.protocol,
        num_clients=args.clients,
        duration=args.duration,
        ramp_up=args.ramp_up
    )
    
    tester.run()


if __name__ == '__main__':
    main()
