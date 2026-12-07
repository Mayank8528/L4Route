Write-Host "=== Running Test FR-04: Least-Connections Strategy ===" -ForegroundColor Green

# 1. Build Gateway
Write-Host "Building Gateway..." -ForegroundColor Yellow
& .\scripts\build.ps1
if ($LASTEXITCODE -ne 0) {
    Write-Host "CMake C++ build failed!" -ForegroundColor Red
    exit 1
}

# 2. Start two dummy backend instances on ports 20001 and 20002
Write-Host "Starting Dummy Backend 1 on port 20001..." -ForegroundColor Yellow
$orderProc1 = Start-Process build\dummy_backend.exe -ArgumentList "20001" -PassThru -NoNewWindow

Write-Host "Starting Dummy Backend 2 on port 20002..." -ForegroundColor Yellow
$orderProc2 = Start-Process build\dummy_backend.exe -ArgumentList "20002" -PassThru -NoNewWindow

# 3. Start Traffic Gateway
Write-Host "Starting Traffic Gateway..." -ForegroundColor Yellow
$gatewayProc = Start-Process build\traffic-gateway.exe -ArgumentList "--config backend/gateway.yaml" -PassThru -NoNewWindow

# 4. Wait for processes to bind
Start-Sleep -Seconds 4

$exitCode = 1
$socket1 = $null
$socket2 = $null

try {
    # 5. Open TCP connection 1 to port 9002 (Gateway)
    Write-Host "Opening connection 1 to Gateway port 9002..." -ForegroundColor Cyan
    $socket1 = New-Object System.Net.Sockets.TcpClient
    $socket1.Connect("127.0.0.1", 9002)
    Start-Sleep -Seconds 1

    # Check metrics to find where connection 1 landed
    Write-Host "Checking active connection distribution via admin API..." -ForegroundColor Cyan
    $rawStatus = curl.exe -s "http://127.0.0.1:9090/admin/backends"
    Write-Host "Raw Status Response: $rawStatus" -ForegroundColor Gray
    $status = $rawStatus | ConvertFrom-Json
    $backends = $status.pools."order-service-pool".backends

    $connCount1 = 0
    $connCount2 = 0
    foreach ($b in $backends) {
        if ($b.address -eq "127.0.0.1:20001") { $connCount1 = $b.active_connections }
        if ($b.address -eq "127.0.0.1:20002") { $connCount2 = $b.active_connections }
    }
    Write-Host "Active connections - 20001: $connCount1, 20002: $connCount2" -ForegroundColor Cyan

    # Ensure exactly one connection is active
    if (($connCount1 + $connCount2) -ne 1) {
        throw "Imbalance setup failed: expected exactly 1 active connection, got $($connCount1 + $connCount2)."
    }

    # 6. Open TCP connection 2 to port 9002 (Gateway)
    # The Least-Connections strategy should route it to the other instance (connection count 0)
    Write-Host "Opening connection 2 to Gateway port 9002..." -ForegroundColor Cyan
    $socket2 = New-Object System.Net.Sockets.TcpClient
    $socket2.Connect("127.0.0.1", 9002)
    Start-Sleep -Seconds 1

    # Check metrics again
    $status2 = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
    $backends2 = $status2.pools."order-service-pool".backends

    $newCount1 = 0
    $newCount2 = 0
    foreach ($b in $backends2) {
        if ($b.address -eq "127.0.0.1:20001") { $newCount1 = $b.active_connections }
        if ($b.address -eq "127.0.0.1:20002") { $newCount2 = $b.active_connections }
    }
    Write-Host "Updated active connections - 20001: $newCount1, 20002: $newCount2" -ForegroundColor Cyan

    # Assertions: both should now have exactly 1 connection
    if ($newCount1 -eq 1 -and $newCount2 -eq 1) {
        Write-Host "Assertion PASSED: Least-Connections distributed load to the less-loaded backend instance." -ForegroundColor Green
        Write-Host "Test FR-04: SUCCESS" -ForegroundColor Green
        $exitCode = 0
    } else {
        Write-Host "Assertion FAILED: Connection was not routed to the less-loaded instance." -ForegroundColor Red
        $exitCode = 1
    }
} catch {
    Write-Host "Test execution failed: $_" -ForegroundColor Red
    $exitCode = 1
}

# 7. Cleanup
Write-Host "Closing TCP sockets..." -ForegroundColor Yellow
if ($socket1) { $socket1.Close() }
if ($socket2) { $socket2.Close() }

Write-Host "Cleaning up background processes..." -ForegroundColor Yellow
if ($orderProc1 -and -not $orderProc1.HasExited) {
    Stop-Process -Id $orderProc1.Id -Force
}
if ($orderProc2 -and -not $orderProc2.HasExited) {
    Stop-Process -Id $orderProc2.Id -Force
}
if ($gatewayProc -and -not $gatewayProc.HasExited) {
    Stop-Process -Id $gatewayProc.Id -Force
}

exit $exitCode
