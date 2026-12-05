# SPDX-License-Identifier: GPL-3.0-or-later
# Global test of the D3D11 layer on a real game: does it help, and does every
# module work? Interleaved runs without/with the layer (off, on, off, on, ...).
# The script starts the game for every run and closes it after. In every run
# the player loads the save, presses F10 (-Key) at the start of the route and
# plays it for -Record seconds while PresentMon records. Run 0 is a warm-up
# left out of the means (-NoWarmup skips it). -Variants "a=0;b=0" runs only
# runs, one per set of tessera.ini overrides (bisecting a module); a variant
# "off" is a run without the layer. Means are per mode (off, on, on-<variant>). The "on" runs also keep the layer's log and session
# summary (shaders, VRAM, working set, mip residency) and list what each
# module reported. Needs an elevated shell (PresentMon uses ETW) and a fresh
# build (build.ps1: build\<host>\cargo\release\tessera_d3d11.dll and the layer/session
# examples).
#   powershell -File tools\global_test.ps1 -AppId 1462040 -LaunchArgs "-dx11" `
#       -GameDir "D:\Steam\steamapps\common\FINAL FANTASY VII REMAKE\End\Binaries\Win64" `
#       -ExeName ff7remake_.exe -PresentMon build\bench\pm\PresentMon-2.6.0-x64.exe
# Limiter comparison: a variant "ext:<name>" is a run without the layer for
# another limiter (RTSS, the NVIDIA or AMD limiter, Special K, framepacer, the
# game's Reflex); the script waits for Enter while you set it up, and before
# the next run without it, while you turn it off. With -FpsLimit set, the
# "on" runs change only the limiter keys (no mip_residency), e.g. -FpsLimit 60
# -NoWarmup -Variants
# "limiter_mode=1;ext:rtss-front;ext:rtss-async;ext:nvcp;ext:framepacer;limiter_mode=1;ext:rtss-front;..."
# -Api d3d12 or vulkan installs the layer as dxgi.dll or vulkan-1.dll (as the
# app does for those games); -X86 uses the 32-bit layer.
# The summary adds display-side numbers per run: cadence (MsBetweenDisplayChange
# p99 deviation from its median), present-to-screen time (MsUntilDisplayed)
# input-to-photon latency (MsAllInputToPhotonLatency, needs input during
# the route) and PC latency (MsPCLatency, games that send Reflex or other
# latency markers) when the PresentMon version reports them.
# -Auto records at whatever the game shows after -Settle seconds (no player).
# The "on" runs use the game's tessera.ini with mip_residency=1 and fps_limit
# set to -FpsLimit (0 by default, so the limiter does not bias the
# comparison). Leaves the layer and tessera.ini as it found them.
# Output: <OutDir>\run<N>_<off|on>.csv/.log/.session.txt, global.log, summary.txt.
param(
    [Parameter(Mandatory)][string]$AppId,
    [string]$LaunchArgs = "",
    [Parameter(Mandatory)][string]$GameDir,
    [Parameter(Mandatory)][string]$ExeName,
    [Parameter(Mandatory)][string]$PresentMon,
    [int]$Runs = 4,
    [int]$Record = 30,
    [int]$Key = 0x79,  # F10: starts the recording from inside the game
    [switch]$NoWarmup,
    [int]$Settle = 60,
    [int]$FpsLimit = 0,
    [ValidateSet("d3d11", "d3d12", "vulkan")][string]$Api = "d3d11",
    [switch]$X86,
    [switch]$Auto,
    [string]$Steam = "C:\Program Files (x86)\Steam\steam.exe",
    [string]$OutDir = "",
    # Bisect mode: only "on" runs, one per variant, each variant a list of
    # tessera.ini overrides like "workset=0" or "workset=0,flip_model=0".
    [string[]]$Variants = @()
)
$ErrorActionPreference = "Stop"
# -File passes "a;b" as one string; split variants on ";".
$Variants = @($Variants -join ";" -split ";" | Where-Object { $_.Trim() })
# $PSScriptRoot is still empty in Windows PowerShell's parameter defaults.
$root = Split-Path $PSScriptRoot -Parent
if (-not $OutDir) { $OutDir = Join-Path $root "build\global" }
. "$root\tools\paths.ps1"
$layer = Join-Path $root "$cargoOut\examples\layer.exe"
$sessionExe = Join-Path $root "$cargoOut\examples\session.exe"
$proxy = @{ d3d11 = "d3d11.dll"; d3d12 = "dxgi.dll"; vulkan = "vulkan-1.dll" }[$Api]
$payloadName = @{ d3d11 = "tessera_d3d11"; d3d12 = "tessera_dxgi"; vulkan = "tessera_vulkan" }[$Api] + $(if ($X86) { "_x86" } else { "" }) + ".dll"
$payload = Join-Path $root "$cargoOut\$payloadName"
# A limiter comparison changes only the limiter: no texture module in the "on" runs.
$limiterTest = $FpsLimit -gt 0
$PresentMon = (Resolve-Path $PresentMon).Path
$procName = [IO.Path]::GetFileNameWithoutExtension($ExeName)
$data = Join-Path $env:LOCALAPPDATA "Tessera"
$ini = Join-Path $GameDir "tessera.ini"
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { throw "run this from an elevated shell (PresentMon needs ETW)" }
foreach ($f in $layer, $sessionExe, $payload, $PresentMon) { if (-not (Test-Path $f)) { throw "missing $f (run build.ps1)" } }
if (Get-Process $procName -ErrorAction SilentlyContinue) { throw "$ExeName is already running" }
New-Item -ItemType Directory -Force $OutDir | Out-Null
Get-ChildItem $OutDir -Filter "run*" -ErrorAction SilentlyContinue | Remove-Item
$log = Join-Path $OutDir "global.log"
function Log($m) {
    $l = "{0:HH:mm:ss} {1}" -f (Get-Date), $m; $l
    # Another reader may hold the log briefly; retry instead of losing the line.
    for ($t = 0; $t -lt 10; $t++) {
        try { Add-Content -Path $log -Value $l -Encoding utf8 -ErrorAction Stop; break } catch { Start-Sleep -Milliseconds 200 }
    }
}
Set-Content -Path $log -Value "" -Encoding utf8
Add-Type -Name W -Namespace Tessera -MemberDefinition (
    '[DllImport("user32.dll")] public static extern bool PostMessage(System.IntPtr h, uint m, System.IntPtr w, System.IntPtr l);' +
    '[DllImport("user32.dll")] public static extern short GetAsyncKeyState(int k);')

