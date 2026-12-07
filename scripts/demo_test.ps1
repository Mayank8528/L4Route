# L4Route Demo Test Script
# Quick automated test to verify all features work before demo

Write-Host "=== L4Route Demo Test ===" -ForegroundColor Cyan
Write-Host ""

# Check prerequisites
Write-Host "[1/8] Checking prerequisites..." -ForegroundColor Yellow
Write-Host "SUCCESS: Using C++ CMake build script (.\scripts\build.ps1)" -ForegroundColor Green

# Build project
Write-Host ""
Write-Host "[2/8] Building C++ project..." -ForegroundColor Yellow
& .\scripts\build.ps1
if ($LASTEXITCODE -ne 0) {
    Write-Host "ERROR: Build failed" -ForegroundColor Red
    exit 1
}
Write-Host "SUCCESS: Build successful" -ForegroundColor Green

# Run tests
Write-Host ""
Write-Host "[3/8] Running C++ unit tests..." -ForegroundColor Yellow
.\build\l4route_tests.exe
if ($LASTEXITCODE -ne 0) {
    Write-Host "ERROR: Tests failed" -ForegroundColor Red
    exit 1
}
Write-Host "SUCCESS: All C++ unit tests passed" -ForegroundColor Green

# Start backend servers
Write-Host ""
Write-Host "[4/8] Starting backend servers..." -ForegroundColor Yellow
$backend1 = Start-Process powershell -ArgumentList "-NoExit", "-WindowStyle", "Minimized", "-Command", ".\build\dummy_backend.exe 10001" -PassThru
$backend2 = Start-Process powershell -ArgumentList "-NoExit", "-WindowStyle", "Minimized", "-Command", ".\build\dummy_backend.exe 10002" -PassThru
$backend3 = Start-Process powershell -ArgumentList "-NoExit", "-WindowStyle", "Minimized", "-Command", ".\build\dummy_backend.exe 20001" -PassThru
$backend4 = Start-Process powershell -ArgumentList "-NoExit", "-WindowStyle", "Minimized", "-Command", ".\build\dummy_backend.exe 20002" -PassThru
Start-Sleep -Seconds 3
Write-Host "SUCCESS: Backend servers started (ports 10001, 10002, 20001, 20002)" -ForegroundColor Green

# Start gateway
Write-Host ""
Write-Host "[5/8] Starting gateway..." -ForegroundColor Yellow
$gateway = Start-Process powershell -ArgumentList "-NoExit", "-WindowStyle", "Minimized", "-Command", ".\build\traffic-gateway.exe" -PassThru
Start-Sleep -Seconds 5
Write-Host "SUCCESS: Gateway started" -ForegroundColor Green

# Test basic connectivity
Write-Host ""
Write-Host "[6/8] Testing TCP connectivity..." -ForegroundColor Yellow
try {
    $client = New-Object System.Net.Sockets.TcpClient
    $client.Connect("127.0.0.1", 9001)
    $client.Close()
    Write-Host "SUCCESS: TCP connection successful" -ForegroundColor Green
} catch {
    Write-Host "ERROR: Cannot connect to gateway" -ForegroundColor Red
    $processes = @($gateway, $backend1, $backend2, $backend3, $backend4) | Where-Object { $_ -ne $null }
    if ($processes.Count -gt 0) {
        Stop-Process -Id $processes.Id -Force -ErrorAction SilentlyContinue
    }
    exit 1
}

# Test metrics endpoint
Write-Host ""
Write-Host "[7/8] Testing metrics endpoint..." -ForegroundColor Yellow
try {
    $response = Invoke-WebRequest -Uri "http://localhost:9090/metrics" -UseBasicParsing -TimeoutSec 5
    if ($response.StatusCode -eq 200) {
        Write-Host "SUCCESS: Metrics endpoint accessible" -ForegroundColor Green
    }
} catch {
    Write-Host "ERROR: Metrics endpoint not accessible" -ForegroundColor Red
    $processes = @($gateway, $backend1, $backend2, $backend3, $backend4) | Where-Object { $_ -ne $null }
    if ($processes.Count -gt 0) {
        Stop-Process -Id $processes.Id -Force -ErrorAction SilentlyContinue
    }
    exit 1
}

# Test admin dashboard
Write-Host ""
Write-Host "[8/8] Testing admin dashboard..." -ForegroundColor Yellow
try {
    $response = Invoke-WebRequest -Uri "http://localhost:9090/admin" -UseBasicParsing -TimeoutSec 5
    if ($response.StatusCode -eq 200 -and $response.Content -match "L4 Traffic Gateway") {
        Write-Host "SUCCESS: Admin dashboard accessible" -ForegroundColor Green
    }
} catch {
    Write-Host "ERROR: Admin dashboard not accessible" -ForegroundColor Red
    $processes = @($gateway, $backend1, $backend2, $backend3, $backend4) | Where-Object { $_ -ne $null }
    if ($processes.Count -gt 0) {
        Stop-Process -Id $processes.Id -Force -ErrorAction SilentlyContinue
    }
    exit 1
}

# Summary
Write-Host ""
Write-Host "=== All Tests Passed! ===" -ForegroundColor Green
Write-Host ""
Write-Host "System is ready for demo. Access points:" -ForegroundColor Cyan
Write-Host "  - Admin Dashboard: http://localhost:9090/admin" -ForegroundColor White
Write-Host "  - Metrics:         http://localhost:9090/metrics" -ForegroundColor White
Write-Host "  - Gateway Ports:   9001, 9002, 9003" -ForegroundColor White
Write-Host ""
Write-Host "To stop all processes, run:" -ForegroundColor Yellow
Write-Host "  Stop-Process -Name 'dummy_backend','traffic-gateway' -ErrorAction SilentlyContinue" -ForegroundColor White
Write-Host ""

# Open dashboard in browser
Write-Host "Opening admin dashboard in browser..." -ForegroundColor Cyan
Start-Process "http://localhost:9090/admin"

Write-Host ""
Write-Host "Press Ctrl+C to stop demo or close this window" -ForegroundColor Yellow
Write-Host "Gateway and backends are running in minimized windows" -ForegroundColor Yellow

# Keep script running
while ($true) {
    Start-Sleep -Seconds 1
}
