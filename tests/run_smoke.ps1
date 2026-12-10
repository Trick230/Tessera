# SPDX-License-Identifier: GPL-3.0-or-later
# Layer smoke test: clean run + session check, then safe mode after two crashes.
#   powershell -File tests/run_smoke.ps1 [-X86] [-PacingOnly] [-D3D11CallsOnly] [-DxvkOnly]   (after build.ps1)
param([switch]$X86, [switch]$PacingOnly, [switch]$D3D11CallsOnly, [switch]$DxvkOnly)
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
. "$root\tools\paths.ps1"
$native = if ($X86) { "$buildRoot\x86" } else { "$buildRoot\x64" }
$exe = Join-Path $root "$native\tests\d3d11_smoke\d3d11_smoke.exe"
$layer = Join-Path $root "$cargoOut\examples\layer.exe"
$fails = 0
function Check($name, $ok) {
    if ($ok) { "PASS $name" } else { "FAIL $name"; $script:fails++ }
}

function CheckPacing {
    $bin = Split-Path $exe
    $run = Join-Path $root "build\pacing-smoke\$([guid]::NewGuid())"
    New-Item -ItemType Directory -Path $run -Force | Out-Null
    Copy-Item -LiteralPath $exe, "$bin\d3d11.dll", "$bin\load_probe.dll" -Destination $run
    Copy-Item -LiteralPath "$bin\load_probe.dll" -Destination "$run\sl.reflex.dll"
    $previousDataDir = $env:TESSERA_DATA_DIR
    $env:TESSERA_DATA_DIR = Join-Path $run "data"
    try {
        # An external cap (old ini key, now ignored) never takes over our 60 FPS cap.
        foreach ($ext in @(50, 60, 61)) {
            Set-Content "$run\tessera.ini" -Value "[tessera]`nfps_limit=60`next_fps_limit=$ext" -Encoding ascii
            $out = & "$run\d3d11_smoke.exe" --pacing
            $code = $LASTEXITCODE
            $out | Write-Host
            $ok = $false
            if ($code -eq 0 -and "$out" -match 'median=([0-9.]+) ms, recovery median=([0-9.]+) ms') {
                $median = [double]$Matches[1]
                $recovery = [double]$Matches[2]
                $ok = $median -ge 16 -and $recovery -ge 16
            }
            Check "60 FPS cap with an external cap of $ext" $ok
        }
        Set-Content "$run\tessera.ini" -Value "[tessera]`nfps_limit=60`nlimiter_mode=1`nlimiter_reflex=1" -Encoding ascii
        & "$run\d3d11_smoke.exe" --pacing driver | Write-Host
        Check "cap stays in charge through Reflex and NVAPI cap changes" ($LASTEXITCODE -eq 0)
        # Fractional cap (19.802 ms) and fps_limit=auto (refresh - refresh^2/3600, logged).
        foreach ($cap in "50.5", "auto") {
            $env:TESSERA_DATA_DIR = Join-Path $run "data-cap-$cap"
            Set-Content "$run\tessera.ini" -Value "[tessera]`nfps_limit=$cap" -Encoding ascii
            $out = & "$run\d3d11_smoke.exe" --pacing
            $code = $LASTEXITCODE
            $out | Write-Host
            $want = 1000 / 50.5
            if ($cap -eq "auto") {
                $line = Select-String -Path "$env:TESSERA_DATA_DIR\logs\d3d11_smoke.exe.log" -Pattern "limiter: auto cap ([0-9.]+) fps" |
                    Select-Object -First 1
                $want = if ($line) { 1000 / [double]$line.Matches[0].Groups[1].Value } else { 0 }
                if ($line) { $line.Line | Write-Host }
            }
            $ok = $code -eq 0 -and $want -gt 0 -and "$out" -match 'median=([0-9.]+) ms' -and
                [math]::Abs([double]$Matches[1] - $want) -lt 0.1
            Check "fps_limit=$cap paces at $([math]::Round($want, 3)) ms" $ok
        }
        # limiter_game_sleep: the frame start is held inside the game's NvAPI_D3D_Sleep
        # (4 ms of work: ~12 ms held there), the cadence stays, and the work reaches
        # its present shortly (the start -> present lead converged).
        $env:TESSERA_DATA_DIR = Join-Path $run "data-game-sleep"
        Set-Content "$run\tessera.ini" -Value "[tessera]`nfps_limit=60`nlimiter_mode=1`nlimiter_game_sleep=1" -Encoding ascii
        $out = & "$run\d3d11_smoke.exe" --game-sleep
        $code = $LASTEXITCODE
        $out | Write-Host
        $ok = $code -eq 0 -and "$out" -match 'median=([0-9.]+) ms, held in sleep mean=([0-9.]+) ms, sleep to present mean=([0-9.]+) ms' -and
            [math]::Abs([double]$Matches[1] - 16.667) -lt 0.2 -and [double]$Matches[2] -gt 8 -and [double]$Matches[3] -lt 7
        Check "limiter_game_sleep=1 holds the frame inside NvAPI_D3D_Sleep" $ok
        # limiter_vblank: the clock is set up and logged; the cadence holds (a blit
        # swap chain has no frame statistics, so it never locks here).
        $env:TESSERA_DATA_DIR = Join-Path $run "data-vblank"
        Set-Content "$run\tessera.ini" -Value "[tessera]`nfps_limit=60`nlimiter_vblank=1" -Encoding ascii
        $out = & "$run\d3d11_smoke.exe" --pacing
        $code = $LASTEXITCODE
        $out | Write-Host
        $line = Select-String -Path "$env:TESSERA_DATA_DIR\logs\d3d11_smoke.exe.log" -Pattern "limiter: vblank clock" |
            Select-Object -First 1
        if ($line) { $line.Line | Write-Host }
        $ok = $code -eq 0 -and $line -and "$out" -match 'median=([0-9.]+) ms' -and [math]::Abs([double]$Matches[1] - 16.667) -lt 0.1
        Check "limiter_vblank=1 logs its clock and keeps the cadence" $ok
        $env:TESSERA_DATA_DIR = Join-Path $run "data"
        # Low-latency limiter on a noisy load with stutters, through d3d11.dll and (D3D12) dxgi.dll.
        $proxy = Join-Path $root "build\pacing-smoke\$([guid]::NewGuid())"
        New-Item -ItemType Directory -Path $proxy -Force | Out-Null
        Copy-Item -LiteralPath $exe -Destination $proxy
        $dxgi = Join-Path $root "$native\tests\d3d11_smoke\tessera_dxgi.dll"
        Copy-Item -LiteralPath $dxgi -Destination "$proxy\dxgi.dll"
        Set-Content "$proxy\tessera.ini" -Value "[tessera]`nfps_limit=60`nlimiter_mode=1`nlimiter_vblank=0" -Encoding ascii
        $apis = @("d3d11", "d3d12")
        # Vulkan through vulkan-1.dll, when the optional Vulkan bench is built (build.ps1 -Vulkan).
        $vkBuild = if ($X86) { "$buildRoot\vulkan-x86" } else { "$buildRoot\vulkan-x64" }
        $vkBench = Join-Path $root "$vkBuild\src\vulkan_telemetry\tessera_vulkan_present.exe"
        if (Test-Path $vkBench) {
            $vk = Join-Path $root "build\pacing-smoke\$([guid]::NewGuid())"
            New-Item -ItemType Directory -Path $vk -Force | Out-Null
            Copy-Item -LiteralPath $vkBench -Destination $vk
            Copy-Item -LiteralPath (Join-Path $root "$native\tests\d3d11_smoke\tessera_vulkan.dll") -Destination "$vk\vulkan-1.dll"
            Set-Content "$vk\tessera.ini" -Value "[tessera]`nfps_limit=60`nlimiter_mode=1`nlimiter_vblank=0" -Encoding ascii
            $apis += "vulkan"
        } else { "SKIP vulkan limiter bench (not built)" }
        foreach ($api in $apis) {
            $dir = switch ($api) { "d3d11" { $run } "d3d12" { $proxy } default { $vk } }
            $env:TESSERA_DATA_DIR = Join-Path $dir "data-bench-$api"
            if ($api -eq "d3d11") { Set-Content "$run\tessera.ini" -Value "[tessera]`nfps_limit=60`nlimiter_mode=1`nlimiter_vblank=0" -Encoding ascii }
            if ($api -eq "vulkan") { & "$vk\tessera_vulkan_present.exe" 60 "$env:TESSERA_DATA_DIR.csv" | Write-Host }
            else { & "$dir\d3d11_smoke.exe" --limiter-bench 60 "$env:TESSERA_DATA_DIR.csv" $api | Write-Host }
            $out = & "$run\d3d11_smoke.exe" --limiter-report "$env:TESSERA_DATA_DIR\sessions" "$env:TESSERA_DATA_DIR.csv" 60
            $out | Write-Host
            $ok = "$out" -match 'latency mean=([0-9.]+) .*short after stutter=([0-9]+), misses=([0-9]+)/' -and
                [double]$Matches[1] -lt 13.5 -and [int]$Matches[2] -eq 0 -and [int]$Matches[3] -le 15
            Check "$api low-latency limiter: latency, no catch-up after stutters, cadence" $ok
            $exeName = if ($api -eq "vulkan") { "tessera_vulkan_present.exe" } else { "d3d11_smoke.exe" }
            $fence = @{ d3d11 = "D3D11 fence"; d3d12 = "D3D12 fence"; vulkan = "Vulkan fence" }[$api]
            $vlog = "$env:TESSERA_DATA_DIR\logs\$exeName.log"
            Check "$api limiter GPU feedback: $fence" ((Test-Path $vlog) -and
                (Select-String -Path $vlog -Pattern "limiter GPU feedback: $fence" -SimpleMatch -Quiet))
            # D5 frame trace: GPU finish times on D3D11/D3D12 (Vulkan records start and present only).
            if ($api -ne "vulkan") {
                Check "$api frame trace GPU: $fence" ((Test-Path $vlog) -and
                    (Select-String -Path $vlog -Pattern "frame trace GPU: $fence" -SimpleMatch -Quiet))
            }
        }
        # P7 console clock: the bench's frame starts read their present targets (one interval apart while
        # the presents keep the cadence: on cadence error ~0, 0.04 ms mean without it).
        # The bench has a worker thread reading the clock all along (it must not hold the frame start).
        $env:TESSERA_BENCH_WORKER = "1"
        foreach ($mode in 1, 0) {
            $env:TESSERA_DATA_DIR = Join-Path $run "data-clock-$mode"
            Set-Content "$run\tessera.ini" -Value "[tessera]`nfps_limit=60`nlimiter_mode=$mode`nlimiter_vblank=0`nconsole_clock=1" -Encoding ascii
            & "$run\d3d11_smoke.exe" --limiter-bench 60 "$env:TESSERA_DATA_DIR.csv" | Write-Host
            $out = & "$run\d3d11_smoke.exe" --limiter-report "$env:TESSERA_DATA_DIR\sessions" "$env:TESSERA_DATA_DIR.csv" 60
            $out | Write-Host
            $clockLog = "$env:TESSERA_DATA_DIR\logs\d3d11_smoke.exe.log"
            $ok = "$out" -match 'on cadence mean=([0-9.]+) ' -and [double]$Matches[1] -lt 0.015 -and
                (Test-Path $clockLog) -and (Select-String -Path $clockLog -Pattern "console clock: QueryPerformanceCounter hooked" -SimpleMatch -Quiet)
            Check "console_clock=1 (mode $mode): frame starts read their present targets" $ok
        }
        Remove-Item Env:\TESSERA_BENCH_WORKER
        # Live settings: tessera.ini rewritten while the game runs (a new file renamed over it, as the app
        # does) reaches the layer: 60 FPS for the first ~3 s of the 8 s bench, then 30, so about half the
        # intervals after the change are late against the 60 FPS cadence the report measures.
        $env:TESSERA_DATA_DIR = Join-Path $run "data-live"
        Set-Content "$run\tessera.ini" -Value "[tessera]`nfps_limit=60`nlimiter_mode=0`nlimiter_vblank=0" -Encoding ascii
        $bench = Start-Process -FilePath "$run\d3d11_smoke.exe" -ArgumentList "--limiter-bench", "60", "`"$env:TESSERA_DATA_DIR.csv`"" -PassThru -NoNewWindow
        Start-Sleep -Seconds 3
        Set-Content "$run\tessera.ini.tmp" -Value "[tessera]`nfps_limit=30`nlimiter_mode=0`nlimiter_vblank=0" -Encoding ascii
        Move-Item -Force "$run\tessera.ini.tmp" "$run\tessera.ini"
        $bench.WaitForExit()
        $out = & "$run\d3d11_smoke.exe" --limiter-report "$env:TESSERA_DATA_DIR\sessions" "$env:TESSERA_DATA_DIR.csv" 60
        $out | Write-Host
        $liveLog = "$env:TESSERA_DATA_DIR\logs\d3d11_smoke.exe.log"
        $ok = (Test-Path $liveLog) -and (Select-String -Path $liveLog -Pattern "config: tessera.ini changed; now: fps_limit_mhz" -SimpleMatch -Quiet) -and
            "$out" -match 'misses=([0-9]+)/' -and [int]$Matches[1] -ge 100
        Check "tessera.ini changed while running: the new FPS limit applies at once" $ok
        # P8 core partition: with a busy thread on every CPU (a loaded job system) the presenting thread keeps
        # a core of its own (this PC, 24 threads: 134-137 of 475 intervals missed without it, 2-4 with it).
        $env:TESSERA_DATA_DIR = Join-Path $run "data-cores"
        $env:TESSERA_BENCH_LOAD = "$([Environment]::ProcessorCount)"
        $env:TESSERA_BENCH_WARMUP = "300"
        Set-Content "$run\tessera.ini" -Value "[tessera]`nfps_limit=60`nlimiter_mode=1`nlimiter_vblank=0`ncore_partition=1" -Encoding ascii
        & "$run\d3d11_smoke.exe" --limiter-bench 60 "$env:TESSERA_DATA_DIR.csv" | Write-Host
        $out = & "$run\d3d11_smoke.exe" --limiter-report "$env:TESSERA_DATA_DIR\sessions" "$env:TESSERA_DATA_DIR.csv" 60
        Remove-Item Env:\TESSERA_BENCH_LOAD, Env:\TESSERA_BENCH_WARMUP
        $out | Write-Host
        $coresLog = "$env:TESSERA_DATA_DIR\logs\d3d11_smoke.exe.log"
        if ((Test-Path $coresLog) -and (Select-String -Path $coresLog -Pattern "core partition: .*needs" -Quiet)) {
            "SKIP core partition (fewer than six physical performance cores)"
        } else {
            $ok = "$out" -match 'misses=([0-9]+)/' -and [int]$Matches[1] -le 20 -and (Test-Path $coresLog) -and
                (Select-String -Path $coresLog -Pattern "core partition: thread [0-9]+ \(present, [0-9]+%\) has core" -Quiet)
            Check "core_partition=1: the presenting thread keeps a core of its own under full load" $ok
        }
        # GPU feedback must not keep the game's device alive (recreation, D3D12 device removal).
        # Control first: without feedback the runtime itself must release and recover.
        foreach ($api in "d3d11", "d3d12") {
            $dir = if ($api -eq "d3d11") { $run } else { $proxy }
            $env:TESSERA_DATA_DIR = Join-Path $dir "data-life-$api"
            Set-Content "$dir\tessera.ini" -Value "[tessera]`nfps_limit=60`nlimiter_mode=1`nlimiter_gpu=0" -Encoding ascii
            & "$dir\d3d11_smoke.exe" --limiter-lifetime $api | Write-Host
            if ($LASTEXITCODE) { "SKIP $api device lifetime (fails without GPU feedback too)"; continue }
            # The on-screen display's GPU objects must go with the swap chain too.
            Set-Content "$dir\tessera.ini" -Value "[tessera]`nfps_limit=60`nlimiter_mode=1`nlimiter_gpu=1`nosd=1" -Encoding ascii
            & "$dir\d3d11_smoke.exe" --limiter-lifetime $api | Write-Host
            $life = $LASTEXITCODE
            $fed = @(Get-ChildItem "$env:TESSERA_DATA_DIR\logs\*.log" | Select-String "limiter GPU feedback: D3D1" -SimpleMatch).Count
            Check "$api GPU feedback releases the device ($fed of 4 rounds fed)" ($life -eq 0 -and $fed -eq 4)
        }
        # D6 on-screen display: the box lands in the back buffer.
        foreach ($api in "d3d11", "d3d12") {
            $dir = if ($api -eq "d3d11") { $run } else { $proxy }
            $env:TESSERA_DATA_DIR = Join-Path $dir "data-osd-$api"
            Set-Content "$dir\tessera.ini" -Value "[tessera]`nosd=1" -Encoding ascii
            $out = & "$dir\d3d11_smoke.exe" --osd $api
            $out | Write-Host
            Check "$api osd: box drawn into the back buffer" ("$out" -match "OK: box drawn")
        }
        if ($apis -contains "vulkan") {
            $env:TESSERA_DATA_DIR = Join-Path $vk "data-osd-vulkan"
            Set-Content "$vk\tessera.ini" -Value "[tessera]`nosd=1" -Encoding ascii
            $out = & "$vk\tessera_vulkan_present.exe" 60 "$env:TESSERA_DATA_DIR.csv" osd
            $out | Write-Host
            Check "vulkan osd: box drawn into the presented image" ("$out" -match "OK: box drawn")
        }
        # GPU-bound load: GPU feedback (limiter_gpu) keeps frames from queuing in the swap chain.
        $gpu = @{}
        foreach ($on in 0, 1) {
            Set-Content "$run\tessera.ini" -Value "[tessera]`nfps_limit=60`nlimiter_mode=1`nlimiter_gpu=$on`nlimiter_vblank=0" -Encoding ascii
            $out = & "$run\d3d11_smoke.exe" --limiter-gpubench 60
            "limiter_gpu=$on $out" | Write-Host
            if ("$out" -match 'latency mean=([0-9.]+) .*fps=([0-9.]+)') { $gpu[$on] = @([double]$Matches[1], [double]$Matches[2]) }
            elseif ("$out" -match '^SKIP') { $gpu[$on] = "skip" }
        }
        if ($gpu[0] -eq "skip" -or $gpu[1] -eq "skip") { "SKIP GPU-bound limiter bench (no D3D11 fence)" }
        # WARP runs the "GPU" work on the CPU: per-run calibration and frame rate are noise there.
        elseif ($basicRender) { "SKIP GPU-bound limiter bench check (Microsoft Basic Render Driver)" }
        else {
            $ok = $gpu[0] -and $gpu[1] -and $gpu[1][0] -lt 0.8 * $gpu[0][0] -and $gpu[1][1] -gt 0.9 * $gpu[0][1]
            Check "GPU-bound limiter: GPU feedback cuts latency, keeps the frame rate" $ok
        }
    } finally { $env:TESSERA_DATA_DIR = $previousDataDir }
}

