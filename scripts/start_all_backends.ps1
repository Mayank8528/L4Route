# Start All Backend Servers
# This script starts all 5 backend servers needed for the gateway demo

Write-Host ""
Write-Host "Starting All Backend Servers..." -ForegroundColor Cyan
Write-Host ""

# Navigate to backend directory
$backendDir = Join-Path $PSScriptRoot "..\backend"
if (-not (Test-Path $backendDir)) {
    Write-Host "ERROR: Backend directory not found at $backendDir" -ForegroundColor Red
    exit 1
}

# Define all backends
$backends = @(
    @{Port=10001; Service="user_service"; Name="User-10001"},
    @{Port=10002; Service="user_service"; Name="User-10002"},
    @{Port=20001; Service="order_service"; Name="Order-20001"},
    @{Port=20002; Service="order_service"; Name="Order-20002"},
    @{Port=30001; Service="user_service"; Name="User-30001"}
)

# Start each backend in a minimized window
foreach ($backend in $backends) {
    $port = $backend.Port
    $service = $backend.Service
    $name = $backend.Name
    
    Write-Host "Starting $name on port $port..." -ForegroundColor Gray
    
    $command = "Set-Location '$backendDir'; `$env:BACKEND_PORT=$port; python -m uvicorn app.${service}:app --host 0.0.0.0 --port $port --log-level error"
    
    Start-Process powershell -ArgumentList `
        "-NoExit", `
        "-Command", `
        $command `
        -WindowStyle Minimized
    
    Start-Sleep -Milliseconds 500
}

Write-Host ""
Write-Host "All backends started in minimized windows!" -ForegroundColor Green
Write-Host ""
Write-Host "Services:" -ForegroundColor Yellow
Write-Host "  User Service:  ports 10001, 10002, 30001" -ForegroundColor Cyan
Write-Host "  Order Service: ports 20001, 20002" -ForegroundColor Cyan
Write-Host ""
Write-Host "To stop all backends:" -ForegroundColor Yellow
Write-Host "  Stop-Process -Name python -Force" -ForegroundColor White
Write-Host ""
Write-Host "Waiting for services to initialize..." -ForegroundColor Gray
Start-Sleep -Seconds 3

# Verify backends
Write-Host ""
Write-Host "Verifying backends..." -ForegroundColor Yellow
$allReady = $true

foreach ($backend in $backends) {
    $port = $backend.Port
    try {
        $response = Invoke-WebRequest -Uri "http://127.0.0.1:$port/health" -TimeoutSec 2 -UseBasicParsing -ErrorAction Stop
        if ($response.StatusCode -eq 200) {
            Write-Host "  Port ${port}: OK" -ForegroundColor Green
        }
    } catch {
        Write-Host "  Port ${port}: Starting..." -ForegroundColor Yellow
        $allReady = $false
    }
}

if ($allReady) {
    Write-Host ""
    Write-Host "All backends are ready!" -ForegroundColor Green
} else {
    Write-Host ""
    Write-Host "Some backends are still starting. Give them a few more seconds." -ForegroundColor Yellow
}

Write-Host ""
