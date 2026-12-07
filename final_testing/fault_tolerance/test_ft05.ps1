Write-Host "=== Running Test FT-05: Mid-Connection Server Crash ===" -ForegroundColor Green

# 1. Build Gateway
Write-Host "Building Gateway..." -ForegroundColor Yellow
& .\scripts\build.ps1
if ($LASTEXITCODE -ne 0) {
    Write-Host "CMake C++ build failed!" -ForegroundColor Red
    exit 1
}

# 2. Start one dummy backend instance on port 10001
Write-Host "Starting Dummy Backend on port 10001..." -ForegroundColor Yellow
$backend1 = Start-Process build\dummy_backend.exe -ArgumentList "10001" -PassThru -NoNewWindow

# 3. Start Traffic Gateway
Write-Host "Starting Traffic Gateway..." -ForegroundColor Yellow
$gatewayProc = Start-Process build\traffic-gateway.exe -ArgumentList "--config backend/gateway.yaml" -PassThru -NoNewWindow

# 4. Wait for processes to bind
Start-Sleep -Seconds 4

$exitCode = 1
$socket = $null

try {
    # 5. Open TCP connection to Gateway port 9001
    Write-Host "Connecting client to Gateway port 9001..." -ForegroundColor Cyan
    $socket = New-Object System.Net.Sockets.TcpClient
    $socket.Connect("127.0.0.1", 9001)

    $stream = $socket.GetStream()
    $reader = New-Object System.IO.StreamReader($stream)

    # Read greeting to ensure bytes have been exchanged
    Write-Host "Waiting for greeting from backend..." -ForegroundColor Cyan
    $greeting = $reader.ReadLine()
    Write-Host "Received Greeting: $greeting" -ForegroundColor Cyan

    if (-not $greeting.Contains("hello-from-dummy-backend")) {
        throw "Failed to receive greeting from backend!"
    }

    # Verify active connection is counted as 1
    Write-Host "Verifying active connection metrics..." -ForegroundColor Cyan
    $status = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
    $activeConns = $status.pools."user-service-pool".backends[0].active_connections
    Write-Host "Active connection count: $activeConns" -ForegroundColor Cyan

    if ($activeConns -ne 1) {
        throw "Expected exactly 1 active connection, got $activeConns"
    }

    # 6. Simulate Server Crash (FT-05): Terminate backend process mid-stream
    Write-Host "Terminating backend process mid-stream..." -ForegroundColor Yellow
    Stop-Process -Id $backend1.Id -Force

    # 7. Check if client socket is notified of closure (EOF)
    Write-Host "Reading from stream to detect EOF from crash..." -ForegroundColor Cyan
    $buf = New-Object byte[] 10
    $stream.ReadTimeout = 3000
    $bytesRead = $stream.Read($buf, 0, $buf.Length)
    Write-Host "Bytes read after crash: $bytesRead" -ForegroundColor Cyan

    if ($bytesRead -ne 0) {
        throw "Expected EOF (0 bytes read), but got $bytesRead bytes."
    }
    Write-Host "Client successfully received EOF from server crash." -ForegroundColor Green

    # Wait 1 second for gateway tasks to complete cleanup
    Start-Sleep -Seconds 1

    # 8. Verify active connection metrics cleared (reclaimed permits)
    Write-Host "Verifying connection metrics are cleared..." -ForegroundColor Cyan
    $status2 = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
    $activeConns2 = $status2.pools."user-service-pool".backends[0].active_connections
    Write-Host "Post-Crash Active connection count: $activeConns2" -ForegroundColor Cyan

    if ($activeConns2 -eq 0) {
        Write-Host "Assertion PASSED: Connection permit successfully reclaimed after backend crash." -ForegroundColor Green
        Write-Host "Test FT-05: SUCCESS" -ForegroundColor Green
        $exitCode = 0
    } else {
        Write-Host "Assertion FAILED: Connection permit was not cleaned up (active connections: $activeConns2)." -ForegroundColor Red
        $exitCode = 1
    }
} catch {
    Write-Host "Test execution failed: $_" -ForegroundColor Red
    $exitCode = 1
}

# 9. Cleanup
Write-Host "Closing sockets..." -ForegroundColor Yellow
if ($socket) { $socket.Close() }

Write-Host "Cleaning up background processes..." -ForegroundColor Yellow
if ($backend1 -and -not $backend1.HasExited) {
    Stop-Process -Id $backend1.Id -Force
}
if ($gatewayProc -and -not $gatewayProc.HasExited) {
    Stop-Process -Id $gatewayProc.Id -Force
}

exit $exitCode