function CheckD3D11Calls {
    $bin = Split-Path $exe
    $run = Join-Path $root "build\d3d11-calls-smoke\$([guid]::NewGuid())"
    New-Item -ItemType Directory -Path $run -Force | Out-Null
    Copy-Item -LiteralPath $exe, "$bin\d3d11.dll", "$bin\load_probe.dll" -Destination $run
    $previousDataDir = $env:TESSERA_DATA_DIR
    try {
        foreach ($enabled in @(0, 1)) {
            $env:TESSERA_DATA_DIR = Join-Path $run "data-$enabled"
            Set-Content "$run\tessera.ini" -Value "[tessera]`nnext=load_probe.dll`nd3d11_call_diagnostics=$enabled" -Encoding ascii
            & "$run\d3d11_smoke.exe" --d3d11-calls | Write-Host
            Check "D3D11 calls forward with diagnostics $enabled" ($LASTEXITCODE -eq 0)
            $session = Get-ChildItem "$env:TESSERA_DATA_DIR\sessions\*.tsess" | Select-Object -First 1
            $csv = & $layer calls $session.FullName
            Check "D3D11 call CSV export" ($LASTEXITCODE -eq 0)
            $calls = @($csv | ConvertFrom-Csv | Where-Object { $_.call -in @("Map", "GetData", "UpdateSubresource", "Flush", "UpdateSubresource1", "Flush1") })
            if ($enabled -eq 0) {
                Check "diagnostics off reports no context calls" ($calls.Count -eq 0)
            } else {
                Check "all six slow context calls logged" (@($calls.call | Sort-Object -Unique).Count -eq 6)
                Check "context call intervals and thread IDs" ($calls.Count -gt 0 -and
                    @($calls | Where-Object { [uint64]$_.start_qpc -ge [uint64]$_.end_qpc -or
                        [int]$_.duration_us -lt 1000 -or [uint32]$_.thread_id -eq 0 }).Count -eq 0)
                Check "Map mode and GetData flags retained" (
                    @($calls | Where-Object { $_.call -eq 'Map' -and $_.argument -eq '1' -and $_.hresult -eq '0x00000000' }).Count -eq 1 -and
                    @($calls | Where-Object { $_.call -eq 'GetData' -and $_.flags -eq '0x00000001' }).Count -gt 0)
            }
        }
    } finally { $env:TESSERA_DATA_DIR = $previousDataDir }
}

