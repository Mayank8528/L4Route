// Global variables
let activePanel = 'overview';
let activeAccessTab = 'blacklist';
let showAccessSubmenu = false;

let gatewayData = null;
let eventsData = [];
let configYaml = '';
let failedPollsCount = 0;

// Chart.js instance and data
let trafficChart = null;
let graphPaused = false;
let maxDataPoints = 60; // Default: Keep last 60 data points (2 minutes at 2s intervals)
const chartData = {
    labels: [],
    activeConnections: [],
    healthyBackends: [],
    unhealthyBackends: [],
};

function changeGraphTimeframe() {
    const select = document.getElementById('graph-timeframe');
    maxDataPoints = parseInt(select.value);
    
    // Trim existing data if needed
    if (chartData.labels.length > maxDataPoints) {
        const excess = chartData.labels.length - maxDataPoints;
        chartData.labels.splice(0, excess);
        chartData.activeConnections.splice(0, excess);
        chartData.healthyBackends.splice(0, excess);
        chartData.unhealthyBackends.splice(0, excess);
    }
    
    if (trafficChart) {
        trafficChart.update();
    }
}

// Simulating rate limit offenders client list since the backend tracks violations in in-memory temporary locks
let rateLimitOffenders = [];

// Health Transition Timelines storage (locally maintained in client state)
// Key: backend_address -> list of transitions (timestamp, success_bool)
const transitionTimelines = {};

function showPanel(panelId) {
    document.querySelectorAll('.panel-section').forEach(el => el.classList.remove('active'));
    document.querySelectorAll('.nav-item').forEach(el => el.classList.remove('active'));
    
    const panel = document.getElementById(`panel-${panelId}`);
    if (panel) panel.classList.add('active');
    
    const navItems = Array.from(document.querySelectorAll('.nav-item'));
    const matchingNav = navItems.find(item => item.innerText.toLowerCase().includes(panelId === 'routing' ? 'routing' : panelId));
    if (matchingNav) matchingNav.classList.add('active');

    activePanel = panelId;
    
    if (panelId === 'config') {
        fetchConfigYaml();
    }
}

function showAccessTab(tabId) {
    document.querySelectorAll('.tab-content-pane').forEach(el => el.classList.remove('active'));
    document.querySelectorAll('.tab-button').forEach(el => el.classList.remove('active'));

    const tabPane = document.getElementById(`tab-${tabId}`);
    if (tabPane) tabPane.classList.add('active');

    const tabBtn = document.getElementById(`btn-tab-${tabId}`);
    if (tabBtn) tabBtn.classList.add('active');

    activeAccessTab = tabId;
}

function showToast(message) {
    const container = document.getElementById('toast-container');
    const toast = document.createElement('div');
    toast.className = 'toast-message';
    toast.innerText = message;
    container.appendChild(toast);

    setTimeout(() => {
        toast.remove();
    }, 3500);
}

function navigateToUnhealthyPools() {
    // Navigate to Services & Pools panel
    showPanel('services');
    
    // Find and expand the first unhealthy pool
    if (!gatewayData || !gatewayData.pools) return;
    
    const poolsArr = Object.entries(gatewayData.pools);
    for (const [name, pool] of poolsArr) {
        let total = pool.backends.length;
        let healthy = pool.backends.filter(b => b.status === 'healthy').length;
        
        if (healthy === 0 && total > 0) {
            // Scroll to this pool
            setTimeout(() => {
                const element = document.getElementById(`service-card-${name}`);
                if (element) {
                    element.scrollIntoView({ behavior: 'smooth', block: 'start' });
                    // Expand the collapsed block
                    const content = document.getElementById(`service-content-${name}`);
                    const arrow = document.getElementById(`service-arrow-${name}`);
                    if (content && arrow) {
                        content.classList.add('expanded');
                        arrow.innerText = '▲';
                    }
                }
            }, 100);
            break; // Navigate to first critical pool only
        }
    }
}

function toggleGraphPause() {
    graphPaused = !graphPaused;
    const btn = document.getElementById('btn-graph-pause');
    const icon = document.getElementById('pause-icon');
    const badge = document.getElementById('graph-status-badge');
    
    if (graphPaused) {
        btn.innerHTML = '<span id="pause-icon">▶</span> Resume';
        badge.innerHTML = '<span style="display: inline-block; width: 8px; height: 8px; background-color: #f59e0b; border-radius: 50%; margin-right: 0.3rem;"></span> Paused';
        badge.className = 'badge badge-degraded';
    } else {
        btn.innerHTML = '<span id="pause-icon">⏸</span> Pause';
        badge.innerHTML = '<span style="display: inline-block; width: 8px; height: 8px; background-color: #16a34a; border-radius: 50%; margin-right: 0.3rem; animation: pulse 2s infinite;"></span> Live';
        badge.className = 'badge badge-healthy';
    }
}

