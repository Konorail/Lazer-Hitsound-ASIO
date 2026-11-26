#requires -Version 5.1
[CmdletBinding()]
param()
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\..')).Path
$release = Join-Path $repo 'release'
$webUiExe = Join-Path $release 'asio_webui.exe'
if (!(Test-Path -LiteralPath $webUiExe -PathType Leaf)) {
    throw 'Missing release\asio_webui.exe. Build native targets first.'
}

$runDir = Join-Path $repo ('tests\bin\webui-qa-' + [guid]::NewGuid().ToString('N'))
$unicode = ([string][char]0x4E2D) + [char]0x6587 + ' ' + [char]0x65E5 + [char]0x672C + [char]0x8A9E
$caseRoot = Join-Path $runDir ("LazerASIO $unicode spaces")
$null = New-Item -ItemType Directory -Path $caseRoot, (Join-Path $caseRoot 'webui'), (Join-Path $caseRoot 'locales'), (Join-Path $caseRoot 'logs') -Force

foreach ($name in @('asio_webui.exe', 'config.exe', 'fmod.dll')) {
    Copy-Item -LiteralPath (Join-Path $release $name) -Destination $caseRoot -Force
}
Copy-Item -Path (Join-Path $repo 'webui\*') -Destination (Join-Path $caseRoot 'webui') -Force
Copy-Item -Path (Join-Path $repo 'locales\*.lang') -Destination (Join-Path $caseRoot 'locales') -Force
[IO.File]::WriteAllText((Join-Path $caseRoot 'config.ini'), "[Config]`r`nBuffer Size = 16`r`nASIO Driver ID = 0`r`nSample Rate = 48000`r`nOutput Volume = 50`r`nDebug Log = 0`r`nContract Mode = 1`r`n", [Text.Encoding]::ASCII)
[IO.File]::WriteAllText((Join-Path $caseRoot 'logs\managed-12345.log'), "[Verified Contract] Reviewed Game/Framework pair matched.`r`n", [Text.UTF8Encoding]::new($true))

$isolatedExe = Join-Path $caseRoot 'asio_webui.exe'
$checks = 0
function Assert-True([bool]$Cond, [string]$Name) {
    if (!$Cond) { throw "FAIL: $Name" }
    $script:checks++
}

# 1. Self-check (hardware-free)
$psi = [Diagnostics.ProcessStartInfo]::new()
$psi.FileName = $isolatedExe
$psi.Arguments = '--self-check'
$psi.WorkingDirectory = $runDir
$psi.UseShellExecute = $false
$psi.RedirectStandardOutput = $true
$psi.RedirectStandardError = $true
$pSelf = [Diagnostics.Process]::Start($psi)
$selfOut = $pSelf.StandardOutput.ReadToEnd()
$selfErr = $pSelf.StandardError.ReadToEnd()
$pSelf.WaitForExit(15000) | Out-Null
Assert-True ($pSelf.ExitCode -eq 0 -and $selfOut.Contains('PASS')) "self-check passed (exit=$($pSelf.ExitCode) out=$selfOut err=$selfErr)"

