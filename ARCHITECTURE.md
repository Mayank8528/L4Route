# Traffic Gateway — Architecture

## 1. Overview

A Layer 4 (TCP) traffic gateway that accepts raw client connections, routes
each one to the correct backend service, load-balances across healthy
instances within that service, and forwards bytes bidirectionally until the
connection closes. No HTTP parsing, no application-layer awareness — the
gateway operates purely on bytes and sockets.

Built as a **single process**, internally structured as two composable
layers (`Router` and `LoadBalancer`) connected by a Rust trait boundary
rather than a network hop. This gives the same conceptual separation as a
multi-tier design (API Gateway → Internal LB) without the added failure
surface and latency of an inter-process link — see §7 for the reasoning and
the deferred two-process variant.

```
                        ┌─────────────────────────────────────────┐
                        │              Gateway Process              │
                        │                                           │
 Client ──TCP──▶ Listener ──▶ Router ──▶ LoadBalancer ──▶ Dialer ──▶ Backe1nd
                        │        │             │                     │
                        │   (config: which  (strategy +          (splice
                        │    service?)      health state)        bytes both
                        │                                          ways)
                        └─────────────────────────────────────────┘
                              ▲                    ▲
                        Config Loader        Health Checker
                        (hot-reload)       (active + passive)
                              │                    │
                        Metrics / Logs (Prometheus + tracing)
```

## 2. Core Components

### 2.1 Listener
- Binds one `TcpListener` per configured service entry-point.
- Queries operating system file descriptor limits at startup and issues warnings if capacity is insufficient for the configured global concurrency limits.
- Accepts connections in a loop; each connection is parsed for the client source IP and run through a **per-IP Rate Limiter** to prevent L4 DDoS/abuse before spawning connection tasks.
- Enforces a global and per-listener max-concurrent-connections cap (backpressure) using semaphores. Allowed connections are spawned as async tasks.

### 2.2 Router
- Trait: `trait Router { fn resolve(&self, local_port: u16, sni_hostname: Option<&str>) -> Option<ServiceId>; }`
- Decides which **service** an incoming connection belongs to based on user-selected rules configured per listener:
  - **Port-Based Routing (`port_based`):** Maps the listener's local port to a static service pool.
  - **SNI-Based Routing (`sni_based`):** Parses the TLS ClientHello SNI extension on connection to map hostnames to different service pools on the same port.

### 2.3 LoadBalancer
- Trait: `pub trait LoadBalancer: Send + Sync { fn pick(&self, backends: &[BackendAddr], active_conns: &HashMap<BackendAddr, usize>) -> Option<BackendAddr>; }`
- Given a resolved service pool, picks a specific healthy backend instance using the user-selected strategy:
  - **Round-Robin (`round_robin`):** Distributes connections sequentially across healthy instances.
  - **Least-Connections (`least_connections`):** Routes to the healthy backend with the lowest active connection count.
- Never returns a backend currently marked unhealthy by the Health Checker.

### 2.4 Health Checker
- One background `tokio::spawn`ed task per backend pool.
- **Active checks:** periodic TCP dial to each backend on a configurable
  interval; failure increments a strike counter.
- **Passive checks:** the connection-splicing task reports dial/connect
  failures back to shared health state directly, so a single hard failure
  can mark a backend down without waiting for the next active probe.
- **State transition:** N consecutive failures → `Down`; backend is skipped
  by the LoadBalancer. Continues to be actively probed while `Down`; M
  consecutive successes → `Up`, rejoins rotation.