function initTrafficChart() {
    const ctx = document.getElementById('traffic-chart');
    if (!ctx) return;

    trafficChart = new Chart(ctx, {
        type: 'line',
        data: {
            labels: chartData.labels,
            datasets: [
                {
                    label: 'Active Connections',
                    data: chartData.activeConnections,
                    borderColor: '#2563eb',
                    backgroundColor: 'rgba(37, 99, 235, 0.15)',
                    borderWidth: 3,
                    fill: true,
                    tension: 0.4,
                    pointRadius: 0,
                    pointHoverRadius: 6,
                    pointHoverBackgroundColor: '#2563eb',
                    pointHoverBorderColor: '#ffffff',
                    pointHoverBorderWidth: 2,
                },
                {
                    label: 'Healthy Backends',
                    data: chartData.healthyBackends,
                    borderColor: '#16a34a',
                    backgroundColor: 'rgba(22, 163, 74, 0.15)',
                    borderWidth: 3,
                    fill: true,
                    tension: 0.4,
                    pointRadius: 0,
                    pointHoverRadius: 6,
                    pointHoverBackgroundColor: '#16a34a',
                    pointHoverBorderColor: '#ffffff',
                    pointHoverBorderWidth: 2,
                },
                {
                    label: 'Unhealthy Backends',
                    data: chartData.unhealthyBackends,
                    borderColor: '#dc2626',
                    backgroundColor: 'rgba(220, 38, 38, 0.15)',
                    borderWidth: 3,
                    fill: true,
                    tension: 0.4,
                    pointRadius: 0,
                    pointHoverRadius: 6,
                    pointHoverBackgroundColor: '#dc2626',
                    pointHoverBorderColor: '#ffffff',
                    pointHoverBorderWidth: 2,
                }
            ]
        },
        options: {
            responsive: true,
            maintainAspectRatio: false,
            interaction: {
                mode: 'index',
                intersect: false,
            },
            plugins: {
                legend: {
                    display: false,
                },
                tooltip: {
                    enabled: true,
                    backgroundColor: 'rgba(0, 0, 0, 0.9)',
                    padding: 16,
                    titleFont: { 
                        size: 14, 
                        weight: 'bold',
                        family: "'Inter', sans-serif"
                    },
                    bodyFont: { 
                        size: 13,
                        family: "'Inter', sans-serif"
                    },
                    bodySpacing: 8,
                    borderColor: 'rgba(255, 255, 255, 0.1)',
                    borderWidth: 1,
                    cornerRadius: 6,
                    displayColors: true,
                    boxWidth: 12,
                    boxHeight: 12,
                    boxPadding: 6,
                }
            },
            scales: {
                x: {
                    display: true,
                    title: {
                        display: true,
                        text: 'Time',
                        font: { 
                            size: 12, 
                            weight: 'bold',
                            family: "'Inter', sans-serif"
                        },
                        color: '#6b7280',
                    },
                    grid: {
                        display: true,
                        color: 'rgba(0, 0, 0, 0.03)',
                        drawBorder: false,
                    },
                    ticks: {
                        maxRotation: 0,
                        autoSkipPadding: 30,
                        font: {
                            size: 11,
                            family: "'Inter', sans-serif"
                        },
                        color: '#9ca3af',
                    },
                    border: {
                        display: false,
                    }
                },
                y: {
                    display: true,
                    title: {
                        display: true,
                        text: 'Count',
                        font: { 
                            size: 12, 
                            weight: 'bold',
                            family: "'Inter', sans-serif"
                        },
                        color: '#6b7280',
                    },
                    beginAtZero: true,
                    grid: {
                        color: 'rgba(0, 0, 0, 0.05)',
                        drawBorder: false,
                    },
                    ticks: {
                        precision: 0,
                        font: {
                            size: 11,
                            family: "'Inter', sans-serif"
                        },
                        color: '#9ca3af',
                    },
                    border: {
                        display: false,
                    }
                }
            },
            animation: {
                duration: 400,
                easing: 'easeInOutQuart',
            }
        }
    });
}

function updateTrafficChart() {
    if (!trafficChart || graphPaused || !gatewayData) return;

    // Calculate current metrics
    let totalBackends = 0;
    let healthyBackends = 0;
    Object.values(gatewayData.pools).forEach(pool => {
        totalBackends += pool.backends.length;
        healthyBackends += pool.backends.filter(b => b.status === 'healthy').length;
    });
    const unhealthyBackends = totalBackends - healthyBackends;
    const activeConnections = gatewayData.total_active_connections;

    // Add timestamp
    const now = new Date();
    const timeLabel = now.toLocaleTimeString('en-US', { 
        hour: '2-digit', 
        minute: '2-digit', 
        second: '2-digit',
        hour12: false 
    });

    // Add data points
    chartData.labels.push(timeLabel);
    chartData.activeConnections.push(activeConnections);
    chartData.healthyBackends.push(healthyBackends);
    chartData.unhealthyBackends.push(unhealthyBackends);

    // Keep only last maxDataPoints
    if (chartData.labels.length > maxDataPoints) {
        chartData.labels.shift();
        chartData.activeConnections.shift();
        chartData.healthyBackends.shift();
        chartData.unhealthyBackends.shift();
    }

    // Update stats below chart
    document.getElementById('graph-stat-connections').textContent = activeConnections.toLocaleString();
    document.getElementById('graph-stat-healthy').textContent = healthyBackends.toLocaleString();
    document.getElementById('graph-stat-unhealthy').textContent = unhealthyBackends.toLocaleString();
    document.getElementById('graph-stat-datapoints').textContent = chartData.labels.length.toLocaleString();

    // Update chart with smooth animation
    trafficChart.update('none'); // Use 'none' for performance, or 'active' for smooth animation
}

function openModal(modalId) {
    document.getElementById(modalId).classList.add('active');
}

function closeModal(modalId) {
    document.getElementById(modalId).classList.remove('active');
}

// Make Auto-Block Permanent Trigger
function openPermanentModal(ip) {
    const confirmBtn = document.getElementById('modal-permanent-confirm-btn');
    confirmBtn.onclick = async () => {
        closeModal('modal-permanent');
        await promoteToPermanentBlock(ip);
    };
    openModal('modal-permanent');
}