# The layer's state and tessera.ini as found, also on disk: an "off" run
# uninstalls the layer (which deletes tessera.ini), and a test stopped by
# closing this window never reaches the finally below. The next start puts
# them back first.
$saveLayer = Join-Path $OutDir "restore.layer"
$saveIni = Join-Path $OutDir "restore.ini"
function Restore-Game($installed, $iniText) {
    if ($installed) { & $layer install $GameDir $payload $proxy | Out-Null } else { & $layer uninstall $GameDir | Out-Null }
    if ($null -ne $iniText) { Set-Content -Path $ini -Value $iniText -NoNewline -Encoding ascii }
    elseif (Test-Path $ini) { Remove-Item $ini }
    Remove-Item $saveLayer, $saveIni -ErrorAction SilentlyContinue
}
if (Test-Path $saveLayer) {
    $text = if (Test-Path $saveIni) { Get-Content $saveIni -Raw } else { $null }
    Restore-Game ((Get-Content $saveLayer -Raw) -notmatch "NotInstalled") $text
    Log "an earlier test was stopped midway: layer and tessera.ini put back as it found them"
}

# tessera.ini for the "on" runs: the game's own settings, plus these.
$iniBackup = $null
if (Test-Path $ini) { $iniBackup = Get-Content $ini -Raw; Set-Content -Path $saveIni -Value $iniBackup -NoNewline -Encoding ascii }
function Write-TestIni {
    param([string]$extra = "")
    $want = if ($limiterTest) { [ordered]@{ fps_limit = "$FpsLimit" } } else { [ordered]@{ mip_residency = "1"; fps_limit = "$FpsLimit" } }
    foreach ($kv in ($extra -split "," | Where-Object { $_ -match "=" })) { $k, $v = $kv -split "=", 2; $want[$k.Trim()] = $v.Trim() }
    $lines = if ($iniBackup) { @($iniBackup -split "`r?`n" | Where-Object { $_ -ne "" }) } else { @("[tessera]") }
    foreach ($k in $want.Keys) {
        $i = [array]::FindIndex([string[]]$lines, [Predicate[string]] { param($l) $l -match "^\s*$k\s*=" })
        if ($i -ge 0) { $lines[$i] = "$k=$($want[$k])" } else { $lines += "$k=$($want[$k])" }
    }
    Set-Content -Path $ini -Value $lines -Encoding ascii
}