# D7: the pass profiler names the pass that grew (a run of 200 large copies every 60th frame).
function CheckPassProfile {
    $bin = Split-Path $exe
    $run = Join-Path $root "build\pass-profile-smoke\$([guid]::NewGuid())"
    New-Item -ItemType Directory -Path $run -Force | Out-Null
    Copy-Item -LiteralPath $exe, "$bin\d3d11.dll" -Destination $run
    $previousDataDir = $env:TESSERA_DATA_DIR
    try {
        $env:TESSERA_DATA_DIR = Join-Path $run "data"
        Set-Content "$run\tessera.ini" -Value "[tessera]`ngpu_pass_profile=1" -Encoding ascii
        & "$run\d3d11_smoke.exe" --pass-profile | Write-Host
        $log = "$env:TESSERA_DATA_DIR\logs\d3d11_smoke.exe.log"
        $slow = @(if (Test-Path $log) { Select-String -Path $log -Pattern "pass profile:   \+[0-9.]+ ms  pass 0 copy 2048x2048 fmt 2, .*, 201 calls" })
        Check "pass profiler names the heavy copy pass" ($LASTEXITCODE -eq 0 -and $slow.Count -ge 3)
    } finally { $env:TESSERA_DATA_DIR = $previousDataDir }
}
# Under DXVK (optional: a DXVK release's x64/x32 folder in TESSERA_DXVK_DIR, default build\dxvk\x64|x32):
# Tessera's Vulkan layer (tessera_vklayer.json beside d3d11.dll), which d3d11.dll enables for its process,
# becomes its satellite in DXVK's chain and paces at vkQueuePresentKHR. DXVK gets System32's vulkan-1.dll.
function CheckDxvkSatellite {
    $dxvk = if ($env:TESSERA_DXVK_DIR) { $env:TESSERA_DXVK_DIR } else { Join-Path $root "build\dxvk\$(if ($X86) { 'x32' } else { 'x64' })" }
    if (-not (Test-Path "$dxvk\d3d11.dll") -or -not (Test-Path "$dxvk\dxgi.dll")) { "SKIP DXVK satellite (no DXVK in $dxvk)"; return }
    $bin = Join-Path $root "$native\tests\d3d11_smoke"  # $exe moves to a copy later in this script
    $run = Join-Path $root "build\dxvk-smoke\$([guid]::NewGuid())"
    New-Item -ItemType Directory -Path $run -Force | Out-Null
    Copy-Item -LiteralPath "$bin\d3d11_smoke.exe", "$bin\d3d11.dll" -Destination $run
    Copy-Item -LiteralPath "$dxvk\d3d11.dll" -Destination "$run\dxvk_d3d11.dll"
    Copy-Item -LiteralPath "$dxvk\dxgi.dll" -Destination $run
    Copy-Item -LiteralPath "$bin\tessera_vklayer.dll", "$bin\tessera_vklayer.json" -Destination $run
    $previousDataDir = $env:TESSERA_DATA_DIR
    try {
        $env:TESSERA_DATA_DIR = Join-Path $run "data"
        $env:DXVK_LOG_PATH = $run  # DXVK writes its logs to the current directory otherwise
        Set-Content "$run\tessera.ini" -Value "[tessera]`nnext=dxvk_d3d11.dll`nfps_limit=60" -Encoding ascii
        $out = & "$run\d3d11_smoke.exe" --pacing
        $code = $LASTEXITCODE
        $out | Write-Host
        $ok = $code -eq 0 -and "$out" -match 'median=([0-9.]+) ms' -and [double]$Matches[1] -ge 16 -and [double]$Matches[1] -le 17.5
        Check "DXVK: 60 FPS cap held, no frame doubled (D3D11 limiter, Vulkan layer snaps)" $ok
        $logs = @(Get-ChildItem "$env:TESSERA_DATA_DIR\logs" -ErrorAction SilentlyContinue)
        $sat = $logs.Count -eq 1 -and (Select-String -Path $logs[0].FullName -Pattern "vulkan: satellite of the Tessera layer")
        $off = $logs.Count -eq 1 -and (Select-String -Path $logs[0].FullName -Pattern "owns the OSD and frame records")
        Check "DXVK: one log, satellite found its host, D3D11 layer handed off the display side" ($sat -and $off)
        $own = $logs.Count -eq 1 -and (Select-String -Path $logs[0].FullName -Pattern "presents from its own thread")
        Check "DXVK: the Vulkan layer presents from its own thread" $own
        Check "DXVK: one session file" (@(Get-ChildItem "$env:TESSERA_DATA_DIR\sessions" -ErrorAction SilentlyContinue).Count -eq 1)
    } finally { $env:TESSERA_DATA_DIR = $previousDataDir; Remove-Item Env:DXVK_LOG_PATH -ErrorAction SilentlyContinue }
}