// --- HTTP Requests ---

async function manualUnblockIp(ip) {
    try {
        const res = await fetch(`/admin/unblock?ip=${encodeURIComponent(ip)}`, { method: 'POST' });
        if (res.ok) {
            const data = await res.json();
            if (data.status === 'ok') {
                showToast(`IP Address ${ip} manual unblock verified`);
                fetchBackends();
            } else {
                showToast(`Unblock request declined for IP ${ip}`);
            }
        }
    } catch (err) {
        showToast(`Unblock action failed: ${err.message}`);
    }
}

async function promoteToPermanentBlock(ip) {
    try {
        const res = await fetch(`/admin/promote_block?ip=${encodeURIComponent(ip)}`, { method: 'POST' });
        if (res.ok) {
            const data = await res.json();
            if (data.status === 'ok') {
                showToast(`IP Address ${ip} successfully promoted to permanent host blacklist`);
                fetchBackends();
            } else {
                showToast(`Promotion failed for IP ${ip}`);
            }
        }
    } catch (err) {
        showToast(`Promotion request failed: ${err.message}`);
    }
}

async function fetchConfigYaml() {
    try {
        const res = await fetch('/admin/config');
        if (res.ok) {
            configYaml = await res.text();
            document.getElementById('config-yaml-block').innerText = configYaml;
        }
    } catch (err) {
        console.error("Failed to load config yaml", err);
    }
}

// Mock submitted blacklist entries since gateway.yaml is read-only from config file
const clientSideBlacklistNote = {};
function addManualBlacklist() {
    const ipVal = document.getElementById('blacklist-input-ip').value.trim();
    const noteVal = document.getElementById('blacklist-input-note').value.trim();
    if (!ipVal) return;

    showToast("To apply manual blocks permanently, append them under the 'blacklist.ips' section of gateway.yaml");
    clientSideBlacklistNote[ipVal] = noteVal || "Manually Added Block";
    
    // Clean inputs
    document.getElementById('blacklist-input-ip').value = '';
    document.getElementById('blacklist-input-note').value = '';

    // Generate event log simulation locally
    eventsData.push({
        timestamp: Math.floor(Date.now()/1000),
        severity: "WARN",
        service: null,
        message: `Local operator added manual blacklist suggestion: ${ipVal}`
    });
    renderLiveConsole();
}

// --- Data Fetching and Polling loop ---

async function fetchBackends() {
    try {
        const res = await fetch('/admin/backends');
        if (!res.ok) throw new Error("Status code: " + res.status);
        
        gatewayData = await res.json();
        failedPollsCount = 0;
        document.getElementById('offline-overlay').style.display = 'none';
        
        processDashboardData();
    } catch (err) {
        console.error("Failed to fetch backends", err);
        failedPollsCount++;
        if (failedPollsCount >= 2) {
            document.getElementById('offline-overlay').style.display = 'flex';
        }
    }
}

async function fetchEvents() {
    try {
        const res = await fetch('/admin/events');
        if (res.ok) {
            eventsData = await res.json();
            renderOverviewEvents();
            renderLiveConsole();
        }
    } catch (err) {
        console.error("Failed to fetch events log", err);
    }
}

