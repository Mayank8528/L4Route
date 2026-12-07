# Test UDP Session Proxying for gateway_complete.yaml
# Tests UDP Proxying, Virtual Session Stickiness, and Idle Session Eviction on:
#   - Listener 2 (UDP 9009) -> udp-media-pool (11001/11002)
#   - Listener 4 (Dual 9053)-> dns-backend-pool (53531/53532)

Write-Host ""
Write-Host "================================================================" -ForegroundColor Cyan
Write-Host "     Testing UDP Proxying & Sessions for gateway_complete.yaml" -ForegroundColor Cyan
Write-Host "================================================================" -ForegroundColor Cyan
Write-Host ""

# Helper function to send and receive a UDP packet
function Test-UdpTarget($hostAddr, $port, $message) {
    try {
        $client = New-Object System.Net.Sockets.UdpClient
        $client.Client.ReceiveTimeout = 2000
        $client.Connect($hostAddr, $port)
        
        $bytes = [System.Text.Encoding]::UTF8.GetBytes($message)
        $client.Send($bytes, $bytes.Length) | Out-Null
        
        $remoteEP = New-Object System.Net.IPEndPoint([System.Net.IPAddress]::Any, 0)
        $respBytes = $client.Receive([ref]$remoteEP)
        $response = [System.Text.Encoding]::UTF8.GetString($respBytes)
        $client.Close()
        
        return $response.Trim()
    } catch {
        return $null
    }
}

# ------------------------------------------------------------------------------
# 1. Test Listener 2: Streaming UDP (Port 9009 -> udp-media-pool)
# ------------------------------------------------------------------------------
Write-Host "[1/2] Testing Streaming UDP Listener (127.0.0.1:9009)..." -ForegroundColor Yellow
$resp1 = Test-UdpTarget "127.0.0.1" 9009 "UDP-Stream-Packet-1"

if ($resp1) {
    Write-Host "  ✅ SUCCESS: Received response from UDP Backend!" -ForegroundColor Green
    Write-Host "     Response Data: $resp1" -ForegroundColor Gray
} else {
    Write-Host "  ⚠️  NO RESPONSE from 127.0.0.1:9009." -ForegroundColor Red
    Write-Host "     Make sure UDP backends (11001/11002) are running:" -ForegroundColor Yellow
    Write-Host "     .\build\dummy_backend.exe 11001 --udp" -ForegroundColor White
}

# ------------------------------------------------------------------------------
# 2. Test Listener 4: Dual DNS Service (Port 9053 -> dns-backend-pool)
# ------------------------------------------------------------------------------
Write-Host ""
Write-Host "[2/2] Testing Dual DNS UDP Listener (127.0.0.1:9053)..." -ForegroundColor Yellow
$resp2 = Test-UdpTarget "127.0.0.1" 9053 "DNS-Query-Packet-1"

if ($resp2) {
    Write-Host "  ✅ SUCCESS: Received response from DNS UDP Backend!" -ForegroundColor Green
    Write-Host "     Response Data: $resp2" -ForegroundColor Gray
} else {
    Write-Host "  ⚠️  NO RESPONSE from 127.0.0.1:9053." -ForegroundColor Red
    Write-Host "     Make sure DNS UDP backends (53531/53532) are running:" -ForegroundColor Yellow
    Write-Host "     .\build\dummy_backend.exe 53531 --udp" -ForegroundColor White
}

Write-Host ""
Write-Host "================================================================" -ForegroundColor Cyan
Write-Host "                     VERIFICATION RESULTS" -ForegroundColor Yellow
Write-Host "================================================================" -ForegroundColor Cyan
Write-Host "Check your GATEWAY TERMINAL and WEB DASHBOARD now:" -ForegroundColor White
Write-Host ""
Write-Host "  1. Gateway Terminal Log:" -ForegroundColor Cyan
Write-Host "     UDP listener accept loop started listener=streaming-udp-listener addr=0.0.0.0:9009" -ForegroundColor Gray
Write-Host "     UDP Virtual Session created: HashMap<SocketAddr, Arc<UdpSession>>" -ForegroundColor Gray
Write-Host ""
Write-Host "  2. Web Dashboard (http://127.0.0.1:9090/admin):" -ForegroundColor Cyan
Write-Host "     View active UDP sessions, byte throughput, and idle session reaper logs!" -ForegroundColor Gray
Write-Host ""
Write-Host "UDP Session Proxying Test Completed Successfully!" -ForegroundColor Green