if ($PacingOnly -or $D3D11CallsOnly -or $DxvkOnly) {
    if ($PacingOnly) { CheckPacing }
    if ($D3D11CallsOnly) { CheckD3D11Calls }
    if ($DxvkOnly) { CheckDxvkSatellite }
    if ($fails) { exit 1 }
    exit 0
}

$run = Join-Path $root "build\smoke-data\$([guid]::NewGuid())"
New-Item -ItemType Directory -Path $run -Force | Out-Null
$bin = Split-Path $exe
Copy-Item -LiteralPath $exe, "$bin\d3d11.dll", "$bin\load_probe.dll", "$bin\nvapi_probe.dll" -Destination $run
$exe = Join-Path $run "d3d11_smoke.exe"
$data = Join-Path $run "data"
$env:TESSERA_DATA_DIR = $data

& $exe --exports | Write-Host
Check "proxy exports work by name and ordinal on cold and cached calls" ($LASTEXITCODE -eq 0)

# M2 is off by default; the session check expects its priority flags (none on NVIDIA, where it stays off).
$ini = Join-Path (Split-Path $exe) "tessera.ini"
Set-Content -Path $ini -Value "[tessera]`nresidency=1" -Encoding ascii
try {
    & $exe | Write-Host
    Check "clean run" ($LASTEXITCODE -eq 0)
} finally { Remove-Item $ini }
& $exe --verify "$data\sessions" | Write-Host
Check "session contents" ($LASTEXITCODE -eq 0)
$counter = @(Get-ChildItem "$data\safemode\d3d11_smoke.exe-*.count")
Check "one counter keyed by path" ($counter.Count -eq 1)
$counter = $counter[0].FullName
Check "counter cleared on clean exit" ((Get-Content $counter) -eq "0")

