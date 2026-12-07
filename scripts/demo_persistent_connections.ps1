# Demo: Open persistent connections to show on dashboard
# These connections stay open until you press Enter

Write-Host "=== Opening Persistent Connections for Demo ===" -ForegroundColor Cyan
Write-Host ""

$connections = @()

Write-Host "Opening 6 connections (3 per service)..." -ForegroundColor Yellow
Write-Host "  - 3 connections to port 9001 (service-1-pool)" -ForegroundColor Gray
Write-Host "  - 3 connections to port 9002 (service-2-pool)" -ForegroundColor Gray
Write-Host ""

# Open 3 connections to service-1 (port 9001)
1..3 | ForEach-Object {
    $client = New-Object System.Net.Sockets.TcpClient
    try {
        $client.Connect("127.0.0.1", 9001)
        $connections += $client
        Write-Host "  Service-1 Connection $_ opened" -ForegroundColor Green
        Start-Sleep -Milliseconds 300
    } catch {
        Write-Host "  Service-1 Connection $_ failed: $_" -ForegroundColor Red
    }
}

# Open 3 connections to service-2 (port 9002)
1..3 | ForEach-Object {
    $client = New-Object System.Net.Sockets.TcpClient
    try {
        $client.Connect("127.0.0.1", 9002)
        $connections += $client
        Write-Host "  Service-2 Connection $_ opened" -ForegroundColor Cyan
        Start-Sleep -Milliseconds 300
    } catch {
        Write-Host "  Service-2 Connection $_ failed: $_" -ForegroundColor Red
    }
}

Write-Host ""
Write-Host "========================================" -ForegroundColor Cyan
Write-Host "6 CONNECTIONS ARE NOW OPEN!" -ForegroundColor Green
Write-Host "========================================" -ForegroundColor Cyan
Write-Host ""
Write-Host "Now show :" -ForegroundColor Yellow
Write-Host " Distribution across ALL 4 backends:" -ForegroundColor White
Write-Host "     • Backend 10001: ~0 connections" -ForegroundColor Green
Write-Host "     • Backend 10002: ~0 connection" -ForegroundColor Green
Write-Host "     • Backend 20001: ~3 connections" -ForegroundColor Cyan
Write-Host "     • Backend 20002: ~3 connection" -ForegroundColor Cyan
Write-Host ""
Write-Host "  This shows multi-tenancy with 2 independent pools!" -ForegroundColor Yellow
Write-Host ""
Write-Host "Press Enter to close all connections..." -ForegroundColor Cyan
Read-Host

Write-Host ""
Write-Host "Closing connections..." -ForegroundColor Yellow
$connections | ForEach-Object { 
    try { $_.Close() } catch {}
}
Write-Host "All connections closed!" -ForegroundColor Green
Write-Host ""
Write-Host "Refresh dashboard - Active Connections should be 0 now" -ForegroundColor Cyan