# 2. Start headless WebUI server on ephemeral loopback port
$psiSrv = [Diagnostics.ProcessStartInfo]::new()
$psiSrv.FileName = $isolatedExe
$psiSrv.Arguments = '--port 0 --no-open --no-tray'
$psiSrv.WorkingDirectory = $runDir
$psiSrv.UseShellExecute = $false
$psiSrv.RedirectStandardOutput = $true
$psiSrv.RedirectStandardError = $true
$srv = [Diagnostics.Process]::Start($psiSrv)
try {
    $urlLine = $srv.StandardOutput.ReadLine()
    Assert-True ($urlLine -match '^ASIO_WEBUI_URL=(http://127\.0\.0\.1:\d+)/$') "server printed loopback URL ($urlLine)"
    $baseUrl = $Matches[1]

    # 3. Fetch index.html and extract injected CSRF token
    $html = (Invoke-WebRequest -UseBasicParsing -Uri "$baseUrl/").Content
    Assert-True ($html -match '<meta name="asio-token" content="([0-9a-f]{48})">') 'index.html contains 48-hex CSRF token'
    $token = $Matches[1]

    foreach ($asset in @('/styles.css', '/i18n.js', '/app.js', '/favicon.svg')) {
        $r = Invoke-WebRequest -UseBasicParsing -Uri "$baseUrl$asset"
        Assert-True ($r.StatusCode -eq 200 -and $r.Content.Length -gt 100) "static asset $asset served"
    }

    # 4. Verify CSRF protection rejects POST without token
    $csrfRejected = $false
    try {
        $null = Invoke-RestMethod -Method Post -Uri "$baseUrl/api/volume" -ContentType 'application/json' -Body '{"volume":40}'
    } catch {
        if ($_.Exception.Response.StatusCode.value__ -eq 403) { $csrfRejected = $true }
    }
    Assert-True $csrfRejected 'POST without X-Asio-Token returns 403'

    $headers = @{ 'X-Asio-Token' = $token }

    # 5. GET /api/state, /api/devices, /api/processes, /api/contract
    $state = Invoke-RestMethod -Uri "$baseUrl/api/state"
    Assert-True ($state.ok -and $state.config.valid -and $state.config.volume -eq 50 -and $state.config.contractMode -eq 1) '/api/state reflects config.ini'

    $devs = Invoke-RestMethod -Uri "$baseUrl/api/devices"
    Assert-True ($devs.ok -eq $true) '/api/devices enumerates safely (0 or more drivers)'

    $procs = Invoke-RestMethod -Uri "$baseUrl/api/processes?name=osu!"
    Assert-True ($procs.ok -eq $true -and $procs.queryName -eq 'osu!') '/api/processes scans cleanly'

    $contract = Invoke-RestMethod -Uri "$baseUrl/api/contract"
    Assert-True ($contract.ok -and $contract.tier1RuleCount -eq 81 -and $contract.latestManagedLog.verdict -eq 'verified') '/api/contract reads latest managed log verdict'

    # 6. Live volume hot-reload endpoint
    $volRes = Invoke-RestMethod -Method Post -Uri "$baseUrl/api/volume" -Headers $headers -ContentType 'application/json' -Body '{"volume":73}'
    Assert-True ($volRes.ok -and $volRes.volume -eq 73) '/api/volume updates Output Volume'
    $rawIni = [IO.File]::ReadAllText((Join-Path $caseRoot 'config.ini'), [Text.Encoding]::ASCII)
    Assert-True ($rawIni -match 'Output Volume = 73' -and $rawIni -match 'Buffer Size = 16' -and $rawIni -match 'Contract Mode = 1') 'config.ini preserved canonical 6-field format'

    # 7. Full config save (direct without hardware init) + validation rejection
    $cfgRes = Invoke-RestMethod -Method Post -Uri "$baseUrl/api/config" -Headers $headers -ContentType 'application/json' -Body '{"buffer":32,"driver":0,"rate":48000,"volume":65,"debug":1,"contractMode":0,"verifyDevice":false}'
    Assert-True ($cfgRes.ok -and $cfgRes.restartRequired -eq $true) '/api/config direct save succeeded'
    $badRejected = $false
    try {
        $null = Invoke-RestMethod -Method Post -Uri "$baseUrl/api/config" -Headers $headers -ContentType 'application/json' -Body '{"buffer":99999,"driver":0,"rate":48000,"volume":50,"debug":0,"contractMode":1,"verifyDevice":false}'
    } catch {
        if ($_.Exception.Response.StatusCode.value__ -eq 422) { $badRejected = $true }
    }
    Assert-True $badRejected 'out-of-range buffer size rejected with 422'

    # 8. Language sync with language.ini and config.exe --current-language
    $langRes = Invoke-RestMethod -Method Post -Uri "$baseUrl/api/language" -Headers $headers -ContentType 'application/json' -Body '{"code":"zh-CN"}'
    Assert-True ($langRes.ok -and $langRes.language -eq 'zh-CN') '/api/language saved zh-CN'
    $cliLang = (& (Join-Path $caseRoot 'config.exe') --current-language).Trim()
    Assert-True ($cliLang -eq 'zh-CN') 'config.exe reads language.ini saved by WebUI'

    # 9. playback-trace.enabled toggle
    $null = Invoke-RestMethod -Method Post -Uri "$baseUrl/api/trace" -Headers $headers -ContentType 'application/json' -Body '{"enabled":true}'
    Assert-True (Test-Path -LiteralPath (Join-Path $caseRoot 'playback-trace.enabled')) 'playback-trace.enabled created'
    $null = Invoke-RestMethod -Method Post -Uri "$baseUrl/api/trace" -Headers $headers -ContentType 'application/json' -Body '{"enabled":false}'
    Assert-True (!(Test-Path -LiteralPath (Join-Path $caseRoot 'playback-trace.enabled'))) 'playback-trace.enabled removed'

    # 10. Device-free software self-test endpoint
    $stRes = Invoke-RestMethod -Method Post -Uri "$baseUrl/api/device/self-test" -Headers $headers -ContentType 'application/json' -Body '{}'
    Assert-True ($stRes.ok -and $stRes.pcmOk -and $stRes.peak -gt 0.04) '/api/device/self-test passed'

    # 11. Log listing, reading, and path traversal rejection
    $logsRes = Invoke-RestMethod -Uri "$baseUrl/api/logs"
    Assert-True ($logsRes.ok -and $logsRes.files.Count -ge 1) '/api/logs lists managed log'
    $readRes = Invoke-RestMethod -Uri "$baseUrl/api/logs/read?file=managed-12345.log"
    Assert-True ($readRes.ok -and $readRes.lines[0].Contains('[Verified Contract]')) '/api/logs/read reads UTF-8 log'
    $travBlocked = $false
    try { $null = Invoke-RestMethod -Uri "$baseUrl/api/logs/read?file=..\config.ini" } catch {
        if ($_.Exception.Response.StatusCode.value__ -eq 404) { $travBlocked = $true }
    }
    Assert-True $travBlocked 'path traversal blocked on /api/logs/read'

    # 12. Clean shutdown
    $shut = Invoke-RestMethod -Method Post -Uri "$baseUrl/api/shutdown" -Headers $headers -ContentType 'application/json' -Body '{}'
    Assert-True ($shut.ok -eq $true) '/api/shutdown acknowledged'
    Assert-True ($srv.WaitForExit(5000)) 'asio_webui.exe exited cleanly after shutdown'

    Write-Output "PASS WebUI QA checks=$checks; Unicode/spaced path, CSRF, config/volume/language/trace/self-test/logs/shutdown all verified."
} finally {
    if ($srv -and !$srv.HasExited) { try { $srv.Kill(); $srv.WaitForExit(3000) } catch {} }
    if ($srv) { $srv.Dispose() }
}