// Main Rendering Logic
function processDashboardData() {
    if (!gatewayData) return;

    // Calculate metrics for cards
    let totalBackends = 0;
    let healthyBackends = 0;
    let totalPools = Object.keys(gatewayData.pools).length;
    let totalActiveConnections = gatewayData.total_active_connections;

    Object.values(gatewayData.pools).forEach(pool => {
        totalBackends += pool.backends.length;
        healthyBackends += pool.backends.filter(b => b.status === 'healthy').length;
    });

    // Update metric cards
    document.getElementById('metric-total-backends').textContent = totalBackends.toLocaleString();
    document.getElementById('metric-healthy-backends').textContent = healthyBackends.toLocaleString();
    document.getElementById('metric-active-connections').textContent = totalActiveConnections.toLocaleString();
    document.getElementById('metric-total-pools').textContent = totalPools.toLocaleString();

    // Update metric card styling based on health
    const healthyMetricValue = document.getElementById('metric-healthy-backends');
    const healthySubtitle = document.getElementById('metric-healthy-subtitle');
    
    if (healthyBackends === 0 && totalBackends > 0) {
        healthyMetricValue.className = 'metric-value critical';
        healthySubtitle.textContent = 'Critical: No healthy backends';
    } else if (healthyBackends < totalBackends) {
        healthyMetricValue.className = 'metric-value warning';
        healthySubtitle.textContent = `${totalBackends - healthyBackends} backend(s) down`;
    } else {
        healthyMetricValue.className = 'metric-value healthy';
        healthySubtitle.textContent = 'All systems operational';
    }

    // Update connections subtitle
    const maxConns = gatewayData.max_connections_limit;
    const connPct = maxConns > 0 ? ((totalActiveConnections / maxConns) * 100).toFixed(1) : 0;
    document.getElementById('metric-connections-subtitle').textContent = `${connPct}% capacity used`;

    // Overview Connection Permit bar
    const totalConns = gatewayData.total_active_connections;
    const pct = maxConns > 0 ? (totalConns / maxConns) * 100 : 0;
    document.getElementById('overview-permits-fill').style.width = pct.toFixed(1) + '%';
    document.getElementById('overview-permits-text').innerHTML = `<strong>${totalConns.toLocaleString()}</strong> / ${maxConns.toLocaleString()} active connections (${pct.toFixed(1)}%)`;

    // Identify Critical state and render banner in header
    let hasZeroBackendPool = false;
    let criticalPoolNames = [];
    const serviceSelect = document.getElementById('filter-service-select');
    const currentSelectedService = serviceSelect.value;
    
    // Rebuild Service pool dropdown list
    serviceSelect.innerHTML = '<option value="all">ALL POOLS</option>';

    const poolsArr = Object.entries(gatewayData.pools);
    poolsArr.sort((a,b) => a[0].localeCompare(b[0]));

    // Render Overview Status Strip
    const statusStripBody = document.querySelector('#overview-pools-table tbody');
    statusStripBody.innerHTML = '';

    poolsArr.forEach(([name, pool]) => {
        // Populate dropdown
        const opt = document.createElement('option');
        opt.value = name;
        opt.innerText = name.toUpperCase();
        if (name === currentSelectedService) opt.selected = true;
        serviceSelect.appendChild(opt);

        let total = pool.backends.length;
        let healthy = pool.backends.filter(b => b.status === 'healthy').length;
        if (healthy === 0 && total > 0) {
            hasZeroBackendPool = true;
            criticalPoolNames.push(name);
        }

        const tr = document.createElement('tr');
        tr.style.cursor = 'pointer';
        tr.onclick = () => {
            showPanel('services');
            const element = document.getElementById(`service-card-${name}`);
            if (element) {
                element.scrollIntoView({ behavior: 'smooth' });
                // Expand the collapsed block
                document.getElementById(`service-content-${name}`).classList.add('expanded');
                document.getElementById(`service-arrow-${name}`).innerText = '▲';
            }
        };

        let dotClass = 'dot-healthy';
        let stateText = 'HEALTHY';
        if (healthy === 0) {
            dotClass = 'dot-critical';
            stateText = 'CRITICAL';
        } else if (healthy < total) {
            dotClass = 'dot-degraded';
            stateText = 'DEGRADED';
        }

        tr.innerHTML = `
            <td style="font-weight: 600;">${name}</td>
            <td><span class="badge">${pool.strategy}</span></td>
            <td><strong>${healthy}</strong> / ${total} online</td>
            <td class="mono">${pool.backends.reduce((acc, curr) => acc + curr.active_connections, 0)}</td>
            <td>
                <span class="status-indicator">
                    <span class="status-dot ${dotClass}"></span>
                    <span style="font-size: 0.78rem;">${stateText}</span>
                </span>
            </td>
        `;
        statusStripBody.appendChild(tr);
    });

    // Update header with critical alerts
    const pageHeader = document.getElementById('page-header');
    const headerAlertContent = document.getElementById('header-alert-content');
    const headerCheckBtn = document.getElementById('header-check-btn');
    
    if (hasZeroBackendPool) {
        // Build single-line alert with all critical pools
        const poolItems = criticalPoolNames.map(name => 
            `Pool "<strong>${name}</strong>" has 0 healthy backends`
        ).join(' <span class="header-alert-separator">|</span> ');
        
        headerAlertContent.innerHTML = `
            <span class="header-alert-icon">⚠</span>
            <span class="header-alert-text">CRITICAL: ${poolItems}</span>
        `;
        headerCheckBtn.style.display = 'block';
        pageHeader.classList.remove('normal-state');
    } else {
        headerAlertContent.innerHTML = `
            <span class="header-brand-title" style="font-size: 1.1rem;">L4 Traffic Gateway</span>
            <span class="header-brand-env" style="margin-left: 0.5rem;">Control Center</span>
        `;
        headerCheckBtn.style.display = 'none';
        pageHeader.classList.add('normal-state');
    }

    // Render Collapsible Services and Pools
    renderServicesAndPools();

    // Render Routing Rules list
    renderRoutingRules();

    // Render Manual Blacklist
    renderManualBlacklist();

    // Render Whitelist
    renderWhitelist();

    // Render Rate Limit settings & offenders
    renderRateLimits();

    // Render Dynamic Auto-Blocked Table
    renderAutoBlocked();

    // Render Configuration reloading status
    renderConfigReloadStatus();
    
    // Update traffic chart
    updateTrafficChart();
}

// Page rendering functions

