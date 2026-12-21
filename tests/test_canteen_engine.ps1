param(
    [string]$ServerExe = "",
    [int]$Port = 18081
)

$ErrorActionPreference = "Stop"

$baseUrl = "http://localhost:$Port"
$repoRoot = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($ServerExe)) {
    $ServerExe = Join-Path $repoRoot "queueless_server.exe"
}
$testDb = Join-Path $env:TEMP "queueless_canteen_test_$(Get-Random).db"
$copyDb = Join-Path $env:TEMP "queueless_canteen_copy_$(Get-Random).db"
$realDb = Join-Path $repoRoot "database\queueless.db"
$staffKey = "test-canteen-staff-key-2026"
$staffHeaders = @{ "X-Staff-Key" = $staffKey }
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
            $tempBody = Join-Path $env:TEMP "ql_canteen_body_$(Get-Random).json"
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
    $env:QUEUELESS_STAFF_KEY = $staffKey
    Remove-Item Env:QUEUELESS_REQUIRE_AUTH -ErrorAction SilentlyContinue
    Remove-Item Env:QUEUELESS_ADMIN_EMAIL -ErrorAction SilentlyContinue
    Remove-Item Env:QUEUELESS_ADMIN_PASSWORD -ErrorAction SilentlyContinue

    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $ServerExe
    $psi.WorkingDirectory = $repoRoot
    $psi.UseShellExecute = $false
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $proc = [System.Diagnostics.Process]::Start($psi)

    for ($i = 0; $i -lt 40; $i++) {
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

function Place-Order($itemsArray) {
    $itemsJson = ($itemsArray | ForEach-Object {
        '{"menuItemId":' + $_.id + ',"quantity":' + $_.qty + '}'
    }) -join ','
    $payload = '{"items":[' + $itemsJson + ']}'
    return Invoke-Api "POST" "$baseUrl/api/canteen/order" $payload
}

function Set-OrderStatus($token, $status) {
    $payload = '{"token":"' + $token + '","status":"' + $status + '"}'
    return Invoke-Api "POST" "$baseUrl/api/canteen/order/status" $payload $staffHeaders
}

function Cancel-Order($token) {
    return Invoke-Api "POST" "$baseUrl/api/cancel?token=$token"
}

function Get-Order($token) {
    return Invoke-Api "GET" "$baseUrl/api/canteen/order?token=$token"
}

function Get-Dashboard() {
    return Invoke-Api "GET" "$baseUrl/api/canteen/dashboard" $null $staffHeaders
}

function Clear-ActiveOrders($tokens) {
    foreach ($t in $tokens) {
        Cancel-Order $t | Out-Null
    }
}

function Get-SqlitePath() {
    $cmd = Get-Command sqlite3.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $msys = "C:\msys64\ucrt64\bin\sqlite3.exe"
    if (Test-Path $msys) { return $msys }
    return $null
}

try {
    Write-Host "=== Running Smart Canteen 15-Scenario Test Suite ===" -ForegroundColor Cyan
    Write-Host "Server binary: $ServerExe"
    Write-Host "Using temp DB: $testDb"
    $serverProc = Start-TestServer $testDb

    # Assets, auth guards & zero table endpoints
    Write-Host "`n--- Assets, Auth & Zero-Table Verification ---"
    foreach ($path in @("/student.html", "/staff.html", "/canteen-staff.css?v=11", "/canteen-staff.js?v=11")) {
        $code = [int](& curl.exe -s -o NUL -w "%{http_code}" "$baseUrl$path")
        Assert-True ($code -eq 200) "Asset $path -> 200" "got $code"
    }
    $unauthDash = Invoke-Api "GET" "$baseUrl/api/canteen/dashboard"
    Assert-True ($unauthDash.Status -eq 401) "Unauthenticated /api/canteen/dashboard -> 401" "got $($unauthDash.Status)"
    $unauthMetrics = Invoke-Api "GET" "$baseUrl/api/canteen/metrics"
    Assert-True ($unauthMetrics.Status -eq 401) "Unauthenticated /api/canteen/metrics -> 401" "got $($unauthMetrics.Status)"
    $noTableEndpoint = Invoke-Api "POST" "$baseUrl/api/canteen/table" '{"id":1,"status":"available"}' $staffHeaders
    Assert-True ($noTableEndpoint.Status -eq 404 -or $noTableEndpoint.Status -eq 405 -or $noTableEndpoint.Status -eq 501) `
        "Removed /api/canteen/table endpoint is unavailable" "got $($noTableEndpoint.Status)"

    $dash0 = Get-Dashboard
    Assert-True ($dash0.Status -eq 200 -and $dash0.Json.success) "Staff /api/canteen/dashboard -> 200" $dash0.Body
    Assert-True ($dash0.Body -notmatch 'tableWait|assignedTable|"tables"|orderType|dine_in|takeaway') `
        "Dashboard JSON has zero table/dine-in/takeaway fields" $dash0.Body

    $menuByName = @{}
    foreach ($m in $dash0.Json.menu) { $menuByName[$m.name] = $m.id }
    $stByCode = @{}
    foreach ($s in $dash0.Json.stations) { $stByCode[$s.code] = $s.id }

    $eggPuff = $menuByName["Egg Puff"]
    $vegSandwich = $menuByName["Veg Sandwich"]
    $vegNoodles = $menuByName["Veg Noodles"]
    $chkNoodles = $menuByName["Chicken Noodles"]
    $vegBiryani = $menuByName["Veg Biryani"]
    $masalaChai = $menuByName["Masala Chai"]
    $coldCoffee = $menuByName["Cold Coffee"]

    # Honest empty metrics (no fake values)
    $m0 = Invoke-Api "GET" "$baseUrl/api/canteen/metrics" $null $staffHeaders
    Assert-True ($m0.Status -eq 200 -and $m0.Json.totalOrders -eq 0 -and $null -eq $m0.Json.maeMinutes -and $m0.Body -notmatch 'table') `
        "Metrics start honest (0 orders, null MAE, zero table fields)" $m0.Body

    # Input validation & unavailable menu item
    $badItem = Place-Order @(@{ id = 9999; qty = 1 })
    Assert-True ($badItem.Status -eq 400) "Unknown menuItemId -> 400" $badItem.Body
    $badQty = Place-Order @(@{ id = $eggPuff; qty = 51 })
    Assert-True ($badQty.Status -eq 400) "Quantity > 50 -> 400" $badQty.Body
    Invoke-Api "POST" "$baseUrl/api/canteen/menu/update" ('{"id":' + $coldCoffee + ',"available":false}') $staffHeaders | Out-Null
    $unavailRes = Place-Order @(@{ id = $coldCoffee; qty = 1 })
    Assert-True ($unavailRes.Status -eq 409) "Unavailable Cold Coffee rejected -> 409" $unavailRes.Body
    Invoke-Api "POST" "$baseUrl/api/canteen/menu/update" ('{"id":' + $coldCoffee + ',"available":true}') $staffHeaders | Out-Null

    # SCENARIO 1 & 2: One customer orders biryani, another orders egg puff (parallel)
    Write-Host "`n--- SCENARIOS 1 & 2: Biryani + Egg Puff (parallel) ---"
    $r1 = Place-Order @(@{ id = $vegBiryani; qty = 1 })
    $r2 = Place-Order @(@{ id = $eggPuff; qty = 1 })
    $s1 = Get-Order $r1.Json.token
    $s2 = Get-Order $r2.Json.token
    Assert-True ($r1.Status -eq 200 -and $s1.Json.foodReadyMinutes -eq 12 -and $r1.Body -notmatch 'tableWait|orderType|dine_in|takeaway') `
        "S1 Biryani=12m with zero table/orderType fields" $r1.Body
    Assert-True ($s2.Json.foodReadyMinutes -eq 2 -and $s1.Json.foodReadyMinutes -eq 12) `
        "S2 Egg Puff=2m in parallel without delaying Biryani (12m)" "biryani=$($s1.Json.foodReadyMinutes) puff=$($s2.Json.foodReadyMinutes)"
    Clear-ActiveOrders @($r1.Json.token, $r2.Json.token)

    # SCENARIO 3: Multiple customers order noodles (batching + strict station fairness)
    Write-Host "`n--- SCENARIO 3: Noodles batching & station fairness ---"
    $r3a = Place-Order @(@{ id = $vegNoodles; qty = 1 })
    $r3b = Place-Order @(@{ id = $vegNoodles; qty = 1 })
    $d3 = Get-Dashboard
    $ndlTask = $d3.Json.tasks | Where-Object { $_.itemName -eq "Veg Noodles" } | Select-Object -First 1
    Assert-True ($null -ne $ndlTask -and $ndlTask.isBatch -eq $true -and $ndlTask.totalQuantity -eq 2 -and $ndlTask.plannedDurationMin -eq 8.5 -and $ndlTask.batchSavingsMin -eq 5.5) `
        "S3 Back-to-back Veg Noodles batched (qty=2, 8.5m, saved 5.5m)" ($ndlTask | ConvertTo-Json -Compress)
    Clear-ActiveOrders @($r3a.Json.token, $r3b.Json.token)

    # Station fairness: Veg Noodles -> Chicken Noodles -> Veg Noodles must NOT let 3rd jump 2nd
    $rf1 = Place-Order @(@{ id = $vegNoodles; qty = 1 })
    $rf2 = Place-Order @(@{ id = $chkNoodles; qty = 1 })
    $rf3 = Place-Order @(@{ id = $vegNoodles; qty = 1 })
    $df = Get-Dashboard
    $vegTask1 = $df.Json.tasks | Where-Object { $_.tokensCsv -eq $rf1.Json.token } | Select-Object -First 1
    $sf2 = Get-Order $rf2.Json.token
    $sf3 = Get-Order $rf3.Json.token
    Assert-True ($null -ne $vegTask1 -and $sf3.Json.foodReadyMinutes -gt $sf2.Json.foodReadyMinutes) `
        "S3b Station fairness: 3rd Veg Noodles does not jump 2nd Chicken Noodles" "t2=$($sf2.Json.foodReadyMinutes) t3=$($sf3.Json.foodReadyMinutes)"
    Clear-ActiveOrders @($rf1.Json.token, $rf2.Json.token, $rf3.Json.token)

    # SCENARIO 4: One customer orders several different food items
    Write-Host "`n--- SCENARIO 4: Multi-item order ---"
    $r4 = Place-Order @(@{ id = $eggPuff; qty = 1 }, @{ id = $masalaChai; qty = 2 }, @{ id = $vegBiryani; qty = 1 })
    Assert-True ($r4.Status -eq 200 -and $r4.Json.items.Count -eq 3 -and $r4.Json.foodReadyMinutes -eq 12) `
        "S4 Multi-item order (3 items, parallel stations -> max 12m)" $r4.Body
    Clear-ActiveOrders @($r4.Json.token)

    # SCENARIO 5: Multiple customers order large quantities
    Write-Host "`n--- SCENARIO 5: Large quantities ---"
    $r5a = Place-Order @(@{ id = $vegNoodles; qty = 10 }) # 3+3+3+1 = 37m
    $r5b = Place-Order @(@{ id = $vegNoodles; qty = 4 })  # 3+1 = 17m -> waits behind -> 54m
    $s5a = Get-Order $r5a.Json.token
    $s5b = Get-Order $r5b.Json.token
    Assert-True ($s5a.Json.foodReadyMinutes -eq 37 -and $s5b.Json.foodReadyMinutes -eq 54) `
        "S5 Large qty orders: 10x Noodles=37m, queued 4x Noodles=54m" "a=$($s5a.Json.foodReadyMinutes) b=$($s5b.Json.foodReadyMinutes)"
    Clear-ActiveOrders @($r5a.Json.token, $r5b.Json.token)

    # SCENARIO 6: All cooking stations are busy
    Write-Host "`n--- SCENARIO 6: All cooking stations busy ---"
    $b1 = Place-Order @(@{ id = $eggPuff; qty = 5 })     # SNK: 4m
    $b2 = Place-Order @(@{ id = $vegNoodles; qty = 3 })  # NDL: 10m
    $b3 = Place-Order @(@{ id = $vegBiryani; qty = 4 })  # RCE: 16m
    $b4 = Place-Order @(@{ id = $masalaChai; qty = 6 })  # BEV: 3.5m (~4m)
    Set-OrderStatus $b1.Json.token "preparing" | Out-Null
    Set-OrderStatus $b2.Json.token "preparing" | Out-Null
    Set-OrderStatus $b3.Json.token "preparing" | Out-Null
    Set-OrderStatus $b4.Json.token "preparing" | Out-Null
    $bWait = Place-Order @(@{ id = $vegNoodles; qty = 1 }) # waits behind 10m NDL -> ~17m
    $sbWait = Get-Order $bWait.Json.token
    Assert-True ($sbWait.Json.foodReadyMinutes -ge 16 -and $sbWait.Json.foodReadyMinutes -le 18) `
        "S6 All stations busy -> new Noodles queues (~17m)" "eta=$($sbWait.Json.foodReadyMinutes)"
    Clear-ActiveOrders @($b1.Json.token, $b2.Json.token, $b3.Json.token, $b4.Json.token, $bWait.Json.token)

    # SCENARIO 7: A cooking station becomes unavailable then available again
    Write-Host "`n--- SCENARIO 7: Station outage & recovery ---"
    $r7 = Place-Order @(@{ id = $eggPuff; qty = 1 })
    Invoke-Api "POST" "$baseUrl/api/canteen/station" ('{"id":' + $stByCode["SNK"] + ',"available":false}') $staffHeaders | Out-Null
    $s7off = Get-Order $r7.Json.token
    Assert-True ($s7off.Json.foodReadyMinutes -eq -1 -and $s7off.Json.blockedReason -match "Snacks") `
        "S7 Snacks unavailable -> foodReady=-1, blockedReason shown" $s7off.Body
    Invoke-Api "POST" "$baseUrl/api/canteen/station" ('{"id":' + $stByCode["SNK"] + ',"available":true}') $staffHeaders | Out-Null
    $s7on = Get-Order $r7.Json.token
    Assert-True ($s7on.Json.foodReadyMinutes -eq 2 -and [string]::IsNullOrEmpty($s7on.Json.blockedReason)) `
        "S7 Snacks available again -> ETA recovers to 2m" $s7on.Body
    Clear-ActiveOrders @($r7.Json.token)

    # SCENARIO 8: Earlier order cancelled
    Write-Host "`n--- SCENARIO 8: Earlier order cancelled ---"
    $r8a = Place-Order @(@{ id = $vegSandwich; qty = 3 }) # 7m
    $r8b = Place-Order @(@{ id = $vegSandwich; qty = 1 }) # 11m
    $s8bBefore = Get-Order $r8b.Json.token
    Cancel-Order $r8a.Json.token | Out-Null
    $s8bAfter = Get-Order $r8b.Json.token
    Assert-True ($s8bBefore.Json.foodReadyMinutes -ge 10 -and $s8bAfter.Json.foodReadyMinutes -eq 4) `
        "S8 Earlier cancelled -> later sandwich drops from $($s8bBefore.Json.foodReadyMinutes)m to 4m" "before=$($s8bBefore.Json.foodReadyMinutes) after=$($s8bAfter.Json.foodReadyMinutes)"
    Clear-ActiveOrders @($r8b.Json.token)

    # SCENARIO 9: Later order cancelled (earlier unaffected)
    Write-Host "`n--- SCENARIO 9: Later order cancelled ---"
    $r9a = Place-Order @(@{ id = $vegBiryani; qty = 1 })
    $r9b = Place-Order @(@{ id = $eggPuff; qty = 1 })
    Cancel-Order $r9b.Json.token | Out-Null
    $s9a = Get-Order $r9a.Json.token
    $s9b = Get-Order $r9b.Json.token
    Assert-True ($s9a.Json.foodReadyMinutes -eq 12 -and $s9b.Json.status -eq "cancelled") `
        "S9 Later cancelled -> earlier Biryani stays 12m" "a=$($s9a.Json.foodReadyMinutes) b=$($s9b.Json.status)"
    Clear-ActiveOrders @($r9a.Json.token)

    # SCENARIO 10 & 11: Order marked preparing, then served (+ real metrics!)
    Write-Host "`n--- SCENARIOS 10 & 11: Preparing -> Served + Real Metrics ---"
    $r10 = Place-Order @(@{ id = $eggPuff; qty = 1 })
    $p10 = Set-OrderStatus $r10.Json.token "preparing"
    $s10p = Get-Order $r10.Json.token
    Start-Sleep -Milliseconds 1100
    $sv10 = Set-OrderStatus $r10.Json.token "served"
    $s10s = Get-Order $r10.Json.token
    $m10 = Invoke-Api "GET" "$baseUrl/api/canteen/metrics" $null $staffHeaders
    Assert-True ($p10.Status -eq 200 -and $s10p.Json.status -eq "preparing" -and $s10p.Json.readyAt -gt 0) `
        "S10 Marked preparing with anchored readyAt timestamp" $s10p.Body
    Assert-True ($sv10.Status -eq 200 -and $s10s.Json.status -eq "served" -and $m10.Json.predictionSamples -ge 1 -and $null -ne $m10.Json.maeMinutes -and $null -ne $m10.Json.avgPredictionDelayMin) `
        "S11 Marked served -> real SQLite prep history & MAE populated" $m10.Body

    # SCENARIO 12: New orders arrive while another order is preparing
    Write-Host "`n--- SCENARIO 12: New arrivals while preparing ---"
    $r12a = Place-Order @(@{ id = $vegSandwich; qty = 3 }) # 7m
    Set-OrderStatus $r12a.Json.token "preparing" | Out-Null
    $s12a0 = Get-Order $r12a.Json.token
    $r12b = Place-Order @(@{ id = $vegSandwich; qty = 1 }) # same station -> waits ~11m
    $r12c = Place-Order @(@{ id = $masalaChai; qty = 1 })  # free BEV station -> 2m
    $s12a1 = Get-Order $r12a.Json.token
    $s12b = Get-Order $r12b.Json.token
    $s12c = Get-Order $r12c.Json.token
    Assert-True ($s12a1.Json.readyAt -eq $s12a0.Json.readyAt -and $s12b.Json.foodReadyMinutes -ge 10 -and $s12c.Json.foodReadyMinutes -eq 2) `
        "S12 Preparing stays anchored, same-station waits (~11m), free-station runs (2m)" "same=$($s12b.Json.foodReadyMinutes) free=$($s12c.Json.foodReadyMinutes)"
    Clear-ActiveOrders @($r12a.Json.token, $r12b.Json.token, $r12c.Json.token)

    # SCENARIO 14: Live student countdown sync (no drift on read, updates on ETA changes)
    Write-Host "`n--- SCENARIO 14: Live countdown synchronization ---"
    $r14 = Place-Order @(@{ id = $vegNoodles; qty = 1 })
    $c0 = Get-Order $r14.Json.token
    Start-Sleep -Milliseconds 2100
    $c1 = Get-Order $r14.Json.token
    Assert-True ($c1.Json.readyAt -eq $c0.Json.readyAt -and $c1.Json.remainingSeconds -lt $c0.Json.remainingSeconds -and $c0.Json.countdown -match '^\d+:\d{2}$' -and $c1.Json.countdown -match '^\d+:\d{2}$') `
        "S14 Read-only countdown ticks backwards ($($c0.Json.countdown) -> $($c1.Json.countdown))" `
        "r0=$($c0.Json.readyAt)/$($c0.Json.countdown) r1=$($c1.Json.readyAt)/$($c1.Json.countdown)"
    $r14b = Place-Order @(@{ id = $vegNoodles; qty = 1 }) # batches with r14 -> readyAt increases slightly (7m -> 8.5m)
    $c2 = Get-Order $r14.Json.token
    Assert-True ($c2.Json.readyAt -gt $c1.Json.readyAt) `
        "S14 Countdown syncs upward when batching updates ETA" "before=$($c1.Json.readyAt) after=$($c2.Json.readyAt)"
    Clear-ActiveOrders @($r14.Json.token, $r14b.Json.token)

    # SCENARIO 13: Server restart and DB persistence
    Write-Host "`n--- SCENARIO 13: Restart persistence ---"
    $r13 = Place-Order @(@{ id = $vegBiryani; qty = 1 })
    Invoke-Api "POST" "$baseUrl/api/canteen/menu/update" ('{"id":' + $coldCoffee + ',"available":false}') $staffHeaders | Out-Null
    Stop-TestServer $serverProc
    $serverProc = Start-TestServer $testDb
    $p13 = Get-Order $r13.Json.token
    $pd = Get-Dashboard
    $pCc = $pd.Json.menu | Where-Object { $_.id -eq $coldCoffee } | Select-Object -First 1
    Assert-True ($p13.Status -eq 200 -and $p13.Json.items.Count -eq 1 -and $pCc.available -eq $false) `
        "S13 Order, items & menu availability persisted across restart" $p13.Body

    # SCENARIO 15: Other 4 services retain existing systematic waiting-time logic
    Write-Host "`n--- SCENARIO 15: Other 4 services unchanged ---"
    $svcs = @(
        @{ code = "general"; avg = 3 },
        @{ code = "xerox";   avg = 4 },
        @{ code = "admin";   avg = 5 },
        @{ code = "library"; avg = 2 }
    )
    foreach ($sv in $svcs) {
        $j1 = Invoke-Api "POST" "$baseUrl/api/join?service=$($sv.code)"
        $j2 = Invoke-Api "POST" "$baseUrl/api/join?service=$($sv.code)"
        Assert-True ($j1.Status -eq 200 -and $j1.Json.estimatedWait -eq 0 -and $j2.Json.estimatedWait -eq $sv.avg) `
            "S15 Service $($sv.code) uses systematic ETA (0m, $($sv.avg)m)" "j1=$($j1.Json.estimatedWait) j2=$($j2.Json.estimatedWait)"
    }

    # SQLite history check
    $sqliteExe = Get-SqlitePath
    if ($sqliteExe) {
        $histCnt = [int](& $sqliteExe $testDb "SELECT COUNT(*) FROM canteen_status_history;")
        $prepCnt = [int](& $sqliteExe $testDb "SELECT COUNT(*) FROM canteen_prep_history;")
        Assert-True ($histCnt -ge 10 -and $prepCnt -ge 1) `
            "SQLite status & prep history populated" "status_history=$histCnt prep_history=$prepCnt"
    }

    # Legacy DB copy compatibility (preserves existing real canteen_orders & students rows)
    Stop-TestServer $serverProc
    $serverProc = $null
    if (Test-Path $realDb) {
        Write-Host "`n--- Existing DB Copy Compatibility Check ---"
        Copy-Item $realDb $copyDb -Force
        $origStudents = 0
        $origOrders = 0
        if ($sqliteExe) {
            $origStudents = [int](& $sqliteExe $copyDb "SELECT COUNT(*) FROM students;")
            $origOrders = [int](& $sqliteExe $copyDb "SELECT COUNT(*) FROM canteen_orders;")
        }
        $serverProc = Start-TestServer $copyDb
        $cd = Get-Dashboard
        $availItem = $cd.Json.menu | Where-Object { $_.available -eq $true } | Select-Object -First 1
        $newOrder = Place-Order @(@{ id = $availItem.id; qty = 1 })
        Assert-True ($cd.Status -eq 200 -and $null -ne $availItem -and $newOrder.Status -eq 200) `
            "Legacy DB copy loads dashboard & accepts new canteen order ($($availItem.name))" "dash=$($cd.Status) order=$($newOrder.Status)"
        if ($sqliteExe) {
            $afterStudents = [int](& $sqliteExe $copyDb "SELECT COUNT(*) FROM students;")
            $afterOrders = [int](& $sqliteExe $copyDb "SELECT COUNT(*) FROM canteen_orders;")
            Assert-True ($afterStudents -eq ($origStudents + 1) -and $afterOrders -eq ($origOrders + 1)) `
                "Legacy DB copy preserved all existing rows ($origStudents students, $origOrders orders)" "after=$afterStudents/$afterOrders"
        }
        Stop-TestServer $serverProc
        $serverProc = $null
    }
} finally {
    Stop-TestServer $serverProc
    Remove-Item $testDb -ErrorAction SilentlyContinue
    Remove-Item $copyDb -ErrorAction SilentlyContinue
}

Write-Host "`n=== CANTEEN SUITE SUMMARY: $passed passed, $failed failed ===" -ForegroundColor Cyan
if ($failed -gt 0) { exit 1 }
