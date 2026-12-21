param(
    [string]$ServerExe = "",
    [int]$Port = 18080
)

$ErrorActionPreference = "Stop"

$baseUrl = "http://localhost:$Port"
$repoRoot = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($ServerExe)) {
    $ServerExe = Join-Path $repoRoot "queueless_server.exe"
}
$serverExe = $ServerExe
$testDb = Join-Path $env:TEMP "queueless_test_$(Get-Random).db"
$copyDb = Join-Path $env:TEMP "queueless_existing_copy_$(Get-Random).db"
$realDb = Join-Path $repoRoot "database\queueless.db"
$serverProc = $null
$passed = 0
$failed = 0

function Assert-True($condition, $label, $detail) {
    if ($condition) {
        Write-Host "[PASS] $label" -ForegroundColor Green
        $script:passed++
    } else {
        Write-Host "[FAIL] $label -- $detail" -ForegroundColor Red
        $script:failed++
    }
}

function Invoke-Api($method, $url, $jsonBody = $null, $headers = $null) {
    $tempBody = $null
    try {
        $args = @("-s", "-X", $method, "-w", "`n%{http_code}")
        if ($null -ne $headers) {
            foreach ($k in $headers.Keys) {
                $args += @("-H", "$k`: $($headers[$k])")
            }
        }
        if ($null -ne $jsonBody) {
            # Write raw JSON to a temp file so Windows PowerShell 5.1 does not strip inner double quotes
            $tempBody = Join-Path $env:TEMP "ql_body_$(Get-Random).json"
            [System.IO.File]::WriteAllText($tempBody, $jsonBody, (New-Object System.Text.UTF8Encoding($false)))
            $args += @("-H", "Content-Type: application/json", "--data-binary", "@$tempBody")
        }
        $args += $url
        $raw = & curl.exe @args
        $lines = $raw -split "`n"
        $code = [int]$lines[-1].Trim()
        $bodyText = ($lines[0..($lines.Length - 2)] -join "`n").Trim()
        $json = $null
        try { $json = $bodyText | ConvertFrom-Json } catch {}
        return [PSCustomObject]@{ Status = $code; Body = $bodyText; Json = $json }
    } finally {
        if ($null -ne $tempBody) {
            Remove-Item $tempBody -ErrorAction SilentlyContinue
        }
    }
}

function Start-TestServer($dbPath, $staffKey = "", $extraEnv = $null) {
    $env:QUEUELESS_DB_PATH = $dbPath
    $env:QUEUELESS_PORT = "$Port"
    if ([string]::IsNullOrEmpty($staffKey)) {
        Remove-Item Env:QUEUELESS_STAFF_KEY -ErrorAction SilentlyContinue
    } else {
        $env:QUEUELESS_STAFF_KEY = $staffKey
    }
    Remove-Item Env:QUEUELESS_REQUIRE_AUTH -ErrorAction SilentlyContinue
    Remove-Item Env:QUEUELESS_ADMIN_EMAIL -ErrorAction SilentlyContinue
    Remove-Item Env:QUEUELESS_ADMIN_PASSWORD -ErrorAction SilentlyContinue
    if ($null -ne $extraEnv) {
        foreach ($ek in $extraEnv.Keys) {
            Set-Item -Path "Env:$ek" -Value $extraEnv[$ek]
        }
    }
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $serverExe
    $psi.WorkingDirectory = $repoRoot
    $psi.UseShellExecute = $false
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $proc = [System.Diagnostics.Process]::Start($psi)

    for ($i = 0; $i -lt 30; $i++) {
        if ($proc.HasExited) {
            $out = $proc.StandardOutput.ReadToEnd()
            $err = $proc.StandardError.ReadToEnd()
            throw "Server exited early ($($proc.ExitCode)):`n$out`n$err"
        }
        Start-Sleep -Milliseconds 150
        try {
            $resp = & curl.exe -s -o NUL -w "%{http_code}" "$baseUrl/"
            if ($resp -eq "200") { return $proc }
        } catch {}
    }
    throw "Server failed to start within timeout."
}

function Stop-TestServer($proc) {
    if ($null -ne $proc -and -not $proc.HasExited) {
        try {
            $proc.StandardInput.WriteLine("")
            $proc.StandardInput.Flush()
        } catch {}
        if (-not $proc.WaitForExit(3000)) {
            $proc.Kill()
            $proc.WaitForExit(3000) | Out-Null
        }
    }
}

