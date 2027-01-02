# Builds the test scene into -Out (nothing is written beside the sources) and gives back the program's path.
param([Parameter(Mandatory)][string]$Out)
$ErrorActionPreference = 'Stop'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
if (-not (Test-Path -LiteralPath $vswhere)) { throw 'Visual Studio Installer/vswhere was not found.' }
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual Studio Desktop C++ tools were not found.' }
New-Item -ItemType Directory -Force $Out | Out-Null; $Out = (Resolve-Path $Out).Path
$cmd = "$Out\build.cmd"
"@echo off`r`ncd /d `"$Out`"`r`ncall `"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul 2>nul`r`ncl /nologo /std:c++20 /EHsc /O2 `"$PSScriptRoot\glow_game.cpp`" d3d11.lib d3d12.lib dxgi.lib d3dcompiler.lib user32.lib gdi32.lib winmm.lib" | Out-File $cmd -Encoding ascii
$said = & cmd /c $cmd
if ($LASTEXITCODE) { throw "The scene did not build:`n$($said -join "`n")" }
"$Out\glow_game.exe"
