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

function Invoke-Api($method, $url, $jsonBody = $null) {
    $tempBody = $null
    try {
        $args = @("-s", "-X", $method, "-w", "`n%{http_code}")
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

function Start-TestServer($dbPath) {
    $env:QUEUELESS_DB_PATH = $dbPath
    $env:QUEUELESS_PORT = "$Port"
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
    Write-Host "`n--- BONUS: Backward compatibility with existing database/queueless.db (via copy) ---"
    Stop-TestServer $serverProc
    $serverProc = $null
    Copy-Item $realDb $copyDb -Force
    $serverProc = Start-TestServer $copyDb
    $ex1 = Invoke-Api "GET" "$baseUrl/api/status?token=QL001"
    $ex5 = Invoke-Api "GET" "$baseUrl/api/status?token=QL005"
    $ex9 = Invoke-Api "GET" "$baseUrl/api/status?token=QL009"
    Assert-True ($ex1.Status -eq 200 -and $ex1.Json.peopleAhead -eq 0 -and $ex1.Json.estimatedWait -eq 0) "Existing DB copy QL001 (0 ahead, 0 min)" $ex1.Body
    Assert-True ($ex5.Status -eq 200 -and $ex5.Json.peopleAhead -eq 4 -and $ex5.Json.estimatedWait -eq 12) "Existing DB copy QL005 (4 ahead, 12 min)" $ex5.Body
    Assert-True ($ex9.Status -eq 200 -and $ex9.Json.peopleAhead -eq 8 -and $ex9.Json.estimatedWait -eq 24) "Existing DB copy QL009 (8 ahead, 24 min)" $ex9.Body

    Write-Host "`n=== SUMMARY: $passed passed, $failed failed ===" -ForegroundColor Cyan
    if ($failed -gt 0) { exit 1 }
} finally {
    Stop-TestServer $serverProc
    Remove-Item Env:QUEUELESS_DB_PATH -ErrorAction SilentlyContinue
    Remove-Item Env:QUEUELESS_PORT -ErrorAction SilentlyContinue
    Remove-Item $testDb -ErrorAction SilentlyContinue
    Remove-Item $copyDb -ErrorAction SilentlyContinue
}
