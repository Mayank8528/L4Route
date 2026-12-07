# Start All Complete Backends (TCP + UDP)
# Launches all 11 dummy backend instances required by config/gateway_complete.yaml

Write-Host "Starting All 11 Backend Servers for gateway_complete.yaml..." -ForegroundColor Cyan

$tcpPorts = 10001, 10002, 10003, 20001, 20002, 30001, 30002
$udpPorts = 11001, 11002, 53531, 53532

# 1. Start TCP Backends
foreach ($port in $tcpPorts) {
    Write-Host "Starting TCP Dummy Backend on port $port..." -ForegroundColor Gray
    Start-Process powershell -ArgumentList "-NoExit", "-Command", ".\build\dummy_backend.exe $port" -WindowStyle Minimized
    Start-Sleep -Milliseconds 300
}

# 2. Start UDP Backends
foreach ($port in $udpPorts) {
    Write-Host "Starting UDP Dummy Backend on port $port..." -ForegroundColor Gray
    Start-Process powershell -ArgumentList "-NoExit", "-Command", ".\build\dummy_backend.exe $port --udp" -WindowStyle Minimized
    Start-Sleep -Milliseconds 300
}

Write-Host ""
Write-Host "SUCCESS: All 11 backend servers (7 TCP + 4 UDP) started in minimized windows!" -ForegroundColor Green