try {
    Write-Host "=== Running QueueLess Verification Suite ===" -ForegroundColor Cyan
    Write-Host "Using temporary DB: $testDb"
    $serverProc = Start-TestServer $testDb

    # TEST 1: First user joins (QL001)
    Write-Host "`n--- TEST 1: First user joins ---"
    $j1 = Invoke-Api "POST" "$baseUrl/api/join"
    $s1 = Invoke-Api "GET" "$baseUrl/api/status?token=QL001"
    Assert-True ($j1.Status -eq 200 -and $j1.Json.token -eq "QL001" -and $j1.Json.peopleAhead -eq 0 -and $j1.Json.estimatedWait -eq 0) "TEST 1 join QL001" $j1.Body
    Assert-True ($s1.Status -eq 200 -and $s1.Json.status -eq "waiting" -and $s1.Json.peopleAhead -eq 0 -and $s1.Json.estimatedWait -eq 0) "TEST 1 status QL001 (0 ahead, 0 min, waiting)" $s1.Body

    # TEST 2: Second user joins (QL002)
    Write-Host "`n--- TEST 2: Second user joins ---"
    $j2 = Invoke-Api "POST" "$baseUrl/api/join"
    $s2 = Invoke-Api "GET" "$baseUrl/api/status?token=QL002"
    Assert-True ($j2.Status -eq 200 -and $j2.Json.token -eq "QL002" -and $j2.Json.peopleAhead -eq 1 -and $j2.Json.estimatedWait -eq 3) "TEST 2 join QL002" $j2.Body
    Assert-True ($s2.Status -eq 200 -and $s2.Json.status -eq "waiting" -and $s2.Json.peopleAhead -eq 1 -and $s2.Json.estimatedWait -eq 3) "TEST 2 status QL002 (1 ahead, 3 min)" $s2.Body

    # TEST 3: Third user joins (QL003)
    Write-Host "`n--- TEST 3: Third user joins ---"
    $j3 = Invoke-Api "POST" "$baseUrl/api/join"
    $s3 = Invoke-Api "GET" "$baseUrl/api/status?token=QL003"
    Assert-True ($j3.Status -eq 200 -and $j3.Json.token -eq "QL003" -and $j3.Json.peopleAhead -eq 2 -and $j3.Json.estimatedWait -eq 6) "TEST 3 join QL003" $j3.Body
    Assert-True ($s3.Status -eq 200 -and $s3.Json.status -eq "waiting" -and $s3.Json.peopleAhead -eq 2 -and $s3.Json.estimatedWait -eq 6) "TEST 3 status QL003 (2 ahead, 6 min)" $s3.Body

    # TEST 4: First token cancellation (cancel QL001)
    Write-Host "`n--- TEST 4: Cancel QL001 ---"
    $c1 = Invoke-Api "POST" "$baseUrl/api/cancel?token=QL001"
    $s1After = Invoke-Api "GET" "$baseUrl/api/status?token=QL001"
    $s2After = Invoke-Api "GET" "$baseUrl/api/status?token=QL002"
    $s3After = Invoke-Api "GET" "$baseUrl/api/status?token=QL003"
    Assert-True ($c1.Status -eq 200 -and $c1.Json.status -eq "cancelled") "TEST 4 cancel QL001 API" $c1.Body
    Assert-True ($s1After.Status -eq 200 -and $s1After.Json.status -eq "cancelled") "TEST 4 QL001 status is cancelled" $s1After.Body
    Assert-True ($s2After.Status -eq 200 -and $s2After.Json.peopleAhead -eq 0 -and $s2After.Json.estimatedWait -eq 0) "TEST 4 QL002 now 0 ahead, 0 min" $s2After.Body
    Assert-True ($s3After.Status -eq 200 -and $s3After.Json.peopleAhead -eq 1 -and $s3After.Json.estimatedWait -eq 3) "TEST 4 QL003 now 1 ahead, 3 min" $s3After.Body

    # TEST 5: Call next (should serve QL002; QL003 becomes first)
    Write-Host "`n--- TEST 5: Call next ---"
    $cn = Invoke-Api "POST" "$baseUrl/api/call-next"
    $s2Served = Invoke-Api "GET" "$baseUrl/api/status?token=QL002"
    $s3First = Invoke-Api "GET" "$baseUrl/api/status?token=QL003"
    Assert-True ($cn.Status -eq 200 -and $cn.Json.token -eq "QL002" -and $cn.Json.status -eq "served") "TEST 5 call-next served QL002" $cn.Body
    Assert-True ($s2Served.Status -eq 200 -and $s2Served.Json.status -eq "served") "TEST 5 QL002 status is served" $s2Served.Body
    Assert-True ($s3First.Status -eq 200 -and $s3First.Json.status -eq "waiting" -and $s3First.Json.peopleAhead -eq 0 -and $s3First.Json.estimatedWait -eq 0) "TEST 5 QL003 is now first (0 ahead, 0 min)" $s3First.Body

    # Check direct SQLite records before restart
    $dbRowsBefore = (& sqlite3.exe $testDb "SELECT number, token, active FROM students ORDER BY number;") -join ","
    Assert-True ($dbRowsBefore -eq "1|QL001|0,2|QL002|2,3|QL003|1") "TEST 5 SQLite rows accurate (0=cancelled, 2=served, 1=waiting)" $dbRowsBefore

    # TEST 6: Database persistence across server stop & restart
    Write-Host "`n--- TEST 6: Database persistence across restart ---"
    Stop-TestServer $serverProc
    $serverProc = $null
    $serverProc = Start-TestServer $testDb
    $p1 = Invoke-Api "GET" "$baseUrl/api/status?token=QL001"
    $p2 = Invoke-Api "GET" "$baseUrl/api/status?token=QL002"
    $p3 = Invoke-Api "GET" "$baseUrl/api/status?token=QL003"
    $j4 = Invoke-Api "POST" "$baseUrl/api/join"
    Assert-True ($p1.Status -eq 200 -and $p1.Json.status -eq "cancelled") "TEST 6 QL001 stayed cancelled" $p1.Body
    Assert-True ($p2.Status -eq 200 -and $p2.Json.status -eq "served") "TEST 6 QL002 stayed served" $p2.Body
    Assert-True ($p3.Status -eq 200 -and $p3.Json.status -eq "waiting" -and $p3.Json.peopleAhead -eq 0) "TEST 6 QL003 stayed waiting (0 ahead)" $p3.Body
    Assert-True ($j4.Status -eq 200 -and $j4.Json.token -eq "QL004" -and $j4.Json.peopleAhead -eq 1 -and $j4.Json.estimatedWait -eq 3) "TEST 6 next token after restart is QL004 (1 ahead, 3 min)" $j4.Body

    # TEST 7: Invalid tokens & edge cases
    Write-Host "`n--- TEST 7: Invalid tokens & edge cases ---"
    $tEmpty1 = Invoke-Api "GET" "$baseUrl/api/status"
    $tEmpty2 = Invoke-Api "GET" "$baseUrl/api/status?token="
    $tFmt1 = Invoke-Api "GET" "$baseUrl/api/status?token=ABC"
    $tFmt2 = Invoke-Api "GET" "$baseUrl/api/status?token=QL000"
    $tFmt3 = Invoke-Api "GET" "$baseUrl/api/status?token=QL-1"
    $tFmt4 = Invoke-Api "GET" "$baseUrl/api/status?token=QL+001"
    $tFmt5 = Invoke-Api "GET" "$baseUrl/api/status?token=QL001XYZ"
    $tFmt6 = Invoke-Api "GET" "$baseUrl/api/status?token=QL1"
    $tFmt7 = Invoke-Api "GET" "$baseUrl/api/status?token=QL%20001"
    $tFmt8 = Invoke-Api "GET" "$baseUrl/api/status?token=QL99999999999999999999"
    $tFmt9 = Invoke-Api "GET" "$baseUrl/api/status?token=ql003"
    $tMissing = Invoke-Api "GET" "$baseUrl/api/status?token=QL999"
    $tCancelServed = Invoke-Api "POST" "$baseUrl/api/cancel?token=QL002"
    $tCancelCancelled = Invoke-Api "POST" "$baseUrl/api/cancel?token=QL001"
    $tCancelMissing = Invoke-Api "POST" "$baseUrl/api/cancel?token=QL999"
    $tWrongMethod = Invoke-Api "GET" "$baseUrl/api/join"
    $tCancelJson = Invoke-Api "POST" "$baseUrl/api/cancel" '{"token":"QL004"}'
    $tCallLast = Invoke-Api "POST" "$baseUrl/api/call-next"
    $tCallEmpty = Invoke-Api "POST" "$baseUrl/api/call-next"

    Assert-True ($tEmpty1.Status -eq 400) "TEST 7 missing token param -> 400" $tEmpty1.Body
    Assert-True ($tEmpty2.Status -eq 400) "TEST 7 empty token -> 400" $tEmpty2.Body
    Assert-True ($tFmt1.Status -eq 400) "TEST 7 format ABC -> 400" $tFmt1.Body
    Assert-True ($tFmt2.Status -eq 400) "TEST 7 format QL000 -> 400" $tFmt2.Body
    Assert-True ($tFmt3.Status -eq 400) "TEST 7 format QL-1 -> 400" $tFmt3.Body
    Assert-True ($tFmt4.Status -eq 400) "TEST 7 format QL+001 -> 400" $tFmt4.Body
    Assert-True ($tFmt5.Status -eq 400) "TEST 7 format QL001XYZ -> 400" $tFmt5.Body
    Assert-True ($tFmt6.Status -eq 400) "TEST 7 format QL1 -> 400" $tFmt6.Body
    Assert-True ($tFmt7.Status -eq 400) "TEST 7 format 'QL 001' -> 400" $tFmt7.Body
    Assert-True ($tFmt8.Status -eq 400) "TEST 7 overflow token -> 400" $tFmt8.Body
    Assert-True ($tFmt9.Status -eq 400) "TEST 7 lowercase ql003 -> 400" $tFmt9.Body
    Assert-True ($tMissing.Status -eq 404) "TEST 7 nonexistent QL999 -> 404" $tMissing.Body
    Assert-True ($tCancelServed.Status -eq 409 -and $tCancelServed.Json.status -eq "served") "TEST 7 cancel already served QL002 -> 409" $tCancelServed.Body
    Assert-True ($tCancelCancelled.Status -eq 409 -and $tCancelCancelled.Json.status -eq "cancelled") "TEST 7 cancel already cancelled QL001 -> 409" $tCancelCancelled.Body
    Assert-True ($tCancelMissing.Status -eq 404) "TEST 7 cancel nonexistent QL999 -> 404" $tCancelMissing.Body
    Assert-True ($tWrongMethod.Status -eq 405) "TEST 7 GET /api/join -> 405" $tWrongMethod.Body
    Assert-True ($tCancelJson.Status -eq 200 -and $tCancelJson.Json.token -eq "QL004" -and $tCancelJson.Json.status -eq "cancelled") "TEST 7 cancel QL004 via JSON body -> 200" $tCancelJson.Body
    Assert-True ($tCallLast.Status -eq 200 -and $tCallLast.Json.token -eq "QL003") "TEST 7 call-next serves remaining QL003 -> 200" $tCallLast.Body
    Assert-True ($tCallEmpty.Status -eq 404) "TEST 7 call-next on empty queue -> 404" $tCallEmpty.Body

    # Server still healthy check
    $healthCheck = Invoke-Api "GET" "$baseUrl/api/status?token=QL003"
    Assert-True ($healthCheck.Status -eq 200 -and $healthCheck.Json.status -eq "served") "TEST 7 server still alive with no crash" $healthCheck.Body

    # Bonus: Backward compatibility check on a COPY of the real existing database
    Write-Host "`n--- PHASE 3: Staff Queue APIs (skip, serve, pause/resume, snapshot) ---"
    $qa = Invoke-Api "POST" "$baseUrl/api/join"
    $qb = Invoke-Api "POST" "$baseUrl/api/join"
    $qc = Invoke-Api "POST" "$baseUrl/api/join"
    # Should be QL005, QL006, QL007
    $snap1 = Invoke-Api "GET" "$baseUrl/api/queue"
    Assert-True ($snap1.Status -eq 200 -and $snap1.Json.counts.waiting -eq 3 -and $snap1.Json.paused -eq $false -and $snap1.Json.authRequired -eq $false) "P3 GET /api/queue returns 3 waiting, open, local dev" $snap1.Body
    Assert-True ($snap1.Json.activeQueue[0].token -eq "QL005" -and $snap1.Json.activeQueue[2].peopleAhead -eq 2) "P3 activeQueue ordered properly" $snap1.Body

    # Skip QL005 -> QL006 becomes position 1 (0 ahead), QL007 becomes 1 ahead
    $sk1 = Invoke-Api "POST" "$baseUrl/api/skip?token=QL005"
    $skStatus = Invoke-Api "GET" "$baseUrl/api/status?token=QL005"
    $skDup = Invoke-Api "POST" "$baseUrl/api/skip?token=QL005"
    $s6AfterSkip = Invoke-Api "GET" "$baseUrl/api/status?token=QL006"
    $s7AfterSkip = Invoke-Api "GET" "$baseUrl/api/status?token=QL007"
    Assert-True ($sk1.Status -eq 200 -and $sk1.Json.status -eq "skipped") "P3 skip QL005 -> 200 skipped" $sk1.Body
    Assert-True ($skStatus.Status -eq 200 -and $skStatus.Json.status -eq "skipped") "P3 status QL005 is skipped" $skStatus.Body
    Assert-True ($skDup.Status -eq 409) "P3 double skip QL005 -> 409" $skDup.Body
    Assert-True ($s6AfterSkip.Json.peopleAhead -eq 0 -and $s7AfterSkip.Json.peopleAhead -eq 1) "P3 waiting queue shifted forward after skip" "$($s6AfterSkip.Body) | $($s7AfterSkip.Body)"

    # Serve skipped QL005 and waiting QL007 directly; reject serving cancelled QL001
    $srvSkipped = Invoke-Api "POST" "$baseUrl/api/serve?token=QL005"
    $srvWait = Invoke-Api "POST" "$baseUrl/api/serve" '{"token":"QL007"}'
    $srvCancelled = Invoke-Api "POST" "$baseUrl/api/serve?token=QL001"
    $srvAgain = Invoke-Api "POST" "$baseUrl/api/serve?token=QL005"
    Assert-True ($srvSkipped.Status -eq 200 -and $srvSkipped.Json.status -eq "served") "P3 serve skipped QL005 -> 200" $srvSkipped.Body
    Assert-True ($srvWait.Status -eq 200 -and $srvWait.Json.status -eq "served") "P3 serve QL007 via JSON -> 200" $srvWait.Body
    Assert-True ($srvCancelled.Status -eq 409) "P3 serve cancelled QL001 -> 409" $srvCancelled.Body
    Assert-True ($srvAgain.Status -eq 409) "P3 serve already served QL005 -> 409" $srvAgain.Body

    # Pause queue, verify join is blocked (503), verify pause persists across restart, then resume
    $pOn = Invoke-Api "POST" "$baseUrl/api/pause"
    $joinPaused = Invoke-Api "POST" "$baseUrl/api/join"
    $stPaused = Invoke-Api "GET" "$baseUrl/api/status?token=QL006"
    Assert-True ($pOn.Status -eq 200 -and $pOn.Json.paused -eq $true) "P3 pause -> 200 paused=true" $pOn.Body
    Assert-True ($joinPaused.Status -eq 503 -and $joinPaused.Json.paused -eq $true) "P3 join while paused -> 503" $joinPaused.Body
    Assert-True ($stPaused.Status -eq 200 -and $stPaused.Json.paused -eq $true) "P3 status reports paused=true" $stPaused.Body

    Stop-TestServer $serverProc
    $serverProc = $null
    $serverProc = Start-TestServer $testDb
    $joinStillPaused = Invoke-Api "POST" "$baseUrl/api/join"
    $pOff = Invoke-Api "POST" "$baseUrl/api/resume"
    $joinResumed = Invoke-Api "POST" "$baseUrl/api/join"
    Assert-True ($joinStillPaused.Status -eq 503) "P3 paused state persisted across restart -> 503" $joinStillPaused.Body
    Assert-True ($pOff.Status -eq 200 -and $pOff.Json.paused -eq $false) "P3 resume -> 200 paused=false" $pOff.Body
    Assert-True ($joinResumed.Status -eq 200 -and $joinResumed.Json.token -eq "QL008") "P3 join works after resume (QL008)" $joinResumed.Body

    # Phase 4: Real-time WebSocket updates (/ws)
    Write-Host "`n--- PHASE 4: Real-time WebSocket (/ws) ---"
    $ws = New-Object System.Net.WebSockets.ClientWebSocket
    $cts = New-Object System.Threading.CancellationTokenSource([TimeSpan]::FromSeconds(5))
    try {
        $wsUri = [Uri]"ws://localhost:$Port/ws"
        $ws.ConnectAsync($wsUri, $cts.Token).GetAwaiter().GetResult() | Out-Null

        function Read-WsMessage($socket, $timeoutSec = 4) {
            $buf = New-Object byte[] 1024
            $seg = New-Object System.ArraySegment[byte] -ArgumentList @(,$buf)
            $rcts = New-Object System.Threading.CancellationTokenSource([TimeSpan]::FromSeconds($timeoutSec))
            $res = $socket.ReceiveAsync($seg, $rcts.Token).GetAwaiter().GetResult()
            $rcts.Dispose()
            return [System.Text.Encoding]::UTF8.GetString($buf, 0, $res.Count)
        }

        $helloMsg = Read-WsMessage $ws
        Assert-True ($helloMsg -match '"type":"connected"') "P4 WS receives connected greeting" $helloMsg

        $wsJoin = Invoke-Api "POST" "$baseUrl/api/join"
        $evJoin = Read-WsMessage $ws
        Assert-True ($evJoin -match '"type":"queue_updated"' -and $evJoin -match '"event":"join"') "P4 WS broadcast on POST /api/join" "$($wsJoin.Body) | $evJoin"

        $wsCancel = Invoke-Api "POST" "$baseUrl/api/cancel?token=$($wsJoin.Json.token)"
        $evCancel = Read-WsMessage $ws
        Assert-True ($evCancel -match '"type":"queue_updated"' -and $evCancel -match '"event":"cancel"') "P4 WS broadcast on POST /api/cancel" "$($wsCancel.Body) | $evCancel"

        $ccts = New-Object System.Threading.CancellationTokenSource([TimeSpan]::FromSeconds(2))
        $ws.CloseAsync([System.Net.WebSockets.WebSocketCloseStatus]::NormalClosure, "done", $ccts.Token).GetAwaiter().GetResult() | Out-Null
        $ccts.Dispose()
    } finally {
        $cts.Dispose()
        $ws.Dispose()
    }

    # Phase 5 & 6: Multi-Service queues, counters, isolation & smart ETA
    Write-Host "`n--- PHASE 5 & 6: Multiple Services, Counters & Smart ETA ---"
    $svcList = Invoke-Api "GET" "$baseUrl/api/services"
    Assert-True ($svcList.Status -eq 200 -and $svcList.Json.services.Count -eq 5) "P5 GET /api/services returns 5 services" $svcList.Body

    # Unknown service and unknown prefix rejected cleanly
    $badSvc = Invoke-Api "POST" "$baseUrl/api/join?service=unknown"
    $badPrefix = Invoke-Api "GET" "$baseUrl/api/status?token=ZZ001"
    Assert-True ($badSvc.Status -eq 400) "P5 unknown service code -> 400" $badSvc.Body
    Assert-True ($badPrefix.Status -eq 400) "P5 unknown token prefix ZZ001 -> 400" $badPrefix.Body

    # Canteen (CN, 2 counters, 2 min baseline) and Xerox (XR, 1 counter, 4 min baseline) stay isolated from QL
    $cn1 = Invoke-Api "POST" "$baseUrl/api/join?service=canteen"
    $cn2 = Invoke-Api "POST" "$baseUrl/api/join?service=canteen"
    $cn3 = Invoke-Api "POST" "$baseUrl/api/join?service=canteen"
    $xr1 = Invoke-Api "POST" "$baseUrl/api/join?service=xerox"
    $xr2 = Invoke-Api "POST" "$baseUrl/api/join?service=xerox"
    Assert-True ($cn1.Json.token -eq "CN001" -and $cn1.Json.peopleAhead -eq 0 -and $cn1.Json.estimatedWait -eq 0) "P5 canteen CN001 (0 ahead, 0 min)" $cn1.Body
    Assert-True ($cn3.Json.token -eq "CN003" -and $cn3.Json.peopleAhead -eq 2 -and $cn3.Json.estimatedWait -eq 2) "P6 canteen CN003 scales wait for 2 counters (2 ahead * 2m / 2 = 2m)" $cn3.Body
    Assert-True ($xr2.Json.token -eq "XR002" -and $xr2.Json.peopleAhead -eq 1 -and $xr2.Json.estimatedWait -eq 4) "P5 xerox XR002 isolated from canteen (1 ahead, 4m)" $xr2.Body

    # Pause canteen only -> general still accepts joins!
    $pauseCn = Invoke-Api "POST" "$baseUrl/api/pause?service=canteen"
    $cnBlocked = Invoke-Api "POST" "$baseUrl/api/join?service=canteen"
    $qlStillOpen = Invoke-Api "POST" "$baseUrl/api/join?service=general"
    Assert-True ($pauseCn.Status -eq 200 -and $cnBlocked.Status -eq 503 -and $qlStillOpen.Status -eq 200) "P5 pausing canteen blocks CN only, QL stays open" "$($cnBlocked.Status) | $($qlStillOpen.Status)"
    Invoke-Api "POST" "$baseUrl/api/resume?service=canteen" | Out-Null

    # Call next on canteen counter 2 leaves XR001 untouched
    $cnCall = Invoke-Api "POST" "$baseUrl/api/call-next?service=canteen&counter=2"
    $xrCheck = Invoke-Api "GET" "$baseUrl/api/status?token=XR001"
    Assert-True ($cnCall.Status -eq 200 -and $cnCall.Json.token -eq "CN001" -and $cnCall.Json.counterId -eq 2) "P5 call-next canteen served CN001 at Counter 2" $cnCall.Body
    Assert-True ($xrCheck.Status -eq 200 -and $xrCheck.Json.status -eq "waiting" -and $xrCheck.Json.peopleAhead -eq 0) "P5 xerox XR001 unaffected by canteen call-next" $xrCheck.Body

    # Update xerox active counters (1 -> 2), reject invalid (0 or 11), verify persistence across restart
    $badCtrLow = Invoke-Api "POST" "$baseUrl/api/service/counters?service=xerox&counters=0"
    $badCtrHigh = Invoke-Api "POST" "$baseUrl/api/service/counters?service=xerox&counters=11"
    $goodCtr = Invoke-Api "POST" "$baseUrl/api/service/counters?service=xerox&counters=2"
    Assert-True ($badCtrLow.Status -eq 400 -and $badCtrHigh.Status -eq 400) "P5 invalid counter counts -> 400" "$($badCtrLow.Status) | $($badCtrHigh.Status)"
    Assert-True ($goodCtr.Status -eq 200 -and $goodCtr.Json.activeCounters -eq 2) "P5 update xerox counters to 2 -> 200" $goodCtr.Body

    # Seed historical served timestamps (5 min apart) for library (baseline 2 min) to prove smart ETA switches to historical
    Stop-TestServer $serverProc
    $serverProc = $null
    $baseTs = [DateTimeOffset]::UtcNow.ToUnixTimeSeconds() - 1800
    & sqlite3.exe $testDb "INSERT INTO students (number, token, active, service_code, service_seq, joined_at, served_at, counter_id) VALUES (901, 'LB001', 2, 'library', 1, $($baseTs - 60), $baseTs, 1), (902, 'LB002', 2, 'library', 2, $($baseTs - 30), $($baseTs + 300), 1), (903, 'LB003', 2, 'library', 3, $baseTs, $($baseTs + 600), 1), (904, 'LB004', 2, 'library', 4, $($baseTs + 60), $($baseTs + 900), 1);"
    $serverProc = Start-TestServer $testDb
    $xrPersisted = Invoke-Api "GET" "$baseUrl/api/status?token=XR002"
    $lb5 = Invoke-Api "POST" "$baseUrl/api/join?service=library"
    $lb6 = Invoke-Api "POST" "$baseUrl/api/join?service=library"
    Assert-True ($xrPersisted.Json.activeCounters -eq 2 -and $xrPersisted.Json.estimatedWait -eq 2) "P6 xerox counters persisted across restart (1 ahead * 4m / 2 = 2m)" $xrPersisted.Body
    Assert-True ($lb5.Json.token -eq "LB005" -and $lb6.Json.token -eq "LB006" -and $lb6.Json.estimateSource -eq "historical" -and $lb6.Json.avgMinutes -eq 5.0 -and $lb6.Json.estimatedWait -eq 5) "P6 library smart ETA uses historical 5.0m avg (3 samples)" $lb6.Body

    # Staff Authorization test with QUEUELESS_STAFF_KEY enabled
    Write-Host "`n--- PHASE 3: Staff Authorization (QUEUELESS_STAFF_KEY) ---"
    Stop-TestServer $serverProc
    $serverProc = $null
    $staffKey = "test-secret-key-42"
    $serverProc = Start-TestServer $testDb $staffKey
    $uQueue = Invoke-Api "GET" "$baseUrl/api/queue"
    $uCall = Invoke-Api "POST" "$baseUrl/api/call-next"
    $uServe = Invoke-Api "POST" "$baseUrl/api/serve?token=QL006"
    $uSkip = Invoke-Api "POST" "$baseUrl/api/skip?token=QL006"
    $uPause = Invoke-Api "POST" "$baseUrl/api/pause"
    $uResume = Invoke-Api "POST" "$baseUrl/api/resume"
    $uCounters = Invoke-Api "POST" "$baseUrl/api/service/counters?service=xerox&counters=3"
    $badKey = Invoke-Api "GET" "$baseUrl/api/queue" $null @{ "X-Staff-Key" = "wrong-key" }
    $goodKey = Invoke-Api "GET" "$baseUrl/api/queue" $null @{ "X-Staff-Key" = $staffKey }
    Assert-True ($uQueue.Status -eq 401 -and $uCall.Status -eq 401 -and $uServe.Status -eq 401 -and $uSkip.Status -eq 401 -and $uPause.Status -eq 401 -and $uResume.Status -eq 401 -and $uCounters.Status -eq 401) "P3/P5 unauthenticated staff endpoints -> 401" "q=$($uQueue.Status) c=$($uCall.Status) sv=$($uServe.Status) sk=$($uSkip.Status) p=$($uPause.Status) r=$($uResume.Status) ctr=$($uCounters.Status)"
    $uAnalytics = Invoke-Api "GET" "$baseUrl/api/analytics"
    Assert-True ($uAnalytics.Status -eq 401) "P7 unauthenticated GET /api/analytics -> 401" $uAnalytics.Body
    Assert-True ($badKey.Status -eq 401) "P3 wrong X-Staff-Key -> 401" $badKey.Body
    Assert-True ($goodKey.Status -eq 200 -and $goodKey.Json.authRequired -eq $true) "P3 valid X-Staff-Key -> 200 authRequired=true" $goodKey.Body

    # Phase 7: Accounts, RBAC, token ownership, HMAC ticket verify, analytics & audit logs
    Write-Host "`n--- PHASE 7: Auth, Ownership, Ticket Verification, Analytics & Audit Logs ---"
    Stop-TestServer $serverProc
    $serverProc = $null
    $serverProc = Start-TestServer $testDb "" @{
        "QUEUELESS_REQUIRE_AUTH" = "1"
        "QUEUELESS_ADMIN_EMAIL" = "staff@campus.edu"
        "QUEUELESS_ADMIN_PASSWORD" = "StaffPass!234"
    }

    # Anonymous join blocked when REQUIRE_AUTH=1
    $anonJoin = Invoke-Api "POST" "$baseUrl/api/join?service=admin"
    Assert-True ($anonJoin.Status -eq 401) "P7 anonymous join blocked when REQUIRE_AUTH=1 -> 401" $anonJoin.Body

    # Register two student accounts (role forced to student even if payload attempts staff)
    $regA = Invoke-Api "POST" "$baseUrl/api/auth/register" '{"name":"Alice Student","email":"alice@campus.edu","password":"Password!123","role":"staff"}'
    $regB = Invoke-Api "POST" "$baseUrl/api/auth/register" '{"name":"Bob Student","email":"bob@campus.edu","password":"Password!456"}'
    $dupReg = Invoke-Api "POST" "$baseUrl/api/auth/register" '{"name":"Alice Dup","email":"alice@campus.edu","password":"Password!789"}'
    Assert-True ($regA.Status -eq 201 -and $regA.Json.user.role -eq "student" -and -not ($regA.Body -match "password_hash")) "P7 register forces student role and hides hash" $regA.Body
    Assert-True ($regB.Status -eq 201 -and $regB.Json.sessionToken) "P7 register second student Bob -> 201" $regB.Body
    Assert-True ($dupReg.Status -eq 409) "P7 duplicate email -> 409" $dupReg.Body

    $hdrA = @{ "Authorization" = "Bearer $($regA.Json.sessionToken)" }
    $hdrB = @{ "Authorization" = "Bearer $($regB.Json.sessionToken)" }

    # Student Alice joins AD001, receives HMAC verifyCode; Bob CANNOT view or cancel Alice's token (403); student CANNOT view analytics (401)
    $joinA = Invoke-Api "POST" "$baseUrl/api/join?service=admin" $null $hdrA
    $bobStatusA = Invoke-Api "GET" "$baseUrl/api/status?token=$($joinA.Json.token)" $null $hdrB
    $aliceStatusA = Invoke-Api "GET" "$baseUrl/api/status?token=$($joinA.Json.token)" $null $hdrA
    $bobCancelA = Invoke-Api "POST" "$baseUrl/api/cancel?token=$($joinA.Json.token)" $null $hdrB
    $stuAnalytics = Invoke-Api "GET" "$baseUrl/api/analytics" $null $hdrA
    Assert-True ($joinA.Status -eq 200 -and $joinA.Json.verifyCode.Length -eq 8 -and -not ($joinA.Body -match "staff\.html")) "P7 Alice joins admin token with 8-char code and no staff link" $joinA.Body
    Assert-True ($bobStatusA.Status -eq 403) "P7 Bob blocked from viewing Alice's token status -> 403" $bobStatusA.Body
    Assert-True ($aliceStatusA.Status -eq 200 -and $aliceStatusA.Json.token -eq $joinA.Json.token) "P7 Alice can view her own token status -> 200" $aliceStatusA.Body
    Assert-True ($bobCancelA.Status -eq 403) "P7 Bob blocked from cancelling Alice's token -> 403" $bobCancelA.Body
    Assert-True ($stuAnalytics.Status -eq 401) "P7 student blocked from /api/analytics -> 401" $stuAnalytics.Body

    # Ticket HMAC verification: valid code passes, tampered code fails
    $verGood = Invoke-Api "GET" "$baseUrl/api/verify?token=$($joinA.Json.token)&sig=$($joinA.Json.verifyCode)"
    $verBad = Invoke-Api "GET" "$baseUrl/api/verify?token=$($joinA.Json.token)&sig=DEADBEEF"
    Assert-True ($verGood.Status -eq 200 -and $verGood.Json.valid -eq $true) "P7 HMAC ticket verify valid -> true" $verGood.Body
    Assert-True ($verBad.Status -eq 200 -and $verBad.Json.valid -eq $false) "P7 HMAC ticket verify tampered -> false" $verBad.Body

    # Owner Alice can view /api/auth/me with AD001 and cancel her own token
    $meA = Invoke-Api "GET" "$baseUrl/api/auth/me" $null $hdrA
    $aliceCancel = Invoke-Api "POST" "$baseUrl/api/cancel?token=$($joinA.Json.token)" $null $hdrA
    Assert-True ($meA.Status -eq 200 -and $meA.Json.myTokens.Count -ge 1 -and $meA.Json.myTokens[0].token -eq $joinA.Json.token) "P7 /api/auth/me lists Alice's token" $meA.Body
    Assert-True ($aliceCancel.Status -eq 200 -and $aliceCancel.Json.status -eq "cancelled") "P7 Alice cancels her own token -> 200" $aliceCancel.Body

    # Staff login (seeded from env) can access /api/analytics and audit logs, cannot join as student; logout invalidates session
    $badLogin = Invoke-Api "POST" "$baseUrl/api/auth/login" '{"email":"staff@campus.edu","password":"wrong"}'
    $staffLogin = Invoke-Api "POST" "$baseUrl/api/auth/login" '{"email":"staff@campus.edu","password":"StaffPass!234"}'
    $hdrStaff = @{ "Authorization" = "Bearer $($staffLogin.Json.sessionToken)" }
    $staffJoinBlocked = Invoke-Api "POST" "$baseUrl/api/join?service=canteen" $null $hdrStaff
    $analyticsOk = Invoke-Api "GET" "$baseUrl/api/analytics" $null $hdrStaff
    $logoutStaff = Invoke-Api "POST" "$baseUrl/api/auth/logout" $null $hdrStaff
    $afterLogout = Invoke-Api "GET" "$baseUrl/api/analytics" $null $hdrStaff
    Assert-True ($badLogin.Status -eq 401) "P7 bad staff password -> 401" $badLogin.Body
    Assert-True ($staffLogin.Status -eq 200 -and $staffLogin.Json.user.role -eq "staff") "P7 seeded staff login -> 200 role=staff" $staffLogin.Body
    Assert-True ($staffJoinBlocked.Status -eq 403) "P7 staff account blocked from joining as student -> 403" $staffJoinBlocked.Body
    Assert-True ($analyticsOk.Status -eq 200 -and $analyticsOk.Json.auditLogs.Count -ge 5 -and $analyticsOk.Json.hourly.Count -eq 24) "P7 /api/analytics returns 24 hourly buckets and audit logs" "logs=$($analyticsOk.Json.auditLogs.Count) hourly=$($analyticsOk.Json.hourly.Count)"
    Assert-True ($logoutStaff.Status -eq 200 -and $afterLogout.Status -eq 401) "P7 logout invalidates staff session -> 401" "logout=$($logoutStaff.Status) after=$($afterLogout.Status)"

    # Static separation check: portal has both options; student UI has zero staff/analytics links; staff/analytics stay isolated from student dashboard
    $portalHtml = Get-Content (Join-Path $repoRoot "frontend\index.html") -Raw
    $stuHtml = Get-Content (Join-Path $repoRoot "frontend\student.html") -Raw
    $stuJs = Get-Content (Join-Path $repoRoot "frontend\script.js") -Raw
    $stfHtml = Get-Content (Join-Path $repoRoot "frontend\staff.html") -Raw
    $admHtml = Get-Content (Join-Path $repoRoot "frontend\admin.html") -Raw
    Assert-True ($portalHtml -match 'selectStudentBtn' -and $portalHtml -match 'selectStaffBtn') "P8 login portal exposes both Student and Staff options" "Missing role cards"
    Assert-True (($stuHtml -notmatch 'staff\.html|admin\.html|Staff Panel') -and ($stuJs -notmatch 'staff\.html|admin\.html')) "P8 student UI contains zero staff/analytics links" "Found forbidden reference"
    Assert-True ($stfHtml -match 'admin\.html' -and $stfHtml -notmatch 'student\.html|Student View' -and $admHtml -notmatch 'student\.html|Student View') "P8 staff and analytics UIs stay isolated from student dashboard" "Found student dashboard link"
    $svcMeta = Invoke-Api "GET" "$baseUrl/api/services"
    Assert-True ($svcMeta.Json.requireAuth -eq $true -and $svcMeta.Json.staffAuthRequired -eq $true) "P8 /api/services reports auth flags accurately" $svcMeta.Body

    # Verify passwords in SQLite are salted PBKDF2 hashes, never plaintext
    $dbPw = (& sqlite3.exe $testDb "SELECT password_hash FROM users WHERE email = 'alice@campus.edu';").Trim()
    Assert-True ($dbPw -match '^pbkdf2_sha256\$100000\$[0-9a-f]{32}\$[0-9a-f]{64}$') "P7 SQLite password stored as salted PBKDF2-SHA256 (100k iter)" $dbPw

    # Bonus: Backward compatibility check on a COPY of the real existing database
    Write-Host "`n--- BONUS: Backward compatibility with existing database/queueless.db (via copy) ---"
    Stop-TestServer $serverProc
    $serverProc = $null
    Copy-Item $realDb $copyDb -Force
    $serverProc = Start-TestServer $copyDb
    $expectedStatusMap = @{ "0" = "cancelled"; "1" = "waiting"; "2" = "served"; "3" = "skipped" }
    foreach ($checkNum in @(1, 5, 9)) {
        $checkTok = "QL" + $checkNum.ToString("D3")
        $rowState = (& sqlite3.exe $copyDb "SELECT active FROM students WHERE number = $checkNum;").Trim()
        if ($rowState) {
            $expStatus = $expectedStatusMap[$rowState]
            $expAhead = 0
            if ($expStatus -eq "waiting") {
                $expAhead = [int](& sqlite3.exe $copyDb "SELECT COUNT(*) FROM students WHERE active = 1 AND number < $checkNum;").Trim()
            }
            $expWait = $expAhead * 3
            $resp = Invoke-Api "GET" "$baseUrl/api/status?token=$checkTok"
            Assert-True ($resp.Status -eq 200 -and $resp.Json.status -eq $expStatus -and $resp.Json.peopleAhead -eq $expAhead -and $resp.Json.estimatedWait -eq $expWait) "Existing DB copy $checkTok ($expStatus, $expAhead ahead, $expWait min)" $resp.Body
        }
    }
    $origCount = [int](& sqlite3.exe $realDb "SELECT COUNT(*) FROM students;").Trim()
    $copyMigratedCount = [int](& sqlite3.exe $copyDb "SELECT COUNT(*) FROM students WHERE service_code = 'general';").Trim()
    Assert-True ($origCount -eq $copyMigratedCount) "Existing DB copy migrated all $origCount rows to general with zero loss" "orig=$origCount migrated=$copyMigratedCount"

    Write-Host "`n=== SUMMARY: $passed passed, $failed failed ===" -ForegroundColor Cyan
    if ($failed -gt 0) { exit 1 }
} finally {
    Stop-TestServer $serverProc
    Remove-Item Env:QUEUELESS_DB_PATH -ErrorAction SilentlyContinue
    Remove-Item Env:QUEUELESS_PORT -ErrorAction SilentlyContinue
    Remove-Item Env:QUEUELESS_STAFF_KEY -ErrorAction SilentlyContinue
    Remove-Item Env:QUEUELESS_REQUIRE_AUTH -ErrorAction SilentlyContinue
    Remove-Item Env:QUEUELESS_ADMIN_EMAIL -ErrorAction SilentlyContinue
    Remove-Item Env:QUEUELESS_ADMIN_PASSWORD -ErrorAction SilentlyContinue
    Remove-Item $testDb -ErrorAction SilentlyContinue
    Remove-Item $copyDb -ErrorAction SilentlyContinue
}