- **Shared state:** `Arc<RwLock<HashMap<BackendId, HealthState>>>` (or a
  lock-free alternative such as `Arc<[AtomicU8]>` indexed by backend if
  contention becomes a measured problem — start with `RwLock`, only replace
  if profiling shows it's hot). This is the one place in the system with
  state shared across every connection task and the checker task — designed
  explicitly up front, not bolted on later.

### 2.5 Splicer
- Once a backend is chosen: `TcpStream::connect` to it, then
  `tokio::io::copy_bidirectional(&mut client_stream, &mut backend_stream)`.
- Sockets are configured with TCP keep-alives (both client-side and backend-side) to detect silent dropouts and close hung sockets.
- Wrapped with:
  - a dial timeout (backend connect must complete within N ms, else treated
    as a health-check failure and a retry against the *next* backend is
    attempted — only before any bytes have been forwarded, never after,
    since retrying after partial forwarding would be incorrect at L4).
  - an idle timeout (connection with no byte movement for N seconds is
    closed).
  - `catch_unwind` / structured error handling around the task body so a
    panic in one connection's task cannot take down the process — logged
    and the connection is cleanly closed instead.

### 2.6 Config Loader
- `serde` + `serde_yaml` deserializing into a typed `Config` struct:
  services → listen address → routing rule → pool → backend list →
  health-check parameters.
- **Dynamic Config Location Resolution**: On startup, the configuration path is resolved by checking:
  1. CLI options (`--config <path>` or `-C <path>`)
  2. The `GATEWAY_CONFIG` environment variable
  3. A local `./gateway.yaml` file in the current working directory
  4. A local `./config/gateway.yaml` file in the current working directory
  5. The compile-time fallback path
- Watched via the `notify` crate; on change, the resolved file's parent directory is monitored, and the config is parsed, validated, and atomically hot-reloaded (`ArcSwap<ValidatedConfig>`). In-flight connections continue running against their initial config, while new connections leverage the new rules without restarting the process.

### 2.7 Observability
- **Metrics** (`metrics` + `metrics-exporter-prometheus`, served via a small
  `axum` endpoint on a separate port from the data plane): active
  connections per backend, total bytes routed, per-backend health state,
  connect/dial error counts, rejected-connection count (backpressure).
- **Logging** (`tracing` + `tracing-subscriber`, structured/JSON output):
  connection accepted/closed, routing decision, backend selected, health
  state transitions, errors. Every log line carries enough context
  (service, backend, connection id) to reconstruct a single connection's
  lifecycle from logs alone.

### 2.8 Admin surface & CLI Checks
- **Live HTML Dashboard:** Exposes `/dashboard` serving a styled single-page application showing real-time stats (bytes routed, active conns, backend health states) and `/health` serving backend pool health state JSON.
- **CLI dry-run checking:** Supports running with `--check` (or `-c`) to immediately parse and validate configuration files without starting the gateway. It exits with code `0` if the configuration is valid, and code `1` (printing the parsing/validation error) if it is invalid, enabling seamless verification in CI/CD or staging.

## 3. Concurrency Model

- One `tokio` task per client connection (spawned from the accept loop).
- One `tokio` task per backend pool for health checking.
- One `tokio` task for the config file watcher.
- One `tokio` task for the metrics/admin HTTP server.
- Shared state crossing task boundaries (health map, live config, per-backend
  connection counters) is the only place synchronization primitives are
  needed — the byte-splicing path itself is fully local to its own task and
  requires no locks.

## 4. Failure Handling Summary

| Failure | Handling |
|---|---|
| Backend refuses connection | Marked as a passive health failure; if no bytes forwarded yet, retry against next backend in pool once. |
| Backend goes unresponsive mid-connection | Idle timeout closes the connection; does not immediately mark backend down (could be a slow client, not a dead backend) — active health check is the source of truth for pool membership. |
| All backends in a pool unhealthy | New connections to that service are rejected with a clear log/metric, not silently hung. |
| Panic inside a connection task | Caught, logged, connection closed; process and all other connections unaffected. |
| Config file becomes invalid mid-edit | New config is rejected at validation; last-known-good config keeps running; error surfaced in logs/metrics. |
| Gateway under connection-count pressure | New connections beyond the configured cap are rejected immediately (backpressure), not queued unbounded. |
| Gateway process shutdown (SIGTERM) | Stop accepting new connections; allow in-flight connections to drain up to a grace period; then exit. |

## 5. Configuration Shape (example)

```yaml
listeners:
  - name: service-1
    listen_addr: "0.0.0.0:9001"
    routing:
      type: port_based
      service: service-1-pool
  - name: service-2-sni
    listen_addr: "0.0.0.0:443"
    routing:
      type: sni_based
      rules:
        "app.example.com": service-1-pool
        "api.example.com": service-2-pool

pools:
  service-1-pool:
    strategy: round_robin
    backends:
      - "127.0.0.1:10001"   # server-1
      - "127.0.0.1:10002"   # server-2
  service-2-pool:
    strategy: least_connections
    backends:
      - "127.0.0.1:20001"   # server-1
      - "127.0.0.1:20025"   # server-25

health_check:
  interval_ms: 2000
  failure_threshold: 3
  recovery_threshold: 2
  dial_timeout_ms: 500

limits:
  max_connections_global: 5000
  idle_timeout_ms: 60000
  rate_limiting:
    enabled: true
    max_conns_per_ip: 50
    window_ms: 1000
```

## 6. Package Layout (Rust)

```
traffic-gateway/
├── Cargo.toml
├── config/
│   └── gateway.yaml
├── src/
│   ├── main.rs              # wiring: load config, start listeners, spawn checkers
│   ├── config/              # Config module + serde + validation
│   │   ├── mod.rs
│   │   ├── types.rs
│   │   └── validation.rs
│   ├── router/              # Router trait + static/SNI implementations
│   │   ├── mod.rs
│   │   ├── port.rs
│   │   └── sni.rs
│   ├── loadbalancer/        # LoadBalancer trait + round_robin / least_conn
│   │   ├── mod.rs
│   │   ├── round_robin.rs
│   │   └── least_connections.rs
│   ├── health/              # HealthChecker + shared HealthState
│   │   ├── mod.rs
│   │   ├── checker.rs
│   │   └── registry.rs
│   ├── proxy/               # accept loop, splice logic, timeouts, panic guard
│   │   ├── mod.rs
│   │   ├── listener.rs
│   │   └── connection.rs
│   ├── metrics/             # metrics registration + axum server
│   │   ├── mod.rs
│   │   └── server.rs
│   └── admin/               # admin dashboard and JSON health endpoints
│       ├── mod.rs
│       └── server.rs
└── tests/
    └── integration.rs       # end-to-end: spin up dummy backends, hit gateway
```

## 7. Deferred: Two-Process Variant

The original design considered splitting this into an **API Gateway**
process (routing only) and per-service **Internal LB** processes (balancing
+ health checks only), communicating over TCP — mirroring a real
service-mesh sidecar topology.

This was deferred in favor of the single-process design because, against
the judging criteria (reliability, performance, exceptions handled,
completeness), the two-process split adds an extra network hop and a second
failure domain (the Gateway↔Internal-LB link itself needs timeouts, retries,
and health checks) without adding capability — the same `Router` /
`LoadBalancer` separation is achieved via a trait boundary instead.

If time remains after the core build is fully hardened, the same
`proxy.rs` core can be reused across two thin binaries (`cmd/gateway`,
`cmd/internallb`) as a demoed stretch goal showing how the design
decomposes for independent horizontal scaling — presented as an addition,
not a dependency for the core score.
