# 📜 L4Route Scripts Guide

This directory contains the PowerShell scripts designed to automate starting, testing, demonstrating, and benchmarking the L4 Traffic Gateway. 

---

## 🚀 Quick Summary of Scripts

| Script Name | Purpose | Execution Command |
| :--- | :--- | :--- |
| **[`demo_test.ps1`](file:///k:/PROJECTS/L4Route/scripts/demo_test.ps1)** | Starts the gateway and 4 backends, tests connectivity, and opens the dashboard. | `.\scripts\demo_test.ps1` |
| **[`start_all_backends.ps1`](file:///k:/PROJECTS/L4Route/scripts/start_all_backends.ps1)** | Spawns all 5 available backend nodes (User & Order service ports) in minimized windows. | `.\scripts\start_all_backends.ps1` |
| **[`demo_sni_routing.ps1`](file:///k:/PROJECTS/L4Route/scripts/demo_sni_routing.ps1)** | Sets up and tests domain-based routing using TLS Server Name Indication (SNI) without decrypting. | `.\scripts\demo_sni_routing.ps1` |
| **[`demo_persistent_connections.ps1`](file:///k:/PROJECTS/L4Route/scripts/demo_persistent_connections.ps1)** | Spawns long-lived background jobs to demonstrate live dashboard connection graphs. | `.\scripts\demo_persistent_connections.ps1` |
| **[`test_rate_limit.ps1`](file:///k:/PROJECTS/L4Route/scripts/test_rate_limit.ps1)** | Simulates DDoS attempts by blasting requests to verify the per-IP sliding window blocker. | `.\scripts\test_rate_limit.ps1` |
| **[`test_traffic.ps1`](file:///k:/PROJECTS/L4Route/scripts/test_traffic.ps1)** | Measures routing latency, packet success rates, and data transmission throughput. | `.\scripts\test_traffic.ps1` |
| **[`test_phase1.ps1`](file:///k:/PROJECTS/L4Route/scripts/test_phase1.ps1)** | Simple sanity check script validating cargo build and initial socket bindings. | `.\scripts\test_phase1.ps1` |

---

## 📖 Detailed Script Explanations

### 1. `demo_test.ps1`
* **Purpose**: Your primary entry point for quick demonstrations. It automatically compiles the codebase, spins up 4 minimized dummy backends, starts the gateway binary, verifies TCP routing/metrics/health check availability, and automatically opens the admin web console.
* **Usage**:
  ```powershell
  .\scripts\demo_test.ps1
  ```

### 2. `start_all_backends.ps1`
* **Purpose**: Starts all 5 dummy backend instances configured for the enterprise topology:
  * Ports `10001`, `10002`, `30001` (serving the `user_service` pool)
  * Ports `20001`, `20002` (serving the `order_service` pool)
* **Usage**:
  ```powershell
  .\scripts\start_all_backends.ps1
  ```

### 3. `demo_sni_routing.ps1`
* **Purpose**: Demonstrates TLS Server Name Indication (SNI) routing at Layer 4. It swaps to the SNI configuration, spins up the gateway, generates dummy self-signed OpenSSL certificates for two domain routes (e.g. `api.example.com` and `web.example.com`), starts background TLS listener ports, and fires encrypted TLS handshakes, proving the gateway routes them successfully to separate backend pools based on hostname peeking *without decrypting the TLS payloads*.
* **Usage**:
  ```powershell
  .\scripts\demo_sni_routing.ps1
  ```

### 4. `demo_persistent_connections.ps1`
* **Purpose**: Tests metrics updating. Spawns 10 concurrent connections to the gateway that sleep for 15 seconds before closing. This provides a rolling connection workload to make the Admin Control Dashboard graphs and allocation bars shift dynamically.
* **Usage**:
  ```powershell
  .\scripts\demo_persistent_connections.ps1
  ```

### 5. `test_rate_limit.ps1`
* **Purpose**: Stress tests the IP-based connection sliding-window limiter. It attempts to open connections exceeding the threshold limit (e.g. 50 conns/sec) from the local IP. It reports how many connections were accepted and how many were successfully dropped/rejected by the gateway blocker.
* **Usage**:
  ```powershell
  .\scripts\test_rate_limit.ps1
  ```

### 6. `test_traffic.ps1`
* **Purpose**: Evaluates payload transmission latency and success metrics. It connects to the gateway, transmits payload strings, reads responses returned from backend microservices, prints transmission round-trip times (RTT), and records connection integrity statistics.
* **Usage**:
  ```powershell
  .\scripts\test_traffic.ps1
  ```

### 7. `test_phase1.ps1`
* **Purpose**: A basic initial sanity checking script verifying that compilation builds cleanly and the gateway process is able to bind successfully to ports.
* **Usage**:
  ```powershell
  .\scripts\test_phase1.ps1
  ```

---

## 🧹 Global Cleanup Command
To terminate all background backend servers, gateway processes, and detached PowerShell tasks started by these scripts, run this clean up block in your PowerShell terminal:
```powershell
Stop-Process -Name "dummy_backend","traffic-gateway" -Force -ErrorAction SilentlyContinue
Get-Job | Remove-Job -Force
```
