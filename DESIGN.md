# Traffic Gateway — Implementation-Ready Design Document

## Document Purpose

This document serves as the **implementation guide** for a Layer 4 TCP Traffic Gateway written in Rust. It expands upon the high-level architecture with detailed implementation specifications, data structures, algorithms, concurrency patterns, and workflow diagrams. This document is intended for developers building the system and assumes familiarity with Rust, async programming, and TCP networking.

**What this document is:**
- A detailed blueprint for implementation
- A reference for understanding component interactions
- A guide for making consistent architectural decisions during development

**What this document is NOT:**
- A replacement for code documentation
- A tutorial on Rust or TCP networking
- A production-grade enterprise gateway design (this is a hackathon project)

---

## Table of Contents

1. [Overview & System Design](#1-overview--system-design)
2. [Core Components - Detailed Specifications](#2-core-components---detailed-specifications)
3. [Data Structures & Types](#3-data-structures--types)
4. [Concurrency Model & Synchronization](#4-concurrency-model--synchronization)
5. [Connection Lifecycle](#5-connection-lifecycle)
6. [Backend Lifecycle & Health Management](#6-backend-lifecycle--health-management)
7. [Configuration Management](#7-configuration-management)
8. [Failure Handling & Recovery](#8-failure-handling--recovery)
9. [Observability & Monitoring](#9-observability--monitoring)
10. [Performance Considerations](#10-performance-considerations)
11. [Testing Strategy](#11-testing-strategy)
12. [Package Layout & Module Organization](#12-package-layout--module-organization)

---

## 1. Overview & System Design

### 1.1 What is This System?

A Layer 4 (TCP) traffic gateway that accepts raw client connections, routes each one to the correct backend service, load-balances across healthy instances within that service, and forwards bytes bidirectionally until the connection closes. 

**Key characteristics:**
- **Layer 4 operation**: No HTTP parsing, no application-layer awareness — operates purely on bytes and sockets
- **Single process architecture**: Internally structured as composable layers connected by Rust trait boundaries
- **Hot-reloadable configuration**: Changes to routing/backends without restart
- **Active and passive health checking**: Automatic failover when backends fail
- **Observable**: Structured logging and Prometheus metrics for all operations

### 1.2 Architectural Diagram

```
                        ┌─────────────────────────────────────────┐
                        │              Gateway Process              │
                        │                                           │
 Client ──TCP──▶ Listener ──▶ Router ──▶ LoadBalancer ──▶ Dialer ──▶ Backend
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

### 1.3 Design Rationale

**Why a single process?**
This gives the same conceptual separation as a multi-tier design (API Gateway → Internal LB) without the added failure surface and latency of an inter-process link. The `Router` and `LoadBalancer` are separated by trait boundaries, making them independently testable and composable, but eliminating network hops between them.

**Why trait-based composition?**
Traits allow us to swap implementations (e.g., different routing strategies, different load balancing algorithms) without changing the connection handling code. This makes the system extensible for a hackathon demo while keeping complexity manageable.

**Why tokio tasks per connection?**
Each connection is independent and long-lived. Using one task per connection provides natural isolation — a panic or hang in one connection cannot affect others. The overhead of spawning tasks is negligible compared to the I/O costs of TCP proxying.

### 1.4 Component Interaction Overview

```mermaid
graph TD
    A[Client] -->|TCP Connect| B[Listener]
    B -->|Accept| C[Rate Limiter]
    C -->|Spawn Task| D[Connection Handler]
    D -->|Get Service| E[Router]
    D -->|Pick Backend| F[LoadBalancer]
    F -->|Check Health| G[Backend Registry]
    D -->|Connect| H[Backend Dialer]
    H -->|Splice| I[Backend]
    J[Config Loader] -->|Update| K[Config Snapshot]
    K -.->|Read| E
    K -.->|Read| F
    L[Health Checker Task] -->|Update| G
    G -.->|Read| F
    D -->|Report| M[Metrics]
    D -->|Log| N[Tracing]
```

---

## 2. Core Components - Detailed Specifications

This section provides implementation-ready specifications for each major component.

### 2.1 Listener

**Purpose**: Accept incoming TCP connections and spawn connection handler tasks.

**Responsibilities**:
- Bind `TcpListener` sockets for each configured listener
- Check system file descriptor limits at startup
- Enforce rate limiting per client IP
- Enforce global and per-listener connection limits
- Spawn async tasks for accepted connections
- Handle accept errors gracefully

**Public API**:
```rust
pub struct ListenerConfig {
    pub name: String,
    pub listen_addr: SocketAddr,
    pub routing: RoutingConfig,
    pub max_connections: Option<usize>,
}

pub struct Listener {
    config: ListenerConfig,
    tcp_listener: TcpListener,
    connection_semaphore: Arc<Semaphore>,
    global_semaphore: Arc<Semaphore>,
    rate_limiter: Arc<RateLimiter>,
}

impl Listener {
    pub async fn new(
        config: ListenerConfig,
        global_semaphore: Arc<Semaphore>,
        rate_limiter: Arc<RateLimiter>,
    ) -> Result<Self, ListenerError>;
    
    pub async fn run(
        self,
        router: Arc<dyn Router>,
        load_balancer: Arc<dyn LoadBalancer>,
        backend_registry: Arc<BackendRegistry>,
        metrics: Arc<Metrics>,
    ) -> Result<(), ListenerError>;
}
```

**Internal Workflow**:

1. **Initialization**:
   - Bind `TcpListener` to the configured address
   - Query system FD limits using `rlimit` crate or `/proc/sys/fs/file-max` on Linux
   - Calculate available FDs: `available = system_limit - reserved_for_other_fds`
   - If `max_connections_global` exceeds 80% of `available`, log a warning
   - Create per-listener semaphore with `max_connections` permits (if configured)

2. **Accept Loop** (runs until shutdown signal):
   ```rust
   loop {
       // Wait for permit from global semaphore
       let global_permit = global_semaphore.clone().acquire_owned().await?;
       
       // Wait for permit from per-listener semaphore (if configured)
       let listener_permit = if let Some(sem) = &listener_semaphore {
           Some(sem.clone().acquire_owned().await?)
       } else {
           None
       };
       
       // Accept connection
       let (stream, peer_addr) = tcp_listener.accept().await?;
       
       // Check rate limit for this IP
       if !rate_limiter.check_and_increment(peer_addr.ip()).await {
           metrics.record_connection_rejected("rate_limit");
           drop(global_permit);
           drop(listener_permit);
           continue;
       }
       
       // Spawn connection handler task
       let conn_id = generate_connection_id();
       tokio::spawn(handle_connection(
           stream,
           peer_addr,
           conn_id,
           router.clone(),
           load_balancer.clone(),
           backend_registry.clone(),
           metrics.clone(),
           global_permit,  // Permit dropped when connection closes
           listener_permit,
       ));
   }
   ```

3. **Accept Error Handling**:
   - `EMFILE`/`ENFILE` (too many open files): Log error, sleep briefly, continue
   - `EINVAL` (listener closed): Break loop, initiate shutdown
   - Other errors: Log and continue

**Concurrency Model**:
- One accept loop task per listener
- Each accepted connection runs in its own spawned task
- Semaphores provide backpressure without blocking the accept loop

**Synchronization**:
- `Arc<Semaphore>`: Global connection limit (shared across all listeners)
- `Arc<Semaphore>`: Per-listener connection limit (one per listener)
- `Arc<RateLimiter>`: Shared rate limiting state

**Error Handling**:
- Accept errors are logged but don't crash the listener
- Configuration errors (invalid address) are fatal at startup
- Semaphore acquisition errors propagate shutdown signal

**Edge Cases**:
- What if all permits are exhausted? New connections block in `acquire()` until permits available
- What if a connection is accepted but task spawn fails? Permits are dropped immediately
- What if the rate limiter state grows unbounded? Implement LRU eviction for IP entries older than `window_ms * 2`

**Interaction with Other Components**:
- **Config Loader**: Reads `ListenerConfig` from snapshot
- **Router**: Passes routing config to router during connection handling
- **Rate Limiter**: Checks per-IP limits before spawning task
- **Metrics**: Reports accepted/rejected connection counts



---

### 2.2 Rate Limiter

**Purpose**: Prevent Layer 4 DDoS and connection abuse by limiting connections per client IP.

**Responsibilities**:
- Track connection attempts per IP address within a sliding time window
- Accept or reject connection attempts based on configured limits
- Evict old entries to prevent unbounded memory growth
- Provide thread-safe concurrent access

**Public API**:
```rust
pub struct RateLimitConfig {
    pub enabled: bool,
    pub max_conns_per_ip: usize,
    pub window_ms: u64,
}

pub struct RateLimiter {
    config: RateLimitConfig,
    state: Arc<RwLock<HashMap<IpAddr, ConnectionWindow>>>,
    cleanup_task: Option<JoinHandle<()>>,
}

struct ConnectionWindow {
    timestamps: VecDeque<Instant>,
    last_access: Instant,
}

impl RateLimiter {
    pub fn new(config: RateLimitConfig) -> Self;
    
    pub async fn check_and_increment(&self, ip: IpAddr) -> bool;
    
    pub async fn cleanup_old_entries(&self);
}
```

**Internal Workflow**:

1. **check_and_increment**:
   ```rust
   pub async fn check_and_increment(&self, ip: IpAddr) -> bool {
       if !self.config.enabled {
           return true;
       }
       
       let now = Instant::now();
       let window_duration = Duration::from_millis(self.config.window_ms);
       
       let mut state = self.state.write().await;
       
       // Get or create entry for this IP
       let entry = state.entry(ip).or_insert_with(|| ConnectionWindow {
           timestamps: VecDeque::new(),
           last_access: now,
       });
       
       // Remove timestamps outside the window
       while let Some(&oldest) = entry.timestamps.front() {
           if now.duration_since(oldest) > window_duration {
               entry.timestamps.pop_front();
           } else {
               break;
           }
       }
       
       // Check if under limit
       if entry.timestamps.len() < self.config.max_conns_per_ip {
           entry.timestamps.push_back(now);
           entry.last_access = now;
           true
       } else {
           entry.last_access = now;
           false
       }
   }
   ```

2. **Background Cleanup Task**:
   - Spawned at RateLimiter creation
   - Runs every `window_ms * 2` milliseconds
   - Removes entries with `last_access` older than `window_ms * 4`
   - Prevents memory leak from tracking millions of historical IPs

**Algorithm Choice**:
We use a **sliding window** algorithm rather than fixed window or token bucket because:
- Sliding window prevents burst attacks that exploit window boundaries
- Simple to implement with VecDeque
- Memory overhead is bounded: max `max_conns_per_ip` timestamps per IP
- No timer complexity (unlike leaky bucket)

**Concurrency Model**:
- Shared `RwLock<HashMap>` allows concurrent reads (multiple IPs can be checked simultaneously)
- Writes (incrementing counter) lock briefly per IP
- Cleanup task acquires write lock periodically

**Synchronization**:
- `RwLock<HashMap<IpAddr, ConnectionWindow>>`: Protects per-IP state
- Why RwLock? Most operations are reads during steady state (checking existing IPs)
- Alternative considered: `DashMap` for lock-free concurrent HashMap, but added dependency not justified for hackathon scope

**Performance Considerations**:
- Worst case: all connections from same IP → lock contention on single entry
- Mitigation: This is the attack scenario we want to block, so degraded performance for attacker is acceptable
- Typical case: distributed IPs → minimal lock contention

**Edge Cases**:
- Clock skew: Use monotonic `Instant` rather than wall clock
- IPv4 vs IPv6: `IpAddr` handles both transparently
- Localhost testing: May hit limits with single test IP; document this in testing guide

---

### 2.3 Router

**Purpose**: Determine which backend service pool should handle an incoming connection based on routing rules.

**Responsibilities**:
- Parse routing configuration for each listener
- Extract routing information from connection (port, SNI hostname)
- Map connection to a service pool ID
- Return `None` if no matching service found

**Trait Definition**:
```rust
pub trait Router: Send + Sync {
    fn resolve(
        &self,
        local_port: u16,
        sni_hostname: Option<&str>,
    ) -> Option<ServiceId>;
}

#[derive(Debug, Clone, PartialEq, Eq, Hash)]
pub struct ServiceId(String);

pub enum RoutingConfig {
    PortBased {
        service: ServiceId,
    },
    SniBased {
        rules: HashMap<String, ServiceId>,
        default: Option<ServiceId>,
    },
}
```

**Implementations**:

#### 2.3.1 Port-Based Router

**Purpose**: Route based solely on the listener's local port (simplest routing strategy).

**Algorithm**: Direct mapping from port to service pool.

```rust
pub struct PortBasedRouter {
    service: ServiceId,
}

impl PortBasedRouter {
    pub fn new(service: ServiceId) -> Self {
        Self { service }
    }
}

impl Router for PortBasedRouter {
    fn resolve(&self, _local_port: u16, _sni_hostname: Option<&str>) -> Option<ServiceId> {
        Some(self.service.clone())
    }
}
```

**Internal Workflow**:
1. Return the configured service ID immediately
2. Ignore all connection properties

**Why so simple?** This router is used when a listener is dedicated to a single service. The mapping decision was already made in the configuration.

#### 2.3.2 SNI-Based Router

**Purpose**: Route connections on the same port to different services based on TLS Server Name Indication (SNI).

**Algorithm**: Parse ClientHello for SNI extension, lookup in hostname map.

```rust
pub struct SniBasedRouter {
    rules: HashMap<String, ServiceId>,
    default: Option<ServiceId>,
}

impl SniBasedRouter {
    pub fn new(rules: HashMap<String, ServiceId>, default: Option<ServiceId>) -> Self {
        Self { rules, default }
    }
}

impl Router for SniBasedRouter {
    fn resolve(&self, _local_port: u16, sni_hostname: Option<&str>) -> Option<ServiceId> {
        match sni_hostname {
            Some(hostname) => {
                // Try exact match first
                if let Some(service) = self.rules.get(hostname) {
                    return Some(service.clone());
                }
                
                // Try wildcard match (e.g., *.example.com matches api.example.com)
                for (pattern, service) in &self.rules {
                    if Self::matches_wildcard(pattern, hostname) {
                        return Some(service.clone());
                    }
                }
                
                // Fall back to default service
                self.default.clone()
            }
            None => self.default.clone(),
        }
    }
}

impl SniBasedRouter {
    fn matches_wildcard(pattern: &str, hostname: &str) -> bool {
        if let Some(suffix) = pattern.strip_prefix("*.") {
            // *.example.com matches api.example.com, but not example.com
            hostname.ends_with(suffix) && hostname.len() > suffix.len() && hostname.as_bytes()[hostname.len() - suffix.len() - 1] == b'.'
        } else {
            false
        }
    }
}
```

**SNI Extraction** (in connection handler, before calling router):

```rust
async fn extract_sni(stream: &mut TcpStream) -> Result<Option<String>, SniError> {
    // Peek at the first bytes without consuming them
    let mut buf = [0u8; 1024];
    let n = stream.peek(&mut buf).await?;
    
    if n < 43 {
        return Ok(None); // Too short to contain SNI
    }
    
    // Parse TLS ClientHello
    // Byte 0: Content Type (0x16 = Handshake)
    if buf[0] != 0x16 {
        return Ok(None); // Not TLS
    }
    
    // Bytes 1-2: TLS version (ignored for SNI extraction)
    // Bytes 3-4: Record length
    // Byte 5: Handshake type (0x01 = ClientHello)
    if buf[5] != 0x01 {
        return Ok(None); // Not ClientHello
    }
    
    // Parse SNI extension from ClientHello
    // This is simplified; production code would use a proper TLS parser
    parse_sni_extension(&buf[..n])
}

fn parse_sni_extension(data: &[u8]) -> Result<Option<String>, SniError> {
    // Skip: Handshake header, version, random, session ID
    let mut offset = 43;
    
    // Skip cipher suites
    if offset + 2 > data.len() { return Ok(None); }
    let cipher_suites_len = u16::from_be_bytes([data[offset], data[offset + 1]]) as usize;
    offset += 2 + cipher_suites_len;
    
    // Skip compression methods
    if offset + 1 > data.len() { return Ok(None); }
    let compression_len = data[offset] as usize;
    offset += 1 + compression_len;
    
    // Parse extensions
    if offset + 2 > data.len() { return Ok(None); }
    let extensions_len = u16::from_be_bytes([data[offset], data[offset + 1]]) as usize;
    offset += 2;
    
    let extensions_end = offset + extensions_len;
    while offset + 4 <= extensions_end {
        let ext_type = u16::from_be_bytes([data[offset], data[offset + 1]]);
        let ext_len = u16::from_be_bytes([data[offset + 2], data[offset + 3]]) as usize;
        offset += 4;
        
        if ext_type == 0x0000 {  // SNI extension
            return parse_sni_data(&data[offset..offset + ext_len]);
        }
        
        offset += ext_len;
    }
    
    Ok(None)
}

fn parse_sni_data(data: &[u8]) -> Result<Option<String>, SniError> {
    if data.len() < 5 { return Ok(None); }
    
    let list_len = u16::from_be_bytes([data[0], data[1]]) as usize;
    if data.len() < 2 + list_len { return Ok(None); }
    
    let name_type = data[2];
    if name_type != 0x00 { return Ok(None); }  // Must be hostname
    
    let name_len = u16::from_be_bytes([data[3], data[4]]) as usize;
    if data.len() < 5 + name_len { return Ok(None); }
    
    let hostname = std::str::from_utf8(&data[5..5 + name_len])?;
    Ok(Some(hostname.to_string()))
}
```

**Internal Workflow**:
1. Connection handler peeks at first bytes of stream
2. If bytes start with TLS handshake, parse ClientHello for SNI extension
3. Extract hostname from SNI
4. Pass hostname to router's `resolve()` method
5. Router looks up hostname in rules map
6. If no match, try wildcard patterns
7. If still no match, use default service (if configured)
8. If no default, return `None` → connection is rejected

**Why peek instead of read?**
We must preserve the ClientHello bytes for forwarding to the backend. Using `peek()` lets us inspect without consuming the data from the socket buffer.

**Concurrency Model**:
- Router state is immutable after creation → no synchronization needed
- Multiple connection tasks can call `resolve()` concurrently without locking

**Error Handling**:
- Malformed TLS: Return `None` (no SNI available) → use default service or reject
- Non-TLS traffic on SNI-enabled port: Return `None` → use default service or reject
- Parse errors: Log warning, return `None`

**Edge Cases**:
- Client sends no SNI extension (older TLS clients): Use default service
- Client sends multiple SNI entries: Use first hostname entry
- SNI hostname is invalid UTF-8: Reject connection
- Very long SNI hostname (>255 bytes): Reject during parsing

**Performance Considerations**:
- HashMap lookup is O(1) average case
- Wildcard matching is O(n) where n = number of wildcard rules; keep wildcard rules minimal
- SNI parsing happens once per connection, not per byte

**Interaction with Other Components**:
- **Config Loader**: Provides routing rules
- **Connection Handler**: Calls `resolve()` to determine service
- **Metrics**: Router records routing decisions (matched rule, default used, no match)



---

### 2.4 Load Balancer

**Purpose**: Select a specific healthy backend from a service pool to handle a connection.

**Responsibilities**:
- Implement load distribution algorithm (Round-Robin, Least Connections)
- Consult Backend Registry to skip unhealthy backends
- Track per-backend connection counts (for Least Connections strategy)
- Return `None` if no healthy backends available

**Trait Definition**:
```rust
pub trait LoadBalancer: Send + Sync {
    fn pick(
        &self,
        service_id: &ServiceId,
        backends: &[BackendAddr],
        backend_registry: &BackendRegistry,
    ) -> Option<BackendAddr>;
    
    fn on_connection_start(&self, backend: &BackendAddr);
    fn on_connection_end(&self, backend: &BackendAddr);
}

#[derive(Debug, Clone, PartialEq, Eq, Hash)]
pub struct BackendAddr {
    pub host: String,
    pub port: u16,
}

impl BackendAddr {
    pub fn to_socket_addr(&self) -> Result<SocketAddr, AddrParseError> {
        format!("{}:{}", self.host, self.port).parse()
    }
}
```

**Why these callbacks?**
- `on_connection_start`/`on_connection_end`: Allows the load balancer to track active connection counts per backend for Least Connections algorithm
- Called by connection handler at connection lifecycle boundaries

**Implementations**:

#### 2.4.1 Round-Robin Load Balancer

**Purpose**: Distribute connections evenly across healthy backends in a circular fashion.

**Algorithm**: Increment a counter modulo the number of backends, skip unhealthy backends.

```rust
pub struct RoundRobinBalancer {
    // Per-service counter to track next backend index
    counters: Arc<RwLock<HashMap<ServiceId, AtomicUsize>>>,
}

impl RoundRobinBalancer {
    pub fn new() -> Self {
        Self {
            counters: Arc::new(RwLock::new(HashMap::new())),
        }
    }
    
    fn get_counter(&self, service_id: &ServiceId) -> Arc<AtomicUsize> {
        let counters = self.counters.read().unwrap();
        if let Some(counter) = counters.get(service_id) {
            return counter.clone();
        }
        drop(counters);
        
        let mut counters = self.counters.write().unwrap();
        counters.entry(service_id.clone())
            .or_insert_with(|| Arc::new(AtomicUsize::new(0)))
            .clone()
    }
}

impl LoadBalancer for RoundRobinBalancer {
    fn pick(
        &self,
        service_id: &ServiceId,
        backends: &[BackendAddr],
        backend_registry: &BackendRegistry,
    ) -> Option<BackendAddr> {
        if backends.is_empty() {
            return None;
        }
        
        let counter = self.get_counter(service_id);
        let start_index = counter.fetch_add(1, Ordering::Relaxed) % backends.len();
        
        // Try all backends starting from start_index
        for i in 0..backends.len() {
            let index = (start_index + i) % backends.len();
            let backend = &backends[index];
            
            if backend_registry.is_healthy(backend) {
                return Some(backend.clone());
            }
        }
        
        // No healthy backends available
        None
    }
    
    fn on_connection_start(&self, _backend: &BackendAddr) {
        // Round-robin doesn't need to track connection counts
    }
    
    fn on_connection_end(&self, _backend: &BackendAddr) {
        // No-op for round-robin
    }
}
```

**Internal Workflow**:
1. Get or create atomic counter for this service
2. Atomically increment counter and get previous value
3. Calculate starting index: `previous_value % backend_count`
4. Starting from that index, check each backend's health
5. Return first healthy backend found
6. If full loop completes without finding healthy backend, return `None`

**Why start from counter value and search forward?**
If backends[3] is down, we don't want to skip it permanently. By checking all backends in a rotated order, we ensure that when backends[3] recovers, it will be included in rotation immediately.

**Concurrency Model**:
- `AtomicUsize` counter provides lock-free increment
- Multiple connections can call `pick()` concurrently without blocking
- Counter overflow is safe: wraps around modulo, behavior remains correct

**Fairness**:
- In steady state with all backends healthy: perfect round-robin distribution
- With unhealthy backends: distribution favors healthy backends proportionally
- With mixed health states: distribution adapts automatically as health changes

#### 2.4.2 Least-Connections Load Balancer

**Purpose**: Route new connections to the backend with the fewest active connections.

**Algorithm**: Track active connection count per backend, select minimum.

```rust
pub struct LeastConnectionsBalancer {
    // Track active connection count per backend
    connection_counts: Arc<DashMap<BackendAddr, AtomicUsize>>,
}

impl LeastConnectionsBalancer {
    pub fn new() -> Self {
        Self {
            connection_counts: Arc::new(DashMap::new()),
        }
    }
    
    fn get_count(&self, backend: &BackendAddr) -> usize {
        self.connection_counts
            .get(backend)
            .map(|entry| entry.load(Ordering::Relaxed))
            .unwrap_or(0)
    }
}

impl LoadBalancer for LeastConnectionsBalancer {
    fn pick(
        &self,
        _service_id: &ServiceId,
        backends: &[BackendAddr],
        backend_registry: &BackendRegistry,
    ) -> Option<BackendAddr> {
        let mut best_backend: Option<BackendAddr> = None;
        let mut min_connections = usize::MAX;
        
        for backend in backends {
            if !backend_registry.is_healthy(backend) {
                continue;
            }
            
            let count = self.get_count(backend);
            if count < min_connections {
                min_connections = count;
                best_backend = Some(backend.clone());
            }
        }
        
        best_backend
    }
    
    fn on_connection_start(&self, backend: &BackendAddr) {
        self.connection_counts
            .entry(backend.clone())
            .or_insert_with(|| AtomicUsize::new(0))
            .fetch_add(1, Ordering::Relaxed);
    }
    
    fn on_connection_end(&self, backend: &BackendAddr) {
        if let Some(entry) = self.connection_counts.get(backend) {
            entry.fetch_sub(1, Ordering::Relaxed);
        }
    }
}
```

**Internal Workflow**:
1. Iterate through all backends in the pool
2. Skip backends marked unhealthy
3. For each healthy backend, get its active connection count
4. Track backend with minimum count
5. Return backend with fewest connections
6. On connection start: atomically increment that backend's counter
7. On connection end: atomically decrement that backend's counter

**Why DashMap instead of RwLock<HashMap>?**
- `on_connection_start`/`on_connection_end` are called frequently (every connection lifecycle)
- `DashMap` provides lock-free sharded hash map with better concurrent write performance
- Read performance (`get_count`) is also excellent with minimal contention

**Concurrency Model**:
- `DashMap` allows concurrent reads and writes across different shards
- `AtomicUsize` per backend eliminates locking for counter updates
- Race condition between `pick()` reading counts and another connection updating them is acceptable: counts are approximate, algorithm is best-effort

**Edge Cases**:
- All backends have equal connection counts: Returns first healthy backend in iteration order (deterministic)
- Backend counter underflows (more ends than starts): Prevented by using saturating_sub or checking before decrement (implementation choice)
- Backend removed from config while having active connections: Counters remain in map (minor memory leak), cleaned up eventually when connections close

**Performance Considerations**:
- O(n) where n = number of backends in pool (must check all backends to find minimum)
- For pools with 100+ backends, consider sampling (pick 3 random, choose least loaded) for O(1) amortized
- For hackathon scope, full scan is acceptable up to ~100 backends

**Comparison: When to use which strategy?**

| Scenario | Recommended Strategy | Reason |
|----------|---------------------|--------|
| Backends have similar capacity | Round-Robin | Simpler, less overhead, equally distributes load |
| Backends have different capacity | Least-Connections | Adapts to capacity differences automatically |
| Long-lived connections | Least-Connections | Prevents hot-spotting from unlucky round-robin distribution |
| Short-lived connections | Round-Robin | Connection counts change too fast, overhead not justified |
| Mixed connection durations | Least-Connections | Balances both short and long connections effectively |



---

### 2.5 Backend Registry

**Purpose**: Single source of truth for all backend metadata, health state, and runtime statistics.

**Responsibilities**:
- Maintain complete backend metadata (address, pool membership, configuration)
- Store health state (healthy/unhealthy, consecutive failures/successes)
- Track runtime statistics (active connections, total requests, bytes transferred)
- Track drain state (for graceful backend removal)
- Provide thread-safe concurrent access to all backend information
- Generate immutable snapshots for consumption by load balancers

**Why a separate Backend Registry?**

The Architecture document defines Backend Registry as the central coordination point. Rather than having health state scattered across multiple components, the Backend Registry consolidates all backend-related state in one place. This provides:
- Single source of truth for backend information
- Simplified state management
- Clear ownership boundaries
- Atomic snapshot generation

**Public API**:
```rust
pub struct BackendRegistry {
    // Backend metadata and state
    backends: Arc<DashMap<BackendAddr, BackendEntry>>,
    
    // Snapshot generation
    snapshot_version: AtomicU64,
    current_snapshot: Arc<ArcSwap<BackendSnapshot>>,
}

struct BackendEntry {
    // Identity
    addr: BackendAddr,
    pool_id: ServiceId,
    
    // Health state
    health_status: AtomicU8,  // 0=Healthy, 1=Unhealthy
    consecutive_failures: AtomicUsize,
    consecutive_successes: AtomicUsize,
    last_health_check: AtomicU64,  // Unix timestamp in ms
    
    // Statistics
    active_connections: AtomicUsize,
    total_requests: AtomicU64,
    total_bytes: AtomicU64,
    
    // Drain state
    draining: AtomicBool,
    drain_deadline: AtomicU64,  // Unix timestamp when drain started
}

#[derive(Debug, Clone)]
pub struct BackendSnapshot {
    pub version: u64,
    pub generated_at: SystemTime,
    pub backends_by_pool: HashMap<ServiceId, Vec<BackendInfo>>,
}

#[derive(Debug, Clone)]
pub struct BackendInfo {
    pub addr: BackendAddr,
    pub health_status: HealthStatus,
    pub active_connections: usize,
    pub draining: bool,
}

impl BackendRegistry {
    pub fn new() -> Self;
    
    // Backend lifecycle
    pub fn register_backend(&self, addr: BackendAddr, pool_id: ServiceId);
    pub fn unregister_backend(&self, addr: &BackendAddr);
    pub fn start_draining(&self, addr: &BackendAddr);
    
    // Health management
    pub fn report_health_check_success(&self, addr: &BackendAddr);
    pub fn report_health_check_failure(&self, addr: &BackendAddr);
    pub fn is_healthy(&self, addr: &BackendAddr) -> bool;
    pub fn get_health_status(&self, addr: &BackendAddr) -> Option<HealthStatus>;
    
    // Connection tracking
    pub fn on_connection_start(&self, addr: &BackendAddr);
    pub fn on_connection_end(&self, addr: &BackendAddr);
    pub fn get_active_connections(&self, addr: &BackendAddr) -> usize;
    
    // Statistics
    pub fn record_request(&self, addr: &BackendAddr);
    pub fn record_bytes(&self, addr: &BackendAddr, bytes: u64);
    
    // Snapshot generation
    pub fn generate_snapshot(&self, config: &ValidatedConfig) -> Arc<BackendSnapshot>;
    pub fn get_current_snapshot(&self) -> Arc<BackendSnapshot>;
    
    // Queries
    pub fn get_all_backends(&self) -> Vec<BackendAddr>;
    pub fn get_backends_for_pool(&self, pool_id: &ServiceId) -> Vec<BackendAddr>;
}
```

**Internal Implementation**:

```rust
impl BackendRegistry {
    pub fn report_health_check_success(&self, addr: &BackendAddr) {
        if let Some(entry) = self.backends.get(addr) {
            let now_ms = Self::now_ms();
            entry.last_health_check.store(now_ms, Ordering::Release);
            entry.consecutive_failures.store(0, Ordering::Release);
            
            let successes = entry.consecutive_successes.fetch_add(1, Ordering::AcqRel) + 1;
            
            // Transition to healthy if recovery threshold reached
            if successes >= self.health_config.recovery_threshold {
                let old_status = entry.health_status.swap(0, Ordering::AcqRel);
                if old_status == 1 {
                    tracing::info!(
                        backend = %addr,
                        consecutive_successes = successes,
                        "Backend transitioned to healthy"
                    );
                    
                    // Trigger snapshot regeneration
                    self.mark_snapshot_stale();
                }
            }
        }
    }
    
    pub fn report_health_check_failure(&self, addr: &BackendAddr) {
        if let Some(entry) = self.backends.get(addr) {
            let now_ms = Self::now_ms();
            entry.last_health_check.store(now_ms, Ordering::Release);
            entry.consecutive_successes.store(0, Ordering::Release);
            
            let failures = entry.consecutive_failures.fetch_add(1, Ordering::AcqRel) + 1;
            
            // Transition to unhealthy if failure threshold reached
            if failures >= self.health_config.failure_threshold {
                let old_status = entry.health_status.swap(1, Ordering::AcqRel);
                if old_status == 0 {
                    tracing::warn!(
                        backend = %addr,
                        consecutive_failures = failures,
                        "Backend transitioned to unhealthy"
                    );
                    
                    // Trigger snapshot regeneration
                    self.mark_snapshot_stale();
                }
            }
        }
    }
    
    pub fn on_connection_start(&self, addr: &BackendAddr) {
        if let Some(entry) = self.backends.get(addr) {
            entry.active_connections.fetch_add(1, Ordering::Relaxed);
            entry.total_requests.fetch_add(1, Ordering::Relaxed);
        }
    }
    
    pub fn on_connection_end(&self, addr: &BackendAddr) {
        if let Some(entry) = self.backends.get(addr) {
            entry.active_connections.fetch_sub(1, Ordering::Relaxed);
        }
    }
    
    fn mark_snapshot_stale(&self) {
        // Snapshot regeneration happens lazily or on next timer tick
        // This just marks that a regeneration is needed
        self.snapshot_version.fetch_add(1, Ordering::Relaxed);
    }
}
```

**Backend Registration Flow** (on config reload):

```rust
// In ConfigLoader::build_validated()
pub fn sync_backends_with_config(
    registry: &BackendRegistry,
    old_config: &Config,
    new_config: &Config,
) {
    let old_backends = extract_all_backends(old_config);
    let new_backends = extract_all_backends(new_config);
    
    // Register new backends
    for (addr, pool_id) in &new_backends {
        if !old_backends.contains_key(addr) {
            registry.register_backend(addr.clone(), pool_id.clone());
            tracing::info!(backend = %addr, pool = %pool_id, "Backend registered");
        }
    }
    
    // Start draining removed backends (don't immediately unregister)
    for (addr, _) in &old_backends {
        if !new_backends.contains_key(addr) {
            registry.start_draining(addr);
            tracing::info!(backend = %addr, "Backend marked for draining");
        }
    }
    
    // Generate new snapshot
    let snapshot = registry.generate_snapshot(new_config);
    registry.publish_snapshot(snapshot);
}
```

**Drain State Management**:

```rust
impl BackendRegistry {
    pub fn start_draining(&self, addr: &BackendAddr) {
        if let Some(entry) = self.backends.get(addr) {
            entry.draining.store(true, Ordering::Release);
            entry.drain_deadline.store(Self::now_ms(), Ordering::Release);
            
            tracing::info!(
                backend = %addr,
                active_connections = entry.active_connections.load(Ordering::Relaxed),
                "Backend started draining"
            );
        }
    }
    
    // Background task to clean up fully drained backends
    pub async fn run_drain_cleanup_task(self: Arc<Self>) {
        let mut interval = tokio::time::interval(Duration::from_secs(10));
        
        loop {
            interval.tick().await;
            
            let backends: Vec<_> = self.backends.iter()
                .filter(|entry| entry.draining.load(Ordering::Acquire))
                .map(|entry| entry.key().clone())
                .collect();
            
            for addr in backends {
                if let Some(entry) = self.backends.get(&addr) {
                    let active = entry.active_connections.load(Ordering::Relaxed);
                    let drain_started = entry.drain_deadline.load(Ordering::Relaxed);
                    let drain_duration_ms = Self::now_ms() - drain_started;
                    
                    // Unregister if fully drained or timeout exceeded
                    if active == 0 || drain_duration_ms > 300_000 {  // 5 min timeout
                        tracing::info!(
                            backend = %addr,
                            active_connections = active,
                            drain_duration_ms = drain_duration_ms,
                            "Backend unregistered after drain"
                        );
                        self.backends.remove(&addr);
                    }
                }
            }
        }
    }
}
```

**Why this design?**
- **Centralized state**: All backend information in one place, easier to reason about
- **Atomic operations**: Health transitions, connection counts use atomics for lock-free updates
- **Snapshot isolation**: Load balancers work with immutable snapshots, no runtime locks
- **Graceful draining**: Removed backends don't immediately disconnect, they drain naturally

---

### 2.6 Snapshot Generator

**Purpose**: Generate immutable snapshots of backend state for consumption by load balancers and routers.

**Why Snapshots?**

Load balancers need a consistent view of backends while making decisions. Reading directly from the Backend Registry would require locks and could see inconsistent state mid-update. Instead, we generate periodic immutable snapshots that load balancers can use without any synchronization.

**Responsibilities**:
- Aggregate backend state from Backend Registry
- Filter backends based on health and drain status
- Generate immutable snapshot data structures
- Publish snapshots atomically via ArcSwap
- Version snapshots for debugging and observability

**Snapshot Generation Algorithm**:

```rust
impl BackendRegistry {
    pub fn generate_snapshot(&self, config: &ValidatedConfig) -> Arc<BackendSnapshot> {
        let version = self.snapshot_version.fetch_add(1, Ordering::Relaxed);
        let generated_at = SystemTime::now();
        
        let mut backends_by_pool: HashMap<ServiceId, Vec<BackendInfo>> = HashMap::new();
        
        // Iterate through all configured pools
        for (pool_id, pool_config) in &config.pools {
            let mut pool_backends = Vec::new();
            
            // For each backend in the pool configuration
            for backend_addr in &pool_config.backends {
                if let Some(entry) = self.backends.get(backend_addr) {
                    let health_status = HealthStatus::from(
                        entry.health_status.load(Ordering::Acquire)
                    );
                    let active_connections = entry.active_connections.load(Ordering::Relaxed);
                    let draining = entry.draining.load(Ordering::Acquire);
                    
                    // Include in snapshot if:
                    // - Healthy AND not draining
                    // - OR has active connections (keep in snapshot until drained)
                    if (health_status == HealthStatus::Healthy && !draining) || active_connections > 0 {
                        pool_backends.push(BackendInfo {
                            addr: backend_addr.clone(),
                            health_status,
                            active_connections,
                            draining,
                        });
                    }
                }
            }
            
            backends_by_pool.insert(pool_id.clone(), pool_backends);
        }
        
        Arc::new(BackendSnapshot {
            version,
            generated_at,
            backends_by_pool,
        })
    }
    
    pub fn publish_snapshot(&self, snapshot: Arc<BackendSnapshot>) {
        tracing::debug!(
            version = snapshot.version,
            total_backends = snapshot.backends_by_pool.values().map(|v| v.len()).sum::<usize>(),
            "Publishing new backend snapshot"
        );
        
        self.current_snapshot.store(snapshot);
    }
    
    pub fn get_current_snapshot(&self) -> Arc<BackendSnapshot> {
        self.current_snapshot.load_full()
    }
}
```

**Snapshot Trigger Points**:

Snapshots are regenerated when:
1. **Backend health transitions** (healthy ↔ unhealthy)
2. **Configuration reload** (backends added/removed)
3. **Periodic timer** (every 5 seconds as a fallback, catches missed triggers)
4. **Manual trigger** (admin API for debugging)

```rust
// Periodic snapshot generation task
pub async fn run_snapshot_generator(
    registry: Arc<BackendRegistry>,
    config_loader: Arc<ConfigLoader>,
) {
    let mut interval = tokio::time::interval(Duration::from_secs(5));
    interval.set_missed_tick_behavior(MissedTickBehavior::Skip);
    
    loop {
        interval.tick().await;
        
        let config = config_loader.get_current();
        let snapshot = registry.generate_snapshot(&config);
        registry.publish_snapshot(snapshot);
    }
}
```

**Snapshot Consumption**:

```rust
// In LoadBalancer::pick()
impl LoadBalancer for RoundRobinBalancer {
    fn pick(
        &self,
        service_id: &ServiceId,
        backend_registry: &BackendRegistry,
    ) -> Option<BackendAddr> {
        // Get current snapshot (cheap Arc clone)
        let snapshot = backend_registry.get_current_snapshot();
        
        // Get backends for this service from snapshot
        let backends = snapshot.backends_by_pool.get(service_id)?;
        
        // Filter: only pick healthy, non-draining backends
        let available: Vec<_> = backends.iter()
            .filter(|b| b.health_status == HealthStatus::Healthy && !b.draining)
            .collect();
        
        if available.is_empty() {
            return None;
        }
        
        // Round-robin selection
        let counter = self.get_counter(service_id);
        let index = counter.fetch_add(1, Ordering::Relaxed) % available.len();
        Some(available[index].addr.clone())
    }
}
```

**Snapshot Versioning for Debugging**:

```rust
// In connection handler logs
tracing::info!(
    conn_id = %conn_id,
    snapshot_version = snapshot.version,
    backend = %backend,
    "Connection using backend from snapshot"
);

// This allows correlating connection decisions with specific snapshot versions
// If a connection used stale data, we can see which snapshot version it was
```

**Why this design works:**
- Load balancers never block on locks (read from immutable snapshot)
- Snapshot generation happens off the hot path (background task)
- Old snapshots kept alive by Arc until all readers done
- Version numbers enable debugging ("why was this backend picked?")

---

### 2.7 Health Checker

**Purpose**: Monitor backend health and report results to the Backend Registry.

**Responsibilities**:
- Perform periodic active health checks (TCP dial to each backend)
- Report results to Backend Registry
- Run one health check task per backend pool

**Why separate active and passive checks?**
- **Active checks**: Detect slow failures (backend becomes unresponsive)
- **Passive checks**: Detect fast failures (connection refused, immediate error)
- Combination provides both responsiveness and accuracy

**Note**: Health state is now stored in the Backend Registry (see §2.5). The Health Checker is purely a worker that performs checks and reports results.

---

#### 2.7.1 Health Checker Integration with Backend Registry

**Architecture**:
```
Health Checker Task  ──check──>  Backend  ──result──>  Backend Registry (§2.5)
                                                              │
                                                              ├─> Update health state
                                                              ├─> Trigger snapshot regeneration
                                                              └─> Log transition
```

**Health State Management**:

The Health Checker **does not own health state**. All health state is managed by the Backend Registry (see §2.5 for complete implementation details). The Health Checker is purely a worker task that:

1. Performs periodic TCP dials to backends
2. Reports results to Backend Registry via:
   - `backend_registry.report_health_check_success(&backend)`
   - `backend_registry.report_health_check_failure(&backend)`

The Backend Registry handles:
- Health state transitions (healthy ↔ unhealthy)
- Consecutive failure/success counting
- Threshold enforcement
- Snapshot regeneration triggers
- Health status queries for load balancers

**Public API**:
```rust
pub struct HealthChecker {
    service_id: ServiceId,
    backends: Vec<BackendAddr>,
    backend_registry: Arc<BackendRegistry>,  // Does not own health state
    config: HealthCheckConfig,
}

impl HealthChecker {
    pub fn new(
        service_id: ServiceId,
        backends: Vec<BackendAddr>,
        backend_registry: Arc<BackendRegistry>,
        config: HealthCheckConfig,
    ) -> Self;
    
    pub async fn run(self) -> Result<(), HealthCheckError>;
    
    async fn check_backend(&self, backend: &BackendAddr) -> Result<(), HealthCheckError>;
}
```

**Internal Workflow**:

```rust
impl HealthChecker {
    pub async fn run(self) -> Result<(), HealthCheckError> {
        let mut interval = tokio::time::interval(
            Duration::from_millis(self.config.interval_ms)
        );
        interval.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
        
        loop {
            interval.tick().await;
            
            // Check all backends concurrently
            let checks: Vec<_> = self.backends.iter().map(|backend| {
                let backend = backend.clone();
                let checker = &self;
                async move {
                    let start = Instant::now();
                    let result = checker.check_backend(&backend).await;
                    let duration = start.elapsed();
                    
                    match result {
                        Ok(()) => {
                            // Report success to Backend Registry
                            // Backend Registry handles state transition logic
                            checker.backend_registry.report_health_check_success(&backend);
                            
                            tracing::trace!(
                                service = %checker.service_id,
                                backend = %backend,
                                duration_ms = duration.as_millis(),
                                "Health check succeeded"
                            );
                        }
                        Err(e) => {
                            // Report failure to Backend Registry
                            // Backend Registry handles state transition logic
                            checker.backend_registry.report_health_check_failure(&backend);
                            
                            tracing::debug!(
                                service = %checker.service_id,
                                backend = %backend,
                                error = %e,
                                "Health check failed"
                            );
                        }
                    }
                }
            }).collect();
            
            futures::future::join_all(checks).await;
        }
    }
    
    async fn check_backend(&self, backend: &BackendAddr) -> Result<(), HealthCheckError> {
        let addr = backend.to_socket_addr()?;
        
        let connect_future = TcpStream::connect(addr);
        let timeout_duration = Duration::from_millis(self.config.dial_timeout_ms);
        
        match tokio::time::timeout(timeout_duration, connect_future).await {
            Ok(Ok(stream)) => {
                // Successfully connected
                drop(stream);  // Immediately close, we just wanted to verify connectivity
                Ok(())
            }
            Ok(Err(e)) => {
                // Connection failed (refused, host unreachable, etc.)
                Err(HealthCheckError::ConnectionFailed(e))
            }
            Err(_) => {
                // Timeout
                Err(HealthCheckError::Timeout)
            }
        }
    }
}
```

**Why check all backends concurrently?**
- If we have 25 backends and check them sequentially with 500ms timeout each, one interval would take 12.5 seconds
- Concurrent checks ensure the interval is respected
- Tokio's async tasks make this efficient (not spawning OS threads)

**Why just TCP connect (not HTTP request or custom protocol)?**
- We're a Layer 4 gateway, we don't understand application protocols
- TCP connect verifies: network reachability, backend process listening, OS accepting connections
- This is the same operation we'll perform for real client connections
- Backend's application health is out of scope (could be Layer 7 concern)

**Interval Timing Strategy**:
```rust
interval.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
```
- If a health check round takes longer than the interval (e.g., all backends timing out), skip missed ticks rather than rushing to catch up
- Prevents "thundering herd" of accumulated health checks if system is already struggling

**Passive Health Checks**:

Connection handlers also report health results directly to the Backend Registry:

```rust
// In connection handler, after attempting to connect to backend
match TcpStream::connect(backend_addr).await {
    Ok(stream) => {
        // Connection succeeded, optionally report success
        backend_registry.report_health_check_success(&backend_addr);
        // Proceed with proxying
    }
    Err(e) => {
        // Connection failed, report to Backend Registry
        backend_registry.report_health_check_failure(&backend_addr);
        
        tracing::debug!(
            backend = %backend_addr,
            error = %e,
            "Passive health check failure"
        );
        
        // Retry with different backend if possible
    }
}
```

**Why report passive failures?**
- Faster detection: Don't wait for next active check interval
- Real traffic signal: Active checks might succeed if backend is partially broken (e.g., accepts TCP but hangs on application logic)
- Defense against retry storms: If a backend starts refusing connections, mark it down immediately

**Configuration Tuning Guidelines**:

| Parameter | Typical Value | Rationale |
|-----------|---------------|-----------|
| `interval_ms` | 2000-5000 | Balance between responsiveness and backend load |
| `failure_threshold` | 3 | Prevents flapping from transient network issues |
| `recovery_threshold` | 2 | Faster recovery than failure (optimistic) |
| `dial_timeout_ms` | 500-1000 | Must be less than interval to allow concurrent checks |

For a hackathon demo with local backends:
```yaml
health_check:
  interval_ms: 2000
  failure_threshold: 3
  recovery_threshold: 2
  dial_timeout_ms: 500
```

---

---

### 2.8 Backend Dialer & Connection Splicer

**Purpose**: Establish connection to selected backend and splice bytes bidirectionally between client and backend.

**Responsibilities**:
- Dial TCP connection to backend with timeout
- Configure TCP socket options (keepalive, nodelay)
- Splice bytes bidirectionally using `tokio::io::copy_bidirectional`
- Enforce idle timeout
- Handle errors gracefully and report metrics
- Retry logic for connection failures (before bytes forwarded)

---

#### 2.8.1 Backend Dialer

**Purpose**: Connect to backend with proper timeout and socket configuration.

**Public API**:
```rust
pub struct BackendDialer {
    config: DialerConfig,
}

pub struct DialerConfig {
    pub connect_timeout_ms: u64,
    pub tcp_keepalive_interval_secs: u32,
    pub tcp_nodelay: bool,
}

impl BackendDialer {
    pub fn new(config: DialerConfig) -> Self;
    
    pub async fn dial(&self, backend: &BackendAddr) -> Result<TcpStream, DialError>;
}
```

**Internal Implementation**:

```rust
impl BackendDialer {
    pub async fn dial(&self, backend: &BackendAddr) -> Result<TcpStream, DialError> {
        let addr = backend.to_socket_addr()
            .map_err(|e| DialError::InvalidAddress(e))?;
        
        let connect_future = TcpStream::connect(addr);
        let timeout_duration = Duration::from_millis(self.config.connect_timeout_ms);
        
        let mut stream = tokio::time::timeout(timeout_duration, connect_future)
            .await
            .map_err(|_| DialError::Timeout)?
            .map_err(|e| DialError::ConnectionFailed(e))?;
        
        // Configure TCP socket options
        self.configure_socket(&mut stream)?;
        
        Ok(stream)
    }
    
    fn configure_socket(&self, stream: &mut TcpStream) -> Result<(), DialError> {
        // Enable TCP keepalive to detect broken connections
        let keepalive = socket2::TcpKeepalive::new()
            .with_time(Duration::from_secs(self.config.tcp_keepalive_interval_secs as u64))
            .with_interval(Duration::from_secs(self.config.tcp_keepalive_interval_secs as u64));
        
        let sock_ref = socket2::SockRef::from(stream);
        sock_ref.set_tcp_keepalive(&keepalive)
            .map_err(|e| DialError::SocketConfigError(e))?;
        
        // Disable Nagle's algorithm for lower latency
        if self.config.tcp_nodelay {
            stream.set_nodelay(true)
                .map_err(|e| DialError::SocketConfigError(e))?;
        }
        
        Ok(())
    }
}
```

**Why TCP Keepalive?**
- Detects "half-open" connections where peer has crashed or network path is broken
- OS sends periodic probes; if no response, socket is marked as errored
- Prevents resources being held by zombie connections
- Especially important for long-lived proxy connections

**Why TCP_NODELAY?**
- Nagle's algorithm batches small packets to reduce network overhead
- For interactive protocols, this adds latency (waits for more data or ACK)
- Since we're proxying arbitrary TCP, we disable Nagle to minimize latency
- Tradeoff: Slightly more packets, significantly lower latency

**Configuration Tuning**:
```rust
pub const DEFAULT_DIALER_CONFIG: DialerConfig = DialerConfig {
    connect_timeout_ms: 5000,  // 5 seconds
    tcp_keepalive_interval_secs: 60,  // 1 minute
    tcp_nodelay: true,
};
```

---

#### 2.8.2 Connection Splicer

**Purpose**: The heart of the gateway—bidirectionally relay bytes between client and backend.

**Public API**:
```rust
pub struct ConnectionHandler {
    config: ConnectionConfig,
    dialer: Arc<BackendDialer>,
    metrics: Arc<Metrics>,
}

pub struct ConnectionConfig {
    pub idle_timeout_ms: u64,
    pub max_retries: usize,
}

struct ConnectionContext {
    conn_id: u64,
    client_stream: TcpStream,
    client_addr: SocketAddr,
    service_id: ServiceId,
}

impl ConnectionHandler {
    pub async fn handle(
        &self,
        ctx: ConnectionContext,
        router: Arc<dyn Router>,
        load_balancer: Arc<dyn LoadBalancer>,
        backend_registry: Arc<BackendRegistry>,
    ) -> Result<(), ConnectionError>;
}
```

**Internal Workflow**:

```rust
impl ConnectionHandler {
    pub async fn handle(
        &self,
        mut ctx: ConnectionContext,
        router: Arc<dyn Router>,
        load_balancer: Arc<dyn LoadBalancer>,
        backend_registry: Arc<BackendRegistry>,
    ) -> Result<(), ConnectionError> {
        let span = tracing::info_span!(
            "connection",
            conn_id = ctx.conn_id,
            client_addr = %ctx.client_addr,
            service_id = tracing::field::Empty,
            backend = tracing::field::Empty,
        );
        let _enter = span.enter();
        
        // Phase 1: Routing - determine which service this connection belongs to
        let service_id = match self.resolve_service(&mut ctx, &router).await {
            Some(id) => id,
            None => {
                tracing::warn!("No service found for connection");
                self.metrics.record_connection_failed("no_service");
                return Err(ConnectionError::NoServiceFound);
            }
        };
        
        span.record("service_id", service_id.as_ref());
        
        // Phase 2: Load balancing - select backend with retry logic
        let (backend, backend_stream) = self.connect_to_backend(
            &service_id,
            &load_balancer,
            &backend_registry,
        ).await?;
        
        span.record("backend", backend.to_string());
        
        // Phase 3: Splicing - bidirectional byte relay
        load_balancer.on_connection_start(&backend);
        let splice_result = self.splice_streams(
            ctx.client_stream,
            backend_stream,
            &backend,
        ).await;
        load_balancer.on_connection_end(&backend);
        
        match splice_result {
            Ok((client_bytes, backend_bytes)) => {
                tracing::info!(
                    client_to_backend_bytes = client_bytes,
                    backend_to_client_bytes = backend_bytes,
                    "Connection closed gracefully"
                );
                self.metrics.record_connection_success(&service_id, &backend);
                self.metrics.record_bytes_transferred(client_bytes + backend_bytes);
                Ok(())
            }
            Err(e) => {
                tracing::warn!(error = %e, "Connection splice failed");
                self.metrics.record_connection_failed("splice_error");
                Err(e)
            }
        }
    }
    
    async fn resolve_service(
        &self,
        ctx: &mut ConnectionContext,
        router: &Arc<dyn Router>,
    ) -> Option<ServiceId> {
        // Extract routing information from connection
        let local_addr = ctx.client_stream.local_addr().ok()?;
        
        // For SNI-based routing, peek at TLS ClientHello
        let sni_hostname = if needs_sni_extraction(&router) {
            extract_sni(&mut ctx.client_stream).await.ok().flatten()
        } else {
            None
        };
        
        // Call router to determine service
        router.resolve(local_addr.port(), sni_hostname.as_deref())
    }
    
    async fn connect_to_backend(
        &self,
        service_id: &ServiceId,
        load_balancer: &Arc<dyn LoadBalancer>,
        backend_registry: &Arc<BackendRegistry>,
    ) -> Result<(BackendAddr, TcpStream), ConnectionError> {
        let backends = self.get_backends_for_service(service_id)?;
        
        let mut last_error = None;
        
        for attempt in 0..=self.config.max_retries {
            if attempt > 0 {
                tracing::debug!(attempt, "Retrying backend connection");
            }
            
            // Pick a backend
            let backend = match load_balancer.pick(service_id, &backends, backend_registry) {
                Some(b) => b,
                None => {
                    tracing::warn!("No healthy backends available");
                    return Err(ConnectionError::NoHealthyBackends);
                }
            };
            
            // Attempt to dial
            match self.dialer.dial(&backend).await {
                Ok(stream) => {
                    tracing::debug!(backend = %backend, "Connected to backend");
                    return Ok((backend, stream));
                }
                Err(e) => {
                    tracing::debug!(backend = %backend, error = %e, "Backend connection failed");
                    
                    // Report passive health failure
                    backend_registry.report_failure(&backend);
                    
                    last_error = Some(e);
                    // Continue to retry with next backend
                }
            }
        }
        
        Err(ConnectionError::AllBackendsFailed(last_error.unwrap()))
    }
    
    async fn splice_streams(
        &self,
        mut client_stream: TcpStream,
        mut backend_stream: TcpStream,
        backend: &BackendAddr,
    ) -> Result<(u64, u64), ConnectionError> {
        // Apply idle timeout to the splice operation
        let idle_timeout = Duration::from_millis(self.config.idle_timeout_ms);
        
        let splice_future = tokio::io::copy_bidirectional(&mut client_stream, &mut backend_stream);
        
        match tokio::time::timeout(idle_timeout, splice_future).await {
            Ok(Ok((client_to_backend, backend_to_client))) => {
                Ok((client_to_backend, backend_to_client))
            }
            Ok(Err(e)) => {
                tracing::debug!(error = %e, "Splice I/O error");
                Err(ConnectionError::IoError(e))
            }
            Err(_) => {
                tracing::debug!("Connection idle timeout");
                Err(ConnectionError::IdleTimeout)
            }
        }
    }
}
```

**How `copy_bidirectional` Works**:

```
Client Stream                              Backend Stream
     │                                            │
     ├─────── read ────────┐                     │
     │                     │                     │
     │                     ▼                     │
     │              ┌─────────────┐              │
     │              │   Buffer    │              │
     │              └─────────────┘              │
     │                     │                     │
     │                     └─── write ──────────▶│
     │                                            │
     │◀──── read ───────┐                        │
     │                  │                        │
     │                  ▼                        │
     │          ┌─────────────┐                  │
     │          │   Buffer    │                  │
     │          └─────────────┘                  │
     │                  │                        │
     │                  └──────── write ─────────│
```

- Tokio internally manages two concurrent tasks: one copying client→backend, one copying backend→client
- Uses internal buffers (typically 8KB per direction)
- Returns when either direction encounters EOF or error
- Byte counts returned: (client_to_backend_bytes, backend_to_client_bytes)

**Retry Logic**:

When should we retry?
```
Connection Attempt Failed
         │
         ├─ Any bytes forwarded yet?
         │   ├─ YES → Cannot retry (partial data sent, would duplicate)
         │   │         Close connection, report error
         │   │
         │   └─ NO → Safe to retry with different backend
         │            Report failure to Backend Registry
         │            Let load balancer pick another backend
         │            Attempt < max_retries? Continue : Give up
```

**Why limit retries?**
- Prevents infinite retry loops if all backends are down
- Bounds connection setup latency
- Typical: max_retries = 1 (try 2 backends total)

**Idle Timeout Behavior**:

```rust
tokio::time::timeout(idle_timeout, splice_future)
```

This timeout applies to the **entire splice operation**, not per-read/write. Behavior:
- If no data moves in either direction for `idle_timeout_ms`, connection is closed
- Timeout starts fresh each time data is transferred
- Prevents hung connections from consuming resources indefinitely

**Why timeout the entire splice instead of individual reads?**
- Simpler: one timeout mechanism instead of per-operation timeouts
- Sufficient: if application is healthy, it will send data periodically
- If application hangs (e.g., database query stuck), connection is freed

**Panic Isolation**:

Each connection handler is wrapped in a panic-catching boundary in `main.rs`:

```rust
tokio::spawn(async move {
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        tokio::runtime::Handle::current().block_on(async {
            handler.handle(ctx, router, load_balancer, backend_registry).await
        })
    }));
    
    match result {
        Ok(Ok(())) => { /* normal completion */ }
        Ok(Err(e)) => {
            tracing::error!(error = %e, "Connection handler returned error");
        }
        Err(panic) => {
            tracing::error!(?panic, "Connection handler panicked");
            metrics.record_panic();
        }
    }
});
```

**Why catch panics?**
- Defense in depth: a bug in connection handling shouldn't crash the entire gateway
- Allows graceful connection closure and resource cleanup
- Metrics/logs capture the panic for debugging

**Socket Configuration on Client Side**:

We also apply similar TCP options to the client-facing socket:

```rust
// In listener, after accept
let sock_ref = socket2::SockRef::from(&stream);

// Client-side keepalive (same as backend-side)
sock_ref.set_tcp_keepalive(&keepalive)?;

// Client-side nodelay
stream.set_nodelay(true)?;
```

**Performance Considerations**:
- `copy_bidirectional` is highly optimized by tokio
- Uses `splice(2)` syscall on Linux when possible (zero-copy)
- Fallback to userspace copy on other platforms
- Buffer sizes tuned by tokio (8KB default)
- No custom buffering needed in our code

**Edge Cases**:
- Client closes connection mid-transfer: `copy_bidirectional` returns immediately with bytes transferred so far
- Backend closes connection mid-transfer: Same behavior
- Both sides close simultaneously: No race, tokio handles gracefully
- Very slow clients/backends: Idle timeout ensures they don't hang forever
- Backend accepts connection but never sends data: Idle timeout closes it



---

### 2.9 Configuration Loader & Hot Reload

**Purpose**: Load, validate, and hot-reload configuration without restarting the gateway.

**Responsibilities**:
- Parse YAML configuration into typed structs
- Validate configuration for correctness and consistency
- Watch config file for changes
- Atomically swap in new configuration
- Ensure in-flight connections continue with old config
- Log and reject invalid configuration updates

---

#### 2.9.1 Configuration Structure

**Configuration Schema**:

```rust
#[derive(Debug, Clone, Deserialize, Serialize)]
pub struct Config {
    pub listeners: Vec<ListenerConfig>,
    pub pools: HashMap<ServiceId, PoolConfig>,
    pub health_check: HealthCheckConfig,
    pub limits: LimitsConfig,
}

#[derive(Debug, Clone, Deserialize, Serialize)]
pub struct ListenerConfig {
    pub name: String,
    pub listen_addr: String,  // Parsed to SocketAddr during validation
    pub routing: RoutingConfig,
    pub max_connections: Option<usize>,
}

#[derive(Debug, Clone, Deserialize, Serialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum RoutingConfig {
    PortBased {
        service: String,  // ServiceId
    },
    SniBased {
        rules: HashMap<String, String>,  // hostname -> ServiceId
        default: Option<String>,  // Default ServiceId
    },
}

#[derive(Debug, Clone, Deserialize, Serialize)]
pub struct PoolConfig {
    pub strategy: LoadBalancerStrategy,
    pub backends: Vec<String>,  // Parsed to BackendAddr during validation
}

#[derive(Debug, Clone, Copy, Deserialize, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum LoadBalancerStrategy {
    RoundRobin,
    LeastConnections,
}

#[derive(Debug, Clone, Deserialize, Serialize)]
pub struct HealthCheckConfig {
    pub interval_ms: u64,
    pub failure_threshold: usize,
    pub recovery_threshold: usize,
    pub dial_timeout_ms: u64,
}

#[derive(Debug, Clone, Deserialize, Serialize)]
pub struct LimitsConfig {
    pub max_connections_global: usize,
    pub idle_timeout_ms: u64,
    pub rate_limiting: RateLimitConfig,
}
```

**Example Configuration**:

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
      default: service-1-pool

pools:
  service-1-pool:
    strategy: round_robin
    backends:
      - "127.0.0.1:10001"
      - "127.0.0.1:10002"
  
  service-2-pool:
    strategy: least_connections
    backends:
      - "127.0.0.1:20001"
      - "127.0.0.1:20002"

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

---

#### 2.9.2 Configuration Loader

**Public API**:

```rust
pub struct ConfigLoader {
    config_path: PathBuf,
    current: Arc<ArcSwap<ValidatedConfig>>,
}

pub struct ValidatedConfig {
    pub raw: Config,
    pub listeners: Vec<ValidatedListener>,
    pub pools: HashMap<ServiceId, ValidatedPool>,
}

pub struct ValidatedListener {
    pub config: ListenerConfig,
    pub addr: SocketAddr,  // Pre-parsed
    pub router: Arc<dyn Router>,  // Pre-built
}

pub struct ValidatedPool {
    pub config: PoolConfig,
    pub backends: Vec<BackendAddr>,  // Pre-parsed
    pub load_balancer: Arc<dyn LoadBalancer>,  // Pre-built
}

impl ConfigLoader {
    pub fn new(config_path: PathBuf) -> Result<Self, ConfigError>;
    
    pub fn load_initial() -> Result<ValidatedConfig, ConfigError>;
    
    pub fn get_current(&self) -> Arc<ValidatedConfig>;
    
    pub async fn watch_and_reload(self) -> Result<(), ConfigError>;
}
```

**Internal Implementation**:

```rust
impl ConfigLoader {
    pub fn new(config_path: PathBuf) -> Result<Self, ConfigError> {
        let initial_config = Self::load_and_validate(&config_path)?;
        
        Ok(Self {
            config_path,
            current: Arc::new(ArcSwap::new(Arc::new(initial_config))),
        })
    }
    
    fn load_and_validate(path: &Path) -> Result<ValidatedConfig, ConfigError> {
        // Phase 1: Parse YAML
        let content = std::fs::read_to_string(path)
            .map_err(|e| ConfigError::IoError(e))?;
        
        let config: Config = serde_yaml::from_str(&content)
            .map_err(|e| ConfigError::ParseError(e))?;
        
        // Phase 2: Validate
        Self::validate(&config)?;
        
        // Phase 3: Build validated structures
        let validated = Self::build_validated(config)?;
        
        Ok(validated)
    }
    
    fn validate(config: &Config) -> Result<(), ConfigError> {
        // Rule 1: All listeners must reference existing pools
        for listener in &config.listeners {
            let service_ids = match &listener.routing {
                RoutingConfig::PortBased { service } => vec![service],
                RoutingConfig::SniBased { rules, default } => {
                    let mut ids: Vec<_> = rules.values().collect();
                    if let Some(def) = default {
                        ids.push(def);
                    }
                    ids
                }
            };
            
            for service_id in service_ids {
                if !config.pools.contains_key(&ServiceId(service_id.clone())) {
                    return Err(ConfigError::UnknownPool(service_id.clone()));
                }
            }
        }
        
        // Rule 2: All pool backends must be valid socket addresses
        for (pool_name, pool) in &config.pools {
            if pool.backends.is_empty() {
                return Err(ConfigError::EmptyPool(pool_name.clone()));
            }
            
            for backend in &pool.backends {
                backend.parse::<SocketAddr>()
                    .map_err(|e| ConfigError::InvalidBackendAddress {
                        pool: pool_name.clone(),
                        backend: backend.clone(),
                        error: e,
                    })?;
            }
        }
        
        // Rule 3: No duplicate listener addresses
        let mut seen_addrs = HashSet::new();
        for listener in &config.listeners {
            let addr: SocketAddr = listener.listen_addr.parse()
                .map_err(|e| ConfigError::InvalidListenAddress {
                    listener: listener.name.clone(),
                    address: listener.listen_addr.clone(),
                    error: e,
                })?;
            
            if !seen_addrs.insert(addr) {
                return Err(ConfigError::DuplicateListenAddress(addr));
            }
        }
        
        // Rule 4: Health check parameters are sane
        if config.health_check.failure_threshold == 0 {
            return Err(ConfigError::InvalidHealthCheck(
                "failure_threshold must be > 0".to_string()
            ));
        }
        if config.health_check.recovery_threshold == 0 {
            return Err(ConfigError::InvalidHealthCheck(
                "recovery_threshold must be > 0".to_string()
            ));
        }
        if config.health_check.dial_timeout_ms == 0 {
            return Err(ConfigError::InvalidHealthCheck(
                "dial_timeout_ms must be > 0".to_string()
            ));
        }
        if config.health_check.dial_timeout_ms >= config.health_check.interval_ms {
            return Err(ConfigError::InvalidHealthCheck(
                "dial_timeout_ms must be < interval_ms".to_string()
            ));
        }
        
        // Rule 5: Limits are reasonable
        if config.limits.max_connections_global == 0 {
            return Err(ConfigError::InvalidLimit(
                "max_connections_global must be > 0".to_string()
            ));
        }
        
        Ok(())
    }
    
    fn build_validated(config: Config) -> Result<ValidatedConfig, ConfigError> {
        // Build validated pools
        let mut validated_pools = HashMap::new();
        for (service_id, pool_config) in &config.pools {
            let backends: Vec<BackendAddr> = pool_config.backends.iter()
                .map(|s| {
                    let addr: SocketAddr = s.parse().unwrap();  // Already validated
                    BackendAddr {
                        host: addr.ip().to_string(),
                        port: addr.port(),
                    }
                })
                .collect();
            
            let load_balancer: Arc<dyn LoadBalancer> = match pool_config.strategy {
                LoadBalancerStrategy::RoundRobin => {
                    Arc::new(RoundRobinBalancer::new())
                }
                LoadBalancerStrategy::LeastConnections => {
                    Arc::new(LeastConnectionsBalancer::new())
                }
            };
            
            validated_pools.insert(service_id.clone(), ValidatedPool {
                config: pool_config.clone(),
                backends,
                load_balancer,
            });
        }
        
        // Build validated listeners
        let mut validated_listeners = Vec::new();
        for listener_config in &config.listeners {
            let addr: SocketAddr = listener_config.listen_addr.parse().unwrap();  // Already validated
            
            let router: Arc<dyn Router> = match &listener_config.routing {
                RoutingConfig::PortBased { service } => {
                    Arc::new(PortBasedRouter::new(ServiceId(service.clone())))
                }
                RoutingConfig::SniBased { rules, default } => {
                    let rules_map: HashMap<String, ServiceId> = rules.iter()
                        .map(|(k, v)| (k.clone(), ServiceId(v.clone())))
                        .collect();
                    let default_service = default.as_ref().map(|s| ServiceId(s.clone()));
                    Arc::new(SniBasedRouter::new(rules_map, default_service))
                }
            };
            
            validated_listeners.push(ValidatedListener {
                config: listener_config.clone(),
                addr,
                router,
            });
        }
        
        Ok(ValidatedConfig {
            raw: config,
            listeners: validated_listeners,
            pools: validated_pools,
        })
    }
    
    pub fn get_current(&self) -> Arc<ValidatedConfig> {
        self.current.load_full()
    }
    
    pub async fn watch_and_reload(self) -> Result<(), ConfigError> {
        use notify::{Watcher, RecursiveMode, Event};
        use tokio::sync::mpsc;
        
        let (tx, mut rx) = mpsc::channel(10);
        
        // Spawn file watcher on blocking thread pool
        let config_path = self.config_path.clone();
        let mut watcher = notify::recommended_watcher(move |res: Result<Event, _>| {
            if let Ok(event) = res {
                if event.kind.is_modify() {
                    let _ = tx.blocking_send(());
                }
            }
        })?;
        
        watcher.watch(&self.config_path, RecursiveMode::NonRecursive)?;
        
        tracing::info!(path = ?self.config_path, "Watching config file for changes");
        
        while let Some(()) = rx.recv().await {
            tracing::info!("Config file changed, reloading...");
            
            match Self::load_and_validate(&self.config_path) {
                Ok(new_config) => {
                    let old_config = self.current.load_full();
                    self.current.store(Arc::new(new_config));
                    
                    tracing::info!("Configuration reloaded successfully");
                    
                    // Log what changed
                    self.log_config_diff(&old_config, &self.current.load_full());
                }
                Err(e) => {
                    tracing::error!(error = %e, "Failed to reload config, keeping old config");
                    // Keep running with old config
                }
            }
        }
        
        Ok(())
    }
    
    fn log_config_diff(&self, old: &ValidatedConfig, new: &ValidatedConfig) {
        // Compare and log differences (for observability)
        
        // Listeners added/removed/changed
        let old_listener_names: HashSet<_> = old.listeners.iter()
            .map(|l| &l.config.name)
            .collect();
        let new_listener_names: HashSet<_> = new.listeners.iter()
            .map(|l| &l.config.name)
            .collect();
        
        for added in new_listener_names.difference(&old_listener_names) {
            tracing::info!(listener = %added, "Listener added");
        }
        for removed in old_listener_names.difference(&new_listener_names) {
            tracing::info!(listener = %removed, "Listener removed (will stop after active connections drain)");
        }
        
        // Backends added/removed per pool
        for (service_id, new_pool) in &new.pools {
            if let Some(old_pool) = old.pools.get(service_id) {
                let old_backends: HashSet<_> = old_pool.backends.iter().collect();
                let new_backends: HashSet<_> = new_pool.backends.iter().collect();
                
                for added in new_backends.difference(&old_backends) {
                    tracing::info!(service = %service_id, backend = %added, "Backend added to pool");
                }
                for removed in old_backends.difference(&new_backends) {
                    tracing::info!(service = %service_id, backend = %removed, "Backend removed from pool");
                }
            } else {
                tracing::info!(service = %service_id, "Service pool added");
            }
        }
    }
}
```

**Hot Reload Workflow**:

```mermaid
sequenceDiagram
    participant FileSystem
    participant Watcher
    participant Loader
    participant ArcSwap
    participant Listeners
    participant Connections
    
    FileSystem->>Watcher: File modified event
    Watcher->>Loader: Notify change
    Loader->>Loader: Read file
    Loader->>Loader: Parse YAML
    Loader->>Loader: Validate config
    alt Validation succeeds
        Loader->>Loader: Build validated structures
        Loader->>ArcSwap: Store new config
        Note over ArcSwap: Atomic pointer swap
        Listeners->>ArcSwap: Load current config (new connections)
        Connections->>ArcSwap: Keep using old config (existing connections)
        Loader->>Loader: Log diff
    else Validation fails
        Loader->>Loader: Log error
        Note over ArcSwap: Keep old config
    end
```

**Why ArcSwap?**
- Provides atomic pointer swapping with Arc
- Readers (connection handlers, listeners) always get a consistent config snapshot
- No locks needed for reads (lock-free for hot path)
- Writers (config loader) swap in new pointer atomically
- Old config kept alive by Arc until all references dropped

**Configuration Versioning**:

We can add a version field to track config generations:

```rust
pub struct ValidatedConfig {
    pub version: u64,  // Incremented on each reload
    pub loaded_at: SystemTime,
    pub raw: Config,
    // ... other fields
}
```

This helps with debugging: "Why is connection using old backend? Check version in logs."

**Edge Cases & Behavior**:
- Config file deleted: Error logged, keep old config running
- Config file becomes invalid mid-edit: Validation fails, keep old config
- Rapid config changes: Only last successful config is used
- Config change during connection surge: New connections use new config immediately, no disruption
- Listener address changed: Old listener keeps running (can't rebind), new listener spawned (or error if port conflict)

**Dry-Run Validation**:

For CI/CD integration:

```rust
impl ConfigLoader {
    pub fn validate_file(path: &Path) -> Result<(), ConfigError> {
        Self::load_and_validate(path)?;
        Ok(())
    }
}

// In main.rs
if args.check {
    match ConfigLoader::validate_file(&args.config) {
        Ok(()) => {
            println!("✓ Configuration is valid");
            std::process::exit(0);
        }
        Err(e) => {
            eprintln!("✗ Configuration error: {}", e);
            std::process::exit(1);
        }
    }
}
```

Usage:
```bash
./traffic-gateway --check --config gateway.yaml
```

This allows configuration validation in deployment pipelines before actually restarting the gateway.



---

## 3. Data Structures & Types

This section documents the core data types and their ownership/lifetime semantics.

### 3.1 Core Type Definitions

```rust
// === Identity Types ===

/// Unique identifier for a backend service pool
#[derive(Debug, Clone, PartialEq, Eq, Hash, Serialize, Deserialize)]
pub struct ServiceId(String);

impl ServiceId {
    pub fn as_ref(&self) -> &str {
        &self.0
    }
}

impl Display for ServiceId {
    fn fmt(&self, f: &mut Formatter) -> fmt::Result {
        write!(f, "{}", self.0)
    }
}

/// Address of a backend server
#[derive(Debug, Clone, PartialEq, Eq, Hash)]
pub struct BackendAddr {
    pub host: String,
    pub port: u16,
}

impl Display for BackendAddr {
    fn fmt(&self, f: &mut Formatter) -> fmt::Result {
        write!(f, "{}:{}", self.host, self.port)
    }
}

/// Unique identifier for a connection (for logging/tracing)
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct ConnectionId(u64);

impl ConnectionId {
    pub fn new() -> Self {
        static COUNTER: AtomicU64 = AtomicU64::new(0);
        Self(COUNTER.fetch_add(1, Ordering::Relaxed))
    }
}

// === Health State ===

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum HealthStatus {
    Healthy = 0,
    Unhealthy = 1,
}

impl From<u8> for HealthStatus {
    fn from(value: u8) -> Self {
        match value {
            0 => HealthStatus::Healthy,
            _ => HealthStatus::Unhealthy,
        }
    }
}

// === Error Types ===

#[derive(Debug, thiserror::Error)]
pub enum ConnectionError {
    #[error("No service found for connection")]
    NoServiceFound,
    
    #[error("No healthy backends available")]
    NoHealthyBackends,
    
    #[error("All backends failed: {0}")]
    AllBackendsFailed(#[source] DialError),
    
    #[error("Connection idle timeout")]
    IdleTimeout,
    
    #[error("I/O error: {0}")]
    IoError(#[from] std::io::Error),
}

#[derive(Debug, thiserror::Error)]
pub enum DialError {
    #[error("Invalid backend address: {0}")]
    InvalidAddress(#[source] AddrParseError),
    
    #[error("Connection timeout")]
    Timeout,
    
    #[error("Connection failed: {0}")]
    ConnectionFailed(#[source] std::io::Error),
    
    #[error("Socket configuration error: {0}")]
    SocketConfigError(#[source] std::io::Error),
}

#[derive(Debug, thiserror::Error)]
pub enum ConfigError {
    #[error("I/O error: {0}")]
    IoError(#[from] std::io::Error),
    
    #[error("Parse error: {0}")]
    ParseError(#[from] serde_yaml::Error),
    
    #[error("Unknown pool: {0}")]
    UnknownPool(String),
    
    #[error("Empty pool: {0}")]
    EmptyPool(ServiceId),
    
    #[error("Invalid backend address in pool {pool}: {backend} - {error}")]
    InvalidBackendAddress {
        pool: ServiceId,
        backend: String,
        error: AddrParseError,
    },
    
    #[error("Invalid listen address for listener {listener}: {address} - {error}")]
    InvalidListenAddress {
        listener: String,
        address: String,
        error: AddrParseError,
    },
    
    #[error("Duplicate listen address: {0}")]
    DuplicateListenAddress(SocketAddr),
    
    #[error("Invalid health check configuration: {0}")]
    InvalidHealthCheck(String),
    
    #[error("Invalid limit configuration: {0}")]
    InvalidLimit(String),
    
    #[error("File watcher error: {0}")]
    WatcherError(#[from] notify::Error),
}
```

### 3.2 Shared State Ownership Model

```rust
/// Global shared state across all components
pub struct Gateway {
    /// Current configuration snapshot (immutable Arc, swapped atomically)
    config: Arc<ArcSwap<ValidatedConfig>>,
    
    /// Health state registry (concurrent map with atomic counters)
    backend_registry: Arc<BackendRegistry>,
    
    /// Rate limiter (concurrent map with time windows)
    rate_limiter: Arc<RateLimiter>,
    
    /// Global connection limit semaphore
    global_semaphore: Arc<Semaphore>,
    
    /// Metrics registry (thread-safe counters)
    metrics: Arc<Metrics>,
    
    /// Graceful shutdown signal
    shutdown: CancellationToken,
}
```

**Ownership Rules**:

1. **Config**: Immutable after validation, wrapped in Arc, swapped atomically via ArcSwap
   - Readers (listeners, connection handlers) hold Arc to a snapshot
   - Writer (config loader) creates new Arc and swaps pointer
   - Old snapshots kept alive until all readers drop their Arc

2. **Backend Registry**: Shared mutable state, synchronized via DashMap + AtomicU8
   - Health checker tasks write (report_success/report_failure)
   - Load balancers read (is_healthy)
   - No locks on hot path due to atomics

3. **Rate Limiter**: Shared mutable state, synchronized via RwLock<HashMap>
   - Listener tasks read/write (check_and_increment)
   - Cleanup task writes (remove old entries)
   - Contention minimal due to per-IP isolation

4. **Semaphores**: Permit-based backpressure, cloned Arc provides shared counter
   - Listeners acquire permits before spawning connection tasks
   - Permits auto-released when dropped (RAII)

5. **Metrics**: Lock-free atomic counters (via metrics crate)
   - All components write (increment counters)
   - Prometheus exporter reads (scrape endpoint)

### 3.3 Memory Layout Considerations

**Per-Connection Memory**:
```
ConnectionHandler task:
  - TcpStream (client): ~80 bytes (kernel buffer pointers)
  - TcpStream (backend): ~80 bytes
  - Task stack: ~2 KB (tokio default)
  - Tracing span: ~100 bytes
  - Total: ~2.5 KB per connection
  
For 5000 connections: ~12.5 MB
```

**Shared State Memory**:
```
Config snapshot: ~10 KB (typical)
Backend Registry: ~100 bytes per backend
Rate Limiter: ~200 bytes per tracked IP
Load Balancer counters: ~100 bytes per backend
Metrics: ~50 KB (thousands of counters)

For 100 backends, 10,000 tracked IPs: ~2.5 MB
```

**Total Memory Estimate**: ~15-20 MB for 5000 concurrent connections + overhead

**Why these structures?**
- DashMap: Sharded lock-free HashMap, excellent concurrent read/write performance
- Arc: Cheap to clone (just incrementing atomic counter), no data copying
- ArcSwap: Lock-free atomic pointer swapping, readers never block
- AtomicU8/AtomicUsize: Smallest atomic types for the data, cache-friendly

---

## 4. Concurrency Model & Synchronization

### 4.1 Task Structure

```
Gateway Process
│
├─ Main Task
│  └─ Spawns and coordinates all other tasks
│
├─ Config Watcher Task (1x)
│  └─ Watches file, reloads on change
│
├─ Listener Tasks (N = number of listeners)
│  ├─ Listener 1: Accept loop for port 9001
│  ├─ Listener 2: Accept loop for port 443
│  └─ ...
│
├─ Health Checker Tasks (M = number of pools)
│  ├─ Pool 1: Periodic checks for all backends in pool
│  ├─ Pool 2: ...
│  └─ ...
│
├─ Connection Handler Tasks (K = active connections, dynamic)
│  ├─ Connection 1: Client<->Backend splice
│  ├─ Connection 2: Client<->Backend splice
│  ├─ ... (potentially thousands)
│  └─ ...
│
└─ Metrics/Admin Server Task (1x)
   └─ Axum HTTP server for /metrics and /dashboard
```

**Total Task Count**:
- Fixed: 1 (main) + 1 (config) + N (listeners) + M (health checkers) + 1 (metrics) = 4-10 typically
- Dynamic: K (connections) = 0-10,000+

### 4.2 Synchronization Primitives

| Primitive | Used For | Contention | Alternatives Considered |
|-----------|----------|------------|-------------------------|
| `Arc<ArcSwap<T>>` | Config hot-reload | None (lock-free) | `Arc<RwLock<T>>` (slower reads) |
| `Arc<DashMap<K,V>>` | Backend Registry, Load balancer counters | Low (sharded) | `RwLock<HashMap>` (higher contention) |
| `Arc<RwLock<HashMap>>` | Rate limiter | Medium (per-IP) | `DashMap` (overkill for this use case) |
| `Arc<Semaphore>` | Connection limits | Medium (acquire/release) | Channel-based (more complex) |
| `AtomicU8`, `AtomicUsize` | Health status, Counters | None (lock-free) | Mutex (unnecessary overhead) |
| `CancellationToken` | Graceful shutdown | None (signal-based) | mpsc channel (more boilerplate) |

### 4.3 Lock-Free Hot Path

**Hot Path**: Listener accept → Route → Pick backend → Dial → Splice

Operations on this path:
1. ✅ Load config snapshot (Arc::clone, atomic inc)
2. ✅ Check rate limit (RwLock read, typically uncontended)
3. ✅ Acquire semaphore permit (atomic decrement)
4. ✅ Call Router::resolve (immutable data, no locks)
5. ✅ Call LoadBalancer::pick (atomic loads for health/counters)
6. ✅ TCP dial (kernel operation, no locks)
7. ✅ Splice bytes (tokio I/O, no locks)
8. ✅ Update metrics (atomic increments)

**No blocking locks on the hot path!** All synchronization uses atomics or lock-free structures.

### 4.4 Contention Analysis

**Potential Contention Points**:

1. **Rate Limiter RwLock**:
   - Contention: Multiple connections from same IP acquiring write lock simultaneously
   - Impact: Minimal — per-IP contention only, not global
   - Mitigation: Could shard by IP if needed, but unlikely bottleneck

2. **Semaphore Acquire**:
   - Contention: All listeners contending for global permit counter
   - Impact: Low — atomic operations are fast
   - Mitigation: Already optimal (lock-free)

3. **DashMap Shard Locks**:
   - Contention: Multiple tasks accessing different backends (rare) or same backend (possible for health updates)
   - Impact: Very low — DashMap distributes load across 16+ shards
   - Mitigation: None needed

4. **TCP Accept**:
   - Contention: One listener per port, no contention
   - Impact: None
   - Mitigation: N/A

**Benchmark Expectations**:
- 10,000 connections/sec throughput on modest hardware (4-core CPU)
- Latency: P50 < 1ms, P99 < 10ms (routing + dial + setup, not including backend processing)
- CPU: 20-30% per core at 10k conn/s (mostly spent in tokio I/O, not our code)

### 4.5 Async Runtime Configuration

```rust
fn main() -> Result<()> {
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(num_cpus::get())  // One thread per CPU core
        .thread_name("gateway-worker")
        .enable_all()  // Enable both I/O and time drivers
        .build()?;
    
    runtime.block_on(async {
        run_gateway().await
    })
}
```

**Why multi-threaded runtime?**
- Tokio work-stealing scheduler distributes tasks across all cores
- Connection handlers are independent, parallelize naturally
- Blocking operations (file I/O, DNS) don't stall other tasks

**Thread Pool Size**:
- Default: One thread per CPU core
- Configurable: Allow override via environment variable if needed for tuning



---

## 5. Connection Lifecycle

This section provides a complete end-to-end walkthrough of a connection's lifecycle through the gateway.

### 5.1 Lifecycle Phases

```mermaid
stateDiagram-v2
    [*] --> Pending: Client connects
    Pending --> RateLimited: Check rate limit
    RateLimited --> Rejected: Over limit
    RateLimited --> Admitted: Under limit
    Admitted --> Routing: Acquire permits
    Routing --> Rejected: No service found
    Routing --> LoadBalancing: Service resolved
    LoadBalancing --> Rejected: No healthy backends
    LoadBalancing --> Dialing: Backend selected
    Dialing --> Retrying: Dial failed (no bytes sent)
    Retrying --> Dialing: Try next backend
    Retrying --> Rejected: Max retries exceeded
    Dialing --> Splicing: Connected to backend
    Splicing --> Completed: Graceful close
    Splicing --> Failed: Error or timeout
    Rejected --> [*]
    Completed --> [*]
    Failed --> [*]
```

### 5.2 Detailed Step-by-Step Flow

**Phase 0: Pre-Accept**
```rust
// In Listener::run()
loop {
    // Block here until kernel has a connection ready
    let (stream, peer_addr) = tcp_listener.accept().await?;
    // Continue to Phase 1...
}
```

**Phase 1: Accept & Rate Limit** (0-1 ms typical)
```rust
// Step 1.1: Acquire global connection permit
let global_permit = global_semaphore.clone()
    .acquire_owned()
    .await
    .map_err(|_| "Shutdown signal received")?;

// Step 1.2: Acquire per-listener permit (if configured)
let listener_permit = if let Some(sem) = &listener_semaphore {
    Some(sem.clone().acquire_owned().await?)
} else {
    None
};

// Step 1.3: Check rate limit for this client IP
if !rate_limiter.check_and_increment(peer_addr.ip()).await {
    metrics.record_connection_rejected("rate_limit");
    // Permits automatically released via Drop
    continue;  // Drop connection
}

// Step 1.4: Generate connection ID
let conn_id = ConnectionId::new();

// Step 1.5: Spawn connection handler task
tokio::spawn(handle_connection(
    stream,
    peer_addr,
    conn_id,
    // ... Arc-cloned dependencies
    global_permit,  // Moved into task, held until connection closes
    listener_permit,
));
```

**Permits Lifetime**: Held from accept until connection task completes, providing backpressure.

**Phase 2: Routing** (0-100 μs typical, 1-5 ms if SNI parsing needed)
```rust
// In handle_connection()

// Step 2.1: Get local address (which port did client connect to?)
let local_addr = stream.local_addr()?;

// Step 2.2: Extract SNI if needed for this listener
let sni_hostname = if listener_config.routing.needs_sni() {
    // Peek at TLS ClientHello
    extract_sni(&mut stream).await?
} else {
    None
};

// Step 2.3: Call router to determine service
let service_id = router.resolve(local_addr.port(), sni_hostname.as_deref());

match service_id {
    Some(id) => {
        tracing::info!(service_id = %id, "Routed to service");
        // Continue to Phase 3
    }
    None => {
        tracing::warn!("No matching service found");
        metrics.record_connection_rejected("no_service");
        return Err(ConnectionError::NoServiceFound);
    }
}
```

**Routing Decision Tree**:
```
Port-Based Routing:
  lookup_port(local_port) -> ServiceId (O(1))

SNI-Based Routing:
  peek_stream() -> TLS bytes
  parse_client_hello() -> SNI hostname
  lookup_hostname(hostname) -> ServiceId (O(1) for exact, O(n) for wildcards)
  fallback_to_default() -> ServiceId (if no match)
```

**Phase 3: Load Balancing** (1-10 μs typical)
```rust
// Step 3.1: Get backend list for service
let backends = config.get_backends_for_service(&service_id)?;

// Step 3.2: Pick healthy backend
let backend = load_balancer.pick(&service_id, &backends, &backend_registry);

match backend {
    Some(addr) => {
        tracing::debug!(backend = %addr, "Selected backend");
        // Continue to Phase 4
    }
    None => {
        tracing::error!("No healthy backends available");
        metrics.record_connection_rejected("no_backends");
        return Err(ConnectionError::NoHealthyBackends);
    }
}
```

**Load Balancer Algorithms**:
```
Round-Robin:
  counter.fetch_add(1) -> index
  for i in 0..backends.len() {
      candidate = backends[(index + i) % backends.len()]
      if backend_registry.is_healthy(candidate) {
          return candidate
      }
  }
  return None

Least-Connections:
  min_count = MAX
  best = None
  for backend in backends {
      if !backend_registry.is_healthy(backend) { continue }
      count = connection_counts.get(backend)
      if count < min_count {
          min_count = count
          best = backend
      }
  }
  return best
```

**Phase 4: Backend Dialing** (1-50 ms typical, depends on backend latency)
```rust
// Step 4.1: Attempt to dial backend with timeout
let dial_result = tokio::time::timeout(
    Duration::from_millis(config.dial_timeout_ms),
    TcpStream::connect(backend.to_socket_addr()?)
).await;

match dial_result {
    Ok(Ok(backend_stream)) => {
        tracing::debug!("Connected to backend");
        // Continue to Phase 5
    }
    Ok(Err(e)) => {
        tracing::debug!(error = %e, "Backend connection failed");
        
        // Step 4.2: Report passive health failure
        backend_registry.report_failure(&backend);
        
        // Step 4.3: Retry with different backend?
        if attempts < max_retries {
            attempts += 1;
            // Go back to Phase 3 (pick different backend)
        } else {
            return Err(ConnectionError::AllBackendsFailed(e));
        }
    }
    Err(_timeout) => {
        tracing::debug!("Backend dial timeout");
        backend_registry.report_failure(&backend);
        // Retry logic same as above
    }
}
```

**Retry Decision Matrix**:

| Condition | Action | Reason |
|-----------|--------|--------|
| Dial failed, attempts < max_retries, bytes_sent = 0 | Retry with next backend | Safe to retry, no partial data |
| Dial failed, attempts >= max_retries | Reject connection | Exhausted retries, all backends failed |
| Dial succeeded but splice failed later, bytes_sent > 0 | Close connection, no retry | Cannot retry mid-stream |
| Dial succeeded | Proceed to splice | Happy path |

**Phase 5: Splicing** (Duration: entire connection lifetime, seconds to hours)
```rust
// Step 5.1: Notify load balancer (for connection counting)
load_balancer.on_connection_start(&backend);

// Step 5.2: Splice bytes bidirectionally
let splice_future = tokio::io::copy_bidirectional(&mut client_stream, &mut backend_stream);

// Step 5.3: Apply idle timeout
let result = tokio::time::timeout(
    Duration::from_millis(config.idle_timeout_ms),
    splice_future
).await;

// Step 5.4: Handle result
match result {
    Ok(Ok((client_to_backend, backend_to_client))) => {
        tracing::info!(
            bytes_c2b = client_to_backend,
            bytes_b2c = backend_to_client,
            "Connection closed gracefully"
        );
        
        metrics.record_bytes_transferred(client_to_backend + backend_to_client);
        metrics.record_connection_success(&service_id, &backend);
    }
    Ok(Err(io_error)) => {
        tracing::warn!(error = %io_error, "Splice I/O error");
        metrics.record_connection_failed("io_error");
    }
    Err(_timeout) => {
        tracing::debug!("Connection idle timeout");
        metrics.record_connection_failed("idle_timeout");
    }
}

// Step 5.5: Notify load balancer (decrement connection count)
load_balancer.on_connection_end(&backend);

// Step 5.6: Permits auto-released via Drop
// global_permit and listener_permit dropped here
```

**Splice Internal Behavior**:

`tokio::io::copy_bidirectional` spawns two concurrent futures:

```rust
// Conceptual implementation (actual tokio code is more optimized)
async fn copy_bidirectional(a: &mut TcpStream, b: &mut TcpStream) -> Result<(u64, u64)> {
    let a_to_b = copy_one_direction(a, b);  // Future 1
    let b_to_a = copy_one_direction(b, a);  // Future 2
    
    tokio::try_join!(a_to_b, b_to_a)
}

async fn copy_one_direction(read: &mut TcpStream, write: &mut TcpStream) -> Result<u64> {
    let mut buf = [0u8; 8192];
    let mut total = 0u64;
    
    loop {
        let n = read.read(&mut buf).await?;
        if n == 0 { break; }  // EOF
        
        write.write_all(&buf[..n]).await?;
        total += n as u64;
    }
    
    Ok(total)
}
```

**When does splice terminate?**
- Either side sends TCP FIN (graceful close) → other direction completes → both futures complete
- Either side sends TCP RST (abrupt close) → I/O error → both futures abort
- Idle timeout fires → both futures cancelled → streams dropped
- I/O error in either direction → both futures abort

**Phase 6: Cleanup** (Automatic via RAII)
```rust
// All cleanup happens via Drop implementations:
// - TcpStream::drop() closes sockets
// - SemaphorePermit::drop() releases permits
// - Arc::drop() decrements reference counts
// - Tracing span::drop() finalizes logs

// No explicit cleanup code needed!
```

### 5.3 Timing Breakdown (Typical)

| Phase | Typical Latency | Notes |
|-------|----------------|-------|
| Accept | 0 ms (async, kernel notification) | Blocked until kernel has connection |
| Rate limit check | 0.01 ms | HashMap lookup + atomic increment |
| Semaphore acquire | 0.001 ms | Atomic decrement (fast path) |
| Task spawn | 0.01 ms | Tokio task allocation |
| SNI extraction | 0-5 ms | Only if SNI routing enabled, peek + parse |
| Routing lookup | 0.001 ms | HashMap/direct lookup |
| Load balancer pick | 0.01 ms | Iterate backends + health checks |
| Backend dial | 1-50 ms | Network RTT + backend accept time |
| Splice setup | 0.01 ms | Setup buffers |
| **Total connection setup** | **1-55 ms** | **Mostly backend dial latency** |
| Splice duration | Seconds - Hours | Application-dependent |
| Cleanup | 0.01 ms | Drop implementations |

**Optimization Focus**: Backend dial is the longest phase. Health checking + connection pooling (future work) could reduce this.

### 5.4 Error Paths

**Quick Rejection Paths** (connection never proxied):
1. Rate limit exceeded → immediate drop, no backend contacted
2. Semaphore permits exhausted → block until available or timeout
3. No service found in routing → immediate drop
4. No healthy backends → immediate drop
5. All backends failed after retries → drop after retry attempts

**Mid-Connection Failures** (partial data may have been transferred):
1. Splice I/O error → close both streams, no retry
2. Idle timeout → close both streams, no retry
3. Backend closes unexpectedly → relay FIN to client, graceful close
4. Client closes unexpectedly → relay FIN to backend, graceful close

**Metrics for Each Path**:
- `connections_rejected_total{reason="rate_limit"}`
- `connections_rejected_total{reason="no_service"}`
- `connections_rejected_total{reason="no_backends"}`
- `connections_failed_total{reason="io_error"}`
- `connections_failed_total{reason="idle_timeout"}`
- `connections_success_total{service="...", backend="..."}`



---

## 6. Backend Lifecycle & Health Management

This section describes how backends transition through states and how the gateway responds.

### 6.1 Backend State Machine

```mermaid
stateDiagram-v2
    [*] --> Unknown: Backend added to config
    Unknown --> Healthy: First health check succeeds
    Unknown --> Unhealthy: First health check fails
    
    Healthy --> Healthy: Health check succeeds (reset failure count)
    Healthy --> Healthy: Passive success (connection succeeds)
    Healthy --> Unhealthy: consecutive_failures >= threshold
    
    Unhealthy --> Unhealthy: Health check fails (reset success count)
    Unhealthy --> Unhealthy: Passive failure (connection fails)
    Unhealthy --> Healthy: consecutive_successes >= threshold
    
    Healthy --> Removed: Config removes backend
    Unhealthy --> Removed: Config removes backend
    Removed --> [*]: Active connections drain
```

### 6.2 Health Check State Transitions

**Initial State**:
```rust
// When a backend is first seen (config load or reload)
HealthState {
    status: Healthy,  // Optimistic initial state
    consecutive_failures: 0,
    consecutive_successes: 0,
    last_check: now(),
}
```

**Why start as Healthy?**
- Optimistic: assume backends are healthy until proven otherwise
- Allows immediate traffic routing
- First active health check will quickly correct if backend is actually down

**Transition: Healthy → Unhealthy**:
```rust
// Triggered by: Health check failure OR passive connection failure

fn report_failure(backend: &BackendAddr) {
    let state = get_or_create_state(backend);
    
    state.consecutive_successes.store(0, Ordering::Release);  // Reset success streak
    let failures = state.consecutive_failures.fetch_add(1, Ordering::AcqRel) + 1;
    
    if failures >= config.failure_threshold {
        let old_status = state.status.swap(Unhealthy, Ordering::AcqRel);
        
        if old_status == Healthy {
            // Transition occurred
            tracing::warn!(
                backend = %backend,
                consecutive_failures = failures,
                "Backend marked unhealthy"
            );
            metrics.record_backend_unhealthy(backend);
        }
    }
}
```

**Failure Threshold Example**:
```
Threshold = 3

Check 1: Success → failures=0
Check 2: Success → failures=0
Check 3: Fail    → failures=1 (still Healthy)
Check 4: Fail    → failures=2 (still Healthy)
Check 5: Fail    → failures=3 (transition to Unhealthy) ← Threshold reached
```

**Why require consecutive failures?**
- Prevents flapping from transient network blips
- Single packet loss shouldn't mark backend down
- Configurable threshold allows tuning sensitivity

**Transition: Unhealthy → Healthy**:
```rust
// Triggered by: Health check success (active checks continue even when Unhealthy)

fn report_success(backend: &BackendAddr) {
    let state = get_or_create_state(backend);
    
    state.consecutive_failures.store(0, Ordering::Release);  // Reset failure streak
    let successes = state.consecutive_successes.fetch_add(1, Ordering::AcqRel) + 1;
    
    if successes >= config.recovery_threshold {
        let old_status = state.status.swap(Healthy, Ordering::AcqRel);
        
        if old_status == Unhealthy {
            // Transition occurred
            tracing::info!(
                backend = %backend,
                consecutive_successes = successes,
                "Backend recovered to healthy"
            );
            metrics.record_backend_healthy(backend);
        }
    }
}
```

**Recovery Threshold Example**:
```
Threshold = 2

Check 1: Fail    → successes=0 (Unhealthy)
Check 2: Success → successes=1 (still Unhealthy)
Check 3: Success → successes=2 (transition to Healthy) ← Threshold reached
Check 4: Success → successes continues incrementing (stays Healthy)
```

**Why recovery_threshold < failure_threshold typically?**
- Faster recovery promotes availability
- Once a backend proves it's back (2 successes), trust it
- Failures require more proof (3 failures) because false positives are worse than false negatives

**Typical Configuration**:
```yaml
health_check:
  failure_threshold: 3    # Require 3 failures to mark down
  recovery_threshold: 2   # Require 2 successes to mark up
```

### 6.3 Active Health Checking

**Health Checker Task per Pool**:
```rust
// Spawned once per backend pool at gateway startup
async fn health_check_loop(
    service_id: ServiceId,
    backends: Vec<BackendAddr>,
    registry: Arc<BackendRegistry>,
    config: HealthCheckConfig,
) {
    let mut interval = tokio::time::interval(Duration::from_millis(config.interval_ms));
    interval.set_missed_tick_behavior(MissedTickBehavior::Skip);
    
    loop {
        interval.tick().await;
        
        // Check all backends concurrently
        let check_futures = backends.iter().map(|backend| {
            check_single_backend(backend.clone(), &registry, &config)
        });
        
        futures::future::join_all(check_futures).await;
    }
}

async fn check_single_backend(
    backend: BackendAddr,
    registry: &BackendRegistry,
    config: &HealthCheckConfig,
) {
    let start = Instant::now();
    
    // Attempt TCP connection with timeout
    let result = tokio::time::timeout(
        Duration::from_millis(config.dial_timeout_ms),
        TcpStream::connect(backend.to_socket_addr())
    ).await;
    
    let duration = start.elapsed();
    
    match result {
        Ok(Ok(stream)) => {
            drop(stream);  // Close immediately, we just wanted to verify connectivity
            registry.report_success(&backend);
            
            tracing::trace!(
                backend = %backend,
                duration_ms = duration.as_millis(),
                "Health check passed"
            );
        }
        Ok(Err(e)) => {
            registry.report_failure(&backend);
            
            tracing::debug!(
                backend = %backend,
                error = %e,
                "Health check failed: connection error"
            );
        }
        Err(_) => {
            registry.report_failure(&backend);
            
            tracing::debug!(
                backend = %backend,
                timeout_ms = config.dial_timeout_ms,
                "Health check failed: timeout"
            );
        }
    }
}
```

**Active Check Interval Tuning**:

| Interval | Pros | Cons | Use Case |
|----------|------|------|----------|
| 1s | Fast failure detection | Higher backend load | Critical services, need fast failover |
| 2-5s | Balanced | Moderate backend load | General purpose (recommended) |
| 10s+ | Low backend overhead | Slow failure detection | Non-critical services, resource-constrained |

**Why check unhealthy backends?**
- They might recover! Need to detect recovery to bring them back into rotation
- No traffic is routed to them while unhealthy, so no harm in checking
- Alternative (stop checking when unhealthy) would require separate recovery mechanism

### 6.4 Passive Health Checking

**Reported from Connection Handlers**:
```rust
// In connection handler, during backend dial phase
match dialer.dial(&backend).await {
    Ok(stream) => {
        // Success - optionally report to Backend Registry
        // (Not strictly necessary since active checks will succeed too,
        //  but provides faster positive signal)
        backend_registry.report_success(&backend);
        
        // Proceed with connection
    }
    Err(e) => {
        // Failure - definitely report this
        backend_registry.report_failure(&backend);
        
        tracing::debug!(
            backend = %backend,
            error = %e,
            "Passive health check failure"
        );
        
        // Retry with different backend if possible
    }
}
```

**Why Passive Checks Matter**:

Scenario: Backend starts refusing connections (e.g., hit connection limit)
- Active check interval: 2000ms
- Without passive checks: New connections fail for up to 2 seconds until next active check
- With passive checks: First connection failure immediately marks backend down, subsequent connections route elsewhere

**Passive Check Limitations**:
- Only triggered when traffic is flowing
- Low-traffic services might not detect failures until next active check
- Cannot detect recovery (requires successful connection, but load balancer won't pick unhealthy backend)

**Hybrid Approach**:
- Active checks: Authoritative source of truth, periodic heartbeat
- Passive checks: Fast failure detection, complements active checks
- Together: Best of both worlds

### 6.5 Backend Configuration Changes

**Scenario: Backend Added via Config Reload**

```rust
// In config loader, after parsing new config
let new_backends = new_config.pools.get("service-1").backends;
let old_backends = old_config.pools.get("service-1").backends;

for backend in new_backends.difference(&old_backends) {
    tracing::info!(backend = %backend, "New backend added to pool");
    
    // Backend starts in Unknown/Healthy state (optimistic)
    // First health check will verify actual state
    // Immediately available for traffic
}
```

**Flow**:
1. Config reload detects new backend
2. Backend added to pool's backend list
3. Health checker begins checking it on next interval
4. Load balancer can pick it immediately (starts as Healthy)
5. First health check/connection determines actual state

**Scenario: Backend Removed via Config Reload**

```rust
for backend in old_backends.difference(&new_backends) {
    tracing::info!(backend = %backend, "Backend removed from pool");
    
    // Backend removed from pool's backend list
    // Load balancer will no longer pick it
    // Active connections to it continue until they close naturally
    // Health state remains in registry (harmless, just takes memory)
}
```

**Flow**:
1. Config reload detects backend removal
2. Backend removed from pool's backend list
3. Load balancer stops picking it for new connections
4. Health checker stops checking it (no longer in pool's backend list)
5. Active connections continue until they close naturally
6. Health state entry persists (minor memory leak, acceptable for hackathon)

**Grace Period for Backend Removal**:

We don't forcefully close active connections to a removed backend because:
- Could be in the middle of a transaction
- Layer 4 gateway can't know if safe to interrupt
- Graceful drain is safer

Alternative approach (future work):
```rust
// Track active connections per backend
connection_counts: Arc<DashMap<BackendAddr, AtomicUsize>>,

// On backend removal
while connection_counts.get(removed_backend).load() > 0 {
    tokio::time::sleep(Duration::from_secs(1)).await;
}
// Wait for active connections to drain before proceeding
```

### 6.6 Backend Pool Scenarios

**Scenario 1: All Backends Healthy** (Happy Path)
- Load balancer distributes traffic according to strategy
- All backends receive approximately equal traffic (Round-Robin) or proportional to capacity (Least-Connections)
- Active checks periodically verify health
- No passive failures reported

**Scenario 2: One Backend Fails**
1. Backend stops responding (e.g., process crashes)
2. Active health check times out → failure count increments
3. After 3 consecutive failures (threshold), backend marked Unhealthy
4. Load balancer stops routing new connections to it
5. Active connections to it eventually timeout (idle timeout)
6. Remaining healthy backends absorb the traffic
7. Health checker continues checking failed backend
8. Backend recovers (e.g., process restarted)
9. Health check succeeds → success count increments
10. After 2 consecutive successes (threshold), backend marked Healthy
11. Load balancer resumes routing connections to it

**Scenario 3: All Backends Fail** (Cascading Failure)
1. All backends in pool become Unhealthy
2. Load balancer's `pick()` method returns `None`
3. New connections immediately rejected with `NoHealthyBackends` error
4. Metrics record spike in connection rejections
5. Health checker continues attempting to reach backends
6. First backend to recover gets all traffic initially
7. As more backends recover, traffic redistributes

**Scenario 4: Flapping Backend** (Unstable)
```
Time 0s: Healthy
Time 2s: Check fails → failures=1 (still Healthy)
Time 4s: Check fails → failures=2 (still Healthy)
Time 6s: Check succeeds → failures=0, successes=1 (still Healthy)
Time 8s: Check fails → successes=0, failures=1 (still Healthy)
Time 10s: Check fails → failures=2 (still Healthy)
Time 12s: Check fails → failures=3 (transition to Unhealthy)

Result: Eventually marked Unhealthy due to consecutive threshold
```

**Why consecutive threshold handles flapping**:
- Prevents rapid state transitions
- Requires sustained failure to mark down
- Requires sustained success to mark up
- Avoids routing instability

### 6.7 Observability for Backend Health

**Metrics**:
```rust
// Current health state per backend
backend_health_status{service="...", backend="...", status="healthy|unhealthy"} = 1

// Health check results
health_check_total{service="...", backend="...", result="success|failure"} = counter
health_check_duration_seconds{service="...", backend="..."} = histogram

// State transitions
backend_transitions_total{service="...", backend="...", from="...", to="..."} = counter
```

**Logs**:
```rust
// State transitions (always logged at info/warn level)
INFO  backend="127.0.0.1:10001" consecutive_successes=2 "Backend recovered to healthy"
WARN  backend="127.0.0.1:10002" consecutive_failures=3 "Backend marked unhealthy"

// Individual health checks (logged at debug/trace level)
TRACE backend="127.0.0.1:10001" duration_ms=5 "Health check passed"
DEBUG backend="127.0.0.1:10002" error="connection refused" "Health check failed"
```

**Admin Dashboard**:
```rust
// GET /admin/backends
{
  "pools": {
    "service-1-pool": {
      "backends": [
        {
          "address": "127.0.0.1:10001",
          "status": "healthy",
          "consecutive_successes": 15,
          "consecutive_failures": 0,
          "last_check": "2024-01-15T10:30:25Z",
          "active_connections": 42
        },
        {
          "address": "127.0.0.1:10002",
          "status": "unhealthy",
          "consecutive_successes": 0,
          "consecutive_failures": 5,
          "last_check": "2024-01-15T10:30:26Z",
          "active_connections": 0
        }
      ]
    }
  }
}
```



---

## 7. Configuration Management

### 7.1 Config Reload Workflow

```mermaid
sequenceDiagram
    participant FS as File System
    participant Watcher as Config Watcher
    participant Loader as Config Loader
    participant ArcSwap as Config Snapshot
    participant L1 as Listener 1
    participant L2 as Listener 2
    participant C1 as Connection (old config)
    participant C2 as Connection (new config)
    
    Note over FS: User edits gateway.yaml
    FS->>Watcher: File modified event
    Watcher->>Loader: Trigger reload
    Loader->>Loader: Read file from disk
    Loader->>Loader: Parse YAML
    Loader->>Loader: Validate structure
    
    alt Validation succeeds
        Loader->>Loader: Build routers/balancers
        Loader->>ArcSwap: Atomic pointer swap
        Note over ArcSwap: New config installed
        
        L1->>ArcSwap: Get current config (new)
        L2->>ArcSwap: Get current config (new)
        C1->>ArcSwap: Still holds reference to old config
        C2->>ArcSwap: Get current config (new)
        
        Note over C1: Continues with old config
        Note over C2: Starts with new config
        Note over L1,L2: New connections use new config
        
        Loader->>Loader: Log config diff
    else Validation fails
        Loader->>Loader: Log error
        Note over ArcSwap: Old config remains active
        Note over L1,L2,C1: All continue with old config
    end
```

### 7.2 Configuration Validation Rules

**Rule 1: Referential Integrity**
```rust
// Every listener must reference an existing pool
for listener in config.listeners {
    let referenced_pools = listener.routing.get_pool_ids();
    for pool_id in referenced_pools {
        if !config.pools.contains_key(pool_id) {
            return Err(ConfigError::UnknownPool(pool_id));
        }
    }
}
```

**Rule 2: Pool Validity**
```rust
// Every pool must have at least one backend
// Every backend must be a valid socket address
for (pool_id, pool) in config.pools {
    if pool.backends.is_empty() {
        return Err(ConfigError::EmptyPool(pool_id));
    }
    
    for backend_str in pool.backends {
        let addr: SocketAddr = backend_str.parse()
            .map_err(|e| ConfigError::InvalidBackendAddress { pool_id, backend_str, error: e })?;
    }
}
```

**Rule 3: Listener Uniqueness**
```rust
// No two listeners can bind to the same address
let mut seen_addresses = HashSet::new();
for listener in config.listeners {
    let addr: SocketAddr = listener.listen_addr.parse()?;
    if !seen_addresses.insert(addr) {
        return Err(ConfigError::DuplicateListenAddress(addr));
    }
}
```

**Rule 4: Health Check Sanity**
```rust
// Timeout must be less than interval
if config.health_check.dial_timeout_ms >= config.health_check.interval_ms {
    return Err(ConfigError::InvalidHealthCheck(
        "dial_timeout_ms must be less than interval_ms"
    ));
}

// Thresholds must be positive
if config.health_check.failure_threshold == 0 || config.health_check.recovery_threshold == 0 {
    return Err(ConfigError::InvalidHealthCheck(
        "thresholds must be positive"
    ));
}
```

**Rule 5: Limit Sanity**
```rust
// Max connections must be positive
if config.limits.max_connections_global == 0 {
    return Err(ConfigError::InvalidLimit(
        "max_connections_global must be positive"
    ));
}

// Rate limiting parameters must be sane
if config.limits.rate_limiting.enabled {
    if config.limits.rate_limiting.max_conns_per_ip == 0 {
        return Err(ConfigError::InvalidLimit("rate limit must be positive"));
    }
    if config.limits.rate_limiting.window_ms == 0 {
        return Err(ConfigError::InvalidLimit("rate limit window must be positive"));
    }
}
```

### 7.3 Configuration Hot-Reload Semantics

**What changes immediately:**
- New listeners spawn (if address available)
- New pools become available for routing
- Backend lists update (load balancers pick from new list)
- Health check parameters (applied to next check cycle)
- Rate limiting parameters (applied to next check)

**What changes gradually:**
- Active connections continue with their original config snapshot
- Load balancers continue using their original strategy (connection's lifetime)
- Health state transitions based on old thresholds for in-flight checks

**What doesn't change without restart:**
- Removed listeners keep running (cannot unbind socket gracefully)
- Tokio runtime configuration
- Metrics endpoint port
- Logging configuration

**Config Snapshot Isolation**:
```rust
// In connection handler
async fn handle_connection(
    // Config snapshot captured at connection start
    config: Arc<ValidatedConfig>,
    // ...
) {
    // This connection uses `config` for its entire lifetime
    // Even if config is reloaded, this connection keeps its snapshot
    
    let service_id = config.router.resolve(...)?;
    let backends = config.pools.get(service_id).backends;
    let backend = config.load_balancer.pick(...)?;
    
    // All decisions based on consistent snapshot
}
```

**Why snapshot isolation?**
- Prevents mid-connection config inconsistencies
- Connection sees stable view of backends throughout its lifetime
- Simplifies reasoning about connection behavior
- No locks needed during connection handling

### 7.4 Configuration Diff Logging

**Added Listeners**:
```
INFO  listener="api-service" addr="0.0.0.0:8080" "Listener added"
```

**Removed Listeners**:
```
INFO  listener="old-service" addr="0.0.0.0:9090" "Listener removed (will drain active connections)"
```

**Added Backends**:
```
INFO  service="service-1-pool" backend="127.0.0.1:10003" "Backend added to pool"
```

**Removed Backends**:
```
INFO  service="service-1-pool" backend="127.0.0.1:10001" "Backend removed from pool"
```

**Strategy Changes**:
```
INFO  service="service-1-pool" old="round_robin" new="least_connections" "Load balancing strategy changed"
```

**Health Check Parameter Changes**:
```
INFO  old_interval_ms=2000 new_interval_ms=5000 "Health check interval changed"
```

### 7.5 Configuration File Resolution & Verification CLI

#### 7.5.1 Path Resolution Precedence
To ensure ease of deployment and programmatic execution without editing binary code, the gateway determines the configuration path on startup by querying the environment and filesystem in the following order:
1. **Command Line Argument**: Specified via `--config <path>`, `-C <path>`, or `--config=<path>`.
2. **Environment Variable**: Loaded from the `GATEWAY_CONFIG` variable.
3. **Local Directory Direct Fallback**: Searches for `./gateway.yaml` in the active working directory.
4. **Local Directory Nested Fallback**: Searches for `./config/gateway.yaml` in the active working directory.
5. **Compile-time Fallback**: Falls back to the build-time directory `env!("CARGO_MANIFEST_DIR")/config/gateway.yaml` for developer testing.

#### 7.5.2 Dry-Run Verification Command
To enable integration testing and CI/CD pipelines, the gateway supports validation checking without launching listeners.
- **Trigger**: Run with `--check` or `-c`.
- **Behavior**:
  - Resolves configuration via the standard resolution order.
  - Loads and executes all cross-reference validator checks (referential integrity, unique port bindings, positive thresholds).
  - Prints check status and exits immediately.
- **Exit Codes**:
  - `0` on successful check.
  - `1` on check failure (printing the exact parsing or validation error).

### 7.6 Configuration Best Practices

**Development Setup**:
```yaml
# Fast feedback, aggressive health checking
health_check:
  interval_ms: 1000
  failure_threshold: 2
  recovery_threshold: 1
  dial_timeout_ms: 500

limits:
  max_connections_global: 100
  idle_timeout_ms: 30000
```

**Production Setup**:
```yaml
# Conservative, stable
health_check:
  interval_ms: 5000
  failure_threshold: 3
  recovery_threshold: 2
  dial_timeout_ms: 2000

limits:
  max_connections_global: 10000
  idle_timeout_ms: 300000  # 5 minutes
```

**Load Testing Setup**:
```yaml
# Permissive limits, minimal health checking overhead
health_check:
  interval_ms: 10000
  failure_threshold: 5
  recovery_threshold: 2
  dial_timeout_ms: 1000

limits:
  max_connections_global: 50000
  idle_timeout_ms: 600000  # 10 minutes
  rate_limiting:
    enabled: false  # Disable for load tests
```

---

## 8. Failure Handling & Recovery

### 8.1 Failure Scenarios & Responses

| Failure | Detection Method | Response | Recovery |
|---------|-----------------|----------|----------|
| Backend refuses connection | Connection attempt returns ECONNREFUSED | Report passive failure, retry with next backend | Health check marks unhealthy after threshold |
| Backend times out on connect | Dial timeout expires | Report passive failure, retry with next backend | Health check marks unhealthy after threshold |
| Backend closes mid-connection | Splice returns EOF or RST | Close client connection gracefully, no retry | No state change (could be normal close) |
| Backend hangs mid-connection | Idle timeout expires | Close both connections | No immediate state change (active checks will detect if persistent) |
| All backends unhealthy | Load balancer returns None | Reject new connections immediately | First backend to recover accepts traffic |
| Config file invalid | Validation fails during reload | Keep old config running, log error | User fixes config, reload retries |
| Config file inaccessible | File read error | Keep old config running, log error | Wait for file to become accessible |
| Listener bind fails | Socket bind returns EADDRINUSE | Log error, skip listener | User resolves port conflict, restart gateway |
| Semaphore permits exhausted | All permits acquired | Block new connections until permit available | Connections close, permits released |
| Rate limit exceeded | Per-IP counter over threshold | Drop connection immediately | Wait for time window to pass |
| Health checker task panics | Panic caught by tokio | Pool appears unhealthy, reject connections | Restart health checker task (future work) |
| Connection handler panics | Panic caught by catch_unwind | Close connection, log panic | Other connections unaffected |
| Memory exhaustion | OOM killer or allocation failure | Process terminates | Restart process (external supervision) |
| File descriptor exhaustion | Accept returns EMFILE | Log error, sleep briefly, continue | Connections close, FDs freed |

### 8.2 Retry Logic

**When to Retry**:
```rust
fn should_retry(error: &DialError, bytes_transferred: u64, attempt: usize, max_attempts: usize) -> bool {
    // Never retry if we've already forwarded data (could duplicate data)
    if bytes_transferred > 0 {
        return false;
    }
    
    // Only retry connection-level failures, not validation errors
    let retryable = matches!(error,
        DialError::ConnectionFailed(_) |
        DialError::Timeout
    );
    
    // Respect max attempts
    retryable && attempt < max_attempts
}
```

**Retry Example Flow**:
```
Attempt 1: Pick backend A → Dial fails (ECONNREFUSED)
           Report passive failure for A
           bytes_transferred=0 → Safe to retry

Attempt 2: Pick backend B → Dial succeeds
           Splice begins → Transfer 1024 bytes
           Backend B crashes → Splice fails
           bytes_transferred=1024 → Cannot retry

Result: Connection closed, error reported to client
```

**Max Retries Configuration**:
```rust
pub struct RetryConfig {
    pub max_backend_dial_attempts: usize,  // Typical: 2 (try 2 different backends)
}
```

**Why limit retries to 2?**
- With 2 backends: Try both, then give up
- With 10 backends: Don't try all 10 (would take too long), fail faster
- If load balancer is working correctly, first picked backend should be healthy
- If first backend fails, second try catches transient issues
- If second also fails, likely systemic problem

### 8.3 Circuit Breaker (Future Work)

Currently not implemented, but worth considering for production:

```rust
pub struct CircuitBreaker {
    state: AtomicU8,  // 0=Closed, 1=Open, 2=HalfOpen
    failure_count: AtomicUsize,
    last_failure_time: AtomicU64,
    
    // Config
    failure_threshold: usize,  // Open circuit after N failures
    timeout_ms: u64,  // Try half-open after timeout
}
```

**Circuit States**:
- **Closed**: Normal operation, requests flow through
- **Open**: Too many failures, reject immediately (fail fast)
- **Half-Open**: After timeout, allow one request to test if backend recovered

**Why not implemented now?**
- Health checking provides similar functionality
- Additional complexity not justified for hackathon scope
- Can add later if needed

### 8.4 Graceful Shutdown

**Shutdown Workflow**:

```rust
#[tokio::main]
async fn main() -> Result<()> {
    // Setup signal handler
    let shutdown_signal = setup_signal_handler();
    
    // Start gateway
    let gateway_handle = tokio::spawn(run_gateway(shutdown_signal.clone()));
    
    // Wait for SIGTERM or SIGINT
    shutdown_signal.cancelled().await;
    
    tracing::info!("Shutdown signal received, draining connections...");
    
    // Phase 1: Stop accepting new connections (stop listeners)
    // Listeners exit their accept loops when shutdown_signal is triggered
    
    // Phase 2: Wait for in-flight connections to drain
    let drain_timeout = Duration::from_secs(30);
    tokio::select! {
        _ = gateway_handle => {
            tracing::info!("All connections drained gracefully");
        }
        _ = tokio::time::sleep(drain_timeout) => {
            tracing::warn!("Drain timeout exceeded, force shutdown");
        }
    }
    
    // Phase 3: Cleanup
    tracing::info!("Shutdown complete");
    Ok(())
}

fn setup_signal_handler() -> CancellationToken {
    let token = CancellationToken::new();
    let token_clone = token.clone();
    
    tokio::spawn(async move {
        tokio::signal::ctrl_c().await.ok();
        tracing::info!("Received SIGINT");
        token_clone.cancel();
    });
    
    // Unix-specific: SIGTERM
    #[cfg(unix)]
    {
        let token_clone = token.clone();
        tokio::spawn(async move {
            use tokio::signal::unix::{signal, SignalKind};
            let mut sigterm = signal(SignalKind::terminate()).unwrap();
            sigterm.recv().await;
            tracing::info!("Received SIGTERM");
            token_clone.cancel();
        });
    }
    
    token
}
```

**Listener Shutdown**:
```rust
async fn listener_loop(
    tcp_listener: TcpListener,
    shutdown: CancellationToken,
    // ...
) {
    loop {
        tokio::select! {
            accept_result = tcp_listener.accept() => {
                // Handle new connection
            }
            _ = shutdown.cancelled() => {
                tracing::info!("Listener shutting down");
                break;
            }
        }
    }
    
    // Listener exits, stops accepting new connections
    // Active connections continue in their tasks
}
```

**Connection Task Behavior During Shutdown**:
```rust
// Connection tasks don't actively check shutdown signal
// They run to completion naturally

async fn handle_connection(/* ... */) {
    // This connection will complete its splice operation
    // Then exit normally, releasing permits
}

// Why not interrupt connections?
// - Would leave clients with broken connections
// - Layer 4 gateway can't know if safe to interrupt
// - Better to let them complete gracefully
```

**Shutdown Phases Timeline**:
```
T+0s:   SIGTERM received
        Stop accepting new connections
        
T+0s-30s: Drain phase
          Active connections continue
          Permits gradually released
          
T+30s:  Drain timeout
        Force shutdown (if any connections still active)
        Process exits
```

**Why 30 second drain timeout?**
- Long enough for typical connections to complete
- Short enough to not delay deployments excessively
- Configurable via command-line argument

**Observability During Shutdown**:
```rust
// Metrics remain accessible during drain
// Last scrape captures final state

tracing::info!(
    active_connections = active_connection_count,
    elapsed_sec = shutdown_elapsed.as_secs(),
    "Draining connections"
);
```

### 8.5 Panic Recovery

**Per-Connection Panic Isolation**:
```rust
tokio::spawn(async move {
    let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        tokio::runtime::Handle::current().block_on(async {
            handle_connection(/* ... */).await
        })
    }));
    
    match result {
        Ok(Ok(())) => {
            // Connection completed successfully
        }
        Ok(Err(e)) => {
            tracing::error!(
                conn_id = ?conn_id,
                error = %e,
                "Connection handler error"
            );
            metrics.record_connection_failed("error");
        }
        Err(panic_err) => {
            tracing::error!(
                conn_id = ?conn_id,
                panic = ?panic_err,
                "Connection handler panicked (bug in gateway code!)"
            );
            metrics.record_panic();
            
            // Consider alerting or circuit-breaking if panics are frequent
        }
    }
    
    // Cleanup happens via Drop regardless of panic
});
```

**Why catch panics?**
- Rust panic in one task would terminate only that task, not the process
- But we wrap anyway for explicit logging and metrics
- Allows us to track panic frequency
- In production, frequent panics should trigger alerts

**What not to catch**:
- Panics in main task → let process crash, restart via supervisor
- Panics in critical infrastructure tasks (health checker, config watcher) → consider restarting task
- Double-panics (panic during panic handling) → unrecoverable, process will abort



---

## 9. Observability & Monitoring

### 9.1 Metrics

**Metrics Crate Integration**:
```rust
use metrics::{counter, gauge, histogram, describe_counter, describe_gauge, describe_histogram};

pub fn register_metrics() {
    // Connection metrics
    describe_counter!("connections_accepted_total", "Total connections accepted");
    describe_counter!("connections_rejected_total", "Total connections rejected");
    describe_counter!("connections_success_total", "Total successful connections");
    describe_counter!("connections_failed_total", "Total failed connections");
    describe_gauge!("connections_active", "Current active connections");
    
    // Traffic metrics
    describe_counter!("bytes_transferred_total", "Total bytes proxied");
    describe_histogram!("connection_duration_seconds", "Connection duration");
    
    // Backend metrics
    describe_gauge!("backend_health_status", "Backend health (1=healthy, 0=unhealthy)");
    describe_counter!("health_check_total", "Total health checks performed");
    describe_histogram!("health_check_duration_seconds", "Health check duration");
    describe_counter!("backend_dial_failures_total", "Backend connection failures");
    
    // Resource metrics
    describe_gauge!("semaphore_available_permits", "Available connection permits");
    describe_gauge!("rate_limiter_tracked_ips", "Number of IPs tracked by rate limiter");
    
    // Error metrics
    describe_counter!("panics_total", "Total panics caught");
}
```

**Recording Metrics in Components**:

```rust
// In Listener
counter!("connections_accepted_total", "listener" => listener_name).increment(1);
gauge!("connections_active").increment(1.0);

// In Connection Handler
let start = Instant::now();
// ... handle connection ...
histogram!("connection_duration_seconds").record(start.elapsed().as_secs_f64());
counter!("bytes_transferred_total").increment(total_bytes);

// In Health Checker
counter!(
    "health_check_total",
    "service" => service_id,
    "backend" => backend,
    "result" => "success"
).increment(1);

// In Load Balancer
gauge!(
    "backend_health_status",
    "service" => service_id,
    "backend" => backend,
).set(if healthy { 1.0 } else { 0.0 });
```

**Prometheus Exporter**:
```rust
use metrics_exporter_prometheus::PrometheusBuilder;

pub async fn start_metrics_server(port: u16) -> Result<()> {
    let builder = PrometheusBuilder::new();
    builder.install().expect("Failed to install Prometheus exporter");
    
    let app = axum::Router::new()
        .route("/metrics", axum::routing::get(metrics_handler));
    
    let addr = SocketAddr::from(([0, 0, 0, 0], port));
    tracing::info!("Metrics server listening on http://{}/metrics", addr);
    
    axum::Server::bind(&addr)
        .serve(app.into_make_service())
        .await?;
    
    Ok(())
}

async fn metrics_handler() -> String {
    metrics_exporter_prometheus::render()
}
```

**Example Prometheus Output**:
```
# HELP connections_accepted_total Total connections accepted
# TYPE connections_accepted_total counter
connections_accepted_total{listener="service-1"} 1523

# HELP connections_active Current active connections
# TYPE connections_active gauge
connections_active 42

# HELP backend_health_status Backend health (1=healthy, 0=unhealthy)
# TYPE backend_health_status gauge
backend_health_status{service="service-1-pool",backend="127.0.0.1:10001"} 1
backend_health_status{service="service-1-pool",backend="127.0.0.1:10002"} 0

# HELP connection_duration_seconds Connection duration
# TYPE connection_duration_seconds histogram
connection_duration_seconds_bucket{le="0.1"} 45
connection_duration_seconds_bucket{le="1.0"} 230
connection_duration_seconds_bucket{le="10.0"} 1200
connection_duration_seconds_bucket{le="+Inf"} 1523
connection_duration_seconds_sum 8543.2
connection_duration_seconds_count 1523
```

### 9.2 Structured Logging

**Tracing Subscriber Setup**:
```rust
use tracing_subscriber::{layer::SubscriberExt, util::SubscriberInitExt, EnvFilter};

pub fn init_tracing() {
    tracing_subscriber::registry()
        .with(EnvFilter::try_from_default_env()
            .unwrap_or_else(|_| EnvFilter::new("info")))
        .with(tracing_subscriber::fmt::layer()
            .json()  // Structured JSON output
            .with_target(true)
            .with_thread_ids(true)
            .with_file(true)
            .with_line_number(true))
        .init();
}
```

**Logging Throughout Connection Lifecycle**:
```rust
// Connection accepted
tracing::info!(
    conn_id = %conn_id,
    client_addr = %client_addr,
    listener = %listener_name,
    "Connection accepted"
);

// Routing decision
tracing::debug!(
    conn_id = %conn_id,
    service_id = %service_id,
    routing_type = "port_based",
    "Service resolved"
);

// Backend selected
tracing::debug!(
    conn_id = %conn_id,
    service_id = %service_id,
    backend = %backend,
    strategy = "round_robin",
    "Backend selected"
);

// Backend dial failure (with retry)
tracing::warn!(
    conn_id = %conn_id,
    backend = %backend,
    error = %error,
    attempt = attempt,
    "Backend dial failed, retrying"
);

// Connection closed
tracing::info!(
    conn_id = %conn_id,
    service_id = %service_id,
    backend = %backend,
    duration_ms = duration.as_millis(),
    bytes_c2b = client_to_backend_bytes,
    bytes_b2c = backend_to_client_bytes,
    "Connection closed"
);
```

**Example JSON Log Output**:
```json
{
  "timestamp": "2024-01-15T10:30:15.123Z",
  "level": "INFO",
  "target": "gateway::proxy::connection",
  "fields": {
    "message": "Connection accepted",
    "conn_id": "12345",
    "client_addr": "192.168.1.100:54321",
    "listener": "service-1"
  },
  "span": {
    "name": "connection",
    "conn_id": "12345"
  }
}

{
  "timestamp": "2024-01-15T10:30:15.156Z",
  "level": "DEBUG",
  "target": "gateway::proxy::connection",
  "fields": {
    "message": "Backend selected",
    "service_id": "service-1-pool",
    "backend": "127.0.0.1:10001",
    "strategy": "round_robin"
  },
  "span": {
    "name": "connection",
    "conn_id": "12345"
  }
}

{
  "timestamp": "2024-01-15T10:30:45.789Z",
  "level": "INFO",
  "target": "gateway::proxy::connection",
  "fields": {
    "message": "Connection closed",
    "duration_ms": 30633,
    "bytes_c2b": 15234,
    "bytes_b2c": 98234
  },
  "span": {
    "name": "connection",
    "conn_id": "12345"
  }
}
```

**Span Instrumentation**:
```rust
#[tracing::instrument(
    skip(stream, router, load_balancer),
    fields(
        conn_id = %conn_id,
        client_addr = %client_addr,
        service_id = tracing::field::Empty,
        backend = tracing::field::Empty,
    )
)]
async fn handle_connection(
    conn_id: ConnectionId,
    stream: TcpStream,
    client_addr: SocketAddr,
    router: Arc<dyn Router>,
    load_balancer: Arc<dyn LoadBalancer>,
    // ...
) -> Result<(), ConnectionError> {
    // Fields automatically included in all logs within this function
    
    // Update span fields as we go
    Span::current().record("service_id", &service_id.as_ref());
    Span::current().record("backend", &backend.to_string());
    
    // ...
}
```

**Why JSON logging?**
- Machine-parseable for log aggregation systems (ELK, Loki, CloudWatch)
- Structured fields enable filtering and querying
- Consistent format across all log entries
- Easy to add new fields without breaking parsers

**Log Levels**:
- `ERROR`: Something broke that shouldn't (panics, unexpected errors)
- `WARN`: Something concerning but handled (backend failures, config errors, retries)
- `INFO`: Important lifecycle events (connections accepted/closed, config reload, health transitions)
- `DEBUG`: Detailed flow information (routing decisions, backend selection)
- `TRACE`: Very verbose, typically disabled (individual health check results, byte counts)

### 9.3 Admin Dashboard

**HTML Dashboard Endpoint**:
```rust
// GET /dashboard
pub async fn dashboard_handler(
    State(state): State<Arc<Gateway>>,
) -> Html<String> {
    let config = state.config_loader.get_current();
    let health_states = state.backend_registry.get_all_states();
    
    let html = render_dashboard(&config, &health_states, &state.metrics);
    Html(html)
}

fn render_dashboard(
    config: &ValidatedConfig,
    health_states: &[(BackendAddr, HealthStatus)],
    metrics: &Metrics,
) -> String {
    format!(r#"
<!DOCTYPE html>
<html>
<head>
    <title>Traffic Gateway Dashboard</title>
    <style>
        body {{ font-family: monospace; margin: 20px; }}
        .healthy {{ color: green; }}
        .unhealthy {{ color: red; }}
        table {{ border-collapse: collapse; margin: 20px 0; }}
        th, td {{ border: 1px solid #ccc; padding: 8px; text-align: left; }}
        th {{ background-color: #f0f0f0; }}
    </style>
    <meta http-equiv="refresh" content="5">
</head>
<body>
    <h1>Traffic Gateway Dashboard</h1>
    <p>Last updated: {}</p>
    
    <h2>Global Statistics</h2>
    <table>
        <tr><th>Metric</th><th>Value</th></tr>
        <tr><td>Active Connections</td><td>{}</td></tr>
        <tr><td>Total Accepted</td><td>{}</td></tr>
        <tr><td>Total Rejected</td><td>{}</td></tr>
        <tr><td>Bytes Transferred</td><td>{} MB</td></tr>
    </table>
    
    <h2>Backend Health</h2>
    <table>
        <tr>
            <th>Service</th>
            <th>Backend</th>
            <th>Status</th>
            <th>Active Connections</th>
        </tr>
        {}
    </table>
    
    <h2>Listeners</h2>
    <table>
        <tr><th>Name</th><th>Address</th><th>Routing</th></tr>
        {}
    </table>
</body>
</html>
"#,
        chrono::Utc::now().to_rfc3339(),
        metrics.get_active_connections(),
        metrics.get_total_accepted(),
        metrics.get_total_rejected(),
        metrics.get_bytes_transferred() / 1_000_000,
        render_backend_rows(config, health_states, metrics),
        render_listener_rows(config),
    )
}
```

**Health Status JSON Endpoint**:
```rust
// GET /health
pub async fn health_handler(
    State(state): State<Arc<Gateway>>,
) -> Json<HealthResponse> {
    let health_states = state.backend_registry.get_all_states();
    
    let mut pools = HashMap::new();
    for (backend, status) in health_states {
        let pool_backends = pools.entry(backend.service_id.clone())
            .or_insert_with(Vec::new);
        pool_backends.push(BackendHealth {
            address: backend.to_string(),
            status: status,
        });
    }
    
    Json(HealthResponse { pools })
}

#[derive(Serialize)]
pub struct HealthResponse {
    pools: HashMap<ServiceId, Vec<BackendHealth>>,
}

#[derive(Serialize)]
pub struct BackendHealth {
    address: String,
    status: HealthStatus,
}
```

**Example JSON Response**:
```json
{
  "pools": {
    "service-1-pool": [
      {
        "address": "127.0.0.1:10001",
        "status": "healthy"
      },
      {
        "address": "127.0.0.1:10002",
        "status": "unhealthy"
      }
    ],
    "service-2-pool": [
      {
        "address": "127.0.0.1:20001",
        "status": "healthy"
      }
    ]
  }
}
```

### 9.4 Observability Queries

**Prometheus PromQL Examples**:

```promql
# Request rate per service
rate(connections_accepted_total[5m])

# Error rate
rate(connections_failed_total[5m]) / rate(connections_accepted_total[5m])

# Backend availability
avg(backend_health_status) by (service, backend)

# Connection duration P95
histogram_quantile(0.95, rate(connection_duration_seconds_bucket[5m]))

# Health check failure rate per backend
rate(health_check_total{result="failure"}[5m]) by (backend)

# Active connections over time
connections_active
```

**Alerting Rules**:
```yaml
groups:
  - name: gateway_alerts
    rules:
      - alert: HighErrorRate
        expr: rate(connections_failed_total[5m]) / rate(connections_accepted_total[5m]) > 0.05
        for: 2m
        annotations:
          summary: "High connection error rate (>5%)"
      
      - alert: AllBackendsDown
        expr: sum(backend_health_status{service="service-1-pool"}) == 0
        for: 1m
        annotations:
          summary: "All backends unhealthy in service-1-pool"
      
      - alert: HighConnectionLatency
        expr: histogram_quantile(0.95, rate(connection_duration_seconds_bucket[5m])) > 10
        for: 5m
        annotations:
          summary: "P95 connection duration >10s"
```

---

## 10. Performance Considerations

### 10.1 Throughput Expectations

**Hardware Assumptions** (for reference):
- 4-core CPU (modern x86_64)
- 8 GB RAM
- 1 Gbps network
- Linux kernel 5.10+

**Expected Performance**:
- **Connections/second**: 10,000+ new connections/sec
- **Concurrent connections**: 10,000+ simultaneous connections
- **Throughput**: Limited by network bandwidth, not CPU (can saturate 1 Gbps)
- **Latency overhead**: <1ms P50, <10ms P99 (routing + dial, not including backend processing)
- **Memory per connection**: ~2.5 KB
- **CPU per connection**: Minimal (mostly kernel I/O, not userspace CPU)

**Bottlenecks**:
1. **Network bandwidth**: Will saturate before CPU
2. **File descriptors**: System limit must be raised (`ulimit -n`)
3. **Backend dial latency**: Dominates connection setup time
4. **Port exhaustion**: Client port range limits outbound connections (61,000 ephemeral ports typically)

### 10.2 Memory Profile

**Fixed Overhead**:
- Binary size: ~5 MB
- Shared libraries: ~20 MB
- Tokio runtime: ~10 MB
- Config/health/metrics: ~5 MB
- **Total fixed**: ~40 MB

**Per-Connection Overhead**:
- Task stack: ~2 KB
- TcpStream structs: ~160 bytes
- Tracing context: ~100 bytes
- **Total per connection**: ~2.5 KB

**Scaling**:
- 1,000 connections: ~40 MB + 2.5 MB = 42.5 MB
- 10,000 connections: ~40 MB + 25 MB = 65 MB
- 50,000 connections: ~40 MB + 125 MB = 165 MB

### 10.3 CPU Profile

**Expected CPU Usage**:
- At idle (no traffic): <1%
- At 1,000 conn/s: ~10-15% per core
- At 10,000 conn/s: ~30-40% per core (well within capacity)

**Where CPU is spent**:
- 60%: Kernel (TCP processing, context switching)
- 20%: Tokio runtime (task scheduling, I/O polling)
- 10%: Our code (routing, health checks, metrics)
- 10%: Memory allocation/deallocation

**Optimization Opportunities** (if needed):
- Use `splice(2)` syscall for zero-copy on Linux (tokio already does this)
- Reduce tracing verbosity (debug/trace logs have overhead)
- Batch metrics updates (not critical for hackathon)
- Connection pooling to backends (avoids dial overhead)

### 10.4 Scalability Limits

**Theoretical Limits**:
- File descriptors: ~1 million (with `ulimit -n 1048576` and kernel tuning)
- Memory: ~2.5 GB for 1 million connections (impractical but technically possible)
- CPU: Scales linearly with cores (work-stealing scheduler)

**Practical Limits** (single instance):
- ~50,000 concurrent connections (comfortable)
- ~100,000 connections (pushing limits, need kernel tuning)
- Beyond that: Scale horizontally (multiple gateway instances)

**Kernel Tuning for High Connection Counts**:
```bash
# Increase file descriptor limit
ulimit -n 1048576

# Increase ephemeral port range (for outbound connections to backends)
sysctl -w net.ipv4.ip_local_port_range="10000 65000"

# Enable TCP fast open
sysctl -w net.ipv4.tcp_fastopen=3

# Increase connection backlog
sysctl -w net.core.somaxconn=4096

# Increase receive/send buffer sizes
sysctl -w net.core.rmem_max=16777216
sysctl -w net.core.wmem_max=16777216
```

### 10.5 Profiling & Benchmarking

**CPU Profiling**:
```bash
# Using cargo-flamegraph
cargo install flamegraph
cargo flamegraph --bin traffic-gateway

# Using perf
cargo build --release
perf record --call-graph=dwarf ./target/release/traffic-gateway
perf report
```

**Memory Profiling**:
```bash
# Using valgrind/massif
valgrind --tool=massif ./target/release/traffic-gateway
ms_print massif.out.*

# Using heaptrack
heaptrack ./target/release/traffic-gateway
heaptrack_gui heaptrack.traffic-gateway.*
```

**Load Testing**:
```bash
# Using wrk (HTTP)
wrk -t4 -c1000 -d30s http://localhost:9001/

# Using tcp-flood (raw TCP)
tcp-flood --connections 10000 --duration 60s localhost:9001

# Using vegeta (more sophisticated)
echo "GET http://localhost:9001/" | vegeta attack -duration=30s -rate=1000 | vegeta report
```

---

## 11. Testing Strategy

### 11.1 Unit Tests

**Component-Level Testing**:
```rust
#[cfg(test)]
mod tests {
    use super::*;
    
    #[test]
    fn test_round_robin_distribution() {
        let balancer = RoundRobinBalancer::new();
        let backends = vec![
            BackendAddr { host: "127.0.0.1".to_string(), port: 10001 },
            BackendAddr { host: "127.0.0.1".to_string(), port: 10002 },
            BackendAddr { host: "127.0.0.1".to_string(), port: 10003 },
        ];
        let service_id = ServiceId("test".to_string());
        let registry = Arc::new(BackendRegistry::new(HealthCheckConfig::default()));
        
        // All backends healthy by default
        let picks: Vec<_> = (0..6).map(|_| {
            balancer.pick(&service_id, &backends, &registry).unwrap()
        }).collect();
        
        // Should cycle through backends
        assert_eq!(picks[0], backends[0]);
        assert_eq!(picks[1], backends[1]);
        assert_eq!(picks[2], backends[2]);
        assert_eq!(picks[3], backends[0]);  // Wraps around
    }
    
    #[test]
    fn test_health_state_transitions() {
        let registry = BackendRegistry::new(HealthCheckConfig {
            interval_ms: 1000,
            failure_threshold: 3,
            recovery_threshold: 2,
            dial_timeout_ms: 500,
        });
        
        let backend = BackendAddr { host: "127.0.0.1".to_string(), port: 10001 };
        
        // Initially healthy
        assert!(registry.is_healthy(&backend));
        
        // Two failures - still healthy
        registry.report_failure(&backend);
        registry.report_failure(&backend);
        assert!(registry.is_healthy(&backend));
        
        // Third failure - transitions to unhealthy
        registry.report_failure(&backend);
        assert!(!registry.is_healthy(&backend));
        
        // One success - still unhealthy
        registry.report_success(&backend);
        assert!(!registry.is_healthy(&backend));
        
        // Second success - transitions to healthy
        registry.report_success(&backend);
        assert!(registry.is_healthy(&backend));
    }
}
```

### 11.2 Integration Tests

**End-to-End Connection Flow**:
```rust
#[tokio::test]
async fn test_connection_proxy() {
    // Start dummy backend
    let backend = DummyBackend::start("127.0.0.1:10001").await;
    
    // Load config
    let config = Config {
        listeners: vec![ListenerConfig {
            name: "test".to_string(),
            listen_addr: "127.0.0.1:9001".to_string(),
            routing: RoutingConfig::PortBased {
                service: "test-pool".to_string(),
            },
            max_connections: None,
        }],
        pools: HashMap::from([(
            ServiceId("test-pool".to_string()),
            PoolConfig {
                strategy: LoadBalancerStrategy::RoundRobin,
                backends: vec!["127.0.0.1:10001".to_string()],
            },
        )]),
        // ... other config
    };
    
    // Start gateway
    let gateway = Gateway::start(config).await.unwrap();
    
    // Connect client
    let mut client = TcpStream::connect("127.0.0.1:9001").await.unwrap();
    
    // Send data
    client.write_all(b"hello").await.unwrap();
    
    // Read response
    let mut buf = vec![0u8; 5];
    client.read_exact(&mut buf).await.unwrap();
    assert_eq!(&buf, b"hello");  // Echo server
    
    // Cleanup
    gateway.shutdown().await.unwrap();
    backend.shutdown().await;
}
```

### 11.3 Chaos Testing

**Backend Failure Scenarios**:
```rust
#[tokio::test]
async fn test_backend_failover() {
    let backend1 = DummyBackend::start("127.0.0.1:10001").await;
    let backend2 = DummyBackend::start("127.0.0.1:10002").await;
    
    let gateway = Gateway::start(config_with_two_backends()).await.unwrap();
    
    // Connections work normally
    assert!(try_connection().await.is_ok());
    
    // Kill backend1
    backend1.shutdown().await;
    
    // Wait for health check to detect failure
    tokio::time::sleep(Duration::from_secs(5)).await;
    
    // Connections still work (failover to backend2)
    assert!(try_connection().await.is_ok());
    
    // Kill backend2
    backend2.shutdown().await;
    tokio::time::sleep(Duration::from_secs(5)).await;
    
    // Connections now fail (no healthy backends)
    assert!(try_connection().await.is_err());
    
    gateway.shutdown().await.unwrap();
}
```

---

## 12. Package Layout & Module Organization

```
traffic-gateway/
├── Cargo.toml
├── Cargo.lock
├── README.md
├── ARCHITECTURE.md
├── DESIGN.md (this document)
├── PLAN.md
│
├── config/
│   ├── gateway.yaml              # Example configuration
│   └── gateway.dev.yaml          # Development configuration
│
├── scripts/
│   ├── test_phase1.ps1           # Phase 1 test script
│   └── load_test.sh              # Load testing script
│
├── src/
│   ├── main.rs                   # Entry point, wiring, signal handling
│   │
│   ├── config/
│   │   ├── mod.rs                # Config module exports
│   │   ├── types.rs              # Config structs (Config, ListenerConfig, etc.)
│   │   ├── validation.rs         # Config validation logic
│   │   └── loader.rs             # ConfigLoader, file watching, hot reload
│   │
│   ├── router/
│   │   ├── mod.rs                # Router trait definition
│   │   ├── port.rs               # PortBasedRouter implementation
│   │   └── sni.rs                # SniBasedRouter implementation + SNI parsing
│   │
│   ├── loadbalancer/
│   │   ├── mod.rs                # LoadBalancer trait definition
│   │   ├── round_robin.rs        # RoundRobinBalancer implementation
│   │   └── least_connections.rs  # LeastConnectionsBalancer implementation
│   │
│   ├── backend_registry/
│   │   ├── mod.rs                # Backend Registry exports
│   │   ├── registry.rs           # BackendRegistry (single source of truth)
│   │   └── snapshot.rs           # Snapshot generation
│   │
│   ├── health/
│   │   ├── mod.rs                # Health module exports
│   │   └── checker.rs            # HealthChecker task (active checks)
│   │
│   ├── proxy/
│   │   ├── mod.rs                # Proxy module exports
│   │   ├── listener.rs           # Listener (accept loop)
│   │   ├── connection.rs         # ConnectionHandler (splice logic)
│   │   ├── dialer.rs             # BackendDialer (connect with timeouts)
│   │   └── rate_limiter.rs       # RateLimiter (per-IP limiting)
│   │
│   ├── metrics/
│   │   ├── mod.rs                # Metrics registration and recording
│   │   └── server.rs             # Prometheus HTTP server
│   │
│   ├── admin/
│   │   ├── mod.rs                # Admin module exports
│   │   └── server.rs             # Dashboard HTML + Health JSON endpoints
│   │
│   └── bin/
│       └── dummy_backend.rs      # Test backend (echo server)
│
└── tests/
    ├── integration.rs            # End-to-end integration tests
    └── chaos.rs                  # Failure scenario tests
```

**Module Responsibilities**:

- `main.rs`: Initialization, wiring components together, signal handling
- `config/`: Everything related to configuration (parsing, validation, watching, reloading)
- `router/`: Service routing logic (port-based, SNI-based)
- `loadbalancer/`: Backend selection logic (round-robin, least-connections)
- `backend_registry/`: Single source of truth for backend state (health, stats, snapshots)
- `health/`: Health checking (active checker task that reports to Backend Registry)
- `proxy/`: Core proxying logic (listener, connection handler, dialer, rate limiter)
- `metrics/`: Prometheus metrics (registration, recording, HTTP endpoint)
- `admin/`: Admin/observability endpoints (dashboard, health status)
- `bin/`: Auxiliary binaries (test backends)

**Dependency Graph**:
```
main
 ├─> config (loads config)
 ├─> backend_registry (single source of truth for backend state)
 ├─> proxy::listener (spawns accept loops)
 │   ├─> proxy::rate_limiter
 │   └─> proxy::connection (spawns per connection)
 │       ├─> router (determines service)
 │       ├─> loadbalancer (picks backend)
 │       │   └─> backend_registry (gets snapshot, checks health)
 │       └─> proxy::dialer (connects to backend)
 ├─> health::checker (spawns health check tasks)
 │   └─> backend_registry (reports results)
 ├─> metrics::server (spawns Prometheus endpoint)
 └─> admin::server (spawns dashboard endpoint)
     └─> backend_registry (queries backend state)
```

---

## 13. System-Wide Workflows & Diagrams

This section provides complete end-to-end views of system behavior.

### 13.1 Complete Connection Lifecycle Sequence Diagram

```mermaid
sequenceDiagram
    participant Client
    participant Listener
    participant RateLimiter
    participant Semaphore
    participant ConnectionTask
    participant Router
    participant BackendRegistry
    participant LoadBalancer
    participant Dialer
    participant Backend
    participant Metrics
    
    Client->>Listener: TCP SYN
    Listener->>Listener: Accept connection
    Listener->>RateLimiter: Check IP limit
    RateLimiter-->>Listener: OK / Rejected
    
    alt Rate limit exceeded
        Listener->>Client: Drop connection
        Listener->>Metrics: Record rejection
    else Under limit
        Listener->>Semaphore: Acquire permit
        Semaphore-->>Listener: Permit granted
        Listener->>ConnectionTask: Spawn task
        
        ConnectionTask->>Router: resolve(port, SNI)
        Router-->>ConnectionTask: ServiceId
        
        ConnectionTask->>BackendRegistry: Get snapshot
        BackendRegistry-->>ConnectionTask: BackendSnapshot
        
        ConnectionTask->>LoadBalancer: pick(service, snapshot)
        LoadBalancer->>BackendRegistry: Check health
        BackendRegistry-->>LoadBalancer: Backend list
        LoadBalancer-->>ConnectionTask: BackendAddr
        
        ConnectionTask->>BackendRegistry: on_connection_start()
        ConnectionTask->>Dialer: dial(backend)
        Dialer->>Backend: TCP SYN
        Backend-->>Dialer: SYN-ACK
        Dialer-->>ConnectionTask: Connected
        
        ConnectionTask->>ConnectionTask: splice_bidirectional()
        
        loop Data transfer
            Client->>ConnectionTask: Data
            ConnectionTask->>Backend: Forward data
            Backend->>ConnectionTask: Response
            ConnectionTask->>Client: Forward response
        end
        
        alt Graceful close
            Client->>ConnectionTask: FIN
            ConnectionTask->>Backend: FIN
            Backend-->>ConnectionTask: FIN-ACK
            ConnectionTask-->>Client: FIN-ACK
        else Error / Timeout
            ConnectionTask->>ConnectionTask: Detect error
            ConnectionTask->>Client: RST
            ConnectionTask->>Backend: RST
        end
        
        ConnectionTask->>BackendRegistry: on_connection_end()
        ConnectionTask->>Metrics: Record bytes, duration
        ConnectionTask->>Semaphore: Release permit (via Drop)
    end
```

### 13.2 Graceful Shutdown Sequence Diagram

```mermaid
sequenceDiagram
    participant Signal as OS Signal (SIGTERM/SIGINT)
    participant Main as Main Task
    participant CancelToken as Cancellation Token
    participant L1 as Listener 1
    participant L2 as Listener 2
    participant C1 as Connection Task 1
    participant C2 as Connection Task 2
    participant HealthChecker
    participant MetricsServer
    
    Signal->>Main: SIGTERM received
    Main->>Main: Log "Shutdown initiated"
    Main->>CancelToken: cancel()
    
    par Stop accepting new connections
        CancelToken->>L1: Signal cancellation
        L1->>L1: Exit accept loop
        L1->>Main: Listener 1 stopped
        
        CancelToken->>L2: Signal cancellation
        L2->>L2: Exit accept loop
        L2->>Main: Listener 2 stopped
    end
    
    Main->>Main: Log "Listeners stopped, draining connections"
    
    Note over C1,C2: Active connections continue
    
    par Drain existing connections
        C1->>C1: Complete current splice
        C1->>Main: Task completes
        
        C2->>C2: Complete current splice
        C2->>Main: Task completes
    end
    
    alt Drain completes within timeout
        Main->>Main: All connections drained
        Main->>Main: Log "Graceful shutdown complete"
    else Timeout exceeded
        Main->>Main: Drain timeout (30s)
        Main->>Main: Log "Force shutdown after timeout"
        Main->>C1: (Async drop/cancel if still active)
        Main->>C2: (Async drop/cancel if still active)
    end
    
    Main->>HealthChecker: Cancel tasks
    Main->>MetricsServer: Shutdown server
    MetricsServer->>MetricsServer: Final metrics scrape available
    MetricsServer->>Main: Server stopped
    
    Main->>Main: Cleanup resources
    Main->>Signal: Exit(0)
```

### 13.3 Configuration Hot-Reload Lifecycle

```mermaid
sequenceDiagram
    participant FS as File System
    participant Watcher as Config Watcher Task
    participant Loader as Config Loader
    participant Validator as Config Validator
    participant BackendRegistry
    participant SnapshotGen as Snapshot Generator
    participant ArcSwap as Config ArcSwap
    participant OldConn as Existing Connection
    participant NewConn as New Connection
    
    FS->>Watcher: gateway.yaml modified (inotify event)
    Watcher->>Loader: Trigger reload
    
    Loader->>FS: Read file
    FS-->>Loader: YAML content
    
    Loader->>Loader: Parse YAML to Config struct
    Loader->>Validator: validate(config)
    
    alt Validation fails
        Validator-->>Loader: ConfigError
        Loader->>Loader: Log error
        Loader->>Loader: Keep old config
    else Validation succeeds
        Validator-->>Loader: ValidatedConfig
        
        Loader->>Loader: Build routers, load balancers
        Loader->>BackendRegistry: sync_backends(old_config, new_config)
        
        BackendRegistry->>BackendRegistry: Register new backends
        BackendRegistry->>BackendRegistry: Mark removed backends as draining
        
        Loader->>SnapshotGen: generate_snapshot(new_config)
        SnapshotGen->>BackendRegistry: Collect backend states
        BackendRegistry-->>SnapshotGen: Backend info
        SnapshotGen->>SnapshotGen: Build BackendSnapshot
        SnapshotGen->>BackendRegistry: publish_snapshot()
        
        Loader->>ArcSwap: store(Arc::new(new_config))
        Note over ArcSwap: Atomic pointer swap
        
        Loader->>Loader: log_config_diff(old, new)
        Loader->>Loader: Log "Config reloaded successfully"
        
        OldConn->>OldConn: Continue using old config snapshot
        NewConn->>ArcSwap: load() → Get new config
        NewConn->>NewConn: Use new config
    end
```

### 13.4 Backend Health State Machine (Complete)

```mermaid
stateDiagram-v2
    [*] --> Unknown: Backend added to config
    
    Unknown --> Healthy: First active check succeeds
    Unknown --> Unhealthy: First active check fails (after threshold)
    
    Healthy --> Healthy: Check succeeds OR conn succeeds (reset failure count)
    Healthy --> Unhealthy: consecutive_failures >= failure_threshold
    
    Unhealthy --> Unhealthy: Check fails OR conn fails (reset success count)
    Unhealthy --> Healthy: consecutive_successes >= recovery_threshold
    
    Healthy --> Draining: Config removes backend
    Unhealthy --> Draining: Config removes backend
    
    Draining --> Removed: active_connections == 0 OR drain_timeout
    Removed --> [*]
    
    note right of Healthy
        Load balancer picks
        New connections routed here
    end note
    
    note right of Unhealthy
        Load balancer skips
        No new connections
        Active checks continue
    end note
    
    note right of Draining
        Load balancer skips
        No new connections
        Existing connections finish naturally
    end note
```

### 13.5 Error Type Hierarchy

```rust
/// Top-level gateway errors
#[derive(Debug, thiserror::Error)]
pub enum GatewayError {
    #[error("Configuration error: {0}")]
    Config(#[from] ConfigError),
    
    #[error("Listener error: {0}")]
    Listener(#[from] ListenerError),
    
    #[error("Health check error: {0}")]
    Health(#[from] HealthError),
    
    #[error("I/O error: {0}")]
    Io(#[from] std::io::Error),
    
    #[error("Shutdown error: {0}")]
    Shutdown(String),
}

/// Configuration-related errors
#[derive(Debug, thiserror::Error)]
pub enum ConfigError {
    #[error("I/O error reading config: {0}")]
    IoError(#[from] std::io::Error),
    
    #[error("YAML parse error: {0}")]
    ParseError(#[from] serde_yaml::Error),
    
    #[error("Validation error: {0}")]
    Validation(#[from] ValidationError),
    
    #[error("File watcher error: {0}")]
    WatcherError(#[from] notify::Error),
}

/// Config validation errors
#[derive(Debug, thiserror::Error)]
pub enum ValidationError {
    #[error("Unknown pool '{0}' referenced in listener")]
    UnknownPool(String),
    
    #[error("Pool '{0}' has no backends")]
    EmptyPool(String),
    
    #[error("Invalid backend address '{backend}' in pool '{pool}': {error}")]
    InvalidBackendAddress {
        pool: String,
        backend: String,
        error: AddrParseError,
    },
    
    #[error("Invalid listen address '{address}' for listener '{listener}': {error}")]
    InvalidListenAddress {
        listener: String,
        address: String,
        error: AddrParseError,
    },
    
    #[error("Duplicate listen address: {0}")]
    DuplicateListenAddress(SocketAddr),
    
    #[error("Invalid health check config: {0}")]
    InvalidHealthCheck(String),
    
    #[error("Invalid limit config: {0}")]
    InvalidLimit(String),
}

/// Listener operation errors
#[derive(Debug, thiserror::Error)]
pub enum ListenerError {
    #[error("Failed to bind to {addr}: {error}")]
    BindFailed {
        addr: SocketAddr,
        error: std::io::Error,
    },
    
    #[error("Accept error: {0}")]
    AcceptError(#[from] std::io::Error),
    
    #[error("Shutdown signal received")]
    Shutdown,
}

/// Connection handling errors
#[derive(Debug, thiserror::Error)]
pub enum ConnectionError {
    #[error("No service found for connection")]
    NoServiceFound,
    
    #[error("No healthy backends available for service '{0}'")]
    NoHealthyBackends(String),
    
    #[error("All backend dial attempts failed")]
    AllBackendsFailed,
    
    #[error("Backend dial error: {0}")]
    DialError(#[from] DialError),
    
    #[error("Connection idle timeout")]
    IdleTimeout,
    
    #[error("Splice I/O error: {0}")]
    SpliceError(#[from] std::io::Error),
    
    #[error("SNI extraction failed: {0}")]
    SniError(#[from] SniError),
}

/// Backend dial errors
#[derive(Debug, thiserror::Error)]
pub enum DialError {
    #[error("Invalid backend address: {0}")]
    InvalidAddress(#[from] AddrParseError),
    
    #[error("Connection timeout after {0}ms")]
    Timeout(u64),
    
    #[error("Connection refused: {0}")]
    ConnectionRefused(std::io::Error),
    
    #[error("Connection failed: {0}")]
    ConnectionFailed(std::io::Error),
    
    #[error("Socket configuration error: {0}")]
    SocketConfigError(std::io::Error),
}

/// SNI extraction errors
#[derive(Debug, thiserror::Error)]
pub enum SniError {
    #[error("Not a TLS connection")]
    NotTls,
    
    #[error("Malformed TLS ClientHello")]
    MalformedClientHello,
    
    #[error("SNI extension not present")]
    NoSniExtension,
    
    #[error("Invalid SNI hostname: {0}")]
    InvalidHostname(#[from] std::str::Utf8Error),
    
    #[error("I/O error: {0}")]
    IoError(#[from] std::io::Error),
}

/// Health check errors
#[derive(Debug, thiserror::Error)]
pub enum HealthError {
    #[error("Health check connection failed: {0}")]
    ConnectionFailed(std::io::Error),
    
    #[error("Health check timeout")]
    Timeout,
    
    #[error("Invalid backend address: {0}")]
    InvalidAddress(#[from] AddrParseError),
}
```

**Error Handling Strategy**:
- Leaf errors are specific (e.g., `DialError::ConnectionRefused`)
- Higher-level errors wrap with context (e.g., `ConnectionError::DialError`)
- Top-level `GatewayError` unifies all error types
- Use `thiserror` for automatic `Display` and `Error` implementations
- All errors implement `std::error::Error` for compatibility

### 13.6 Module Dependency Diagram

```
main.rs
  │
  ├──> config::loader
  │      ├──> config::types
  │      ├──> config::validation
  │      └──> notify (external)
  │
  ├──> proxy::listener
  │      ├──> proxy::rate_limiter
  │      └──> tokio::net::TcpListener
  │
  ├──> proxy::connection (spawned per connection)
  │      ├──> router::{PortBasedRouter, SniBasedRouter}
  │      │      └──> router::sni (SNI parsing)
  │      │
  │      ├──> loadbalancer::{RoundRobinBalancer, LeastConnectionsBalancer}
  │      │      └──> backend_registry (health queries, snapshot)
  │      │
  │      └──> proxy::dialer
  │             └──> tokio::net::TcpStream
  │
  ├──> backend_registry
  │      ├──> dashmap::DashMap
  │      └──> arc_swap::ArcSwap
  │
  ├──> health::checker (spawned per pool)
  │      └──> backend_registry (report results)
  │
  ├──> metrics::server
  │      ├──> metrics (crate)
  │      ├──> metrics_exporter_prometheus
  │      └──> axum
  │
  └──> admin::server
         ├──> backend_registry (query state)
         └──> axum

External Dependencies:
  - tokio (async runtime)
  - serde + serde_yaml (config parsing)
  - tracing + tracing_subscriber (logging)
  - metrics + metrics_exporter_prometheus (observability)
  - axum (HTTP servers)
  - dashmap (concurrent HashMap)
  - arc_swap (atomic config swapping)
  - notify (file watching)
  - socket2 (TCP socket options)
```

**Dependency Rules**:
- `main.rs` is the only module that depends on everything (wiring layer)
- Core logic modules (`router`, `loadbalancer`, `health`, `proxy`) are independent
- Shared state modules (`config`, `backend_registry`) are depended on by many
- No circular dependencies
- External crate dependencies are isolated to specific modules

### 13.7 Ownership & Lifetime Diagram

```
┌─────────────────────────────────────────────────────────────┐
│ Gateway (main task)                                         │
│                                                              │
│  Arc<ArcSwap<ValidatedConfig>> ──────────────┐              │
│  Arc<BackendRegistry> ────────────────────┐  │              │
│  Arc<RateLimiter> ─────────────────────┐  │  │              │
│  Arc<Semaphore> ────────────────────┐  │  │  │              │
│  Arc<Metrics> ───────────────────┐  │  │  │  │              │
│  CancellationToken ───────────┐  │  │  │  │  │              │
└───────────────────────────────┼──┼──┼──┼──┼──┼──────────────┘
                                │  │  │  │  │  │
        ┌───────────────────────┘  │  │  │  │  │
        │   ┌──────────────────────┘  │  │  │  │
        │   │   ┌─────────────────────┘  │  │  │
        │   │   │   ┌────────────────────┘  │  │
        │   │   │   │   ┌───────────────────┘  │
        │   │   │   │   │   ┌──────────────────┘
        ▼   ▼   ▼   ▼   ▼   ▼
┌─────────────────────────────────────────────────────────────┐
│ Listener Task (one per listener)                            │
│   - Clones of all Arc<T> above                              │
│   - Owns TcpListener                                         │
│   - Spawns connection tasks                                  │
└──────────────────────────┬──────────────────────────────────┘
                           │ Spawns with Arc clones
                           ▼
┌─────────────────────────────────────────────────────────────┐
│ Connection Task (one per connection)                         │
│   - Arc<ValidatedConfig> (snapshot at spawn time)           │
│   - Arc<BackendRegistry>                                     │
│   - Arc<Metrics>                                             │
│   - OwnedSemaphorePermit (held until task completes)        │
│   - Owns TcpStream (client)                                  │
│   - Owns TcpStream (backend)                                 │
│   - Owns connection ID                                       │
└─────────────────────────────────────────────────────────────┘

┌─────────────────────────────────────────────────────────────┐
│ Health Checker Task (one per pool)                          │
│   - Arc<BackendRegistry>                                     │
│   - Owns Vec<BackendAddr>                                    │
│   - Owns HealthCheckConfig                                   │
└─────────────────────────────────────────────────────────────┘

┌─────────────────────────────────────────────────────────────┐
│ Config Watcher Task                                          │
│   - Arc<ArcSwap<ValidatedConfig>>                           │
│   - Arc<BackendRegistry>                                     │
│   - Owns notify::Watcher                                     │
└─────────────────────────────────────────────────────────────┘
```

**Ownership Patterns**:

1. **Shared via Arc**: Config, BackendRegistry, Metrics, RateLimiter, Semaphore
   - Why: Accessed from multiple tasks concurrently
   - Lifetime: Lives until last Arc reference dropped

2. **Cloned per task**: All Arc<T> are cheaply cloned when spawning tasks
   - Why: Tasks need independent references
   - Cost: Just atomic reference count increment

3. **Owned by task**: TcpStream, SemaphorePermit, connection state
   - Why: Used exclusively by one task
   - Lifetime: Dropped when task completes (automatic cleanup via RAII)

4. **Snapshot isolation**: Config snapshots are Arc<ValidatedConfig>
   - Why: Immutable config for connection's entire lifetime
   - Old configs kept alive by Arc until all connections using them close

**Key Insight**: 
- Hot path (connection handling) uses only Arc loads and atomic operations → no runtime locks
- Cold path (config reload, health checks) can use more expensive operations
- RAII ensures cleanup: dropping task drops permits, streams, references

---

## Summary

This design document provides implementation-ready specifications for building a Layer 4 TCP Traffic Gateway in Rust. Key takeaways:

1. **Single-process architecture** with trait-based component separation provides clean abstractions without inter-process overhead

2. **Backend Registry as single source of truth** consolidates all backend state (health, statistics, drain status) with lock-free atomic operations

3. **Snapshot Generator** creates immutable backend snapshots for load balancers, eliminating locks on the hot path

4. **Lock-free hot path** using atomics and lock-free data structures ensures high throughput and low latency

5. **Active + passive health checking** provides fast failure detection and automatic recovery

6. **Hot configuration reload** via ArcSwap enables changes without restart or connection disruption

7. **Comprehensive observability** through structured logging, Prometheus metrics, and admin dashboard

8. **Graceful failure handling** at every level, from per-connection panics to full backend pool failures

9. **Explicit concurrency model** using tokio tasks with clear synchronization boundaries and ownership semantics

10. **Complete error hierarchy** with contextual error types for every failure mode

11. **Detailed sequence diagrams** showing connection lifecycle, shutdown workflow, and config reload

12. **Clear module dependencies** with no circular dependencies and isolated external crate usage

This document maintains full consistency with `ARCHITECTURE.md` while providing the implementation details needed to build the system. The Backend Registry and Snapshot Generator are now properly documented as central architectural components.

**Gaps Resolved**:
- ✅ Backend Registry fully specified (§2.5)
- ✅ Snapshot Generator workflow documented (§2.6)
- ✅ Graceful shutdown sequence diagram (§13.2)
- ✅ Complete connection lifecycle diagram (§13.1)
- ✅ Module dependency diagram (§13.6)
- ✅ Error type hierarchy (§13.5)
- ✅ Ownership and lifetime diagrams (§13.7)
- ✅ Health state machine diagram (§13.4)
- ✅ Config reload lifecycle (§13.3)

**Next Steps**: Begin implementation following the build plan in `PLAN.md`, using this document as the detailed specification for each component. All major design decisions have been made; implementation can proceed with confidence.