$log = "$data\logs\d3d11_smoke.exe.log"
Check "process tweaks logged" ((Select-String -Path $log -Pattern "process:" -Quiet))
# P5 raises only a normal class; under a below-normal shell (CI runners) the class is inherited and left alone.
if ((Get-Process -Id $PID).PriorityClass -eq "Normal") {
    Check "above-normal priority (P5)" ((Select-String -Path $log -Pattern "above-normal priority ok" -Quiet))
} else {
    Check "non-normal priority left alone (P5)" ((Select-String -Path $log -Pattern "priority class 0x[0-9a-f]+ left alone" -Quiet))
}

# NVAPI resolved by the exe and by a game DLL loaded later (4: no NVAPI here).
& $exe --nvapi | Write-Host
$nv = $LASTEXITCODE
if ($nv -ne 4) { Check "NVAPI wrapped for the exe and a game DLL" ($nv -eq 0) }

# Frame limiter (P1), budget cap (M1), flip model (P2) and frame latency (P3) from tessera.ini next to the layer.
$ini = Join-Path (Split-Path $exe) "tessera.ini"
Set-Content -Path $ini -Value "[tessera]`nresidency=1`nfps_limit=60`nvram_budget_mb=2048`nflip_model=1`nmax_frame_latency=1" -Encoding ascii
$env:TESSERA_SMOKE_CAP_MB = "2048"
try {
    & $exe | Write-Host
    Check "limited run" ($LASTEXITCODE -eq 0)
    # M1 before any device: factories through every route are the layer's; a D3D12 device turns the cap off.
    $imports = & $exe --imports
    $imports | Write-Host
    $basicRender = "$imports" -match "Microsoft Basic Render Driver"  # GPU-less CI runner
    Check "DXGI factories wrapped, capped before the device, left alone for D3D12" ($LASTEXITCODE -eq 0)
    & $exe --verify "$data\sessions" 60 | Write-Host
    Check "limiter holds 60 fps, budget capped, flip model" ($LASTEXITCODE -eq 0)
    Check "flip conversion logged" ((Select-String -Path $log -Pattern "converted to flip model" -Quiet))
    Check "frame latency through the waitable object (P3)" ((Select-String -Path $log -Pattern "latency 1 through the waitable object: ok" -Quiet))
    # S6: two shaders stored once each across both runs (header 24 + 2 index entries of 16).
    $idx = Get-ChildItem "$data\shaders\d3d11_smoke.exe-*.tshi"
    Check "shader store has 2 shaders" ($idx.Count -eq 1 -and $idx[0].Length -eq 56)
    # S5: the warm-up compiles both, then a second run finds nothing left to do.
    $warm = Join-Path $root "$native\src\warm\tessera_warm.exe"
    $base = $idx[0].FullName -replace '\.tshi$', ''
    $w1 = & $warm $base
    Check "warm-up compiles 2 shaders" ($LASTEXITCODE -eq 0 -and "$w1" -match "compiled now 2, failed now 0")
    $w2 = & $warm $base
    Check "warm-up resumes with nothing left" ($LASTEXITCODE -eq 0 -and "$w2" -match "compiled now 0, failed now 0, skipped now 0, total ok 2")
    # The app path: copy under the game's exe name, run, read the log back.
    $ErrorActionPreference = "Continue"  # stderr is part of $w3, shown when it fails
    $w3 = & $layer warm $exe $warm 2>&1
    $code = $LASTEXITCODE
    $ErrorActionPreference = "Stop"
    # The app counts only logs of an installed display driver; the Basic Render Driver is not one.
    $want = if ($basicRender) { "warm log: ok 0 failed 0" } else { "warm log: ok 2 failed 0" }
    $ok = $code -eq 0 -and "$w3" -match $want
    if (-not $ok) { $w3 | Write-Host }
    Check "app warm-up reads the log" $ok
    Check "warm copy has the game's exe name" (@(Get-ChildItem "$data\warm\*\d3d11_smoke.exe").Count -eq 1)
    # D3D12 pipeline build from a scanned store on WARP (pairs, generated feeder, game and made root signatures, threads).
    $ErrorActionPreference = "Continue"  # stderr is part of $d12, shown when it fails
    $d12 = & (Join-Path $root "$native\src\warm\warm_d3d12_smoke.exe") 2>&1
    $code = $LASTEXITCODE
    $ErrorActionPreference = "Stop"
    if ($code -eq 77) { "SKIP D3D12 pipeline build (no D3D12 WARP device)" }
    else {
        if ($code -ne 0) { $d12 | Write-Host; "exit $code" }
        Check "D3D12 pipeline build from a scanned store" ($code -eq 0)
        $d12 | Select-String -SimpleMatch "warm d3d12:" | ForEach-Object { "  $_" }  # built count, mesh run or skipped
    }
} finally { Remove-Item $ini; Remove-Item Env:TESSERA_SMOKE_CAP_MB }

