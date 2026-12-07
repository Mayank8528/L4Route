#!/usr/bin/env python3
"""
Interactive UDP Proxy Tester for L4Route
Allows sending custom UDP packets to port 9009 or 9053 and viewing session stickiness live.
"""

import socket
import sys
import time

def main():
    target_host = "127.0.0.1"
    target_port = 9009

    print("=" * 64)
    print("      L4ROUTE GATEWAY - INTERACTIVE UDP SESSION TESTER")
    print("=" * 64)
    print(f"Target Gateway: {target_host}:{target_port} (Streaming UDP Listener)")
    print("Type your message and press ENTER to send.")
    print("Type 'exit' or press Ctrl+C to quit.")
    print("-" * 64)

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(2.0)

    # First auto packet to verify connection
    initial_msg = "Hello Gateway! Initiating UDP Session..."
    print(f"\n[Client -> Gateway] Sending: '{initial_msg}'")
    try:
        sock.sendto(initial_msg.encode('utf-8'), (target_host, target_port))
        data, addr = sock.recvfrom(4096)
        print(f"[Gateway -> Client] Response from Backend: {data.decode('utf-8').strip()}")
        print(f"✅ Virtual UDP Session Established on {target_host}:{target_port}")
    except socket.timeout:
        print(f"❌ Timed out waiting for response from {target_host}:{target_port}")
        print("Please check that the gateway and UDP backends are running!")
        sys.exit(1)

    print("\n---------------- Live Interactive Session ----------------")
    packet_count = 1

    while True:
        try:
            user_input = input(f"\n[Packet #{packet_count}] Enter message (or 'stream' / 'exit'): ").strip()
            if not user_input:
                continue
            if user_input.lower() == 'exit':
                print("Exiting interactive session.")
                break

            if user_input.lower() == 'stream':
                print("Sending rapid stream of 5 UDP packets...")
                for i in range(1, 6):
                    msg = f"Stream-Packet-#{i}"
                    t0 = time.time()
                    sock.sendto(msg.encode('utf-8'), (target_host, target_port))
                    data, addr = sock.recvfrom(4096)
                    elapsed = (time.time() - t0) * 1000
                    print(f"  Packet #{i}: Backend Response = '{data.decode('utf-8').strip()}' (Latency: {elapsed:.2f}ms)")
                    time.sleep(0.3)
                continue

            # Send single custom packet
            t0 = time.time()
            sock.sendto(user_input.encode('utf-8'), (target_host, target_port))
            data, addr = sock.recvfrom(4096)
            elapsed = (time.time() - t0) * 1000
            print(f"  Response: '{data.decode('utf-8').strip()}' (Latency: {elapsed:.2f}ms)")
            packet_count += 1

        except KeyboardInterrupt:
            print("\nExiting interactive session.")
            break
        except socket.timeout:
            print("❌ Timed out waiting for response.")

    sock.close()

if __name__ == "__main__":
    main()
