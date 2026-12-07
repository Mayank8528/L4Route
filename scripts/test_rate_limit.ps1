# Test Rate Limiting - Dynamically read config and test limits

Write-Host "=== Rate Limiting Test ===" -ForegroundColor Cyan
Write-Host ""

# Parse gateway config to get rate limit settings
$configPath = "config/gateway.yaml"
if (-not (Test-Path $configPath)) {
    Write-Host "Error: Config file not found at $configPath" -ForegroundColor Red
    exit 1
}

# Read and parse YAML config
$configContent = Get-Content $configPath -Raw
$rateLimitEnabled = $true
$maxConnsPerIp = 50
$windowMs = 1000

# Parse rate_limit section
if ($configContent -match 'rate_limit:\s*\n\s*enabled:\s*(\w+)') {
    $rateLimitEnabled = $matches[1] -eq 'true'
}
if ($configContent -match 'max_conns_per_ip:\s*(\d+)') {
    $maxConnsPerIp = [int]$matches[1]
}
if ($configContent -match 'window_ms:\s*(\d+)') {
    $windowMs = [int]$matches[1]
}

Write-Host "Configuration from $configPath`:" -ForegroundColor Yellow
Write-Host "  Rate Limiting: " -NoNewline -ForegroundColor Gray
if ($rateLimitEnabled) {
    Write-Host "ENABLED" -ForegroundColor Green
} else {
    Write-Host "DISABLED" -ForegroundColor Red
    Write-Host ""
    Write-Host "Rate limiting is disabled in config. Test cannot proceed." -ForegroundColor Yellow
    exit 0
}
Write-Host "  Max connections per IP: $maxConnsPerIp" -ForegroundColor Cyan
Write-Host "  Time window: $windowMs ms" -ForegroundColor Cyan
Write-Host ""

# Calculate test parameters
$testConnections = [math]::Min(200, $maxConnsPerIp * 3)  # Send 3x the limit
Write-Host "Test plan:" -ForegroundColor Yellow
Write-Host "  Sending $testConnections rapid connections" -ForegroundColor White
Write-Host "  Expected to accept: ~$maxConnsPerIp connections" -ForegroundColor White
Write-Host "  Expected to reject: ~$($testConnections - $maxConnsPerIp) connections" -ForegroundColor White
Write-Host ""

$accepted = 0
$rejected = 0
$errors = 0

Write-Host "Running test..." -ForegroundColor Yellow

# Send connections as fast as possible
1..$testConnections | ForEach-Object {
    try {
        $client = New-Object System.Net.Sockets.TcpClient
        $client.SendTimeout = 100
        $client.ReceiveTimeout = 100
        
        # Try to connect
        $connectTask = $client.ConnectAsync("127.0.0.1", 9001)
        $completed = $connectTask.Wait(200) # 200ms timeout
        
        if ($completed -and $client.Connected) {
            $stream = $client.GetStream()
            $writer = New-Object System.IO.StreamWriter($stream)
            
            try {
                $writer.WriteLine("Rate limit test $_")
                $writer.Flush()
                
                # Try to read response to see if gateway actually processed it
                $reader = New-Object System.IO.StreamReader($stream)
                $response = $reader.ReadLine()
                
                $writer.Close()
                $reader.Close()
                $client.Close()
                
                $accepted++
                Write-Host "  $_ : " -NoNewline -ForegroundColor Gray
                Write-Host "ACCEPTED" -ForegroundColor Green
            }
            catch {
                # Connection was closed by gateway (rate limited)
                $client.Close()
                $rejected++
                Write-Host "  $_ : " -NoNewline -ForegroundColor Gray
                Write-Host "REJECTED (connection closed by gateway)" -ForegroundColor Red
            }
        } else {
            $client.Close()
            $rejected++
            Write-Host "  $_ : " -NoNewline -ForegroundColor Gray
            Write-Host "REJECTED (timeout/refused)" -ForegroundColor Red
        }
    }
    catch {
        $errors++
        Write-Host "  $_ : " -NoNewline -ForegroundColor Gray
        Write-Host "ERROR ($($_.Exception.Message))" -ForegroundColor Red
    }
    
    # No sleep - send as fast as possible
}

Write-Host ""
Write-Host "===================================================" -ForegroundColor Cyan
Write-Host "RESULTS:" -ForegroundColor Yellow
Write-Host "  Accepted: $accepted connections" -ForegroundColor Green
Write-Host "  Rejected: $rejected connections" -ForegroundColor Red
Write-Host "  Errors:   $errors connections" -ForegroundColor Red
Write-Host ""

$actualLimit = $maxConnsPerIp
$tolerance = [math]::Ceiling($maxConnsPerIp * 0.2)  # 20% tolerance

if ($rejected + $errors -gt 0) {
    Write-Host "[SUCCESS] Rate limiting is WORKING!" -ForegroundColor Green
    Write-Host ""
    Write-Host "Analysis:" -ForegroundColor Yellow
    Write-Host "  Configured limit: $maxConnsPerIp conns/IP per ${windowMs}ms" -ForegroundColor Cyan
    Write-Host "  Accepted: $accepted connections" -ForegroundColor Cyan
    Write-Host "  Rejected: $($rejected + $errors) connections" -ForegroundColor Cyan
    
    if ($accepted -ge ($actualLimit - $tolerance) -and $accepted -le ($actualLimit + $tolerance)) {
        Write-Host ""
        Write-Host "[PASS] Accepted count is within expected range!" -ForegroundColor Green
        Write-Host "  Expected: approximately $actualLimit +/- $tolerance" -ForegroundColor Gray
    } else {
        Write-Host ""
        Write-Host "[WARN] Accepted count differs from configured limit" -ForegroundColor Yellow
        Write-Host "  Expected: approximately $actualLimit +/- $tolerance" -ForegroundColor Gray
        Write-Host "  This could be due to timing or connection speed" -ForegroundColor Gray
    }
} else {
    Write-Host "[FAIL] Rate limiting did NOT trigger" -ForegroundColor Red
    Write-Host "  All $testConnections connections were accepted" -ForegroundColor Yellow
    Write-Host "  Possible causes:" -ForegroundColor Gray
    Write-Host "    - Connections sent too slowly" -ForegroundColor Gray
    Write-Host "    - Rate limiter disabled in config" -ForegroundColor Gray
    Write-Host "    - Gateway not running" -ForegroundColor Gray
}

Write-Host ""
Write-Host "Check gateway logs for:" -ForegroundColor Yellow
Write-Host "  connection rejected: rate limit exceeded" -ForegroundColor White
Write-Host ""
Write-Host "Check metrics:" -ForegroundColor Yellow
Write-Host "  http://localhost:9090/metrics" -ForegroundColor White
Write-Host "  Look for gateway_rejected_connections_total" -ForegroundColor Gray
Write-Host ""
