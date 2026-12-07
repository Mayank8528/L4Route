Write-Host "=== Running Test FR-01: Basic TCP Relay ===" -ForegroundColor Green

# 1. Build Gateway
Write-Host "Building Gateway..." -ForegroundColor Yellow
& .\scripts\build.ps1
if ($LASTEXITCODE -ne 0) {
    Write-Host "CMake C++ build failed!" -ForegroundColor Red
    exit 1
}

# 2. Start User Service on port 10001
Write-Host "Starting User Service backend on port 10001..." -ForegroundColor Yellow
$backendProc = Start-Process python -ArgumentList "-m uvicorn app.user_service:app --host 127.0.0.1 --port 10001" -PassThru -NoNewWindow -WorkingDirectory "backend"

# 3. Start Traffic Gateway
Write-Host "Starting Traffic Gateway..." -ForegroundColor Yellow
$gatewayProc = Start-Process build\traffic-gateway.exe -ArgumentList "--config backend/gateway.yaml" -PassThru -NoNewWindow

# 4. Wait for processes to bind
Start-Sleep -Seconds 4

# 5. Make client request through Gateway
$exitCode = 1
try {
    Write-Host "Sending GET request to Gateway on http://127.0.0.1:9001/users ..." -ForegroundColor Cyan
    $response = Invoke-RestMethod -Uri "http://127.0.0.1:9001/users" -Method Get -TimeoutSec 5
    
    Write-Host "Response received:" -ForegroundColor Cyan
    $responseJson = $response | ConvertTo-Json -Depth 4
    Write-Host $responseJson

    # Assertions
    if ($response.service -eq "User Service" -and $response.users.Count -gt 0) {
        Write-Host "Assertion PASSED: Service is 'User Service' and users count > 0." -ForegroundColor Green
        Write-Host "Test FR-01: SUCCESS" -ForegroundColor Green
        $exitCode = 0
    } else {
        Write-Host "Assertion FAILED: Unexpected response shape." -ForegroundColor Red
        $exitCode = 1
    }
} catch {
    Write-Host "HTTP Request failed: $_" -ForegroundColor Red
    $exitCode = 1
}

# 6. Cleanup background processes
Write-Host "Cleaning up background processes..." -ForegroundColor Yellow
if ($backendProc -and -not $backendProc.HasExited) {
    Stop-Process -Id $backendProc.Id -Force
}
if ($gatewayProc -and -not $gatewayProc.HasExited) {
    Stop-Process -Id $gatewayProc.Id -Force
}

exit $exitCode
