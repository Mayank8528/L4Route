param(
    [int]$ConnectionsPerPort = 10,
    [switch]$CheckMetrics
)

$ErrorActionPreference = 'Stop'

    $probe = {
        param(
            [int]$Port,
            [string]$ExpectedBackendPort
        )

        $client = [System.Net.Sockets.TcpClient]::new()
        try {
            $client.ReceiveTimeout = 3000
            $client.SendTimeout = 3000
            $client.Connect('127.0.0.1', $Port)

            $stream = $client.GetStream()
            $reader = [System.IO.StreamReader]::new($stream)
            $line = $reader.ReadLine()

            if (-not $line) {
                throw "no greeting received from 127.0.0.1:$Port"
            }

            if ($line -notmatch "port=$ExpectedBackendPort") {
                throw "unexpected backend on 127.0.0.1:${Port}: $line"
            }

            [pscustomobject]@{
                ListenerPort = $Port
                BackendPort   = $ExpectedBackendPort
                Greeting      = $line
                Passed        = $true
            }
        }
        finally {
            $client.Close()
        }
    }

Write-Host "Starting phase 1 gateway test against 127.0.0.1:9001 and 127.0.0.1:9002..."

$jobs = @()
for ($i = 0; $i -lt $ConnectionsPerPort; $i++) {
    $jobs += Start-Job -ScriptBlock $probe -ArgumentList 9001, '10001'
    $jobs += Start-Job -ScriptBlock $probe -ArgumentList 9002, '20001'
}

Wait-Job -Job $jobs | Out-Null
$results = Receive-Job -Job $jobs
Remove-Job -Job $jobs

$passed = @($results | Where-Object { $_.Passed }).Count
$expected = $ConnectionsPerPort * 2

if ($passed -ne $expected) {
    $results | Format-Table -AutoSize | Out-String | Write-Host
    throw "phase 1 test failed: $passed of $expected probes passed"
}

Write-Host "Phase 1 routing passed: $passed of $expected probes returned the expected backend greetings."

if ($CheckMetrics) {
    try {
        $metrics = Invoke-WebRequest -Uri 'http://127.0.0.1:9090/metrics' -UseBasicParsing
        if ($metrics.StatusCode -ne 200) {
            throw "metrics endpoint returned HTTP $($metrics.StatusCode)"
        }
        Write-Host "Metrics endpoint reachable on 9090."
    }
    catch {
        throw "metrics endpoint check failed: $($_.Exception.Message)"
    }
}