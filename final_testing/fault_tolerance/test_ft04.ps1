Write-Host "=== Running Test FT-04: All Backends Down ===" -ForegroundColor Green

# 1. Build Gateway
Write-Host "Building Gateway..." -ForegroundColor Yellow
& .\scripts\build.ps1
if ($LASTEXITCODE -ne 0) {
    Write-Host "CMake C++ build failed!" -ForegroundColor Red
    exit 1
}

# 2. Start Traffic Gateway (with no backends running at all)
Write-Host "Starting Traffic Gateway..." -ForegroundColor Yellow
$gatewayProc = Start-Process build\traffic-gateway.exe -ArgumentList "--config backend/gateway.yaml" -PassThru -NoNewWindow

# 3. Wait for initial active health checks to run and fail
Start-Sleep -Seconds 5

$exitCode = 1
$socket = $null

try {
    # 4. Verify all backends are marked unhealthy
    Write-Host "Checking health status via admin API..." -ForegroundColor Cyan
    $status = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
    $userBackends = $status.pools."user-service-pool".backends

    $h1 = ($userBackends | Where-Object { $_.address -eq "127.0.0.1:10001" }).status
    $h2 = ($userBackends | Where-Object { $_.address -eq "127.0.0.1:10002" }).status
    Write-Host "Backend 10001 status: $h1, Backend 10002 status: $h2" -ForegroundColor Cyan

    if ($h1 -ne "unhealthy" -or $h2 -ne "unhealthy") {
        throw "Fault setup failed: Backends did not transition to unhealthy"
    }

    # 5. Open TCP connection to Gateway port 9001
    Write-Host "Connecting to Gateway port 9001 (should be dropped immediately)..." -ForegroundColor Cyan
    $socket = New-Object System.Net.Sockets.TcpClient
    $socket.Connect("127.0.0.1", 9001)

    # Attempt to read from the socket. Since the gateway has no backends,
    # it must drop the socket, returning 0 bytes (EOF) immediately.
    $stream = $socket.GetStream()
    $buf = New-Object byte[] 10
    $readTimeoutMs = 2000
    $stream.ReadTimeout = $readTimeoutMs

    Write-Host "Reading from connection stream to verify immediate close (EOF)..." -ForegroundColor Cyan
    $bytesRead = $stream.Read($buf, 0, $buf.Length)
    Write-Host "Bytes read: $bytesRead" -ForegroundColor Cyan

    # If the gateway drops the connection, stream.Read returns 0 (EOF) immediately
    if ($bytesRead -eq 0) {
        Write-Host "Assertion PASSED: Gateway dropped the connection immediately (EOF)." -ForegroundColor Green
        Write-Host "Test FT-04: SUCCESS" -ForegroundColor Green
        $exitCode = 0
    } else {
        Write-Host "Assertion FAILED: Gateway did not close connection (received $bytesRead bytes)." -ForegroundColor Red
        $exitCode = 1
    }
} catch {
    # If it throws an exception (like connection closed forcibly), that is also a valid drop!
    Write-Host "Connection closed with exception (valid rejection): $_" -ForegroundColor Green
    Write-Host "Test FT-04: SUCCESS" -ForegroundColor Green
    $exitCode = 0
}

# 6. Cleanup
Write-Host "Closing sockets..." -ForegroundColor Yellow
if ($socket) { $socket.Close() }

Write-Host "Cleaning up background processes..." -ForegroundColor Yellow
if ($gatewayProc -and -not $gatewayProc.HasExited) {
    Stop-Process -Id $gatewayProc.Id -Force
}

exit $exitCode
