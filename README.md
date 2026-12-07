# High-Performance Layer 4 (L4) Dual-Protocol Traffic Gateway

Developed by **L4Route**, this application is a production-grade, ultra-high-performance Layer 4 (L4) TCP and UDP Traffic Gateway and Reverse Proxy written in **C++20** (using standalone **Asio**, **cpp-httplib**, **yaml-cpp**, and **nlohmann/json**, with a standalone **HTML/CSS/JavaScript** admin dashboard in `web/`). Designed to handle unpredictable, volatile, and highly concurrent workloads, the gateway proxies raw TCP streams and UDP datagrams with sub-millisecond overhead, active/passive health monitoring, Token Bucket rate limiting, progressive AutoBlocker defense, multi-tiered per-listener security policies, and a live web administration console.

---

## 🏗️ Architecture & Processing Flow

```mermaid
flowchart TD
    Client[Client Connection / Datagram] --> GatewayListener[L4 Gateway Listener TCP/UDP]
    GatewayListener --> Step1_AutoBlocker{1. AutoBlocker Check}
    
    Step1_AutoBlocker -- Banned IP --> SilentlyDrop[Drop Immediately at Edge]
    Step1_AutoBlocker -- Allowed IP --> Step2_ACL{2. Blacklist / Whitelist Check}
    
    Step2_ACL -- Forbidden --> SilentlyDrop
    Step2_ACL -- Allowed --> Step3_RateLimiter{3. Rate Limiter Token Bucket}
    
    Step3_RateLimiter -- No Tokens --> RecordViolation[Record AutoBlocker Violation]
    RecordViolation --> SilentlyDrop
    
    Step3_RateLimiter -- Token Available --> Step4_Permits{4. Global & Listener Capacity Permits}
    Step4_Permits -- Capacity Exceeded --> SilentlyDrop
    Step4_Permits -- Permitted --> RouteResolver[Route Resolver: Port or TLS SNI]
    
    RouteResolver --> LBPicker[Load Balancer Strategy Picker]
    LBPicker --> LB_RR[Round Robin]
    LBPicker --> LB_LC[Least Connections]
    LBPicker --> LB_IPHASH[IP Hash / Sticky]
    LBPicker --> LB_RANDOM[Random]
    LBPicker --> LB_RLC[Random Least Connections]
    
    LB_RR --> BackendDispatch[Forward TCP Stream / UDP Datagram]
    LB_LC --> BackendDispatch
    LB_IPHASH --> BackendDispatch
    LB_RANDOM --> BackendDispatch
    LB_RLC --> BackendDispatch
    
    BackendDispatch <--> ActiveChecker[(Active/Passive Health Monitor)]
```

---

## ⚡ Key Features & Capabilities

### 1. Dual-Protocol (TCP & UDP) Proxying
Operates at Layer 4 (Transport Layer) to proxy raw TCP connections and UDP datagram flows with maximum throughput and minimal memory overhead.
* **TCP Proxying**: Zero-copy / async bi-directional TCP stream piping with keep-alive socket tuning.
* **UDP Virtual Sessions**: Stateful session table (`HashMap<SocketAddr, Arc<UdpSession>>`) that tracks client datagram flows, allowing session stickiness, full-duplex forwarding, and an adaptive background Reaper for idle session eviction.
* **Dual-Protocol Bindings**: Binds both TCP and UDP protocols simultaneously on the same port (`protocol: both`).
* **TLS SNI Routing**: Inspects `ClientHello` bytes without terminating TLS encryption, routing streams dynamically based on hostname SNI headers (supporting exact and wildcard matches like `*.internal.local`).
* *Implementation Pointers*: [`src/proxy/listener.cpp`](src/proxy/listener.cpp) & [`src/proxy/udp.cpp`](src/proxy/udp.cpp)

### 2. Multi-Tiered Rate Limiting & Token Bucket Algorithm
Employs an $O(1)$ Token Bucket algorithm per IP to handle natural traffic bursts without false positives:
* **Global Rate Limiting**: Default safety net ensuring every incoming listener has baseline DDoS protection.
* **Per-Listener / Multi-Tiered Overrides**: Allows custom per-listener rate limit overrides in `gateway.yaml` (e.g., high limits for UDP media streaming vs. strict limits for sensitive authentication APIs).
* *Implementation Pointer*: [`src/proxy/rate_limiter.cpp`](src/proxy/rate_limiter.cpp)

### 3. Progressive AutoBlocker (Layer 4 Abuse Defense)
Tracks rate-limit violations per IP within a sliding 10-second window:
* **Escalation Rules**: If an IP accumulates **5 violations within 10 seconds**, it triggers progressive ban escalation:
  * **Level 1**: 5 Minutes temporary ban.
  * **Level 2**: 30 Minutes temporary ban.
  * **Level 3**: 12 Hours temporary ban.
  * **Level 4+**: **Permanent Block** (persisted to disk at `config/blocked_ips.json`).
* **Edge Drop**: Blocked IPs are dropped at the network edge in an $O(1)$ lookup before consuming rate limiter tokens or semaphore permits.
* *Implementation Pointer*: [`src/proxy/auto_blocker.cpp`](src/proxy/auto_blocker.cpp)

### 4. 5 Load Balancing Strategies
Supports 5 optimized scheduling algorithms across backend server pools:
* **Round Robin**: Distributes requests sequentially across healthy backends.
* **Least Connections**: Dispatches traffic to the node currently handling the fewest active connections.
* **IP Hash**: Hashes the client's IP address to guarantee sticky sessions to the same backend.
* **Random**: Randomly selects a healthy backend.
* **Random Least Connections ("Power of Two Choices")**: Picks two random healthy backends and selects whichever of the two has fewer active connections for scalable high-throughput routing.
* *Implementation Pointer*: [`src/loadbalancer/`](src/loadbalancer/)

