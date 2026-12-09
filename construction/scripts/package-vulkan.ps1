[CmdletBinding()]
param(
    # Folder holding the built NeuralAliasVulkan.dll and NeuralAliasVulkan.json.
    [Parameter(Mandatory)][string]$BuildDir,
    # nvngx_dlss.dll to ship (NVIDIA's DLSS runtime).
    [Parameter(Mandatory)][string]$DlssDll,
    # Full path of the game's Vulkan .exe, and the name used in file names and texts.
    [Parameter(Mandatory)][string]$GameExe,
    [Parameter(Mandatory)][string]$GameName,
    [Parameter(Mandatory)][string]$Commit,
    # The package folder to create (must not exist).
    [Parameter(Mandatory)][string]$Out
)
# Makes a Vulkan test package: the layer, the DLSS runtime, deploy-vulkan.ps1 and the four
# numbered launchers (PLAY, UNINSTALL, INSTALL, RESULTS). Installs nothing and starts nothing.
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if (Test-Path -LiteralPath $Out) { throw "$Out already exists." }
if (-not (Test-Path -LiteralPath $GameExe -PathType Leaf)) { throw "Game exe not found: $GameExe" }
$dll = Join-Path $BuildDir 'NeuralAliasVulkan.dll'
$json = Join-Path $BuildDir 'NeuralAliasVulkan.json'
foreach ($f in $dll, $json, $DlssDll) { if (-not (Test-Path -LiteralPath $f -PathType Leaf)) { throw "Missing $f" } }
# A layer built without NVIDIA's library has only the stand-in and could never run DLSS.
$bytes = [IO.File]::ReadAllBytes($dll)
$text = [Text.Encoding]::ASCII.GetString($bytes)
if ($text -match 'built without the NVIDIA NGX library' -or $text -notmatch 'The NVIDIA DLSS runtime did not start') { throw 'This NeuralAliasVulkan.dll was built without the DLSS library (stand-in only). Not packaging it.' }