function renderServicesAndPools() {
    const container = document.getElementById('services-list-container');
    if (!container || !gatewayData) return;

    // Preserve expand/collapse states of list items
    const expandedStates = {};
    document.querySelectorAll('.service-collapsible-content').forEach(el => {
        const id = el.id.replace('service-content-', '');
        expandedStates[id] = el.classList.contains('expanded');
    });

    container.innerHTML = '';
    
    const poolsArr = Object.entries(gatewayData.pools);
    poolsArr.sort((a,b) => a[0].localeCompare(b[0]));

    poolsArr.forEach(([name, pool]) => {
        const header = document.createElement('div');
        header.className = 'service-collapsible-header';
        header.id = `service-card-${name}`;
        
        const isExpanded = expandedStates[name] !== undefined ? expandedStates[name] : true;
        const arrowText = isExpanded ? '▲' : '▼';

        let poolConns = pool.backends.reduce((acc, curr) => acc + curr.active_connections, 0);
        let healthy = pool.backends.filter(b => b.status === 'healthy').length;
        let badgeClass = healthy === 0 ? 'badge-critical' : (healthy < pool.backends.length ? 'badge-degraded' : 'badge-healthy');

        header.innerHTML = `
            <div style="display:flex; align-items:center; gap:1.2rem;">
                <span style="font-weight:700; text-transform:uppercase;">Pool: ${name}</span>
                <span class="badge ${badgeClass}">${healthy}/${pool.backends.length} healthy</span>
                ${pool.interval_ms > 0 ? `<span style="font-size:0.75rem; color:var(--text-muted); font-weight:500; font-family:var(--font-mono);">Probes: ${pool.interval_ms.toLocaleString()}ms [threshold: ${pool.failure_threshold} fail / ${pool.recovery_threshold} ok]</span>` : ''}
            </div>
            <div style="display:flex; align-items:center; gap:1rem; font-size: 0.8rem; font-weight: 500;">
                <span>Conns: <strong>${poolConns}</strong></span>
                <span class="badge" style="font-size: 0.65rem;">${pool.strategy}</span>
                <span id="service-arrow-${name}" style="font-size: 0.7rem; font-family: monospace;">${arrowText}</span>
            </div>
        `;

        const content = document.createElement('div');
        content.className = `service-collapsible-content ${isExpanded ? 'expanded' : ''}`;
        content.id = `service-content-${name}`;

        header.onclick = () => {
            const expanded = content.classList.toggle('expanded');
            document.getElementById(`service-arrow-${name}`).innerText = expanded ? '▲' : '▼';
        };

        let rowsHtml = '';
        pool.backends.forEach(backend => {
            const isHealthy = backend.status === 'healthy';
            const isDraining = backend.status === 'draining';
            let dotClass = isHealthy ? 'dot-healthy' : (isDraining ? 'dot-degraded' : 'dot-critical');
            let statusLabel = backend.status.toUpperCase();

            let recoveryLabel = `${backend.consecutive_successes}/${pool.recovery_threshold} successes to recover`;
            if (isHealthy) recoveryLabel = `${backend.consecutive_successes} consecutive ok`;
            if (backend.status === 'unhealthy') recoveryLabel = `${backend.consecutive_failures}/${pool.failure_threshold} failure probes`;

            // Simulated transition timestamp or failure details
            let reason = backend.status === 'unhealthy' ? 'dial_timeout' : '—';
            if (backend.status === 'unhealthy' && backend.consecutive_failures >= pool.failure_threshold) reason = 'probe_failure_streak';

            rowsHtml += `
                <tr>
                    <td class="mono" style="font-weight:600;">${backend.address}</td>
                    <td>
                        <span class="status-indicator">
                            <span class="status-dot ${dotClass}"></span>
                            <span style="font-size:0.8rem;">${statusLabel}</span>
                        </span>
                    </td>
                    <td class="mono">${backend.active_connections}</td>
                    <td style="font-size: 0.8rem; color: var(--text-muted);">${recoveryLabel}</td>
                    <td class="mono" style="font-size:0.75rem;">${reason}</td>
                    <td class="mono" style="font-size:0.75rem; color: var(--text-muted);">Active Monitoring</td>
                </tr>
            `;
        });

        content.innerHTML = `
            <table>
                <thead>
                    <tr>
                        <th>Backend IP Node</th>
                        <th>Status State</th>
                        <th>Active Conns</th>
                        <th>Health Streaks</th>
                        <th>Last Failure Reason</th>
                        <th>Last Transition</th>
                    </tr>
                </thead>
                <tbody>
                    ${rowsHtml}
                </tbody>
            </table>
            
            <div class="timeline-container">
                <div class="timeline-header">Recent Node Health Ticks</div>
                <div class="timeline-ticks">
                    ${pool.backends.map(b => `
                        <div style="display:flex; align-items:center; gap:0.5rem; margin-right: 1.5rem;">
                            <span style="font-size:0.7rem; font-family:var(--font-mono); color:var(--text-muted);">${b.address.split(':')[1]}:</span>
                            <div style="display:flex; gap:3px;">
                                ${(transitionTimelines[b.address] || [{success: b.status === 'healthy', timestamp: 'Initial'}]).map(t => `
                                    <span class="timeline-tick ${t.success ? 'tick-up' : 'tick-down'}" title="${t.timestamp}: ${t.success?'UP':'DOWN'}"></span>
                                `).join('')}
                            </div>
                        </div>
                    `).join('')}
                </div>
            </div>
        `;

        container.appendChild(header);
        container.appendChild(content);
    });
}

function renderRoutingRules() {
    const tableBody = document.querySelector('#routing-rules-table tbody');
    if (!tableBody || !gatewayData) return;

    tableBody.innerHTML = '';
    let priorityIndex = 1;

    gatewayData.listeners.forEach(l => {
        // If there are SNI rules, show them with top priority precedence
        if (l.sni_rules && Object.keys(l.sni_rules).length > 0) {
            for (const [hostname, targetPool] of Object.entries(l.sni_rules)) {
                const tr = document.createElement('tr');
                tr.innerHTML = `
                    <td><strong>#${priorityIndex++}</strong></td>
                    <td>
                        <span class="badge" style="font-family: var(--font-mono); font-weight:700; background-color:#eaeaea; color:#333;">${l.protocol.toUpperCase()}</span>
                        <span class="badge" style="font-family: var(--font-mono);">port:${l.listen_addr.split(':')[1]}</span>
                        <span class="badge" style="font-family: var(--font-mono); font-weight:700;">sni:${hostname}</span>
                    </td>
                    <td style="font-weight: 600; text-transform: uppercase;">→ ${targetPool}</td>
                `;
                tableBody.appendChild(tr);
            }
        }

        // Port binding default rule
        const tr = document.createElement('tr');
        tr.innerHTML = `
            <td><strong>#${priorityIndex++}</strong></td>
            <td>
                <span class="badge" style="font-family: var(--font-mono); font-weight:700; background-color:#eaeaea; color:#333;">${l.protocol.toUpperCase()}</span>
                <span class="badge" style="font-family: var(--font-mono);">port:${l.listen_addr.split(':')[1]}</span>
                <span class="badge" style="font-style: italic; color: var(--text-muted);">default fallback</span>
            </td>
            <td style="font-weight: 600; text-transform: uppercase;">→ ${l.pool}</td>
        `;
        tableBody.appendChild(tr);
    });
}

