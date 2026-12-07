Write-Host "=== Running Test FR-03: Round-Robin Strategy ===" -ForegroundColor Green

# 1. Build Gateway
Write-Host "Building Gateway..." -ForegroundColor Yellow
& .\scripts\build.ps1
if ($LASTEXITCODE -ne 0) {
    Write-Host "CMake C++ build failed!" -ForegroundColor Red
    exit 1
}

# 2. Start two User Service instances on ports 10001 and 10002
Write-Host "Starting User Service 1 on port 10001..." -ForegroundColor Yellow
$env:BACKEND_PORT="10001"
$userProc1 = Start-Process python -ArgumentList "-m uvicorn app.user_service:app --host 127.0.0.1 --port 10001" -PassThru -NoNewWindow -WorkingDirectory "backend"

Write-Host "Starting User Service 2 on port 10002..." -ForegroundColor Yellow
$env:BACKEND_PORT="10002"
$userProc2 = Start-Process python -ArgumentList "-m uvicorn app.user_service:app --host 127.0.0.1 --port 10002" -PassThru -NoNewWindow -WorkingDirectory "backend"

# 3. Start Traffic Gateway
Write-Host "Starting Traffic Gateway..." -ForegroundColor Yellow
$gatewayProc = Start-Process build\traffic-gateway.exe -ArgumentList "--config backend/gateway.yaml" -PassThru -NoNewWindow

# 4. Wait for processes to bind
Start-Sleep -Seconds 4

# 5. Make sequential queries and verify port distribution
$exitCode = 1
try {
    $ports = @()
    for ($i = 1; $i -le 4; $i++) {
        Write-Host "Query ${i} - Sending GET to http://127.0.0.1:9001/ ..." -ForegroundColor Cyan
        $response = curl.exe -s "http://127.0.0.1:9001/" | ConvertFrom-Json
        $port = $response.port
        Write-Host "Query $i was served by backend on port: $port" -ForegroundColor Cyan
        $ports += $port
    }

    # Verify alternation pattern
    Write-Host "Observed Port Sequence: [ $($ports -join ', ') ]" -ForegroundColor Cyan
    
    # Assertions
    $pattern1 = ($ports[0] -eq 10001 -and $ports[1] -eq 10002 -and $ports[2] -eq 10001 -and $ports[3] -eq 10002)
    $pattern2 = ($ports[0] -eq 10002 -and $ports[1] -eq 10001 -and $ports[2] -eq 10002 -and $ports[3] -eq 10001)

    if ($pattern1 -or $pattern2) {
        Write-Host "Assertion PASSED: Traffic strictly alternated in Round-Robin fashion." -ForegroundColor Green
        Write-Host "Test FR-03: SUCCESS" -ForegroundColor Green
        $exitCode = 0
    } else {
        Write-Host "Assertion FAILED: Ports did not alternate in Round-Robin sequence." -ForegroundColor Red
        $exitCode = 1
    }
} catch {
    Write-Host "HTTP Request failed: $_" -ForegroundColor Red
    $exitCode = 1
}

# 6. Cleanup background processes
Write-Host "Cleaning up background processes..." -ForegroundColor Yellow
if ($userProc1 -and -not $userProc1.HasExited) {
    Stop-Process -Id $userProc1.Id -Force
}
if ($userProc2 -and -not $userProc2.HasExited) {
    Stop-Process -Id $userProc2.Id -Force
}
if ($gatewayProc -and -not $gatewayProc.HasExited) {
    Stop-Process -Id $gatewayProc.Id -Force
}

exit $exitCode