# The manifest's library_path goes to LoadLibrary as written: a forward slash is refused, and a
# layer that cannot load breaks Vulkan start-up for every program once it is registered.
$lib = (Get-Content -Raw -LiteralPath $json | ConvertFrom-Json).layer.library_path
if ($lib -match '/') { throw "NeuralAliasVulkan.json has library_path '$lib' with a forward slash. Not packaging it." }
# Prove it on this PC without registering anything: one Vulkan start-up with the layer added
# through an environment variable of this process only.
# vulkaninfo runs through cmd, which merges its error text: merged by Windows PowerShell 5.1
# itself under ErrorActionPreference 'Stop', the loader's first stderr line would end the script.
$vkinfo = Join-Path $env:SystemRoot 'System32\vulkaninfo.exe'
if (-not (Test-Path -LiteralPath $vkinfo)) { throw 'vulkaninfo.exe not found: cannot prove the layer loads. Not packaging it.' }
$previousPath = $env:VK_IMPLICIT_LAYER_PATH
$previousDebug = $env:VK_LOADER_DEBUG
$previousDisable = $env:DISABLE_NEURALALIAS_VK
try {
    $env:VK_IMPLICIT_LAYER_PATH = (Resolve-Path -LiteralPath $BuildDir).Path
    $env:VK_LOADER_DEBUG = 'error,warn,layer'
    $env:DISABLE_NEURALALIAS_VK = $null
    $probe = (& $env:ComSpec /d /c "`"$vkinfo`" --summary 2>&1" | Out-String); $probeCode = $LASTEXITCODE
} finally {
    $env:VK_IMPLICIT_LAYER_PATH = $previousPath
    $env:VK_LOADER_DEBUG = $previousDebug
    $env:DISABLE_NEURALALIAS_VK = $previousDisable
}
$ours = @($probe -split "`r?`n" | Where-Object { $_ -match 'NeuralAlias' })
Write-Host "Load check: vulkaninfo exit $probeCode; loader lines naming the layer:"
$ours | Select-Object -First 12 | ForEach-Object { Write-Host "  $_" }
if ($probeCode -ne 0) { throw 'Vulkan did not start with the layer added. Not packaging it.' }
$expected = [regex]::Escape((Resolve-Path -LiteralPath $dll).Path)
if ($probe -notmatch ('(?im)Insert instance layer "VK_LAYER_NEURALALIAS_host" \(' + $expected + '\)')) { throw 'The loader did not insert the DLL from this build folder. Not packaging it.' }
if ($ours | Where-Object { $_ -match 'Failed to open|failed to load|error' }) { throw 'The loader reported a problem with the layer. Not packaging it.' }

New-Item -ItemType Directory -Path $Out | Out-Null
Copy-Item -LiteralPath $dll, $json, $DlssDll -Destination $Out
Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'deploy-vulkan.ps1') -Destination $Out
$Commit | Set-Content -LiteralPath (Join-Path $Out 'commit.txt') -Encoding ASCII
$tag = ($GameName -replace '[^A-Za-z0-9]', '')
$exe = [IO.Path]::GetFullPath($GameExe)
$dir = Split-Path -Parent $exe
$leaf = Split-Path -Leaf $exe
function Launcher($name, $title, $action, $extra) {
@"
@echo off
title NeuralAlias Vulkan - $GameName - $title
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%~dp0deploy-vulkan.ps1" -Action $action$extra
set "NA_EXIT=%ERRORLEVEL%"
if not "%NA_EXIT%"=="0" echo The operation failed. Read the message above.
echo.
pause
exit /b %NA_EXIT%
"@ | Set-Content -LiteralPath (Join-Path $Out $name) -Encoding ASCII
}
@"
@echo off
rem Starts $GameName in Vulkan directly.
echo Starting $GameName (Vulkan).
cd /d "$dir"
start "" "$leaf"
"@ | Set-Content -LiteralPath (Join-Path $Out "00-PLAY-$tag-Vulkan.cmd") -Encoding ASCII
Launcher "01-UNINSTALL-$tag-Vulkan.cmd" 'UNINSTALL' 'Rollback' ''
Launcher "02-INSTALL-$tag-Vulkan.cmd" 'INSTALL' 'Install' " -GameExe `"$exe`" -Jitter"
Launcher "03-RESULTS-$tag-Vulkan.cmd" 'RESULTS' 'Results' ''
@"
NeuralAlias Vulkan - $GameName
Build: $Commit

What is in this build: DLAA, the Home menu (the same menu as DirectX 11/12), and new:
Quality / Balanced / Performance by the first method (the world drawn small) and,
where the game cannot be drawn small, by the second method (shaders; the word beside
the level then reads "Upscaled Shaders" and Balanced is greyed, as on DirectX), jitter
done the DirectX way (R2), and LOD Bias live (it follows the level, or the number
you pick under More). If neither method can run, the level stays picked, DLAA stays
on screen, and the log says why.
Still greyed out on purpose: Frame Generation, Neural Rendering, FSR 3.1, Loupe and
Split screen (Ctrl+Delete+Home shows and hides them).

What this run answers: with Quality, Balanced and Performance picked in the menu,
does the word beside the level reach "Upscaled", does the frame rate go up clearly
against DLAA, and does the picture stay whole (no flicker, no missing parts)?

1. Close the game. Run 02-INSTALL-$tag-Vulkan.cmd.
   The Vulkan configuration belongs to this executable. Existing DirectX files stay in place.
2. In the game's settings turn Anti-Aliasing OFF.
3. Run 00-PLAY-$tag-Vulkan.cmd. In a level, press Home. Pick Quality, wait a few
   seconds, look around; then Balanced, Performance, and DLAA again. Under More,
   move LOD Bias once. Close Menu (or Home again, or Escape).
4. Quit the game. Run 03-RESULTS-$tag-Vulkan.cmd. It saves the logs and a short
   summary in Documents\NA-vulkan-results-<time>.
5. Run 01-UNINSTALL-$tag-Vulkan.cmd to put everything back.

The INSTALL window identifies package $Commit. RESULTS uses this installation's time and executable-specific config path when collecting logs.
Frame generation is disabled. Vulkan's DLSS Auto uses K. J is also available. Models L and M are unavailable after Vulkan validation.
"@ | Set-Content -LiteralPath (Join-Path $Out 'READ-ME-FIRST.txt') -Encoding ASCII
Write-Host "Package ready: $Out"
