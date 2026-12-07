#!/usr/bin/env python3
"""
L4Route - Interactive Pool Traffic & Connection Controller
Allows opening persistent connections to any specific backend pool, viewing live dashboard metrics,
and closing connections on demand.
"""

import socket
import ssl
import sys
import time
import threading
import argparse

# Ensure UTF-8 console output on Windows
if hasattr(sys.stdout, 'reconfigure'):
    try:
        sys.stdout.reconfigure(encoding='utf-8')
        sys.stderr.reconfigure(encoding='utf-8')
    except Exception:
        pass

GATEWAY_HOST = "127.0.0.1"

POOLS_CONFIG = {
    "1": {
        "name": "web-http-pool",
        "description": "Tier 1 Web HTTP Pool (Port 8080)",
        "port": 8080,
        "protocol": "tcp",
        "sni": None
    },
    "2": {
        "name": "auth-service-pool",
        "description": "Tier 3 Auth API Pool (Port 9000)",
        "port": 9000,
        "protocol": "tcp",
        "sni": None
    },
    "3": {
        "name": "internal-backend-pool",
        "description": "Tier 5 Internal Pool via SNI app.internal.local (Port 8443)",
        "port": 8443,
        "protocol": "sni",
        "sni": "app.internal.local"
    },
    "4": {
        "name": "udp-media-pool",
        "description": "Tier 2 UDP Media Pool (Port 9009)",
        "port": 9009,
        "protocol": "udp",
        "sni": None
    }
}

ACTIVE_SOCKETS = []
SOCKETS_LOCK = threading.Lock()
STOP_EVENT = threading.Event()

def connection_worker(target_info, client_id):
    port = target_info["port"]
    proto = target_info["protocol"]
    sni = target_info["sni"]
    source_ip = f"127.0.0.{(client_id % 248) + 2}"
    
    sock = None
    try:
        if proto == "udp":
            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            sock.settimeout(2.0)
            try: sock.bind((source_ip, 0))
            except: pass
            
            # Send initial UDP packet to register virtual session
            msg = f"UDP-Session-Init-{client_id}".encode()
            sock.sendto(msg, (GATEWAY_HOST, port))
            with SOCKETS_LOCK:
                ACTIVE_SOCKETS.append(sock)
            
            while not STOP_EVENT.is_set():
                time.sleep(1.0)
                
        elif proto == "sni":
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.settimeout(3.0)
            try: sock.bind((source_ip, 0))
            except: pass
            
            context = ssl.create_default_context()
            context.check_hostname = False
            context.verify_mode = ssl.CERT_NONE
            
            ssl_sock = context.wrap_socket(sock, server_hostname=sni)
            ssl_sock.connect((GATEWAY_HOST, port))
            
            with SOCKETS_LOCK:
                ACTIVE_SOCKETS.append(ssl_sock)
                
            while not STOP_EVENT.is_set():
                time.sleep(1.0)

        else: # Plain TCP / HTTP
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.settimeout(3.0)
            try: sock.bind((source_ip, 0))
            except: pass
            
            sock.connect((GATEWAY_HOST, port))
            req = f"GET / HTTP/1.1\r\nHost: {GATEWAY_HOST}\r\nConnection: keep-alive\r\n\r\n".encode()
            sock.sendall(req)
            
            with SOCKETS_LOCK:
                ACTIVE_SOCKETS.append(sock)
                
            while not STOP_EVENT.is_set():
                time.sleep(1.0)

    except Exception as e:
        if sock:
            try: sock.close()
            except: pass

def main():
    parser = argparse.ArgumentParser(description='L4Route Interactive Pool Connection Controller')
    parser.add_argument('--pool', help='Pool option (1: web-http-pool, 2: auth-service-pool, 3: internal-backend-pool, 4: udp-media-pool)')
    parser.add_argument('--connections', type=int, default=50, help='Number of active connections to open (default: 50)')
    args = parser.parse_args()

    target_choice = args.pool
    num_conns = args.connections

    print("=" * 68)
    print("      L4ROUTE - INTERACTIVE POOL CONTROLLER")
    print("=" * 68)

    if not target_choice or target_choice not in POOLS_CONFIG:
        print("\nSelect Target Pool / Service to Test:")
        for k, cfg in POOLS_CONFIG.items():
            print(f"  [{k}] {cfg['name']:<24} -> {cfg['description']}")
        print("=" * 68)
        
        try:
            target_choice = input("Enter option [1-4] (default 1): ").strip()
            if not target_choice or target_choice not in POOLS_CONFIG:
                target_choice = "1"
        except KeyboardInterrupt:
            sys.exit(0)

        try:
            conn_str = input(f"Enter number of active connections to open (default {num_conns}): ").strip()
            if conn_str.isdigit():
                num_conns = int(conn_str)
        except KeyboardInterrupt:
            sys.exit(0)

    target_cfg = POOLS_CONFIG[target_choice]

    print(f"\n🚀 Opening {num_conns} persistent active connections to pool '{target_cfg['name']}'...")
    print(f"   Target Port: {target_cfg['port']} | Protocol: {target_cfg['protocol'].upper()}")
    print("-" * 68)

    threads = []
    for i in range(num_conns):
        t = threading.Thread(target=connection_worker, args=(target_cfg, i))
        t.start()
        threads.append(t)
        time.sleep(0.01) # Smooth connection ramp-up

    time.sleep(1.0)
    with SOCKETS_LOCK:
        active_count = len(ACTIVE_SOCKETS)

    print(f"\n✅ {active_count} / {num_conns} ACTIVE CONNECTIONS ESTABLISHED!")
    print(f"   View active connections live on: http://127.0.0.1:9090/admin")
    print("-" * 68)
    print("COMMANDS:")
    print("  Type 'close' or press ENTER to close all connections immediately.")
    print("=" * 68)

    try:
        user_cmd = input("\n[Interactive Mode] Type 'close' to disconnect: ").strip()
    except KeyboardInterrupt:
        pass

    print("\n🔻 CLOSING ALL ACTIVE CONNECTIONS NOW...")
    STOP_EVENT.set()

    with SOCKETS_LOCK:
        for s in ACTIVE_SOCKETS:
            try: s.close()
            except: pass
        ACTIVE_SOCKETS.clear()

    print("✓ All connections closed. Check your Admin Dashboard live!")

if __name__ == "__main__":
    main()