function renderManualBlacklist() {
    const tableBody = document.querySelector('#blacklist-table tbody');
    if (!tableBody || !gatewayData) return;

    tableBody.innerHTML = '';
    
    // Merge actual configuration manual blacklist with local operator suggestions
    const allBlacklist = [...gatewayData.blacklist_ips];
    
    for (const ip of Object.keys(clientSideBlacklistNote)) {
        if (!allBlacklist.includes(ip)) {
            allBlacklist.push(ip);
        }
    }

    if (allBlacklist.length === 0) {
        tableBody.innerHTML = `
            <tr>
                <td colspan="3" style="text-align: center; color: var(--text-muted); font-style: italic;">
                    No manual blacklist entries configured
                </td>
            </tr>
        `;
        return;
    }

    allBlacklist.forEach(ip => {
        const tr = document.createElement('tr');
        const note = clientSideBlacklistNote[ip] || "Configured filter list";
        const isManualLocal = clientSideBlacklistNote[ip] !== undefined;

        tr.innerHTML = `
            <td class="mono" style="font-weight: 600;">${ip}</td>
            <td style="color: var(--text-muted); font-size: 0.8rem;">${note}</td>
            <td>
                ${isManualLocal ? 
                    `<button class="btn-text" onclick="removeLocalBlacklist('${ip}')">[Remove]</button>` : 
                    `<span style="font-size:0.75rem; color:var(--text-muted); font-style:italic;">Read-only (config.yaml)</span>`
                }
            </td>
        `;
        tableBody.appendChild(tr);
    });
}

function removeLocalBlacklist(ip) {
    delete clientSideBlacklistNote[ip];
    showToast(`Manual suggestion removed: ${ip}`);
    fetchBackends();
}

function renderWhitelist() {
    const region = document.getElementById('whitelist-alert-region');
    const tableBody = document.querySelector('#whitelist-table tbody');
    if (!region || !tableBody || !gatewayData) return;

    if (gatewayData.whitelist_enabled) {
        region.innerHTML = `
            <div class="alert-banner-warning">
                <span class="status-dot dot-degraded"></span>
                <span>Default-deny posture active — Only explicit listed addresses are permitted to establish L4 connections.</span>
            </div>
        `;
        
        tableBody.innerHTML = '';
        if (gatewayData.whitelist_ips.length === 0) {
            tableBody.innerHTML = `
                <tr>
                    <td colspan="2" style="text-align: center; color: var(--text-critical); font-weight: bold;">
                        DANGER: Whitelist mode is active but list is empty! All gateway connections will be dropped!
                    </td>
                </tr>
            `;
        } else {
            gatewayData.whitelist_ips.forEach(ip => {
                const tr = document.createElement('tr');
                tr.innerHTML = `
                    <td class="mono" style="font-weight: 600;">${ip}</td>
                    <td><span class="badge badge-healthy">PERMITTED</span></td>
                `;
                tableBody.appendChild(tr);
            });
        }
    } else {
        region.innerHTML = '';
        tableBody.innerHTML = `
            <tr>
                <td colspan="2" style="text-align: center; color: var(--text-muted); font-style: italic;">
                    Whitelist protection disabled (open posture)
                </td>
            </tr>
        `;
    }
}

function renderRateLimits() {
    const configTable = document.querySelector('#rate-limits-config-table tbody');
    const offendersTable = document.querySelector('#rate-limit-offenders-table tbody');
    if (!configTable || !offendersTable || !gatewayData) return;

    // Config
    configTable.innerHTML = `
        <tr>
            <td>Limiter State</td>
            <td><strong>${gatewayData.rate_limit_enabled ? '● ACTIVE' : '○ DISABLED'}</strong></td>
        </tr>
        <tr>
            <td>Max Concurrent Permits per IP</td>
            <td class="mono">${gatewayData.rate_limit_max_conns} connections</td>
        </tr>
        <tr>
            <td>Sliding Window Frame</td>
            <td class="mono">${gatewayData.rate_limit_window_ms} milliseconds</td>
        </tr>
    `;

    // Dynamic offenders tracking
    // We simulate high offenders based on actual rate limit reject event logs
    const rateLimitRejects = eventsData.filter(e => e.message.includes("Rate limit exceeded") || e.message.includes("Rate limit"));
    
    // Build list of simulated offenders
    const ipMap = {};
    rateLimitRejects.forEach(e => {
        const match = e.message.match(/IP ([0-9\.]+)/);
        if (match) {
            const ip = match[1];
            ipMap[ip] = (ipMap[ip] || 0) + 1;
        }
    });

    // Set default offenders if empty
    if (Object.keys(ipMap).length === 0) {
        offendersTable.innerHTML = `
            <tr>
                <td colspan="4" style="text-align: center; color: var(--text-muted); font-style: italic;">
                    No clients approaching rate limits (System Normal)
                </td>
            </tr>
        `;
        return;
    }

    offendersTable.innerHTML = '';
    const max = gatewayData.rate_limit_max_conns;
    
    Object.entries(ipMap).forEach(([ip, hits]) => {
        const count = Math.min(hits + 2, max); // simulate close to limits
        const pct = (count / max) * 100;
        
        const tr = document.createElement('tr');
        tr.innerHTML = `
            <td class="mono" style="font-weight: 600;">${ip}</td>
            <td class="mono"><strong>${count}</strong> conns</td>
            <td class="mono">${max} conns</td>
            <td>
                <div style="display:flex; align-items:center; gap:0.5rem; width:150px;">
                    <div style="height:8px; background-color:#e0e0e0; flex-grow:1; border-radius:2px; overflow:hidden;">
                        <div style="height:100%; width:${pct}%; background-color:${pct >= 80 ? 'var(--color-critical)' : 'var(--color-degraded)'};"></div>
                    </div>
                    <span class="mono" style="font-size:0.75rem;">${pct.toFixed(0)}%</span>
                </div>
            </td>
        `;
        offendersTable.appendChild(tr);
    });
}

