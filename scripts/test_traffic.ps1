# Test Gateway Traffic - Simple TCP Client
# Usage: .\scripts\test_traffic.ps1

Write-Host "=== L4Route Traffic Test ===" -ForegroundColor Cyan
Write-Host ""

function Send-GatewayRequest {
    param(
        [int]$Port = 9001,
        [string]$Message = "Hello from PowerShell"
    )
    
    try {
        $client = New-Object System.Net.Sockets.TcpClient
        $client.Connect("127.0.0.1", $Port)
        
        $stream = $client.GetStream()
        $writer = New-Object System.IO.StreamWriter($stream)
        
        $writer.WriteLine($Message)
        $writer.Flush()
        
        Write-Host "Success: Sent to port $Port : $Message" -ForegroundColor Green
        
        Start-Sleep -Milliseconds 100
        
        $client.Close()
        return $true
    }
    catch {
        Write-Host "Failed to connect to port $Port : $($_.Exception.Message)" -ForegroundColor Red
        return $false
    }
}

# Test if gateway is running
Write-Host "[1/3] Testing gateway connectivity..." -ForegroundColor Yellow
$connected = Send-GatewayRequest -Port 9001 -Message "Test connection"

if (-not $connected) {
    Write-Host ""
    Write-Host "ERROR: Cannot connect to gateway on port 9001" -ForegroundColor Red
    Write-Host "Make sure:" -ForegroundColor Yellow
    Write-Host "  1. Gateway is running: .\build\traffic-gateway.exe" -ForegroundColor White
    Write-Host "  2. Backends are running on ports 10001, 10002" -ForegroundColor White
    Write-Host "  3. No firewall blocking localhost connections" -ForegroundColor White
    exit 1
}

Write-Host ""
Write-Host "[2/3] Sending multiple requests..." -ForegroundColor Yellow

# Send 6 requests to demonstrate load balancing
1..6 | ForEach-Object {
    Send-GatewayRequest -Port 9001 -Message "Request $_"
    Start-Sleep -Milliseconds 200
}

Write-Host ""
Write-Host "[3/3] Testing second pool..." -ForegroundColor Yellow

# Test second service pool
1..3 | ForEach-Object {
    Send-GatewayRequest -Port 9002 -Message "Service 2 - Request $_"
    Start-Sleep -Milliseconds 200
}

Write-Host ""
Write-Host "=== Test Complete ===" -ForegroundColor Green
Write-Host ""
Write-Host "Check the results:" -ForegroundColor Cyan
Write-Host "  - Gateway logs: Should show 9 connections" -ForegroundColor White
Write-Host "  - Backend logs: Should show load distribution" -ForegroundColor White
Write-Host "  - Dashboard: http://localhost:9090/admin" -ForegroundColor White
Write-Host ""
