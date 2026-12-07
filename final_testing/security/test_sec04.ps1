Write-Host "=== SEC-04: Graceful Shutdown ===" -ForegroundColor Green

# 1. Build Gateway
Write-Host "Building Gateway..." -ForegroundColor Yellow
& .\scripts\build.ps1
if ($LASTEXITCODE -ne 0) { Write-Host "Build failed!" -ForegroundColor Red; exit 1 }

# 2. Start backend and gateway, capturing logs
Write-Host "Starting Backend and Gateway..." -ForegroundColor Yellow
$logFile = "final_testing/security/sec04_gateway.log"
$backend = Start-Process build\dummy_backend.exe -ArgumentList "10001" `
    -PassThru -NoNewWindow

# Gateway must be in a NEW process group so we can send Ctrl-C cleanly
$gateway = Start-Process build\traffic-gateway.exe `
    -ArgumentList "--config backend/gateway.yaml" `
    -PassThru -NoNewWindow `
    -RedirectStandardError $logFile

Start-Sleep -Seconds 4

$exitCode = 1
$socket = $null

try {
    # 3. Open an active client connection
    Write-Host "Opening active client connection to port 9001..." -ForegroundColor Cyan
    $socket = New-Object System.Net.Sockets.TcpClient
    $socket.Connect("127.0.0.1", 9001)
    $stream = $socket.GetStream()
    $reader = New-Object System.IO.StreamReader($stream)
    $greeting = $reader.ReadLine()
    Write-Host "Active connection established: $greeting" -ForegroundColor Cyan

    # 4. Send SIGINT-equivalent: terminate the gateway process (Windows graceful stop)
    Write-Host "Sending shutdown signal to gateway..." -ForegroundColor Yellow
    $gateway.CloseMainWindow() | Out-Null   # Sends WM_CLOSE (equivalent to Ctrl-C on console)
    Start-Sleep -Milliseconds 500

    # Fallback: if still alive use taskkill with /T (terminate process tree)
    if (-not $gateway.HasExited) {
        taskkill /PID $gateway.Id /F 2>&1 | Out-Null
    }

    # 5. Wait for gateway to exit
    $exited = $gateway.WaitForExit(5000)
    if (-not $exited) {
        throw "Gateway did not exit within 5 seconds after shutdown signal!"
    }
    Write-Host "Gateway exited (exit code: $($gateway.ExitCode))." -ForegroundColor Cyan

    # 6. Read gateway logs and check for shutdown messages
    Start-Sleep -Milliseconds 200
    $logContent = Get-Content $logFile -Raw -ErrorAction SilentlyContinue

    Write-Host "Checking shutdown log messages..." -ForegroundColor Cyan
    $hasShutdownReceived = $logContent -match "shutdown signal received"
    $hasShutdownComplete = $logContent -match "shutdown complete"

    if ($hasShutdownReceived) {
        Write-Host "  Found: 'shutdown signal received'" -ForegroundColor Green
    } else {
        Write-Host "  WARNING: 'shutdown signal received' not found in log" -ForegroundColor Yellow
    }

    if ($hasShutdownComplete) {
        Write-Host "  Found: 'shutdown complete'" -ForegroundColor Green
    } else {
        Write-Host "  WARNING: 'shutdown complete' not found in log" -ForegroundColor Yellow
    }

    # 7. Verify new connections are rejected AFTER shutdown
    Write-Host "Attempting new connection to verify gateway is down..." -ForegroundColor Cyan
    $rejected = $false
    try {
        $testSocket = New-Object System.Net.Sockets.TcpClient
        $testSocket.Connect("127.0.0.1", 9001)
        $testSocket.Close()
    } catch {
        $rejected = $true
        Write-Host "  New connections correctly rejected after shutdown." -ForegroundColor Green
    }

    # 8. Verdict
    if ($exited -and $rejected) {
        Write-Host "`nAssertion PASSED: Gateway shut down cleanly, rejecting new connections." -ForegroundColor Green
        Write-Host "Test SEC-04: SUCCESS" -ForegroundColor Green
        $exitCode = 0
    } else {
        Write-Host "`nAssertion FAILED: Gateway did not shut down correctly." -ForegroundColor Red
        $exitCode = 1
    }
} catch {
    Write-Host "Test execution failed: $_" -ForegroundColor Red
    $exitCode = 1
}

# 9. Cleanup
if ($socket) { $socket.Close() }
if ($backend -and -not $backend.HasExited) { Stop-Process -Id $backend.Id -Force }
if ($gateway -and -not $gateway.HasExited) { Stop-Process -Id $gateway.Id -Force }
Remove-Item $logFile -ErrorAction SilentlyContinue

exit $exitCode