$initial = (& $layer status $GameDir $proxy) -join ""
# Installed under another proxy (a D3D11 + D3D12 game tested with -Api d3d12):
# switching here could not be put back as found.
if ($initial -match 'Installed \{ proxy: "([^"]+)"' -and $Matches[1] -ne $proxy) {
    throw "the layer is installed as $($Matches[1]); uninstall it in the app first, or use the -Api that matches it"
}
Set-Content -Path $saveLayer -Value $initial -Encoding ascii
Log "layer initially: $initial; on runs ($Api, $payloadName as $proxy): $(if ($limiterTest) { '' } else { 'mip_residency=1 ' })fps_limit=$FpsLimit, the rest from tessera.ini"
try {
    # Run 0 (without the layer, left out of the means) warms the driver's
    # shader cache and the file cache, so the first counted run is not the
    # only one paying for the first time through the route.
    $first = if ($NoWarmup -or $Variants.Count) { 1 } else { 0 }
    $lastExt = $null  # the external limiter the previous run used, still on
    if ($Variants.Count) { $Runs = $Variants.Count }
    for ($i = $first; $i -le $Runs; $i++) {
        $variant = if ($Variants.Count) { $Variants[$i - 1].Trim() } else { "" }
        $ext = $variant -match "^ext:(.+)$"
        $on = $i -gt 0 -and -not $ext -and $(if ($Variants.Count) { $variant -ne "off" } else { ($i % 2) -eq 0 })
        $mode = if ($i -eq 0) { "warm" } elseif ($ext) { "ext-" + ($Matches[1] -replace "\W+", "_") } elseif (-not $on) { "off" } elseif ($variant) { "on-" + ($variant -replace "\W+", "_") } else { "on" }
        if ($on) {
            & $layer install $GameDir $payload $proxy | Out-Null
            if (-not $LASTEXITCODE) {
                Write-TestIni $variant
                # U1 lines follow the run's keys (ue_streaming, ue_drs_off, ...).
                $ue = (& $layer ue $GameDir (Join-Path $GameDir $ExeName)) -join " "
                if ($LASTEXITCODE) { throw "run ${i}: layer ue failed" }
                Log "run ${i}: $ue"
            }
            # A crash in an earlier run must not put this one in safe mode.
            $safe = @(Get-ChildItem (Join-Path $data "safemode") -Filter "$ExeName*.count" -ErrorAction SilentlyContinue)
            if ($safe.Count) { $safe | Remove-Item; Log "run ${i}: safe-mode counter cleared" }
        } elseif (((& $layer status $GameDir $proxy) -join "") -notmatch "NotInstalled") { & $layer uninstall $GameDir | Out-Null }
        if ($LASTEXITCODE) { throw "layer $mode failed" }
        $extName = if ($ext) { $mode -replace '^ext-', '' } else { $null }
        if ($lastExt -and $lastExt -ne $extName) {
            [console]::Beep(500, 300)
            Read-Host "run $i ($mode): turn $lastExt off now, then press Enter" | Out-Null
            Log "run ${i}: $lastExt turned off by the player"
        }
        if ($ext -and $lastExt -ne $extName) {
            [console]::Beep(500, 300)
            Read-Host "run $i ($mode): set up $extName now (and turn the other limiters off), then press Enter" | Out-Null
            Log "run ${i}: $mode set up by the player"
        }
        $lastExt = $extName
        $start = Get-Date
        Start-Process $Steam -ArgumentList "-applaunch $AppId $LaunchArgs"
        $p = $null
        for ($t = 0; $t -lt 180 -and -not $p; $t++) { Start-Sleep 1; $p = Get-Process $procName -ErrorAction SilentlyContinue | Select-Object -First 1 }
        if (-not $p) { throw "run ${i}: $ExeName did not start" }
        Log "run $i ($mode): pid $($p.Id)"
        if ($Auto) { Start-Sleep $Settle }
        else {
            Write-Host "run $i ($mode): load the save, stand at the start of the route, press F10 and play it for $Record s"
            [console]::Beep(880, 300)
            [Tessera.W]::GetAsyncKeyState($Key) | Out-Null
            while (-not ([Tessera.W]::GetAsyncKeyState($Key) -band 0x8000)) {
                if ($p.HasExited) { break }
                Start-Sleep -Milliseconds 50
            }
            if ($p.HasExited) {
                # A crash before the route: mark it and go on with the next run.
                Log ("run ${i}: CRASHED before F10 (exit code 0x{0:X8})" -f $p.ExitCode)
                Set-Content (Join-Path $OutDir "run${i}_$mode.crashed") "" -Encoding ascii
                Start-Sleep 10
                continue
            }
            [console]::Beep(1200, 150)
        }
        $csv = Join-Path $OutDir "run${i}_$mode.csv"
        $pmlog = Join-Path $OutDir "run${i}_$mode.pm.txt"
        $pm = Start-Process $PresentMon -PassThru -NoNewWindow -RedirectStandardOutput $pmlog -RedirectStandardError "$pmlog.err" -ArgumentList (
            "--process_id $($p.Id) --output_file `"$csv`" --timed $Record --terminate_after_timed " +
            "--no_console_stats --stop_existing_session --session_name TesseraGlobal")
        if (-not $pm.WaitForExit(($Record + 30) * 1000)) { $pm.Kill() }
        if (Test-Path $csv) { Log "run ${i}: recorded $csv" } else { Log "run ${i}: NO CSV (PresentMon exit $($pm.ExitCode), see $pmlog)" }
        # A clean exit keeps the session file whole and the safe-mode counter at zero.
        if (-not $Auto) { [console]::Beep(660, 300); [console]::Beep(660, 300) }
        if ($p.HasExited) {
            # A crash: keep going, the summary marks the run.
            Log ("run ${i}: CRASHED during the run (exit code 0x{0:X8})" -f $p.ExitCode)
            Set-Content (Join-Path $OutDir "run${i}_$mode.crashed") "" -Encoding ascii
        } else {
            $p.Refresh()
            [Tessera.W]::PostMessage($p.MainWindowHandle, 0x10, [IntPtr]::Zero, [IntPtr]::Zero) | Out-Null
        }
        if (-not $p.WaitForExit(60000)) { Log "run ${i}: the game did not exit, killing (unclean: counts toward safe mode)"; $p.Kill(); $p.WaitForExit() }
        if ($on) {
            $glog = Join-Path $data "logs\$ExeName.log"
            if (Test-Path $glog) { Copy-Item $glog (Join-Path $OutDir "run${i}_on.log") }
            $sess = Get-ChildItem (Join-Path $data "sessions") -Filter "$ExeName*.tsess" -ErrorAction SilentlyContinue |
                Where-Object { $_.LastWriteTime -ge $start } | Sort-Object LastWriteTime | Select-Object -Last 1
            if ($sess) { & $sessionExe $sess.FullName | Set-Content (Join-Path $OutDir "run${i}_on.session.txt") -Encoding utf8 }
            else { Log "run ${i}: no session file written (layer not loaded?)" }
        }
        Start-Sleep 10  # let Steam and the launcher settle
    }
} catch {
    Log "error: $_"
} finally {
    if ($lastExt) { Log "the last run used ${lastExt}: turn it off before playing normally" }
    Restore-Game ($initial -notmatch "NotInstalled") $iniBackup
    Log "layer restored: $((& $layer status $GameDir $proxy) -join ''), tessera.ini restored"
}

# Frame times per run, then off against on (means over the runs).
function Pct($s, $p) { $s[[math]::Max(0, [math]::Ceiling($p / 100 * $s.Count) - 1)] }
$rows = Get-ChildItem (Join-Path $OutDir "run*_*.csv") | Sort-Object { [int]($_.BaseName -replace '\D', '') } | ForEach-Object {
    $r = @(Import-Csv $_.FullName)
    if ($r.Count -eq 0) { return }
    $col = if ($r[0].PSObject.Properties.Name -contains "MsBetweenPresents") { "MsBetweenPresents" } else { "FrameTime" }
    $v = @($r | ForEach-Object { [double]$_.$col } | Where-Object { $_ -gt 0 } | Sort-Object)
    if ($v.Count -eq 0) { return }
    $avg = ($v | Measure-Object -Average).Average
    $p50 = Pct $v 50
    # Display side (PresentMon 1.9+/2.x), NaN when the column is missing or empty.
    $names = $r[0].PSObject.Properties.Name
    $colv = { param($c) if ($names -contains $c) { @($r | ForEach-Object { $_.$c } | Where-Object { $_ -match '^[0-9.]+$' } | ForEach-Object { [double]$_ } | Where-Object { $_ -gt 0 } | Sort-Object) } else { @() } }
    $disp = & $colv "MsBetweenDisplayChange"
    $cad = [double]::NaN
    if ($disp.Count) { $dm = Pct $disp 50; $cad = Pct @($disp | ForEach-Object { [math]::Abs($_ - $dm) } | Sort-Object) 99 }
    $until = & $colv "MsUntilDisplayed"
    $lat = & $colv "MsAllInputToPhotonLatency"
    $pcl = & $colv "MsPCLatency"
    $avgOf = { param($a) if ($a.Count) { ($a | Measure-Object -Average).Average } else { [double]::NaN } }
    $secs = ($v | Measure-Object -Sum).Sum / 1000
    [pscustomobject]@{
        Run = $_.BaseName + $(if (Test-Path ($_.FullName -replace ".csv$", ".crashed")) { "!" } else { "" }); Mode = ($_.BaseName -replace "^run\d+_", ""); Frames = $v.Count; Fps = 1000 / $avg
        P50 = $p50; P99 = (Pct $v 99); P999 = (Pct $v 99.9); Max = $v[-1]
        # Stutters a player notices: over twice the median, and over 50 ms; per minute.
        Hitches = 60 * @($v | Where-Object { $_ -gt 2 * $p50 }).Count / $secs
        Over50 = 60 * @($v | Where-Object { $_ -gt 50 }).Count / $secs
        Cad99 = $cad; Until = (& $avgOf $until); Lat = (& $avgOf $lat); Lat99 = $(if ($lat.Count) { Pct $lat 99 } else { [double]::NaN })
        Pcl = (& $avgOf $pcl); Pcl99 = $(if ($pcl.Count) { Pct $pcl 99 } else { [double]::NaN })
    }
}
$out = @()
$out += "Frame times (ms; hitches = frames over 2x the median, per minute; ! = the game crashed, left out of the means)"
foreach ($r in $rows) {
    $out += "{0,-30} n={1,6}  fps {2,6:N1}  p50 {3,6:N2}  p99 {4,6:N2}  p99.9 {5,6:N2}  max {6,7:N1}  hitches/min {7,6:N1}  >50ms/min {8,5:N1}" -f `
        $r.Run, $r.Frames, $r.Fps, $r.P50, $r.P99, $r.P999, $r.Max, $r.Hitches, $r.Over50
    $out += "{0,-30} display cadence p99 dev {1,6:N2}  present-to-screen {2,6:N2}  input-to-photon mean {3,6:N2} p99 {4,6:N2}  PC latency mean {5,6:N2} p99 {6,6:N2}" -f `
        "", $r.Cad99, $r.Until, $r.Lat, $r.Lat99, $r.Pcl, $r.Pcl99
}
foreach ($m in @($rows | ForEach-Object { $_.Mode } | Select-Object -Unique)) {
    $g = @($rows | Where-Object { $_.Mode -eq $m -and $_.Run -notmatch "!$" })
    if ($g.Count -eq 0) { continue }
    $mean = { param($k) ($g | Measure-Object -Property $k -Average).Average }
    $out += "{0,-30} runs={1}  fps {2,6:N1}  p50 {3,6:N2}  p99 {4,6:N2}  p99.9 {5,6:N2}  hitches/min {6,6:N1}  >50ms/min {7,5:N1}" -f `
        "mean $m", $g.Count, (& $mean Fps), (& $mean P50), (& $mean P99), (& $mean P999), (& $mean Hitches), (& $mean Over50)
    $out += "{0,-30} display cadence p99 dev {1,6:N2}  present-to-screen {2,6:N2}  input-to-photon mean {3,6:N2} p99 {4,6:N2}  PC latency mean {5,6:N2} p99 {6,6:N2}" -f `
        "", (& $mean Cad99), (& $mean Until), (& $mean Lat), (& $mean Lat99), (& $mean Pcl), (& $mean Pcl99)
}
if (-not $rows) { $out += "no PresentMon CSVs: nothing measured (see run*.pm.txt)" }

# What each module said in the "on" runs.
$pattern = "config:|residency:|workset:|memory:|process:|flip:|limiter|pacing|shaders:|nvapi|safe mode|FAILED|failed|disabled|overwritten|clean exit"
foreach ($f in Get-ChildItem (Join-Path $OutDir "run*_on.log") -ErrorAction SilentlyContinue) {
    $out += ""
    $out += "$($f.BaseName): module messages"
    $out += Select-String -Path $f.FullName -Pattern $pattern | ForEach-Object { "  " + $_.Line } | Select-Object -Unique
}
foreach ($f in Get-ChildItem (Join-Path $OutDir "run*_on.session.txt") -ErrorAction SilentlyContinue) {
    $out += ""
    $out += "$($f.BaseName -replace '\.session$', ''): session summary"
    $out += Get-Content $f.FullName | ForEach-Object { "  " + $_ }
}
$out | Set-Content (Join-Path $OutDir "summary.txt") -Encoding utf8
$out
Log "done: $(Join-Path $OutDir 'summary.txt')"
