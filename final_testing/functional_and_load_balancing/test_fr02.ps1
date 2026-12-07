Write-Host "=== Running Test FR-02: Multiple Listener Routing ===" -ForegroundColor Green

# 1. Build Gateway
Write-Host "Building Gateway..." -ForegroundColor Yellow
& .\scripts\build.ps1
if ($LASTEXITCODE -ne 0) {
    Write-Host "CMake C++ build failed!" -ForegroundColor Red
    exit 1
}

# 2. Start User Service on port 10001 & Order Service on port 20001
Write-Host "Starting User Service backend on port 10001..." -ForegroundColor Yellow
$userProc = Start-Process python -ArgumentList "-m uvicorn app.user_service:app --host 127.0.0.1 --port 10001" -PassThru -NoNewWindow -WorkingDirectory "backend"

Write-Host "Starting Order Service backend on port 20001..." -ForegroundColor Yellow
$orderProc = Start-Process python -ArgumentList "-m uvicorn app.order_service:app --host 127.0.0.1 --port 20001" -PassThru -NoNewWindow -WorkingDirectory "backend"

# 3. Start Traffic Gateway
Write-Host "Starting Traffic Gateway..." -ForegroundColor Yellow
$gatewayProc = Start-Process build\traffic-gateway.exe -ArgumentList "--config backend/gateway.yaml" -PassThru -NoNewWindow

# 4. Wait for processes to bind
Start-Sleep -Seconds 4

# 5. Make client requests through both ports and assert
$exitCode = 1
try {
    Write-Host "Querying User Service via Port 9001..." -ForegroundColor Cyan
    $userRes = Invoke-RestMethod -Uri "http://127.0.0.1:9001/users" -Method Get -TimeoutSec 5
    Write-Host "User Service Response: $($userRes.service)" -ForegroundColor Cyan

    Write-Host "Querying Order Service via Port 9002..." -ForegroundColor Cyan
    $orderRes = Invoke-RestMethod -Uri "http://127.0.0.1:9002/orders" -Method Get -TimeoutSec 5
    Write-Host "Order Service Response: $($orderRes.service)" -ForegroundColor Cyan

    # Assertions
    $userPass = ($userRes.service -eq "User Service" -and $userRes.users.Count -gt 0)
    $orderPass = ($orderRes.service -eq "Order Service" -and $orderRes.orders.Count -gt 0)

    if ($userPass -and $orderPass) {
        Write-Host "Assertion PASSED: Both listeners routed to their respective backend pools successfully." -ForegroundColor Green
        Write-Host "Test FR-02: SUCCESS" -ForegroundColor Green
        $exitCode = 0
    } else {
        Write-Host "Assertion FAILED: One or both services returned incorrect responses." -ForegroundColor Red
        $exitCode = 1
    }
} catch {
    Write-Host "HTTP Request failed: $_" -ForegroundColor Red
    $exitCode = 1
}

# 6. Cleanup background processes
Write-Host "Cleaning up background processes..." -ForegroundColor Yellow
if ($userProc -and -not $userProc.HasExited) {
    Stop-Process -Id $userProc.Id -Force
}
if ($orderProc -and -not $orderProc.HasExited) {
    Stop-Process -Id $orderProc.Id -Force
}
if ($gatewayProc -and -not $gatewayProc.HasExited) {
    Stop-Process -Id $gatewayProc.Id -Force
}

exit $exitCode
