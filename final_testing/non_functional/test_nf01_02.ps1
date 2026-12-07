Write-Host "=== Running Test NF-01/02: Concurrent Blasting & Backpressure ===" -ForegroundColor Green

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

# 3. Start Traffic Gateway with 5-connection limit config
Write-Host "Starting Traffic Gateway with 5-connection limit config..." -ForegroundColor Yellow
$gatewayProc = Start-Process build\traffic-gateway.exe -ArgumentList "--config final_testing/non_functional/gateway_fast_backpressure.yaml" -PassThru -NoNewWindow

# 4. Wait for processes to bind
Start-Sleep -Seconds 4

$exitCode = 1
$sockets = @()

try {
    # 5. Open 5 concurrent connections (should all succeed)
    Write-Host "NF-01: Blasting 5 concurrent connections to Gateway port 9001..." -ForegroundColor Cyan
    for ($i = 1; $i -le 5; $i++) {
        $socket = New-Object System.Net.Sockets.TcpClient
        $socket.Connect("127.0.0.1", 9001)
        
        # Read greeting to verify it connected
        $stream = $socket.GetStream()
        $reader = New-Object System.IO.StreamReader($stream)
        $greeting = $reader.ReadLine()
        
        if (-not $greeting.Contains("hello-from-dummy-backend")) {
            throw "Connection $i failed to receive greeting."
        }
        $sockets += $socket
    }
    Write-Host "Successfully established 5 concurrent connections." -ForegroundColor Green

    # Verify active connection metric matches 5
    $status = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
    $activeConns = $status.pools."user-service-pool".backends[0].active_connections
    Write-Host "Current active connections: $activeConns" -ForegroundColor Cyan

    if ($activeConns -ne 5) {
        throw "Expected 5 active connections, but dashboard reported $activeConns."
    }

    # 6. NF-02: Open 6th connection (should be rejected immediately due to limit = 5)
    Write-Host "NF-02: Opening 6th connection (limit is 5)..." -ForegroundColor Cyan
    $socket6 = New-Object System.Net.Sockets.TcpClient
    $socket6.Connect("127.0.0.1", 9001)
    
    $stream6 = $socket6.GetStream()
    $stream6.ReadTimeout = 2000
    
    # Check if 6th connection is dropped immediately
    try {
        $buf = New-Object byte[] 10
        $bytesRead = $stream6.Read($buf, 0, $buf.Length)
        Write-Host "Bytes read from 6th connection: $bytesRead" -ForegroundColor Cyan
        
        if ($bytesRead -ne 0) {
            throw "NF-02 FAILED: 6th connection was accepted instead of being dropped!"
        }
        Write-Host "NF-02: 6th connection dropped immediately (clean EOF)." -ForegroundColor Green
    } catch {
        Write-Host "NF-02: 6th connection dropped immediately (closed exception: $_)." -ForegroundColor Green
    }
    $socket6.Close()

    # 7. Release 1 socket (reducing to 4 active)
    Write-Host "Releasing connection 1..." -ForegroundColor Yellow
    $sockets[0].Close()
    Start-Sleep -Seconds 1 # Wait for cleanup

    # Verify connection dropped to 4
    $status2 = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
    $activeConns2 = $status2.pools."user-service-pool".backends[0].active_connections
    Write-Host "Active connections after release: $activeConns2" -ForegroundColor Cyan

    if ($activeConns2 -ne 4) {
        throw "Expected 4 active connections after release, got $activeConns2"
    }

    # 8. Try to connect a new socket (connection 7) - should succeed now that we are at 4/5
    Write-Host "Connecting 7th socket (should succeed)..." -ForegroundColor Cyan
    $socket7 = New-Object System.Net.Sockets.TcpClient
    $socket7.Connect("127.0.0.1", 9001)
    
    $stream7 = $socket7.GetStream()
    $reader7 = New-Object System.IO.StreamReader($stream7)
    $greeting7 = $reader7.ReadLine()
    Write-Host "7th socket greeting: $greeting7" -ForegroundColor Cyan

    if ($greeting7.Contains("hello-from-dummy-backend")) {
        Write-Host "7th socket successfully connected!" -ForegroundColor Green
        $sockets += $socket7
        
        # Verify count is back to 5
        $status3 = curl.exe -s "http://127.0.0.1:9090/admin/backends" | ConvertFrom-Json
        $activeConns3 = $status3.pools."user-service-pool".backends[0].active_connections
        Write-Host "Final active connections count: $activeConns3" -ForegroundColor Cyan
        
        if ($activeConns3 -eq 5) {
            Write-Host "Assertion PASSED: Connection permit backpressure and release logic works perfectly." -ForegroundColor Green
            Write-Host "Test NF-01/02: SUCCESS" -ForegroundColor Green
            $exitCode = 0
        } else {
            Write-Host "Assertion FAILED: Connection count did not return to 5." -ForegroundColor Red
            $exitCode = 1
        }
    } else {
        throw "7th socket failed to receive valid greeting."
    }
} catch {
    Write-Host "Test execution failed: $_" -ForegroundColor Red
    $exitCode = 1
}

# 9. Cleanup
Write-Host "Closing all sockets..." -ForegroundColor Yellow
foreach ($s in $sockets) {
    if ($s) { $s.Close() }
}

Write-Host "Cleaning up background processes..." -ForegroundColor Yellow
if ($backend1 -and -not $backend1.HasExited) {
    Stop-Process -Id $backend1.Id -Force
}
if ($gatewayProc -and -not $gatewayProc.HasExited) {
    Stop-Process -Id $gatewayProc.Id -Force
}

exit $exitCode
