[CmdletBinding()]
param(
    [ValidateSet('Install','Rollback','Status','Collect','Results')][string]$Action = 'Install',
    # Full path of the game's .exe (NeuralAliasHost.ini goes beside it).
    [string]$GameExe,
    [string]$PackageRoot,
    [switch]$Jitter,
    [switch]$CopyTest
)
# Generic Vulkan test install (construction/docs/VULKAN-HOOKS.md). Never changes a game's own file.
#  - The layer (NeuralAliasVulkan.dll + .json, nvngx_dlss.dll) goes into
#    %LOCALAPPDATA%\NeuralAlias\vulkan\layer, NOT the game folder.
#  - It is registered for this Windows user as an implicit Vulkan layer
#    (HKCU\Software\Khronos\Vulkan\ImplicitLayers). Every Vulkan program then
#    loads it, but it does nothing unless NeuralAliasHost.ini beside that
#    program's exe says [vulkan] enabled=1. Only the game named here gets one.
#  - A DirectX NeuralAlias install already beside the exe (our dxgi.dll with
#    NeuralAliasHost.ini) is set aside under a .parked name, so the two never run
#    in one game at once, and Rollback puts it back exactly as it was.
# Rollback removes exactly what Install added. Collect copies this run's logs.
# Results saves the logs and a short plain summary into Documents.
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if (-not $PackageRoot) { $PackageRoot = $PSScriptRoot }
$state = Join-Path $PackageRoot 'state'
$manifest = Join-Path $state 'vulkan-deployment.json'
$base = Join-Path $env:LOCALAPPDATA 'NeuralAlias\vulkan'
$layerDir = Join-Path $base 'layer'
$regKey = 'HKCU:\Software\Khronos\Vulkan\ImplicitLayers'
function Hash($p) { if (Test-Path -LiteralPath $p -PathType Leaf) { (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash } else { $null } }

if ($Action -eq 'Collect') {
    $out = Join-Path $PackageRoot 'logs'
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    if (Test-Path $base) { Get-ChildItem $base -Filter '*.log' | Copy-Item -Destination $out -Force }
    Write-Host "Logs copied to $out"
    return
}
if ($Action -eq 'Results') {
    $commit = if (Test-Path (Join-Path $PackageRoot 'commit.txt')) { (Get-Content -Raw (Join-Path $PackageRoot 'commit.txt')).Trim() } else { 'unknown' }
    $out = Join-Path ([Environment]::GetFolderPath('MyDocuments')) ("NA-vulkan-results-" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    $logs = @(); if (Test-Path $base) { $logs = @(Get-ChildItem $base -Filter '*.log') }
    $logs | Copy-Item -Destination $out -Force
    $sum = @("NeuralAlias Vulkan results, build $commit", "Logs found: $($logs.Count)")
    if ($logs.Count -eq 0) { $sum += 'No log: the layer was never switched on in a game. Was the game started in Vulkan after INSTALL?' }
    foreach ($l in $logs) {
        $t = @(Get-Content -LiteralPath $l.FullName)
        $sum += '', "== $($l.Name) ($($t.Count) lines)"
        $sum += @($t | Select-Object -First 1)
        foreach ($k in 'device: ', 'swapchain: ', 'selection: ', 'camera: ', 'resources: ', 'dlss: ', 'skip: ', 'jitter: ') {
            $hit = @($t | Where-Object { $_ -like "*$k*" })
            if ($hit.Count) { $sum += "[$($hit.Count)x] $($hit[-1])" } else { $sum += "[0x] no '$($k.Trim())' line" }
        }
        $frames = @($t | Where-Object { $_ -like '*frame *: draws*' })
        if ($frames.Count) { $sum += "last frame line: $($frames[-1])" } else { $sum += 'no frame line: the game never presented a frame through the layer' }
    }
    $sum | Set-Content -LiteralPath (Join-Path $out 'summary.txt') -Encoding UTF8
    $sum | ForEach-Object { Write-Host $_ }
    Write-Host "Saved to $out"
    return
}
if ($Action -eq 'Status') {
    if (-not (Test-Path $manifest)) { Write-Host 'Not installed by this package.'; return }
    $m = Get-Content -Raw $manifest | ConvertFrom-Json
    Write-Host "Installed for $($m.game_exe) from $($m.source_commit)"
    $registered = $null -ne (Get-ItemProperty -Path $regKey -Name $m.layer_json -ErrorAction SilentlyContinue)
    Write-Host "Layer registered: $registered"
    $m.files | ForEach-Object { [PSCustomObject]@{ File = $_.destination; Unchanged = ((Hash $_.destination) -eq $_.hash) } }
    return
}
if ($Action -eq 'Rollback') {
    if (-not (Test-Path $manifest)) { throw 'Nothing to roll back (no manifest).' }
    $m = Get-Content -Raw $manifest | ConvertFrom-Json
    if (Test-Path $regKey) { Remove-ItemProperty -Path $regKey -Name $m.layer_json -ErrorAction SilentlyContinue }
    foreach ($f in $m.files) {
        if (Test-Path -LiteralPath $f.destination) {
            if ((Hash $f.destination) -ne $f.hash) { Write-Warning "Changed since install, kept: $($f.destination)"; continue }
            Remove-Item -LiteralPath $f.destination -Force
        }
    }
    if ($m.PSObject.Properties['parked']) {
        foreach ($p in @($m.parked)) {
            if ((Test-Path -LiteralPath $p.parked_as) -and -not (Test-Path -LiteralPath $p.original)) { Move-Item -LiteralPath $p.parked_as -Destination $p.original }
            else { Write-Warning "Could not put back $($p.original) (see $($p.parked_as))." }
        }
    }
    if ((Test-Path $layerDir) -and -not (Get-ChildItem $layerDir)) { Remove-Item $layerDir -Force }
    Remove-Item -LiteralPath $manifest -Force
    Write-Host 'Removed the NeuralAlias Vulkan layer and its registration. No game file was changed.'
    return
}

# ---- Install ----
if (-not $GameExe -or -not (Test-Path -LiteralPath $GameExe -PathType Leaf)) { throw 'Give -GameExe with the full path of the game''s .exe.' }
$gameExe = [IO.Path]::GetFullPath($GameExe)
$gameDir = Split-Path -Parent $gameExe
$exeName = [IO.Path]::GetFileNameWithoutExtension($gameExe)
if (Get-Process -Name $exeName -ErrorAction SilentlyContinue) { throw 'Close the game first.' }
if (Test-Path $manifest) { throw 'Already installed by this package; run Rollback first.' }
$files = @('NeuralAliasVulkan.dll', 'NeuralAliasVulkan.json', 'nvngx_dlss.dll')
foreach ($f in $files) { if (-not (Test-Path (Join-Path $PackageRoot $f))) { throw "Package is missing $f." } }
foreach ($f in $files) {
    if (Test-Path (Join-Path $layerDir $f)) { throw "$f is already in $layerDir (another install?). Not replacing it." }
}
$ini = Join-Path $gameDir 'NeuralAliasHost.ini'
$parked = @()
$dxProxy = Join-Path $gameDir 'dxgi.dll'
$toPark = @()
if (Test-Path $ini) { $toPark += $ini }
if ((Test-Path $ini) -and (Test-Path $dxProxy)) { $toPark += $dxProxy } # ours: a game never ships dxgi.dll beside our ini
foreach ($f in $toPark) { if (Test-Path -LiteralPath "$f.parked") { throw "$f.parked already exists. Run Rollback of the package that made it first." } }
New-Item -ItemType Directory -Force -Path $state, $layerDir | Out-Null
foreach ($f in $toPark) {
    Move-Item -LiteralPath $f -Destination "$f.parked"
    $parked += [PSCustomObject]@{ original = $f; parked_as = "$f.parked" }
}
# Old logs out of the way, so Collect returns only this run.
if (Test-Path $base) { Get-ChildItem $base -Filter '*.log' | Remove-Item -Force -ErrorAction SilentlyContinue }
$records = @()
foreach ($f in $files) {
    $d = Join-Path $layerDir $f
    Copy-Item -LiteralPath (Join-Path $PackageRoot $f) -Destination $d
    $records += [PSCustomObject]@{ destination = $d; hash = (Hash $d) }
}
$json = Join-Path $layerDir 'NeuralAliasVulkan.json'
@"
; NeuralAlias Vulkan test (construction/docs/VULKAN-HOOKS.md). Delete this file (or run Rollback) to turn it off.
[vulkan]
enabled=1
jitter=$([int][bool]$Jitter)
mip_bias=-1.0
preset=12
copy_test=$([int][bool]$CopyTest)
"@ | Set-Content -LiteralPath $ini -Encoding ASCII
$records += [PSCustomObject]@{ destination = $ini; hash = (Hash $ini) }
if (-not (Test-Path $regKey)) { New-Item -Path $regKey -Force | Out-Null }
New-ItemProperty -Path $regKey -Name $json -PropertyType DWord -Value 0 -Force | Out-Null
$commit = if (Test-Path (Join-Path $PackageRoot 'commit.txt')) { (Get-Content -Raw (Join-Path $PackageRoot 'commit.txt')).Trim() } else { 'unknown' }
[PSCustomObject]@{ game_exe = $gameExe; layer_json = $json; source_commit = $commit; files = $records; parked = $parked } |
    ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $manifest -Encoding UTF8
Write-Host "Installed for $gameExe (jitter=$([int][bool]$Jitter), copy_test=$([int][bool]$CopyTest)). Build $commit. Play for a minute, quit, then run Results."
if ($parked.Count) { Write-Host "The DirectX NeuralAlias install in that folder was set aside; Rollback puts it back." }
# A layer Windows cannot load makes Vulkan start-up fail for EVERY Vulkan program of this user.
# So prove Vulkan still starts with the layer registered, and undo the install if it does not.
# vulkaninfo runs through cmd, which merges its error text: merged by Windows PowerShell 5.1
# itself under ErrorActionPreference 'Stop', the loader's first stderr line would end the script.
$vkinfo = Join-Path $env:SystemRoot 'System32\vulkaninfo.exe'
if (Test-Path -LiteralPath $vkinfo) {
    $env:VK_LOADER_DEBUG = 'error'
    $with = (& $env:ComSpec /d /c "`"$vkinfo`" --summary 2>&1" | Out-String); $withCode = $LASTEXITCODE
    $env:DISABLE_NEURALALIAS_VK = '1'
    $null = (& $env:ComSpec /d /c "`"$vkinfo`" --summary 2>&1" | Out-String); $withoutCode = $LASTEXITCODE
    Remove-Item Env:DISABLE_NEURALALIAS_VK, Env:VK_LOADER_DEBUG -ErrorAction SilentlyContinue
    $bad = ($withCode -ne 0 -and $withoutCode -eq 0) -or ($with -match 'NeuralAliasVulkan' -and $with -match 'Failed to open dynamic library')
    if ($bad) {
        $why = @($with -split "`r?`n" | Where-Object { $_ -match 'NeuralAlias|ERROR' } | Select-Object -First 4) -join ' | '
        & $PSCommandPath -Action Rollback -PackageRoot $PackageRoot
        throw "Vulkan did not start with the NeuralAlias layer registered, so the install was undone and nothing is left behind. Reason: $why"
    }
    if ($withCode -ne 0) { Write-Warning 'Vulkan does not start on this PC even without NeuralAlias (vulkaninfo failed both ways). The install was kept.' }
    else { Write-Host 'Checked: Vulkan still starts with the layer registered.' }
} else { Write-Warning 'vulkaninfo.exe not found, so the Vulkan start-up check was skipped.' }
