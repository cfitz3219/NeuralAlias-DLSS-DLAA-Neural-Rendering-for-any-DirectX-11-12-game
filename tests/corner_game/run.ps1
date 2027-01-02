# Builds the corner test game and runs it once per API and scale: pictures against the same game honestly run small, then
# times beside the Fold. Nothing opens on the screen and nothing is written outside -Out. Pictures are JPEG.
#   run.ps1 -Out E:\NeuralAlias\corner-test [-Scales 0.6667,0.5] [-Work 24] [-Frames 200] [-Screen 3440x1440] [-Apis 11,12,12old]
param([Parameter(Mandatory)][string]$Out, [string[]]$Scales = @('0.6667', '0.5'), [int]$Work = 24, [int]$Frames = 200,
      [string]$Screen = '3440x1440', [string[]]$Apis = @('11', '12', '12old'), [switch]$CheckOnly)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot; $root = (Resolve-Path "$here\..\..").Path
New-Item -ItemType Directory -Force "$Out\shaders" | Out-Null; $Out = (Resolve-Path $Out).Path
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual Studio Desktop C++ tools were not found.' }
"@echo off`r`ncd /d `"$Out`"`r`ncall `"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul 2>nul`r`ncl /nologo /std:c++17 /W4 /EHsc /O2 /I`"$root\src`" /I`"$root\third_party\nvapi`" `"$here\corner_game.cpp`" d3d11.lib d3d12.lib dxgi.lib ole32.lib oleaut32.lib windowscodecs.lib" |
    Out-File "$Out\build.cmd" -Encoding ascii
$said = & cmd /c "$Out\build.cmd"
if ($LASTEXITCODE) { throw "The test game did not build:`n$($said -join "`n")" }
$tools = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\10.*\x64\fxc.exe" | Sort-Object { [version]$_.Directory.Parent.Name } | Select-Object -Last 1 | ForEach-Object DirectoryName
if (-not $tools) { throw 'The Windows SDK shader compilers were not found.' }
foreach ($e in 'VSWorld','VSSunDepth','PSWorld','CSTiles','VSScreen','PSAo','PSBlurAcross','PSBlurDown','PSLight','VSGlass','PSGlass','VSSun','PSSun','PSHaze','PSEnlarge','PSFinish') {
    $t = $e.Substring(0, 2).ToLower()
    & "$tools\fxc.exe" /nologo /O3 /T "${t}_5_0" /E $e /Fo "$Out\shaders\$e.11" "$here\scene.hlsl" | Out-Null; if ($LASTEXITCODE) { throw "fxc 5.0 $e" }
    & "$tools\fxc.exe" /nologo /O3 /T "${t}_5_1" /E $e /Fo "$Out\shaders\$e.12old" "$here\scene.hlsl" | Out-Null; if ($LASTEXITCODE) { throw "fxc 5.1 $e" }
    & "$tools\dxc.exe" -nologo -T "${t}_6_0" -E $e -Fo "$Out\shaders\$e.12" "$here\scene.hlsl" | Out-Null; if ($LASTEXITCODE) { throw "dxc $e" }
}
$results = "$Out\results.txt"
"corner test, $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')" | Out-File $results -Encoding ascii
filter Keep { $_; Add-Content $results $_ -Encoding ascii }
foreach ($a in $Apis -split ',') { foreach ($s in $Scales -split ',') {
    $pictures = "$Out\pictures\$a-$s"; New-Item -ItemType Directory -Force $pictures | Out-Null
    & "$Out\corner_game.exe" -api $a -screen $Screen -scale $s -out $pictures | Keep
    "exit $LASTEXITCODE" | Keep
    if (-not $CheckOnly) { & "$Out\corner_game.exe" -api $a -screen $Screen -scale $s -work $Work -time $Frames | Keep }
} }
