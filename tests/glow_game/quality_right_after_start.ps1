# Card test "Quality right after the start". The start-up warm-up is held back, so that the level's own DLSS is asked for
# before the warm-up is through. In the wrong order DLSS fills the DX12 picture with coloured bands for the whole run.
#   FAIL: bands in a saved picture, a level that never came, a lost device, or a level made before the warm-up was through.
#
#   quality_right_after_start.ps1 -Dll12 <NeuralAliasDXGI.dll> [-Dll11 <...>] -Dlss <nvngx_dlss.dll> -Work <empty folder>
#
# The DLLs must come from a build configured with -DNA_TEST_SLOW_WARM_UP=ON (never in a build for players); others are
# refused, for the test would prove nothing. Needs an NVIDIA RTX card and Visual Studio; about 20 seconds a run.
# Windows stay hidden. Pictures are JPEG only.
param([string]$Dll12, [string]$Dll11, [Parameter(Mandatory)][string]$Dlss, [Parameter(Mandatory)][string]$Work,
      [int[]]$Delays = @(1500), [string[]]$Levels = @('Quality', 'Performance', 'DLAA'), [int]$Seconds = 14)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$dlls = @{}; if ($Dll12) { $dlls[12] = $Dll12 }; if ($Dll11) { $dlls[11] = $Dll11 }
if (-not $dlls.Count) { throw 'Give -Dll12, -Dll11 or both.' }
foreach ($d in $dlls.Values) {
    if (-not [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($d)).Contains('NA_TEST_SLOW_WARM_UP')) { "FAIL built without NA_TEST_SLOW_WARM_UP: $d"; exit 2 }
}
New-Item -ItemType Directory -Force $Work | Out-Null; $Work = (Resolve-Path $Work).Path
$game = & "$PSScriptRoot\build_scene.ps1" -Out "$Work\scene"

# Rows of the picture in which many pixels have a glaring colour: the scene itself has none, a banded one has about 50.
function Get-Bands([string]$file) {
    $b = New-Object Drawing.Bitmap $file; $rows = 0
    for ($y = 1; $y -lt $b.Height; $y += 2) {
        $glaring = 0
        for ($x = 0; $x -lt $b.Width; $x += 12) {
            $p = $b.GetPixel($x, $y)
            if ([Math]::Max($p.R, [Math]::Max($p.G, $p.B)) - [Math]::Min($p.R, [Math]::Min($p.G, $p.B)) -gt 150) { ++$glaring }
        }
        if ($glaring -gt 8) { ++$rows }
    }
    $b.Dispose(); $rows
}

$row = @{ Quality = 603; Performance = 659 } # where the level stands in NeuralAlias's menu in the scene's window
$failed = 0
foreach ($api in $dlls.Keys | Sort-Object) { foreach ($ms in $Delays) { foreach ($level in $Levels) {
    $run = "$Work\dx$api-$level-$ms-$([DateTime]::Now.ToString('HHmmss'))"; New-Item -ItemType Directory -Force "$run\data\runs\card-test" | Out-Null
    Copy-Item $game "$run\glow_game.exe"; Copy-Item $Dlss "$run\nvngx_dlss.dll"; Copy-Item $dlls[$api] "$run\dxgi.dll"
    [IO.File]::WriteAllText("$run\NeuralAliasHost.ini", [IO.File]::ReadAllText("$PSScriptRoot\settings-dx$api.ini").Replace('@DIR@', $run))
    $seconds_now = $Seconds + [int]($ms / 1000)
    $words = @("$api", '1', "$seconds_now", 'adapter=NVIDIA', 'still', 'm:5:1200:400', 'glow', 'nolights', 'ribbon', 'still', 'nodebug')
    if ($row[$level]) { $words += 'k:300:36', "m:460:$($row[$level]):814", "c:470:$($row[$level]):814", 'u:480', 'k:530:36', 'm:535:1200:400' }
    $env:NA_TEST_SLOW_WARM_UP = "$ms"
    try {
        $p = Start-Process "$run\glow_game.exe" -ArgumentList $words -WorkingDirectory $run -RedirectStandardOutput "$run\game.txt" -RedirectStandardError "$run\err.txt" -PassThru -WindowStyle Hidden
        $null = $p.Handle; $ended = $p.WaitForExit(($seconds_now * 4 + 60) * 1000); if (-not $ended) { $p.Kill() }
    } finally { $env:NA_TEST_SLOW_WARM_UP = $null }
    $why = @(); if (-not $ended) { $why += 'hung' } elseif ($p.ExitCode) { $why += 'ended with 0x{0:X8}' -f $p.ExitCode }
    $bands = @(Get-ChildItem $run -Filter 'rib-*.jpg' | Where-Object { $_.Name -match 'rib-(00|10|20|30|39)' } | ForEach-Object { Get-Bands $_.FullName })
    if ($bands.Count -lt 5) { $why += "only $($bands.Count) of 5 pictures" }; if (($bands | Measure-Object -Maximum).Maximum -gt 0) { $why += 'coloured bands' }
    $log = Get-ChildItem "$run\data\runs" -Recurse -Filter 'status*.log' | Sort-Object LastWriteTime | Select-Object -Last 1
    $text = if ($log) { [IO.File]::ReadAllText($log.FullName) } else { $why += 'no log'; '' }
    $warm = $text.IndexOf('levels warmed at start'); $given_up = $text.IndexOf('levels NOT warmed') -ge 0; $made = $text.IndexOf('made off the frame:')
    if (-not $given_up -and $warm -lt 0) { $why += 'the warm-up left no line' } elseif (-not $given_up -and $made -ge 0 -and $made -lt $warm) { $why += 'level made before the warm-up was through' }
    if ($text -match 'device_removed=1|DEVICE_REMOVED') { $why += 'device lost' }
    $frames = [regex]::Matches($text, 'frames dlaa=(\d+) quality=(\d+) performance=(\d+)') | Select-Object -Last 1
    if ($row[$level] -and "$($frames.Value)" -notmatch "$($level.ToLower())=[1-9]") { $why += 'the level never came' }
    if ($why) { ++$failed }
    "$(if ($why) { 'FAIL' } else { 'PASS' }) dx$api $level, warm-up $ms ms late: bands=$($bands -join '/') $($frames.Value)$(if ($why) { ' <- ' + ($why -join ', ') })"
} } }
if ($failed) { "$failed failed"; exit 1 }; 'all passed'
