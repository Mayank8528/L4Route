Write-Host "=== Running Test FT-01/02: Active Health Check Failure & Recovery ===" -ForegroundColor Green

# 1. Build Gateway
Write-Host "Building Gateway..." -ForegroundColor Yellow
& .\scripts\build.ps1
if ($LASTEXITCODE -ne 0) {
    Write-Host "CMake C++ build failed!" -ForegroundColor Red
    exit 1
}

# 2. Start two dummy backend instances on ports 10001 and 10002
Write-Host "Starting Dummy Backend 1 on port 10001..." -ForegroundColor Yellow
$backend1 = Start-Process build\dummy_backend.exe -ArgumentList "10001" -PassThru -NoNewWindow

Write-Host "Starting Dummy Backend 2 on port 10002..." -ForegroundColor Yellow
$backend2 = Start-Process build\dummy_backend.exe -ArgumentList "10002" -PassThru -NoNewWindow

# 3. Start Traffic Gateway
Write-Host "Starting Traffic Gateway..." -ForegroundColor Yellow
$gatewayProc = Start-Process build\traffic-gateway.exe -ArgumentList "--config backend/gateway.yaml" -PassThru -NoNewWindow

# 4. Wait for startup
Start-Sleep -Seconds 4

$exitCode = 1
try {
    # 5. Verify both backends are initially healthy
    Write-Host "Checking initial health status..." -ForegroundColor Cyan
    $status = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
    $userBackends = $status.pools."user-service-pool".backends

    $h1 = ($userBackends | Where-Object { $_.address -eq "127.0.0.1:10001" }).status
    $h2 = ($userBackends | Where-Object { $_.address -eq "127.0.0.1:10002" }).status
    Write-Host "Backend 10001 status: $h1, Backend 10002 status: $h2" -ForegroundColor Cyan

    if ($h1 -ne "healthy" -or $h2 -ne "healthy") {
        throw "Initial setup failed: Backends not healthy"
    }

    # 6. Simulate Failure (FT-01): Terminate Backend 1 (10001)
    Write-Host "Terminating Backend 1 on port 10001 to simulate crash..." -ForegroundColor Yellow
    Stop-Process -Id $backend1.Id -Force
    
    # Wait for failure threshold (3 strikes * 2000ms = 6 seconds + 2 seconds buffer)
    Write-Host "Waiting 8 seconds for health checks to detect failure..." -ForegroundColor Cyan
    Start-Sleep -Seconds 8

    # Query status again
    $status2 = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
    $userBackends2 = $status2.pools."user-service-pool".backends
    $h1_after = ($userBackends2 | Where-Object { $_.address -eq "127.0.0.1:10001" }).status
    $h2_after = ($userBackends2 | Where-Object { $_.address -eq "127.0.0.1:10002" }).status
    Write-Host "Post-Crash - Backend 10001 status: $h1_after, Backend 10002 status: $h2_after" -ForegroundColor Cyan

    if ($h1_after -ne "unhealthy" -or $h2_after -ne "healthy") {
        throw "FT-01 FAILED: Backend 10001 was not correctly marked unhealthy."
    }
    Write-Host "FT-01 SUCCESS: Active health check marked crashed server as unhealthy." -ForegroundColor Green

    # 7. Simulate Recovery (FT-02): Restart Backend 1 (10001)
    Write-Host "Restarting Backend 1 on port 10001 to simulate recovery..." -ForegroundColor Yellow
    $backend1 = Start-Process build\dummy_backend.exe -ArgumentList "10001" -PassThru -NoNewWindow

    # Wait for recovery threshold (2 successes * 2000ms = 4 seconds + 2 seconds buffer)
    Write-Host "Waiting 6 seconds for health checks to detect recovery..." -ForegroundColor Cyan
    Start-Sleep -Seconds 6

    # Query status again
    $status3 = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
    $userBackends3 = $status3.pools."user-service-pool".backends
    $h1_recovered = ($userBackends3 | Where-Object { $_.address -eq "127.0.0.1:10001" }).status
    $h2_recovered = ($userBackends3 | Where-Object { $_.address -eq "127.0.0.1:10002" }).status
    Write-Host "Post-Recovery - Backend 10001 status: $h1_recovered, Backend 10002 status: $h2_recovered" -ForegroundColor Cyan

    if ($h1_recovered -ne "healthy" -or $h2_recovered -ne "healthy") {
        throw "FT-02 FAILED: Backend 10001 did not recover to healthy."
    }
    Write-Host "FT-02 SUCCESS: Active health check marked recovered server as healthy." -ForegroundColor Green
    
    $exitCode = 0
} catch {
    Write-Host "Test execution failed: $_" -ForegroundColor Red
    $exitCode = 1
}

# 8. Cleanup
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
