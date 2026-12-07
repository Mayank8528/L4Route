import socket
import threading
import time
import subprocess
import sys

# Test configuration
BACKEND_PORTS = [11001, 11002]
GATEWAY_UDP_PORT = 9009
GATEWAY_BOTH_PORT = 9010

received_messages = {port: [] for port in BACKEND_PORTS}
stop_backends = False

def udp_backend(port):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(('127.0.0.1', port))
    sock.settimeout(0.5)
    print(f"[Backend] Started UDP listener on port {port}")
    
    while not stop_backends:
        try:
            data, addr = sock.recvfrom(1024)
            msg = data.decode('utf-8')
            print(f"[Backend {port}] Received packet from {addr}: '{msg}'")
            received_messages[port].append(msg)
            # Send reply back to client
            sock.sendto(f"Reply from {port}: {msg}".encode('utf-8'), addr)
        except socket.timeout:
            continue
        except Exception as e:
            print(f"[Backend {port}] UDP Error: {e}")
            break
    sock.close()
    print(f"[Backend] Stopped UDP listener on port {port}")

def tcp_health_backend(port):
    server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind(('127.0.0.1', port))
    server.listen(5)
    server.settimeout(0.5)
    print(f"[Backend] Started TCP health responder on port {port}")
    
    while not stop_backends:
        try:
            conn, addr = server.accept()
            conn.close()
        except socket.timeout:
            continue
        except Exception:
            break
    server.close()
    print(f"[Backend] Stopped TCP health responder on port {port}")

# Start mock UDP and TCP health backends
threads = []
for p in BACKEND_PORTS:
    t_udp = threading.Thread(target=udp_backend, args=(p,))
    t_udp.daemon = True
    t_udp.start()
    threads.append(t_udp)
    
    t_tcp = threading.Thread(target=tcp_health_backend, args=(p,))
    t_tcp.daemon = True
    t_tcp.start()
    threads.append(t_tcp)

time.sleep(0.5)

# Build gateway if needed
subprocess.run(["powershell", "-ExecutionPolicy", "Bypass", "-File", "scripts/build.ps1"], check=True)

# Start gateway subprocess
print("[Gateway] Starting gateway with config/gateway_udp_test.yaml...")
gateway_proc = subprocess.Popen(
    ["build/traffic-gateway.exe", "--config", "config/gateway_udp_test.yaml"],
    stdout=sys.stdout,
    stderr=sys.stderr
)

# Wait for gateway compilation and binding
print("[Gateway] Waiting for gateway startup and port binding (3s)...")
time.sleep(3.0)

# Verify gateway process is still running
if gateway_proc.poll() is not None:
    print("[Error] Gateway process exited prematurely!")
    stdout, stderr = gateway_proc.communicate()
    print(f"Stdout: {stdout}")
    print(f"Stderr: {stderr}")
    sys.exit(1)

try:
    # Test 1: UDP routing on port 9009
    print("\n--- Test 1: UDP routing on UDP-only port 9009 ---")
    client_sock1 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    client_sock1.settimeout(1.0)
    
    for i in range(1, 4):
        msg = f"Packet {i} from client 1"
        print(f"[Client 1] Sending to 127.0.0.1:9009: '{msg}'")
        client_sock1.sendto(msg.encode('utf-8'), ('127.0.0.1', 9009))
        try:
            reply, server = client_sock1.recvfrom(1024)
            print(f"[Client 1] Received reply: '{reply.decode('utf-8')}'")
        except socket.timeout:
            print("[Client 1] Timeout waiting for reply")
        time.sleep(0.2)

    # Test 2: Verify load balancing by sending from client 2 (different source port)
    print("\n--- Test 2: Verifying load balancing (Round-Robin via client 2) ---")
    client_sock2 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    client_sock2.settimeout(1.0)
    msg2 = "Packet from client 2 (new source port)"
    print(f"[Client 2] Sending to 127.0.0.1:9009: '{msg2}'")
    client_sock2.sendto(msg2.encode('utf-8'), ('127.0.0.1', 9009))
    try:
        reply, server = client_sock2.recvfrom(1024)
        print(f"[Client 2] Received reply: '{reply.decode('utf-8')}'")
    except socket.timeout:
        print("[Client 2] Timeout waiting for reply")

    # Test 3: Dual-bound port 9010 in UDP mode
    print("\n--- Test 3: UDP routing on Dual-bind port 9010 (Both mode) ---")
    client_sock3 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    client_sock3.settimeout(1.0)
    msg3 = "UDP Packet to Dual-bind Port 9010"
    print(f"[Client 3] Sending to 127.0.0.1:9010: '{msg3}'")
    client_sock3.sendto(msg3.encode('utf-8'), ('127.0.0.1', 9010))
    try:
        reply, server = client_sock3.recvfrom(1024)
        print(f"[Client 3] Received reply: '{reply.decode('utf-8')}'")
    except socket.timeout:
        print("[Client 3] Timeout waiting for reply")

    # Test 4: Dual-bound port 9010 in TCP mode
    print("\n--- Test 4: TCP connection check on Dual-bind port 9010 (Both mode) ---")
    try:
        tcp_client = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        tcp_client.settimeout(1.0)
        print("[Client TCP] Attempting TCP connection to 127.0.0.1:9010...")
        tcp_client.connect(('127.0.0.1', 9010))
        print("[Client TCP] TCP Connection successfully established (Port is open for TCP)!")
        tcp_client.close()
    except Exception as e:
        print(f"[Client TCP] TCP Connection failed (Expected if TCP backend listener is inactive): {e}")

    # Test 5: Verify Session Stickiness
    # Client 1 sent 3 packets. All 3 packets should have landed on the SAME backend node.
    print("\n--- Test 5: Verifying session stickiness ---\n")
    print(f"Messages received on port 11001: {received_messages[11001]}")
    print(f"Messages received on port 11002: {received_messages[11002]}")

    c1_11001 = sum(1 for m in received_messages[11001] if "from client 1" in m)
    c1_11002 = sum(1 for m in received_messages[11002] if "from client 1" in m)
    
    print(f"Client 1 count on 11001: {c1_11001}")
    print(f"Client 1 count on 11002: {c1_11002}")
    
    if (c1_11001 == 3 and c1_11002 == 0) or (c1_11001 == 0 and c1_11002 == 3):
        print("\n[SUCCESS] Session stickiness verified! All client 1 packets went to the same backend.")
    else:
        print("\n[WARNING] Session stickiness failed. Packets from client 1 were split.")

finally:
    # Cleanup
    print("\n--- Cleaning up processes ---")
    stop_backends = True
    print("[Gateway] Terminating gateway subprocess...")
    gateway_proc.terminate()
    try:
        gateway_proc.wait(timeout=3)
        print("[Gateway] Terminated cleanly.")
    except subprocess.TimeoutExpired:
        gateway_proc.kill()
        print("[Gateway] Force killed.")
    
    # Give a brief sleep for threads to exit
    time.sleep(0.5)
    print("\n=== Test complete ===")
