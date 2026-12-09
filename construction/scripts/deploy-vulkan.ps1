[CmdletBinding()]
param(
    [ValidateSet('Install','Rollback','Status','Collect','Results')][string]$Action = 'Install',
    # Full path of the game's .exe (only this program receives the Vulkan configuration).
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
#    loads it. The per-executable INI opts in the named program. A legacy
#    NeuralAliasHost.ini can still opt in programs in its directory.
#  - The per-executable .NeuralAliasVulkan.ini leaves DirectX configuration and proxies untouched.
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

function Get-VulkanRunLogs {
    if (-not (Test-Path -LiteralPath $base)) { return }
    $receipt = if (Test-Path -LiteralPath $manifest) { $manifest } else { Join-Path $state 'last-vulkan-deployment.json' }
    if (-not (Test-Path -LiteralPath $receipt)) { Write-Warning 'No deployment record for this package. No logs can be attributed to it.'; return }
    $deployment = Get-Content -Raw -LiteralPath $receipt | ConvertFrom-Json
    Get-ChildItem -LiteralPath $base -File -Filter '*.log' | Where-Object {
        if ($deployment -and $deployment.PSObject.Properties['installed_utc']) {
            $_.LastWriteTimeUtc -ge ([DateTimeOffset]$deployment.installed_utc).UtcDateTime -and
                (-not $deployment.PSObject.Properties['ended_utc'] -or $_.LastWriteTimeUtc -le ([DateTimeOffset]$deployment.ended_utc).UtcDateTime) -and
                (Select-String -LiteralPath $_.FullName -SimpleMatch $deployment.config_file -Quiet)
        } else { $false }
    }
}

if ($Action -eq 'Collect') {
    $out = Join-Path $PackageRoot 'logs'
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    Get-VulkanRunLogs | Copy-Item -Destination $out -Force
    Write-Host "Logs copied to $out"
    return
}
if ($Action -eq 'Results') {
    $commit = if (Test-Path (Join-Path $PackageRoot 'commit.txt')) { (Get-Content -Raw (Join-Path $PackageRoot 'commit.txt')).Trim() } else { 'unknown' }
    $out = Join-Path ([Environment]::GetFolderPath('MyDocuments')) ("NA-vulkan-results-" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
    New-Item -ItemType Directory -Force -Path $out | Out-Null
    $logs = @(Get-VulkanRunLogs)
    $logs | Copy-Item -Destination $out -Force
    $sum = @("NeuralAlias Vulkan results, collecting package $commit", "Logs found: $($logs.Count)")
    if ($logs.Count -eq 0) { $sum += 'No log could be attributed to this deployment. This alone does not establish whether the game started.' }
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
    $registeredValue = if (Test-Path $regKey) { Get-ItemPropertyValue -LiteralPath $regKey -Name $m.layer_json -ErrorAction SilentlyContinue }
    $sharedChanged = @($m.files | Where-Object {
        (Split-Path -Parent $_.destination) -eq (Split-Path -Parent $m.layer_json) -and
        (Test-Path -LiteralPath $_.destination) -and (Hash $_.destination) -ne $_.hash
    }).Count -gt 0 -or ($null -ne $registeredValue -and $registeredValue -ne 0)
    if ($sharedChanged) { throw 'Shared Vulkan files or registration changed after install. Kept the files, registration and manifest for review.' }
    if ($null -ne $registeredValue) { Remove-ItemProperty -LiteralPath $regKey -Name $m.layer_json }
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
    $m | Add-Member -NotePropertyName ended_utc -NotePropertyValue ([DateTime]::UtcNow.ToString('o')) -Force
    $m | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $state 'last-vulkan-deployment.json') -Encoding UTF8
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
$ini = "$gameExe.NeuralAliasVulkan.ini"
$json = Join-Path $layerDir 'NeuralAliasVulkan.json'
if (Test-Path -LiteralPath $ini) { throw "Existing Vulkan configuration left in place: $ini" }
if ((Test-Path $regKey) -and ($null -ne (Get-ItemProperty -LiteralPath $regKey -Name $json -ErrorAction SilentlyContinue))) {
    throw "Existing Vulkan registration left in place: $json"
}
New-Item -ItemType Directory -Force -Path $state, $layerDir | Out-Null
$config = @"
; NeuralAlias Vulkan settings for this executable.
[vulkan]
enabled=1
jitter=$([int][bool]$Jitter)
mip_bias=-1.0
preset=255
copy_test=$([int][bool]$CopyTest)
"@
$staged = Join-Path $state 'vulkan-config.ini'
[IO.File]::WriteAllText($staged,$config,[Text.Encoding]::ASCII)
$records = @(
    foreach ($f in $files) { [PSCustomObject]@{ destination = (Join-Path $layerDir $f); hash = (Hash (Join-Path $PackageRoot $f)) } }
    [PSCustomObject]@{ destination = $ini; hash = (Hash $staged) }
)
$commit = if (Test-Path (Join-Path $PackageRoot 'commit.txt')) { (Get-Content -Raw (Join-Path $PackageRoot 'commit.txt')).Trim() } else { 'unknown' }
# Record ownership before the first installed file so interruption leaves a recoverable transaction.
[PSCustomObject]@{ game_exe = $gameExe; layer_json = $json; source_commit = $commit; installed_utc = [DateTime]::UtcNow.ToString('o'); config_file = $ini; files = $records } |
    ConvertTo-Json -Depth 4 | Set-Content -LiteralPath "$manifest.new" -Encoding UTF8
[IO.File]::Move("$manifest.new",$manifest)
try {
    foreach ($f in $files) { [IO.File]::Copy((Join-Path $PackageRoot $f),(Join-Path $layerDir $f),$false) }
    [IO.File]::Copy($staged,$ini,$false)
    if (-not (Test-Path $regKey)) { New-Item -Path $regKey -Force | Out-Null }
    New-ItemProperty -Path $regKey -Name $json -PropertyType DWord -Value 0 | Out-Null
} catch {
    & $PSCommandPath -Action Rollback -PackageRoot $PackageRoot
    throw
}
Write-Host "Installed Vulkan for $gameExe. Build $commit. DirectX files were left in place."
# A layer Windows cannot load makes Vulkan start-up fail for EVERY Vulkan program of this user.
# So prove Vulkan still starts with the layer registered, and undo the install if it does not.
# vulkaninfo runs through cmd, which merges its error text: merged by Windows PowerShell 5.1
# itself under ErrorActionPreference 'Stop', the loader's first stderr line would end the script.
$vkinfo = Join-Path $env:SystemRoot 'System32\vulkaninfo.exe'
if (Test-Path -LiteralPath $vkinfo) {
    $previousDebug = $env:VK_LOADER_DEBUG
    $previousDisable = $env:DISABLE_NEURALALIAS_VK
    try {
    $env:VK_LOADER_DEBUG = 'error'
    $env:DISABLE_NEURALALIAS_VK = $null
    $with = (& $env:ComSpec /d /c "`"$vkinfo`" --summary 2>&1" | Out-String); $withCode = $LASTEXITCODE
    $env:DISABLE_NEURALALIAS_VK = '1'
    $null = (& $env:ComSpec /d /c "`"$vkinfo`" --summary 2>&1" | Out-String); $withoutCode = $LASTEXITCODE
    } finally {
        $env:DISABLE_NEURALALIAS_VK = $previousDisable
        $env:VK_LOADER_DEBUG = $previousDebug
    }
    $bad = ($withCode -ne 0 -and $withoutCode -eq 0) -or ($with -match 'NeuralAliasVulkan' -and $with -match 'Failed to open dynamic library')
    if ($bad) {
        $why = @($with -split "`r?`n" | Where-Object { $_ -match 'NeuralAlias|ERROR' } | Select-Object -First 4) -join ' | '
        & $PSCommandPath -Action Rollback -PackageRoot $PackageRoot
        throw "Vulkan did not start with the NeuralAlias layer registered, so the install was undone and nothing is left behind. Reason: $why"
    }
    if ($withCode -ne 0) { Write-Warning 'Vulkan does not start on this PC even without NeuralAlias (vulkaninfo failed both ways). The install was kept.' }
    else { Write-Host 'Checked: Vulkan still starts with the layer registered.' }
} else { Write-Warning 'vulkaninfo.exe not found, so the Vulkan start-up check was skipped.' }
