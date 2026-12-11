# Runs the install step against a made-up game folder: install, check, uninstall, check the folder is as it was.
# Used by CI (Windows) and before staging on the build PC. Touches only a temporary folder.
param([string] $Engine = (Join-Path $PSScriptRoot '..\..\installer\engine\na-engine.ps1'))
$ErrorActionPreference = 'Stop'
$failed = 0
function Check([bool] $ok, [string] $what) { if ($ok) { Write-Host "ok   $what" } else { Write-Host "FAIL $what"; $script:failed++ } }
$root = Join-Path ([IO.Path]::GetTempPath()) ("na-engine-selftest-" + [Guid]::NewGuid().ToString('N'))
try {
    $sys = Join-Path $env:WINDIR 'System32'
    foreach ($api in 'Dx11', 'Dx12') {
        $game = Join-Path $root "game-$api\bin"; $store = Join-Path $root "store-$api"; $data = Join-Path $root "data-$api"
        New-Item -ItemType Directory -Force -Path $game, $store, (Join-Path $store 'dx11'), (Join-Path $store 'dx12'), (Join-Path $store 'fsr316'), $data | Out-Null
        Copy-Item (Join-Path $sys 'notepad.exe') (Join-Path $game 'Game.exe')
        Set-Content -LiteralPath (Join-Path $game 'data.pak') -Value 'the game''s own file'
        # A real 64-bit library stands in for our program, with our marker added so it is recognised as ours.
        foreach ($f in 'dx11', 'dx12') {
            $dll = Join-Path $store "$f\NeuralAliasDXGI.dll"
            Copy-Item (Join-Path $sys 'version.dll') $dll
            Add-Content -LiteralPath $dll -Value "NeuralAliasHost.ini $f" -Encoding ascii
        }
        Set-Content -LiteralPath (Join-Path $store 'nvngx_dlss.dll') -Value 'stand-in dlss'
        Set-Content -LiteralPath (Join-Path $store 'nvngx_dlssg.dll') -Value 'stand-in fg'
        Set-Content -LiteralPath (Join-Path $store 'AMD-OpticalFlow-LICENSE.txt') -Value 'licence'
        foreach ($n in 'amd_fidelityfx_upscaler_dx12.dll', 'amd_fidelityfx_framegeneration_dx12.dll', 'LICENSE.md') { Set-Content -LiteralPath (Join-Path $store "fsr316\$n") -Value "stand-in $n" }
        $files = @(Get-ChildItem -LiteralPath $store -Recurse -File | ForEach-Object { @{ name = $_.FullName.Substring($store.Length + 1); sha256 = (Get-FileHash -LiteralPath $_.FullName).Hash } })
        @{ source_commit = '0123456789abcdef0123456789abcdef01234567'; files = $files } | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath (Join-Path $store 'package.json') -Encoding UTF8
        $before = @(Get-ChildItem -LiteralPath $game -Force -Recurse | ForEach-Object { $_.FullName.Substring($game.Length) + '|' + $(if ($_.PSIsContainer) { 'dir' } else { (Get-FileHash -LiteralPath $_.FullName).Hash }) })
        $res = Join-Path $root "result-$api.json"; $prog = Join-Path $root "progress-$api.txt"
        $common = @('-GameDir', $game, '-Exe', 'Game.exe', '-Label', "selftest-$api", '-Title', "Self Test's Game ($api)", '-DataRoot', $data, '-ResultFile', $res, '-ProgressFile', $prog)

        & powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $Engine -Action Deploy @common -Api $api -Parts 'dlss,fsr' -Store $store | Out-Null
        $r = Get-Content -LiteralPath $res -Raw | ConvertFrom-Json
        Check ($LASTEXITCODE -eq 0 -and $r.ok) "$api install reports success ($($r.why))"
        Check ((Get-Content -LiteralPath $prog) -contains 'step 3') "$api install reported every step"
        Check (Test-Path (Join-Path $game 'dxgi.dll')) "$api our program is beside the game"
        $flavour = $api.ToLower()
        Check ((Get-FileHash (Join-Path $game 'dxgi.dll')).Hash -eq (Get-FileHash (Join-Path $store "$flavour\NeuralAliasDXGI.dll")).Hash) "$api the $flavour program was the one installed"
        Check (Test-Path (Join-Path $game 'nvngx_dlss.dll')) "$api DLSS file installed"
        Check (Test-Path (Join-Path $game 'fsr316\amd_fidelityfx_upscaler_dx12.dll')) "$api FSR 3.1 files installed"
        $ini = Get-Content -LiteralPath (Join-Path $game 'NeuralAliasHost.ini') -Raw
        Check ($ini -match '(?m)^looking_glass=1\r?$') "$api the Loupe window is switched on in the game's settings"
        Check ($ini -match '(?m)^menu=glass\r?$' -and $ini -match '(?m)^installed_parts=dlss,fsr\r?$') "$api glass menu and installed parts written"
        Check ($ini -match '(?m)^build_commit=0123456789abcdef') "$api build hash written"
        Check ($ini -match '(?m)^capture_frames=12\r?$' -and $ini -match '(?m)^capture_auto=0\r?$') "$api installs with 12-frame captures and automatic capture off"
        if ($api -eq 'Dx11') { Check ($ini -match '(?m)^dx11_proxy=1\r?$' -and $ini -match '(?ms)^\[native11\]\r?\nenabled=1') 'Dx11 settings are the DirectX 11 package settings' }
        else { Check ($ini -match '(?m)^graphics_api=auto\r?$' -and $ini -match '(?ms)^\[adapter\]\r?\nenabled=1') 'Dx12 settings are the DirectX 12 package settings' }
        Check (Test-Path (Join-Path $data 'builds\0123456\nvngx_dlssg.dll')) "$api the build is kept in its own folder on the PC"
        $m = Get-Content -LiteralPath (Join-Path $data "runs\selftest-$api\manifest.json") -Raw | ConvertFrom-Json
        Check (@($m.files).Count -eq 7 -and -not $m.restoredUtc) "$api installation record lists the 7 files added"

        # A second install on top is refused by the window's rules; the engine removes the first, then installs again.
        & powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $Engine -Action Deploy @common -Api $api -Parts 'dlss' -Store $store | Out-Null
        $r = Get-Content -LiteralPath $res -Raw | ConvertFrom-Json
        Check ($r.ok -and -not (Test-Path (Join-Path $game 'fsr316'))) "$api reinstall with DLSS only leaves no FSR folder"

        & powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $Engine -Action Rollback @common | Out-Null
        $r = Get-Content -LiteralPath $res -Raw | ConvertFrom-Json
        Check ($LASTEXITCODE -eq 0 -and $r.ok) "$api uninstall reports success ($($r.why))"
        $after = @(Get-ChildItem -LiteralPath $game -Force -Recurse | ForEach-Object { $_.FullName.Substring($game.Length) + '|' + $(if ($_.PSIsContainer) { 'dir' } else { (Get-FileHash -LiteralPath $_.FullName).Hash }) })
        Check (-not (Compare-Object $before $after)) "$api the game folder is exactly as it was"
    }

    # Refusals: another add-on's dxgi.dll in the way, and a record lost (our files removed by signature).
    $game = Join-Path $root 'game-Dx11\bin'; $store = Join-Path $root 'store-Dx11'; $data = Join-Path $root 'data-Dx11'; $res = Join-Path $root 'result-x.json'
    $common = @('-GameDir', $game, '-Exe', 'Game.exe', '-Label', 'selftest-x', '-Title', 'Refusals', '-DataRoot', $data, '-ResultFile', $res)
    Set-Content -LiteralPath (Join-Path $game 'dxgi.dll') -Value 'someone else''s add-on'
    & powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $Engine -Action Deploy @common -Api Dx11 -Parts 'dlss' -Store $store | Out-Null
    $r = Get-Content -LiteralPath $res -Raw | ConvertFrom-Json
    Check ($LASTEXITCODE -ne 0 -and -not $r.ok -and $r.why -match 'already exists') 'another add-on in the way is refused, with the reason'
    Check ((Get-Content -LiteralPath (Join-Path $game 'dxgi.dll') -Raw) -match 'someone else') 'the other add-on was not touched'
    Remove-Item -LiteralPath (Join-Path $game 'dxgi.dll')
    & powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $Engine -Action Deploy @common -Api Dx11 -Parts 'dlss' -Store $store | Out-Null
    Remove-Item -LiteralPath (Join-Path $data 'runs\selftest-x') -Recurse -Force
    & powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File $Engine -Action Rollback @common -NoRecord | Out-Null
    $r = Get-Content -LiteralPath $res -Raw | ConvertFrom-Json
    Check ($r.ok -and -not (Test-Path (Join-Path $game 'dxgi.dll')) -and -not (Test-Path (Join-Path $game 'NeuralAliasHost.ini'))) 'with the record lost, our own files are still removed'
    Check (Test-Path (Join-Path $game 'data.pak')) 'the game''s own file is still there'
} catch {
    Write-Host "FAIL the self-test stopped: $($_.Exception.Message)"; $failed++
} finally {
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}
if ($failed) { Write-Host "$failed check(s) failed"; exit 1 }
Write-Host 'install step self-test: all checks passed'
exit 0