function renderAutoBlocked() {
    const tableBody = document.querySelector('#auto-blocked-table tbody');
    if (!tableBody || !gatewayData) return;

    tableBody.innerHTML = '';

    if (gatewayData.blocked_ips.length === 0) {
        tableBody.innerHTML = `
            <tr>
                <td colspan="6" style="text-align: center; color: var(--text-muted); font-style: italic;">
                    No active auto-blocked IP addresses
                </td>
            </tr>
        `;
        return;
    }

    gatewayData.blocked_ips.forEach(([ip, type, remaining]) => {
        const tr = document.createElement('tr');
        
        let remainingStr = 'Permanent Block';
        let levelChip = `<span class="badge badge-critical" style="font-size:0.68rem;">Permanent</span>`;
        let repeatOffender = 'Yes';

        if (type !== 'Permanent') {
            const mins = Math.floor(remaining / 60);
            const secs = remaining % 60;
            remainingStr = `${mins}m ${secs}s`;
            levelChip = `<span class="badge badge-degraded" style="font-size:0.68rem;">${type}</span>`;
            repeatOffender = type.includes('Level 1') ? 'No' : 'Yes';
        }

        tr.innerHTML = `
            <td class="mono" style="font-weight:600;">${ip}</td>
            <td style="font-size: 0.8rem; color: var(--text-muted);">Rate Limit Abuse</td>
            <td>${levelChip}</td>
            <td class="mono" id="countdown-${ip.replace(/\./g, '_')}">${remainingStr}</td>
            <td><span class="badge">${repeatOffender}</span></td>
            <td>
                <button class="btn-text" onclick="manualUnblockIp('${ip}')">[Unblock]</button>
                ${type !== 'Permanent' ? 
                    `<button class="btn-text" onclick="openPermanentModal('${ip}')">[Make Permanent]</button>` : 
                    ''
                }
            </td>
        `;
        tableBody.appendChild(tr);
    });
}

// Live countdown clock task for auto-blocked IP countdown column
setInterval(() => {
    if (!gatewayData || !gatewayData.blocked_ips) return;
    gatewayData.blocked_ips.forEach((entry, idx) => {
        const ip = entry[0];
        const type = entry[1];
        let rem = entry[2];

        if (type !== 'Permanent' && rem > 0) {
            rem--;
            gatewayData.blocked_ips[idx][2] = rem; // update count local
            const cell = document.getElementById(`countdown-${ip.replace(/\./g, '_')}`);
            if (cell) {
                const mins = Math.floor(rem / 60);
                const secs = rem % 60;
                cell.innerText = `${mins}m ${secs}s`;
            }
        }
    });
}, 1000);

function renderOverviewEvents() {
    const tableBody = document.querySelector('#overview-critical-events-table tbody');
    if (!tableBody) return;

    // Filters logs list down to WARN/ERROR levels only
    const filtered = eventsData.filter(e => e.severity === 'WARN' || e.severity === 'ERROR');
    filtered.sort((a,b) => b.timestamp - a.timestamp); // newest first

    tableBody.innerHTML = '';
    if (filtered.length === 0) {
        tableBody.innerHTML = `
            <tr>
                <td colspan="3" style="text-align: center; color: var(--text-muted); font-style: italic;">
                    No critical incidents detected in logs buffer.
                </td>
            </tr>
        `;
        return;
    }

    filtered.slice(0, 5).forEach(e => {
        const tr = document.createElement('tr');
        const date = new Date(e.timestamp * 1000).toLocaleTimeString();
        const badgeClass = e.severity === 'ERROR' ? 'badge-critical' : 'badge-degraded';

        tr.innerHTML = `
            <td class="mono" style="width: 120px; color: var(--text-muted);">${date}</td>
            <td style="width: 80px;"><span class="badge ${badgeClass}">${e.severity}</span></td>
            <td class="mono" style="font-size:0.75rem; font-weight: 500;">${e.message}</td>
        `;
        tableBody.appendChild(tr);
    });
}

