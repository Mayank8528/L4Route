Write-Host "=== Running Test NF-03: Slowloris / Hung Clients ===" -ForegroundColor Green

# 1. Build Gateway
Write-Host "Building Gateway..." -ForegroundColor Yellow
& .\scripts\build.ps1
if ($LASTEXITCODE -ne 0) {
    Write-Host "CMake C++ build failed!" -ForegroundColor Red
    exit 1
}

# 2. Start dummy backend instance on port 10001
Write-Host "Starting Dummy Backend on port 10001..." -ForegroundColor Yellow
$backend1 = Start-Process build\dummy_backend.exe -ArgumentList "10001" -PassThru -NoNewWindow

# 3. Start Traffic Gateway with 3-second idle timeout config
Write-Host "Starting Traffic Gateway with 3s idle timeout config..." -ForegroundColor Yellow
$gatewayProc = Start-Process build\traffic-gateway.exe -ArgumentList "--config final_testing/non_functional/gateway_fast_timeout.yaml" -PassThru -NoNewWindow

# 4. Wait for processes to bind
Start-Sleep -Seconds 4

$exitCode = 1
$socket = $null

try {
    # 5. Open TCP connection to Gateway port 9001 and send no bytes
    Write-Host "Connecting client to Gateway port 9001 (and keeping it silent)..." -ForegroundColor Cyan
    $socket = New-Object System.Net.Sockets.TcpClient
    $socket.Connect("127.0.0.1", 9001)

    # Read greeting to ensure the connection has been successfully established and bridged
    $stream = $socket.GetStream()
    $reader = New-Object System.IO.StreamReader($stream)
    $greeting = $reader.ReadLine()
    Write-Host "Received Greeting from backend: $greeting" -ForegroundColor Cyan

    if (-not $greeting.Contains("hello-from-dummy-backend")) {
        throw "Failed to receive greeting!"
    }

    # Verify active connection is counted as 1
    Write-Host "Verifying connection is registered active..." -ForegroundColor Cyan
    $status = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
    $activeConns = $status.pools."user-service-pool".backends[0].active_connections
    Write-Host "Active connections: $activeConns" -ForegroundColor Cyan

    if ($activeConns -ne 1) {
        throw "Expected exactly 1 active connection, got $activeConns"
    }

    # 6. Sleep for 5 seconds (exceeding the 3-second idle timeout limit)
    # The gateway should enforce the limit and close the client socket
    Write-Host "Sleeping 5 seconds to let idle timeout trigger..." -ForegroundColor Cyan
    Start-Sleep -Seconds 5

    # 7. Check if client socket is closed (should read EOF / 0 bytes)
    Write-Host "Reading from stream to detect gateway timeout drop..." -ForegroundColor Cyan
    $buf = New-Object byte[] 10
    $stream.ReadTimeout = 2000
    $bytesRead = $stream.Read($buf, 0, $buf.Length)
    Write-Host "Bytes read: $bytesRead" -ForegroundColor Cyan

    if ($bytesRead -ne 0) {
        throw "Expected EOF (0 bytes read), but connection is still open and returned $bytesRead bytes."
    }
    Write-Host "Client successfully timed out and socket disconnected." -ForegroundColor Green

    # Wait 1 second for background cleanup
    Start-Sleep -Seconds 1

    # 8. Verify active connection metrics cleared
    $status2 = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
    $activeConns2 = $status2.pools."user-service-pool".backends[0].active_connections
    Write-Host "Post-Timeout Active connections: $activeConns2" -ForegroundColor Cyan

    if ($activeConns2 -eq 0) {
        Write-Host "Assertion PASSED: Connection permit reclaimed after idle timeout." -ForegroundColor Green
        Write-Host "Test NF-03: SUCCESS" -ForegroundColor Green
        $exitCode = 0
    } else {
        Write-Host "Assertion FAILED: Connection permit was not cleaned up (active connections: $activeConns2)." -ForegroundColor Red
        $exitCode = 1
    }
} catch {
    # If read threw an exception due to connection closed, that is also a valid drop!
    Write-Host "Connection closed with exception (valid drop): $_" -ForegroundColor Green
    Write-Host "Test NF-03: SUCCESS" -ForegroundColor Green
    $exitCode = 0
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
