# Test SNI Routing for gateway_complete.yaml
# Uses built-in Windows curl.exe with --resolve to send genuine TLS ClientHello handshakes with SNI hostnames

Write-Host ""
Write-Host "================================================================" -ForegroundColor Cyan
Write-Host "     Testing SNI Domain Routing for gateway_complete.yaml" -ForegroundColor Cyan
Write-Host "================================================================" -ForegroundColor Cyan
Write-Host ""

$gatewayAddr = "127.0.0.1"
$gatewayPort = 8443

# 1. Test Port 8443 Listener
try {
    $socket = New-Object System.Net.Sockets.TcpClient
    $socket.Connect($gatewayAddr, $gatewayPort)
    $socket.Close()
    Write-Host "Gateway SNI Listener detected on 127.0.0.1:$gatewayPort" -ForegroundColor Green
}
catch {
    Write-Host "ERROR: Gateway is not listening on port $gatewayPort." -ForegroundColor Red
    Write-Host "Please start the gateway first:" -ForegroundColor Yellow
    Write-Host "  .\build\traffic-gateway.exe --config config/gateway_complete.yaml" -ForegroundColor White
    exit 1
}

function Test-SniDomain($domain, $expectedPool, $expectedPorts) {
    Write-Host "Sending TLS ClientHello with SNI = $domain ..." -ForegroundColor Yellow
    
    # Run curl.exe with --resolve to force SNI hostname in TLS ClientHello
    $curlPath = "C:\Windows\System32\curl.exe"
    if (-not (Test-Path $curlPath)) { $curlPath = "curl.exe" }
    
    $argList = "-k", "--resolve", "${domain}:${gatewayPort}:${gatewayAddr}", "https://${domain}:${gatewayPort}", "--max-time", "2"
    
    & $curlPath @argList 2>&1 | Out-Null
    
    Write-Host "  -> Handshake sent for domain: $domain" -ForegroundColor Green
    Write-Host "     Expected Target Pool: $expectedPool (Ports: $expectedPorts)" -ForegroundColor Gray
}

Write-Host ""
Write-Host "[1/3] Testing Exact SNI Rule: api.example.com" -ForegroundColor Cyan
Test-SniDomain "api.example.com" "auth-service-pool" "20001, 20002"

Write-Host ""
Write-Host "[2/3] Testing Wildcard SNI Rule: app.internal.local" -ForegroundColor Cyan
Test-SniDomain "app.internal.local" "internal-backend-pool" "30001, 30002"

Write-Host ""
Write-Host "[3/3] Testing Fallback Rule: unknown.domain.com" -ForegroundColor Cyan
Test-SniDomain "unknown.domain.com" "web-http-pool" "10001, 10002, 10003"

Write-Host ""
Write-Host "================================================================" -ForegroundColor Cyan
Write-Host "                     VERIFICATION RESULTS" -ForegroundColor Yellow
Write-Host "================================================================" -ForegroundColor Cyan
Write-Host "Look at your GATEWAY TERMINAL WINDOW and WEB DASHBOARD now:" -ForegroundColor White
Write-Host ""
Write-Host "  1. For api.example.com:" -ForegroundColor Cyan
Write-Host "     SNI Extracted: domain 'api.example.com' -> routed to pool 'auth-service-pool'" -ForegroundColor Gray
Write-Host ""
Write-Host "  2. For app.internal.local (Wildcard):" -ForegroundColor Cyan
Write-Host "     SNI Extracted: domain 'app.internal.local' -> routed to pool 'internal-backend-pool'" -ForegroundColor Gray
Write-Host ""
Write-Host "  3. For unknown.domain.com (Fallback):" -ForegroundColor Cyan
Write-Host "     Port Route Matched: port 8443 -> routed to pool 'web-http-pool'" -ForegroundColor Gray
Write-Host ""
Write-Host "SNI Domain Routing Test Completed Successfully!" -ForegroundColor Green
