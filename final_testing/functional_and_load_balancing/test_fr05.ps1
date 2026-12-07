Write-Host "=== Running Test FR-05: SNI-Based Routing ===" -ForegroundColor Green

# 1. Build Gateway
Write-Host "Building Gateway..." -ForegroundColor Yellow
& .\scripts\build.ps1
if ($LASTEXITCODE -ne 0) {
    Write-Host "CMake C++ build failed!" -ForegroundColor Red
    exit 1
}

# 2. Start two dummy backend instances on ports 10001 and 20001
Write-Host "Starting Dummy Backend 1 on port 10001..." -ForegroundColor Yellow
$userProc = Start-Process build\dummy_backend.exe -ArgumentList "10001" -PassThru -NoNewWindow

Write-Host "Starting Dummy Backend 2 on port 20001..." -ForegroundColor Yellow
$orderProc = Start-Process build\dummy_backend.exe -ArgumentList "20001" -PassThru -NoNewWindow

# 3. Start Traffic Gateway with SNI configuration
Write-Host "Starting Traffic Gateway with SNI config..." -ForegroundColor Yellow
$gatewayProc = Start-Process build\traffic-gateway.exe -ArgumentList "--config final_testing/functional_and_load_balancing/gateway_sni.yaml" -PassThru -NoNewWindow

# 4. Wait for processes to bind
Start-Sleep -Seconds 4

$exitCode = 1
$socket = $null
$sslStream = $null

try {
    # 5. Open TCP connection to Gateway port 9003
    Write-Host "Opening connection to SNI port 9003..." -ForegroundColor Cyan
    $socket = New-Object System.Net.Sockets.TcpClient
    $socket.Connect("127.0.0.1", 9003)

    # Wrap in SSL Stream and begin asynchronous handshake with SNI = "app.example.com"
    Write-Host "Initiating TLS handshake with SNI 'app.example.com'..." -ForegroundColor Cyan
    $sslStream = New-Object System.Net.Security.SslStream($socket.GetStream(), $true, { param($sender, $cert, $chain, $errors) $true })
    
    # Authenticate as client (async so the script continues immediately)
    $asyncResult = $sslStream.BeginAuthenticateAsClient("app.example.com", $null, $null)
    Start-Sleep -Seconds 2

    # 6. Check metrics to verify routing to user-service-pool (port 10001)
    Write-Host "Checking active connection distribution via admin API..." -ForegroundColor Cyan
    $rawStatus = curl.exe -s "http://127.0.0.1:9090/admin/backends"
    Write-Host "Raw Status Response: $rawStatus" -ForegroundColor Gray
    $status = $rawStatus | ConvertFrom-Json

    $userPoolConns = $status.pools."user-service-pool".backends[0].active_connections
    $orderPoolConns = $status.pools."order-service-pool".backends[0].active_connections

    Write-Host "Active connections - User Pool (10001): $userPoolConns, Order Pool (20001): $orderPoolConns" -ForegroundColor Cyan

    # Assertions: userPoolConns should be 1, orderPoolConns should be 0
    if ($userPoolConns -eq 1 -and $orderPoolConns -eq 0) {
        Write-Host "Assertion PASSED: Connection routed to 'user-service-pool' based on SNI 'app.example.com'." -ForegroundColor Green
        Write-Host "Test FR-05: SUCCESS" -ForegroundColor Green
        $exitCode = 0
    } else {
        Write-Host "Assertion FAILED: Connection routed incorrectly." -ForegroundColor Red
        $exitCode = 1
    }
} catch {
    Write-Host "Test execution failed: $_" -ForegroundColor Red
    $exitCode = 1
}

# 7. Cleanup
Write-Host "Closing sockets..." -ForegroundColor Yellow
if ($sslStream) { $sslStream.Close() }
if ($socket) { $socket.Close() }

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
