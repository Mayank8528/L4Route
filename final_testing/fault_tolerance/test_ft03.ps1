Write-Host "=== Running Test FT-03: Passive Failure Detection ===" -ForegroundColor Green

# 1. Build Gateway
Write-Host "Building Gateway..." -ForegroundColor Yellow
& .\scripts\build.ps1
if ($LASTEXITCODE -ne 0) {
    Write-Host "CMake C++ build failed!" -ForegroundColor Red
    exit 1
}

# 2. Start BOTH dummy backend instances on ports 10001 and 10002
Write-Host "Starting Dummy Backend 1 on port 10001..." -ForegroundColor Yellow
$backend1 = Start-Process build\dummy_backend.exe -ArgumentList "10001" -PassThru -NoNewWindow

Write-Host "Starting Dummy Backend 2 on port 10002..." -ForegroundColor Yellow
$backend2 = Start-Process build\dummy_backend.exe -ArgumentList "10002" -PassThru -NoNewWindow

# 3. Start Traffic Gateway with fast failure config
Write-Host "Starting Traffic Gateway with fast failure config..." -ForegroundColor Yellow
$gatewayProc = Start-Process build\traffic-gateway.exe -ArgumentList "--config final_testing/fault_tolerance/gateway_fast_health.yaml" -PassThru -NoNewWindow

# 4. Wait for processes to bind and initial active health checks to pass
Start-Sleep -Seconds 4

$exitCode = 1
try {
    # 5. Verify both backends are initially healthy
    Write-Host "Checking initial health status..." -ForegroundColor Cyan
    $status = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
    $userBackends = $status.pools."user-service-pool".backends

    $h1 = ($userBackends | Where-Object { $_.address -eq "127.0.0.1:10001" }).status
    $h2 = ($userBackends | Where-Object { $_.address -eq "127.0.0.1:10002" }).status
    Write-Host "Initial - Backend 10001: $h1, Backend 10002: $h2" -ForegroundColor Cyan

    if ($h1 -ne "healthy" -or $h2 -ne "healthy") {
        throw "Initial setup failed: Backends not healthy"
    }

    # 6. Kill Backend 1 (10001)
    Write-Host "Killing Backend 1 on port 10001..." -ForegroundColor Yellow
    Stop-Process -Id $backend1.Id -Force

    # 7. Immediately trigger client requests through the gateway
    # Since the active health check interval is 10 seconds, it won't check for a long time.
    # The failure transition must happen immediately when the gateway tries to dial 10001.
    Write-Host "Sending requests to trigger passive failure..." -ForegroundColor Cyan
    for ($i = 1; $i -le 3; $i++) {
        try {
            $headers = @{ "Connection" = "close" }
            $res = curl.exe -s "http://127.0.0.1:9001/" -m 2
            Write-Host "Request ${i} - Completed" -ForegroundColor Gray
        } catch {
            Write-Host "Request $i failed (expected when hitting 10001)" -ForegroundColor Gray
        }
    }

    # 8. Query status again to verify 10001 is immediately unhealthy
    Write-Host "Checking updated health status..." -ForegroundColor Cyan
    $status2 = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
    $userBackends2 = $status2.pools."user-service-pool".backends

    $h1_after = ($userBackends2 | Where-Object { $_.address -eq "127.0.0.1:10001" }).status
    $h2_after = ($userBackends2 | Where-Object { $_.address -eq "127.0.0.1:10002" }).status
    Write-Host "Post-Request - Backend 10001: $h1_after, Backend 10002: $h2_after" -ForegroundColor Cyan

    # Assertion
    if ($h1_after -eq "unhealthy" -and $h2_after -eq "healthy") {
        Write-Host "Assertion PASSED: Passive failure detected and dead server marked unhealthy immediately." -ForegroundColor Green
        Write-Host "Test FT-03: SUCCESS" -ForegroundColor Green
        $exitCode = 0
    } else {
        Write-Host "Assertion FAILED: Dead backend did not trigger passive health transition." -ForegroundColor Red
        $exitCode = 1
    }
} catch {
    Write-Host "Test execution failed: $_" -ForegroundColor Red
    $exitCode = 1
}

# 9. Cleanup
Write-Host "Cleaning up background processes..." -ForegroundColor Yellow
if ($backend1 -and -not $backend1.HasExited) {
    Stop-Process -Id $backend1.Id -Force
}
if ($backend2 -and -not $backend2.HasExited) {
    Stop-Process -Id $backend2.Id -Force
}
if ($gatewayProc -and -not $gatewayProc.HasExited) {
    Stop-Process -Id $gatewayProc.Id -Force
}

exit $exitCode