### 5. Access Control (Blacklist & Whitelist Subnets)
* **Blacklist**: Drops traffic matching specific IP addresses or CIDR subnets (e.g., `10.0.0.0/8`).
* **Whitelist**: Restricts gateway access strictly to authorized IPs or CIDR ranges.
* *Implementation Pointer*: [`src/config/types.hpp`](src/config/types.hpp)

### 6. Active & Passive Health Probing
* **Passive Monitoring**: Monitors client-to-backend socket channels in real-time. Dial errors or resets increment strike counts to isolate failing nodes.
* **Active Probing**: Background worker tasks probe configured backends at regular intervals (e.g., `interval_ms: 2000`). Nodes are marked `DOWN` at `failure_threshold` and restored to `UP` after `recovery_threshold` successes.
* *Implementation Pointer*: [`src/health/`](src/health/)

### 7. Real-Time Admin Console & Telemetry
* **Web Dashboard**: Exposes a real-time console with Live Traffic Graphs (Chart.js), Load Allocation Bars, Active Connection Metrics, and Health Streaks.
* **Prometheus Exposition Endpoint**: Exposes metrics on `/metrics` to track active connections, bytes routed, and rejected connections over time.
* *Implementation Pointers*: [`src/admin/server.cpp`](src/admin/server.cpp), [`web/`](web/), & [`src/metrics/`](src/metrics/)

### 8. Dynamic Hot-Reloading
Background watcher thread detects configuration changes and performs atomic in-memory updates (`ConfigStore`) of routes, limits, and rate thresholds without losing active connections.

---

## 🛠️ Configuration & Getting Started

### Master Configuration Example
A comprehensive reference config file demonstrating all knobs and parameters is available at **[`config/gateway_complete.yaml`](file:///k:/PROJECTS/L4Route/config/gateway_complete.yaml)**.

```yaml
config_version: 1

# Operational Limits
max_connections_global: 100000   # Max concurrent connections/sessions
idle_timeout_ms: 60000           # Idle session timeout (60 sec)
blocked_ips_path: "config/blocked_ips.json"

# Global Rate Limiting (Token Bucket Fallback)
rate_limit:
  enabled: true
  max_conns_per_ip: 100
  window_ms: 1000

# Listeners & Multi-Tiered Rate Limiting Overrides
listeners:
  - name: web-http-listener
    listen_addr: "0.0.0.0:8080"
    pool: web-http-pool
    protocol: tcp

  - name: streaming-udp-listener
    listen_addr: "0.0.0.0:9009"
    pool: udp-media-pool
    protocol: udp
    rate_limit:                  # Per-listener rate limit override
      enabled: true
      max_conns_per_ip: 500
      window_ms: 1000

# Pools & Load Balancing Strategies
pools:
  web-http-pool:
    strategy: round_robin
    backends:
      - "127.0.0.1:10001"
      - "127.0.0.1:10002"
    interval_ms: 2000
    failure_threshold: 3
    recovery_threshold: 2
    dial_timeout_ms: 1000
    protocol: tcp
```

---

## 🚀 Running the Gateway & CLI Reference

To compile and launch the gateway locally (CMake + Ninja + MinGW-w64 GCC):
```powershell
.\scripts\build.ps1
.\build\traffic-gateway.exe
```

### CLI Command Reference
* **Specify Custom Config** (`--config <path>` / `-C <path>`):
  ```powershell
  .\build\traffic-gateway.exe --config config/gateway_complete.yaml
  ```
* **Validate Config Mode** (`--check` / `-c`):
  Validates syntax, route resolution, and limits without binding network interfaces.
  ```powershell
  .\build\traffic-gateway.exe --check --config config/gateway_complete.yaml
  ```
* **Run C++ Unit Tests**:
  ```powershell
  .\build\l4route_tests.exe
  ```

### Run Demo Test Suite
Launch the complete automated test suite (spawns 4 backend nodes, launches gateway, and opens live dashboard):
```powershell
.\scripts\demo_test.ps1
```

---

## 📂 Project Directory Structure

* **[`src/admin/`](src/admin/)**: Web dashboard API routes, SSE event stream, and static asset server (`web/`).
* **[`web/`](web/)**: Standalone HTML, CSS, and JavaScript dashboard (`index.html`, `styles.css`, `app.js`).
* **[`src/config/`](src/config/)**: YAML configuration parser, validation logic, and hot-reload watcher.
* **[`src/health/`](src/health/)**: Active and passive health monitoring registries and background probers.
* **[`src/loadbalancer/`](src/loadbalancer/)**: Load balancing algorithms (`RoundRobin`, `LeastConnections`, `IpHash`, `Random`, `RandomLeastConnections`).
* **[`src/metrics/`](src/metrics/)**: Prometheus metrics server (`/metrics`, `/healthz`, `/readyz`) and telemetry counters.
* **[`src/proxy/`](src/proxy/)**: Async TCP/UDP listeners, connection relay, Token Bucket rate limiter, and `AutoBlocker`.
* **[`src/router/`](src/router/)**: Port resolvers and TLS SNI ClientHello header parsers.
* **[`config/`](config/)**: Active configuration files (`gateway_complete.yaml`, `gateway.yaml`, etc.).
* **[`scripts/`](scripts/)**: PowerShell and Python build, deployment, and testing scripts.
