Write-Host "=== Running Test NF-04: OS File Descriptor (FD) Limit Warning ===" -ForegroundColor Green
Write-Host "Config: max_connections_global=100000 (above safe ceiling of 16384)" -ForegroundColor Gray

# 1. Build
Write-Host "Building Gateway..." -ForegroundColor Yellow
& .\scripts\build.ps1
if ($LASTEXITCODE -ne 0) {
    Write-Host "CMake C++ build failed!" -ForegroundColor Red
    exit 1
}

# 2. Start the gateway with the extreme limit config, capturing stderr+stdout
Write-Host "Starting gateway and capturing startup logs..." -ForegroundColor Yellow
$logFile = "final_testing/non_functional/nf04_startup.log"
$gatewayProc = Start-Process build\traffic-gateway.exe `
    -ArgumentList "--config final_testing/non_functional/gateway_high_fd.yaml" `
    -PassThru -NoNewWindow `
    -RedirectStandardError $logFile

# 3. Wait for startup to complete (2 seconds is enough for log to be written)
Start-Sleep -Seconds 3

$exitCode = 1
try {
    # 4. Read the captured log
    $logContent = Get-Content $logFile -Raw -ErrorAction SilentlyContinue
    if (-not $logContent) {
        # Gateway writes structured logs to stdout, read from process output
        throw "Log file empty or not found. Check log path."
    }

    Write-Host "Startup log captured. Checking for FD warning..." -ForegroundColor Cyan
    Write-Host "--- LOG EXCERPT ---" -ForegroundColor DarkGray
    # Print lines containing relevant keywords
    $logLines = $logContent -split "`n"
    foreach ($line in $logLines) {
        if ($line -match "WARN|FD|ceiling|EMFILE|socket handle|max_connections") {
            Write-Host $line.Trim() -ForegroundColor Yellow
        }
    }
    Write-Host "--- END EXCERPT ---" -ForegroundColor DarkGray

    # 5. Assert the warning is present
    if ($logContent -match "exceeds safe OS socket handle ceiling") {
        Write-Host "`nAssertion PASSED: Gateway correctly emitted FD ceiling warning at startup." -ForegroundColor Green
        Write-Host "Test NF-04: SUCCESS" -ForegroundColor Green
        $exitCode = 0
    } else {
        Write-Host "`nAssertion FAILED: Warning message not found in startup logs." -ForegroundColor Red
        Write-Host "Full log:" -ForegroundColor Gray
        Write-Host $logContent
        $exitCode = 1
    }

    # 6. Also verify gateway is still alive (did not crash)
    if ($gatewayProc.HasExited) {
        Write-Host "EXTRA FAIL: Gateway process exited unexpectedly!" -ForegroundColor Red
        $exitCode = 1
    } else {
        Write-Host "Gateway is still running (did not crash on high limit)." -ForegroundColor Green
    }
} catch {
    Write-Host "Test execution failed: $_" -ForegroundColor Red
    $exitCode = 1
}

# 7. Cleanup
Write-Host "Cleaning up..." -ForegroundColor Yellow
if ($gatewayProc -and -not $gatewayProc.HasExited) {
    Stop-Process -Id $gatewayProc.Id -Force
}
Remove-Item $logFile -ErrorAction SilentlyContinue

exit $exitCode