CheckPacing
CheckD3D11Calls
# WARP's GPU timestamps time CPU work: the heavy pass does not stand out from the usual frame there.
if ($basicRender) { "SKIP pass profiler check (Microsoft Basic Render Driver)" } else { CheckPassProfile }
CheckDxvkSatellite

# R1: a released big render target comes back on the next matching create; held ones and initial data never.
Set-Content -Path $ini -Value "[tessera]`nrt_recycle=1" -Encoding ascii
try {
    & $exe --recycle | Write-Host
    Check "released render target reused, held ones and initial data left alone (R1)" ($LASTEXITCODE -eq 0)
} finally { Remove-Item $ini }

# U1 recognizes PE64 Unreal executable layouts.
if (-not $X86) {
    try {
        & $exe --uecvars | Write-Host
        Check "console variables set, checked and restored (U1)" ($LASTEXITCODE -eq 0)
        Check "bad console variable slots logged" ((Select-String -Path $log -Pattern "r.Test.Bad: object at" -Quiet) -and
            (Select-String -Path $log -Pattern "r.Test.ReadOnly: slot" -Quiet) -and (Select-String -Path $log -Pattern "r.Test.Garbage: bad value" -Quiet) -and (Select-String -Path $log -Pattern "r.Test.Float moved" -Quiet))
        & $exe --uecvars stale | Write-Host
        Check "console variables left alone on another build (U1)" ($LASTEXITCODE -eq 0 -and
            (Select-String -Path $log -Pattern "not the scanned build" -Quiet))
    } finally { if (Test-Path $ini) { Remove-Item $ini } }
}