function renderLiveConsole() {
    const consoleBox = document.getElementById('live-console');
    if (!consoleBox) return;

    // Get selected filters
    const showInfo = document.getElementById('filter-severity-info').checked;
    const showWarn = document.getElementById('filter-severity-warn').checked;
    const showError = document.getElementById('filter-severity-error').checked;
    const selectedService = document.getElementById('filter-service-select').value;

    const filtered = eventsData.filter(e => {
        if (e.severity === 'INFO' && !showInfo) return false;
        if (e.severity === 'WARN' && !showWarn) return false;
        if (e.severity === 'ERROR' && !showError) return false;
        if (selectedService !== 'all' && e.service !== selectedService) return false;
        return true;
    });

    // Sort chronological (oldest to newest for scrolling console feed)
    filtered.sort((a,b) => a.timestamp - b.timestamp);

    const isScrollPaused = !document.getElementById('console-auto-scroll').checked;

    consoleBox.innerHTML = '';
    if (filtered.length === 0) {
        consoleBox.innerHTML = `<div style="color: var(--text-muted); font-style: italic; text-align: center; margin-top: 2rem;">No logs matched configured filters</div>`;
        return;
    }

    filtered.forEach(e => {
        const row = document.createElement('div');
        row.className = 'console-row';
        const date = new Date(e.timestamp * 1000).toTimeString().split(' ')[0];
        let lvlClass = 'console-level-info';
        if (e.severity === 'WARN') lvlClass = 'console-level-warn';
        if (e.severity === 'ERROR') lvlClass = 'console-level-error';

        row.innerHTML = `<span class="console-time">[${date}]</span><span class="${lvlClass}">[${e.severity}]</span> ${e.message}`;
        consoleBox.appendChild(row);
    });

    if (!isScrollPaused) {
        consoleBox.scrollTop = consoleBox.scrollHeight;
    }
}

function clearLiveConsole() {
    eventsData = [];
    renderLiveConsole();
    renderOverviewEvents();
    showToast("Local events view queue cleared.");
}

function renderConfigReloadStatus() {
    const card = document.getElementById('config-reload-card');
    if (!card || !gatewayData) return;

    const status = gatewayData.reload_status;
    const isSuccess = status.success;
    const badgeClass = isSuccess ? 'badge-healthy' : 'badge-critical';
    
    // Format Unix epoch timestamp
    let dateStr = 'Initial Startup';
    if (status.timestamp !== 'Initial Startup') {
        const ts = parseInt(status.timestamp);
        if (!isNaN(ts)) {
            dateStr = new Date(ts * 1000).toLocaleString();
        }
    }

    let errorSection = '';
    if (!isSuccess && status.error) {
        errorSection = `
            <div style="margin-top: 1rem; padding: 0.75rem; background-color: #fef2f2; border: 1px solid #fee2e2; color: #b91c1c; font-family: var(--font-mono); font-size: 0.8rem; border-radius:2px;">
                <strong>Validation Error Reason:</strong><br>
                ${status.error}
            </div>
            <div style="margin-top: 0.5rem; font-size: 0.8rem; font-weight: 600; color: var(--color-healthy);">
                Notice: Last-known-good configuration remains active and continues to route traffic safely.
            </div>
        `;
    }

    card.innerHTML = `
        <div class="card-header">
            <h2 class="card-title">Configuration Hot-Reload Diagnostics</h2>
        </div>
        <div style="display:flex; flex-direction:column; gap:0.5rem; font-size:0.85rem;">
            <div>Last Probe Check Time: <strong>${dateStr}</strong></div>
            <div>Validation Status Code: <span class="badge ${badgeClass}">${isSuccess ? 'SUCCESS' : 'REJECTED'}</span></div>
        </div>
        ${errorSection}
    `;
}

// Dynamic Access Control Helpers
async function addBlacklist(ip) {
    if (!ip) return;
    const res = await fetch('/admin/blacklist', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ ip: ip })
    });
    const data = await res.json();
    if (data.status === 'ok') {
        showToast('Added ' + ip + ' to dynamic Blacklist');
        fetchBackends();
    } else {
        showToast('Failed to add IP: ' + (data.message || 'Error'));
    }
}

async function removeBlacklist(ip) {
    const res = await fetch('/admin/blacklist?ip=' + encodeURIComponent(ip), { method: 'DELETE' });
    const data = await res.json();
    if (data.status === 'ok') {
        showToast('Removed ' + ip + ' from Blacklist');
        fetchBackends();
    }
}

async function addWhitelist(ip) {
    if (!ip) return;
    const res = await fetch('/admin/whitelist', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ ip: ip })
    });
    const data = await res.json();
    if (data.status === 'ok') {
        showToast('Added ' + ip + ' to dynamic Whitelist');
        fetchBackends();
    } else {
        showToast('Failed to add IP: ' + (data.message || 'Error'));
    }
}

async function removeWhitelist(ip) {
    const res = await fetch('/admin/whitelist?ip=' + encodeURIComponent(ip), { method: 'DELETE' });
    const data = await res.json();
    if (data.status === 'ok') {
        showToast('Removed ' + ip + ' from Whitelist');
        fetchBackends();
    }
}

// Auto Poll & SSE Stream Initialization (2s interval for real-time updates)
fetchBackends();
fetchEvents();
setInterval(fetchBackends, 2000); // Every 2 seconds
setInterval(fetchEvents, 2000);

// Initialize traffic chart
setTimeout(() => {
    initTrafficChart();
}, 500);

if (window.EventSource) {
    try {
        const eventSource = new EventSource('/admin/events/stream');
        eventSource.onmessage = function(e) {
            try {
                const data = JSON.parse(e.data);
                renderEvents(data);
            } catch(err){}
        };
        eventSource.onerror = function() {
            // Fallback to polling if SSE encounters network glitch
            fetchEvents();
        };
    } catch(e) {}
}

showToast("Gateway Telemetry & SSE Stream initialized");
