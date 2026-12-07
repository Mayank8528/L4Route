import asyncio
import socket
import sys

async def connect_client(index, target_host, target_ports, stop_event):
    # Generate a unique loopback IP (127.0.x.y)
    a = (index // 250)
    b = (index % 250) + 1
    local_ip = f"127.0.{a}.{b}"
    
    # Alternate target ports (9001 and 9002)
    target_port = target_ports[index % len(target_ports)]
    
    try:
        # Connect to target, binding to the unique local IP
        reader, writer = await asyncio.open_connection(
            host=target_host,
            port=target_port,
            local_addr=(local_ip, 0)
        )
        
        # Read greeting if any (non-blocking)
        try:
            await asyncio.wait_for(reader.readline(), timeout=1.0)
        except Exception:
            pass
            
        # Wait until the stop event is set
        await stop_event.wait()
        
        writer.close()
        await writer.wait_closed()
        return True
    except Exception:
        return False

# Since input() blocks the main thread, we run it in an executor
def wait_for_input():
    input("\nPress ENTER to close all connections...")

async def main():
    target_host = "127.0.0.1"
    target_ports = [9001, 9002]
    num_connections = 1000
    
    print(f"=== Simulating {num_connections} Concurrent Clients from Unique IPs ===")
    print(f"Targeting Ports: {target_ports} (500 connections to each pool)")
    print(f"Local IPs used: 127.0.0.1 -> 127.0.4.0")
    print(f"Connecting...")
    
    stop_event = asyncio.Event()
    
    tasks = [
        connect_client(i, target_host, target_ports, stop_event)
        for i in range(num_connections)
    ]
    
    # Run all connections concurrently
    results = await asyncio.gather(*tasks, return_exceptions=True)
    
    successful = sum(1 for r in results if r is True)
    failed = len(results) - successful
    
    print(f"\n=== System Status ===")
    print(f"  Successfully connected: {successful}/{num_connections}")
    print(f"  Failed / Rate limited:  {failed}/{num_connections}")
    print(f"  Active Connections are now held open.")
    print(f"\n👉 Go check the Admin Dashboard: http://localhost:9090/admin")
    
    # Wait for the user to press Enter
    loop = asyncio.get_running_loop()
    await loop.run_in_executor(None, wait_for_input)
    
    print("\nClosing connections...")
    stop_event.set()
    
    # Allow a tiny bit of time for background tasks to complete closing sockets
    await asyncio.sleep(1.0)
    print("All connections closed! Refresh the dashboard.")

if __name__ == "__main__":
    asyncio.run(main())