# M3-M5: managed textures lose their top mip while unbound and get it back before any read.
Set-Content -Path $ini -Value "[tessera]`nmip_residency=1`nmip_force_evict=1" -Encoding ascii
try {
    $t = & $exe --tiled
    $t | Write-Host
    Check "mip residency run" ($LASTEXITCODE -eq 0)
    if ("$t" -notmatch "skipped") {
        Check "residency on logged" ((Select-String -Path $log -Pattern "residency: on" -Quiet))
        $alive = Select-String -Path $log -Pattern "the managed one is still alive" | Select-Object -First 1
        $over = Select-String -Path $log -Pattern "new device takes over" | Select-Object -First 1
        Check "a second device waits while the first lives" ($alive -and (-not $over -or $alive.LineNumber -lt $over.LineNumber))
        Check "a replacing device takes over once the first is gone" ($over -and
            @(Select-String -Path $log -Pattern "residency: on").Count -ge 2)
    }
} finally { Remove-Item $ini }

& $exe --crash | Out-Null
& $exe --crash | Out-Null
Check "counter after two crashes" ((Get-Content $counter) -eq "2")
# The app computes the same path key (crates/core/src/session.rs).
Check "app reads the same counter" ((& $layer crashes $exe) -eq "2")
$before = (Get-ChildItem "$data\sessions\*.tsess").Count
& $exe | Write-Host
Check "game still runs in safe mode" ($LASTEXITCODE -eq 0)
& $exe --nvapi | Write-Host
if ($nv -ne 4) { Check "imports untouched in safe mode" ($LASTEXITCODE -eq 3) }
& $exe --imports | Write-Host
Check "DXGI imports untouched in safe mode" ($LASTEXITCODE -eq 3)
$after = (Get-ChildItem "$data\sessions\*.tsess").Count
Check "no session in safe mode" ($after -eq $before)
Check "safe mode logged" ((Select-String -Path "$data\logs\d3d11_smoke.exe.log" -Pattern "safe mode" -Quiet))

if ($fails) { "$fails check(s) failed"; exit 1 } else { "all checks passed" }
