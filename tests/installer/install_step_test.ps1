# Runs the real install script against made-up games in a temporary folder: what it adds, what it refuses, and that
# Uninstall leaves the folder as it was. Windows only. It never touches a real game, and keeps its records in that folder.
param([Parameter(Mandatory = $true)] [string] $Engine)
$ErrorActionPreference = 'Stop'
$script:failed = 0
$env:PSModulePath = "$PSHOME\Modules" # GitHub starts this from PowerShell 7, whose own modules this one cannot use
function Check([bool] $ok, [string] $promise) { if ($ok) { Write-Host "ok   - $promise" } else { Write-Host "FAIL - $promise"; $script:failed++ } }

$root = Join-Path ([IO.Path]::GetTempPath()) ('na-install-step-' + [Guid]::NewGuid().ToString('N'))
$store = Join-Path $root 'store'
$x64 = Join-Path $env:WINDIR 'System32'
$x86 = Join-Path $env:WINDIR 'SysWOW64'
$commit = '0123456789abcdef0123456789abcdef01234567'

function New-Store {
    New-Item -ItemType Directory -Force -Path $store, "$store\dx11", "$store\dx12", "$store\fsr316" | Out-Null
    foreach ($f in 'dx11', 'dx12') { # a real 64-bit library with our mark stands in for our program
        Copy-Item "$x64\version.dll" "$store\$f\NeuralAliasDXGI.dll"
        Add-Content -LiteralPath "$store\$f\NeuralAliasDXGI.dll" -Value "NeuralAliasHost.ini $f" -Encoding ascii
    }
    foreach ($n in 'nvngx_dlss.dll', 'AMD-OpticalFlow-LICENSE.txt', 'fsr316\amd_fidelityfx_upscaler_dx12.dll',
                   'fsr316\amd_fidelityfx_framegeneration_dx12.dll', 'fsr316\LICENSE.md') { Set-Content -LiteralPath "$store\$n" -Value "stand-in $n" }
    $files = @(Get-ChildItem -LiteralPath $store -Recurse -File | ForEach-Object { @{ name = $_.FullName.Substring($store.Length + 1); sha256 = (Get-FileHash -LiteralPath $_.FullName).Hash } })
    @{ source_commit = $commit; files = $files } | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath "$store\package.json" -Encoding UTF8
}
# One made-up game with its own records, so no case can lean on another.
function New-Game([string] $name, [string] $from = $x64) {
    $dir = Join-Path $root "$name\game"
    New-Item -ItemType Directory -Force -Path $dir, "$dir\data" | Out-Null
    Copy-Item "$from\cmd.exe" "$dir\MadeUpGame.exe"
    Set-Content -LiteralPath "$dir\data\level.pak" -Value "the game's own file"
    return @{ name = $name; dir = $dir; data = (Join-Path $root "$name\records"); result = (Join-Path $root "$name\result.json") }
}
function Invoke-Engine($game, [string] $action, [string[]] $more = @(), [string] $script = $Engine) {
    Remove-Item -LiteralPath $game.result -Force -ErrorAction SilentlyContinue
    $arguments = @('-NoLogo', '-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-File', $script, '-Action', $action, '-GameDir', $game.dir,
                   '-Exe', 'MadeUpGame.exe', '-Label', $game.name, '-DataRoot', $game.data, '-ResultFile', $game.result) + $more
    & powershell.exe @arguments | Out-Null
    $code = $LASTEXITCODE
    $r = if (Test-Path -LiteralPath $game.result) { Get-Content -LiteralPath $game.result -Raw | ConvertFrom-Json } else { [pscustomobject]@{ ok = $false; why = 'no answer'; todo = '' } }
    $r | Add-Member -NotePropertyName code -NotePropertyValue $code -Force
    return $r
}
function Install($game, [string] $api = 'Dx11', [string] $parts = 'dlss,fsr', [string] $script = $Engine) {
    Invoke-Engine $game 'Deploy' @('-Api', $api, '-Parts', $parts, '-Store', $store) $script
}
function Uninstall($game) { Invoke-Engine $game 'Rollback' }
# Every name and every byte in the folder, as one text.
function Picture([string] $dir) {
    (@(Get-ChildItem -LiteralPath $dir -Force -Recurse | ForEach-Object { $_.FullName.Substring($dir.Length) + '|' + $(if ($_.PSIsContainer) { 'folder' } else { (Get-FileHash -LiteralPath $_.FullName).Hash }) } | Sort-Object) -join "`n")
}
function Manifest($game) { Get-Content -LiteralPath (Join-Path $game.data "runs\$($game.name)\manifest.json") -Raw | ConvertFrom-Json }
# The install script with one fault put in at a named line, for faults that cannot be ordered up from Windows.
function New-FaultyEngine([string] $name, [string] $before, [string] $fault) {
    $text = [IO.File]::ReadAllText($Engine)
    $at = $text.LastIndexOf($before)
    if ($at -lt 0) { throw "The install script has no line '$before' any more: update this test's fault." }
    $path = Join-Path $root "$name.ps1"
    [IO.File]::WriteAllText($path, $text.Insert($at, "$fault`r`n    "))
    return $path
}

try {
    New-Item -ItemType Directory -Force -Path $root | Out-Null
    New-Store

    foreach ($api in 'Dx11', 'Dx12') {
        $g = New-Game "plain-$api"
        $before = Picture $g.dir
        $r = Install $g $api
        Check ($r.ok -and $r.code -eq 0) "$api installs ($($r.why))"
        Check ((Get-FileHash "$($g.dir)\dxgi.dll").Hash -eq (Get-FileHash "$store\$api\NeuralAliasDXGI.dll").Hash) "$api gets the program made for it"
        $now = Picture $g.dir
        Check (-not @($before -split "`n" | Where-Object { ($now -split "`n") -notcontains $_ })) "$api installing changes none of the game's files"
        $added = @(Get-ChildItem -LiteralPath $g.dir -Recurse -File -Force).Count - 2
        Check (@((Manifest $g).files).Count -eq $added) "$api the record names every file that was added ($added)"
        $r = Uninstall $g
        Check ($r.ok -and (Picture $g.dir) -eq $before) "$api uninstall leaves the folder exactly as it was ($($r.why))"
    }

    # A Windows user name with letters of another alphabet: the settings file must carry them, or no log is ever written.
    $g = New-Game 'alphabet'
    $letters = -join [char[]](0x0416, 0x0435, 0x043D, 0x044F, 0x0E1F)
    $g.data = Join-Path $root "alphabet\$letters"
    $before = Picture $g.dir
    $r = Install $g
    Check ($r.ok -and [IO.File]::ReadAllText("$($g.dir)\NeuralAliasHost.ini").Contains($letters)) "the settings file keeps letters of every alphabet ($($r.why))"
    $r = Uninstall $g
    Check ($r.ok -and (Picture $g.dir) -eq $before) "and uninstall finds its record there ($($r.why))"

    $g = New-Game 'saves'
    Install $g | Out-Null
    Set-Content -LiteralPath "$($g.dir)\save.dat" -Value 'made while playing'
    Set-Content -LiteralPath "$($g.dir)\fsr316\note.txt" -Value 'put here by the player'
    $r = Uninstall $g
    Check ($r.ok -and (Test-Path "$($g.dir)\save.dat") -and (Test-Path "$($g.dir)\fsr316\note.txt")) 'uninstall keeps files that appeared after the install, also in our own folder'
    Check (-not (Test-Path "$($g.dir)\dxgi.dll") -and -not (Test-Path "$($g.dir)\fsr316\amd_fidelityfx_upscaler_dx12.dll")) 'and still removes all of ours'

    $g = New-Game 'update'
    Install $g | Out-Null
    $ini = "$($g.dir)\NeuralAliasHost.ini"
    [IO.File]::WriteAllText($ini, ([IO.File]::ReadAllText($ini) -replace '(?m)^sharpness=\d+', 'sharpness=37'))
    $r = Install $g 'Dx11' 'dlss'
    Check ($r.ok -and [IO.File]::ReadAllText($ini) -match '(?m)^sharpness=37\r?$') 'installing again keeps the sharpness the player chose'
    Check (-not (Test-Path "$($g.dir)\fsr316")) 'installing again without FSR takes its folder away'

    # A record exactly as the 0.9.0 beta (d5ba565) wrote it. This shape must stay readable: players have it on their PCs.
    foreach ($next in 'uninstalled', 'updated') {
        $g = New-Game "beta-$next"
        $before = Picture $g.dir
        $old = @{ 'dxgi.dll' = 'the beta program'; 'NeuralAliasHost.ini' = "[j2]`r`nmip_bias=-1.0`r`nsharpness=42`r`npreset=M`r`n"; 'nvngx_dlss.dll' = 'the beta DLSS file' }
        $hash = @{}
        foreach ($n in $old.Keys) { [IO.File]::WriteAllText("$($g.dir)\$n", $old[$n]); $hash[$n] = (Get-FileHash -LiteralPath "$($g.dir)\$n").Hash }
        New-Item -ItemType Directory -Force -Path "$($g.data)\runs\$($g.name)" | Out-Null
        @{ createdUtc = '2026-12-13T08:00:00.0000000Z'; sourceCommit = 'd5ba5650000000000000000000000000000000000'; installer = $true; api = 'Dx11'
           parts = @('dlss'); gameBits = '64-bit'; proxyBits = '64-bit'; dlssRuntime = $true; gameDir = $g.dir; exe = 'MadeUpGame.exe'; title = 'Made up'
           privateDlss = $false; createdPrivateDirectory = $false; createdFsrDirectory = $false; folderSnapshot = $null
           gameExeHash = (Get-FileHash -LiteralPath "$($g.dir)\MadeUpGame.exe").Hash
           files = @($old.Keys | ForEach-Object { @{ path = "$($g.dir)\$_"; source = "C:\gone\$_"; deployedHash = $hash[$_]; picked = ($_ -eq 'nvngx_dlss.dll') } }) } |
            ConvertTo-Json -Depth 8 | Set-Content -LiteralPath "$($g.data)\runs\$($g.name)\manifest.json"
        [IO.File]::WriteAllText("$($g.dir)\NeuralAliasHost.ini", $old['NeuralAliasHost.ini'] + "[nr]`r`nenabled=0`r`n") # the menu writes into it
        if ($next -eq 'updated') {
            $r = Install $g 'Dx11' 'dlss'
            Check ($r.ok -and [IO.File]::ReadAllText("$($g.dir)\NeuralAliasHost.ini") -match '(?m)^sharpness=42\r?$') "a game installed by the beta is updated and keeps its sharpness ($($r.why))"
        }
        $r = Uninstall $g
        Check ($r.ok -and (Picture $g.dir) -eq $before) "a game installed by the beta and $next is uninstalled without a trace ($($r.why))"
    }

    $g = New-Game 'own-dlss'
    Set-Content -LiteralPath "$($g.dir)\nvngx_dlss.dll" -Value "the game's own DLSS"
    $before = Picture $g.dir
    $r = Install $g 'Dx12' 'dlss'
    Check ($r.ok -and (Test-Path "$($g.dir)\NeuralAlias-DLSS\nvngx_dlss.dll") -and (Get-Content "$($g.dir)\nvngx_dlss.dll") -eq "the game's own DLSS") "a DLSS file that is already there is left alone; ours goes in a folder of its own"
    $r = Uninstall $g
    Check ($r.ok -and (Picture $g.dir) -eq $before) 'and uninstall takes that folder away again'

    # Refusals. Each must leave the folder untouched and say why.
    $g = New-Game 'bits' $x86
    $before = Picture $g.dir
    $r = Install $g
    Check (-not $r.ok -and $r.why -match '32-bit' -and (Picture $g.dir) -eq $before) "a 32-bit game is refused, untouched ($($r.why))"

    foreach ($n in 'dxgi.dll', 'd3d11.dll') {
        $g = New-Game ('addon-' + $n.Substring(0, 4))
        Set-Content -LiteralPath "$($g.dir)\$n" -Value 'ReShade'
        $before = Picture $g.dir
        $r = Install $g
        Check (-not $r.ok -and $r.why -match 'already exists' -and (Picture $g.dir) -eq $before) "another add-on's $n is refused, untouched"
    }

    $g = New-Game 'damaged'
    $before = Picture $g.dir
    $good = [IO.File]::ReadAllBytes("$store\nvngx_dlss.dll")
    Set-Content -LiteralPath "$store\nvngx_dlss.dll" -Value 'damaged on the way'
    $r = Install $g
    [IO.File]::WriteAllBytes("$store\nvngx_dlss.dll", $good)
    Check (-not $r.ok -and $r.why -match 'damaged' -and (Picture $g.dir) -eq $before) 'a download that does not match its fingerprint is refused, untouched'

    $g = New-Game 'linked-dlss'
    Set-Content -LiteralPath "$($g.dir)\nvngx_dlss.dll" -Value "the game's own DLSS"
    $elsewhere = Join-Path $root 'elsewhere'; New-Item -ItemType Directory -Path $elsewhere | Out-Null
    New-Item -ItemType Junction -Path "$($g.dir)\NeuralAlias-DLSS" -Target $elsewhere | Out-Null
    $r = Install $g 'Dx11' 'dlss'
    Check (-not $r.ok -and $r.why -match 'not an ordinary folder' -and -not (Get-ChildItem -LiteralPath $elsewhere)) 'our DLSS folder is refused when it is a link to somewhere else'
    $g = New-Game 'linked-fsr'
    New-Item -ItemType Junction -Path "$($g.dir)\fsr316" -Target $elsewhere | Out-Null
    $r = Install $g
    Check (-not $r.ok -and -not (Get-ChildItem -LiteralPath $elsewhere) -and -not (Test-Path "$($g.dir)\dxgi.dll")) 'and so is the FSR folder'

    # Many players keep games on another drive behind a link. That must work, both ways.
    $g = New-Game 'moved'
    $before = Picture $g.dir
    $link = Join-Path $root 'library'; New-Item -ItemType Junction -Path $link -Target $g.dir | Out-Null
    $behind = @{ name = $g.name; dir = $link; data = $g.data; result = $g.result }
    $r = Install $behind
    Check ($r.ok -and (Test-Path "$($g.dir)\dxgi.dll")) "a game reached through a link installs ($($r.why))"
    $r = Uninstall $behind
    Check ($r.ok -and (Picture $g.dir) -eq $before) "and uninstalls ($($r.why))"

    $g = New-Game 'changed'
    Install $g | Out-Null
    Set-Content -LiteralPath "$($g.dir)\dxgi.dll" -Value 'someone replaced it'
    $before = Picture $g.dir
    $r = Uninstall $g
    Check (-not $r.ok -and $r.why -match 'changed since' -and (Picture $g.dir) -eq $before) 'uninstall stops, removing nothing, when our file was replaced by another'

    # Started from PowerShell 7, the installer hands on that program's module folder, and Windows' own PowerShell then
    # finds the wrong version of its basic commands first. The same script without its repair must fail here, or this
    # case would prove nothing.
    $seven = Join-Path $env:ProgramFiles 'PowerShell\7\Modules'
    if (Test-Path -LiteralPath $seven) {
        $own = $env:PSModulePath
        $env:PSModulePath = $seven
        $unrepaired = Join-Path $root 'unrepaired.ps1'
        [IO.File]::WriteAllText($unrepaired, ([IO.File]::ReadAllText($Engine) -replace '(?m)^\$env:PSModulePath = .*$', ''))
        $g = New-Game 'seven-unrepaired'
        $r = Install $g 'Dx11' 'dlss' $unrepaired
        Check (-not $r.ok) 'the fault is there without the repair'
        $g = New-Game 'seven'
        $before = Picture $g.dir
        $r = Install $g
        Check ($r.ok) "an installer started from PowerShell 7 installs ($($r.why))"
        $r = Uninstall $g
        Check ($r.ok -and (Picture $g.dir) -eq $before) 'and uninstalls'
        $env:PSModulePath = $own
    } else { Write-Host 'skipped: PowerShell 7 is not on this PC' }

    $g = New-Game 'record-lost'
    $before = Picture $g.dir
    Install $g 'Dx11' 'fsr' | Out-Null
    Remove-Item -LiteralPath (Join-Path $g.data 'runs') -Recurse -Force
    $r = Invoke-Engine $g 'Rollback' @('-NoRecord')
    Check ($r.ok -and -not (Test-Path "$($g.dir)\dxgi.dll") -and (Test-Path "$($g.dir)\data\level.pak")) 'with the record lost, our program still goes and the game stays'

    # Installs that go wrong half way.
    $g = New-Game 'cut-off'
    $before = Picture $g.dir
    $faulty = New-FaultyEngine 'cut-off' 'Step 2' '[Environment]::Exit(9)'
    $r = Install $g 'Dx11' 'dlss,fsr' $faulty
    Check ($r.code -eq 9 -and (Test-Path "$($g.dir)\dxgi.dll") -and @((Manifest $g).files).Count -eq 7) 'the record is complete before the first file arrives (the install was cut off here)'
    $r = Uninstall $g
    Check ($r.ok -and (Picture $g.dir) -eq $before) "so an install that was cut off can still be undone ($($r.why))"

    $g = New-Game 'same-name'
    $other = New-Game 'same-name-elsewhere'
    $runs = Start-Process "$($other.dir)\MadeUpGame.exe" -ArgumentList '/k' -WindowStyle Hidden -PassThru
    try {
        $r = Install $g
        Check $r.ok "another game whose program has the same name does not stop the install ($($r.why))"
        $r = Install $other
        Check (-not $r.ok -and $r.why -match 'is running') "the game itself does ($($r.why))"
    } finally { Stop-Process -Id $runs.Id -Force; $runs.WaitForExit() }

    $g = New-Game 'half-file'
    $before = Picture $g.dir
    $faulty = New-FaultyEngine 'half-file' 'Step 3' "[IO.File]::WriteAllText((Join-Path `$GameDir 'dxgi.dll'), 'half a file')"
    $r = Install $g 'Dx11' 'dlss,fsr' $faulty
    Check (-not $r.ok -and $r.why -match 'did not arrive') "a file that arrives damaged stops the install ($($r.why))"
    Check ((Picture $g.dir) -eq $before) 'and the folder is put back, the damaged file included'

    $g = New-Game 'stuck'
    $faulty = New-FaultyEngine 'stuck' 'Step 3' "`$held = [IO.File]::Open((Join-Path `$GameDir 'dxgi.dll'), 'Open', 'Read', 'Read'); throw 'made-up fault'"
    $r = Install $g 'Dx11' 'dlss' $faulty
    Check (-not $r.ok -and (Test-Path "$($g.dir)\dxgi.dll") -and $r.todo -notmatch 'put back|Nothing was left') "when putting back fails too, the player is not told that all is well ($($r.todo))"
} catch {
    Write-Host "FAIL - the test itself stopped: $($_.Exception.Message) $($_.InvocationInfo.PositionMessage)"; $script:failed++
} finally {
    # Links first, so nothing is ever deleted through one.
    if (Test-Path -LiteralPath $root) {
        Get-ChildItem -LiteralPath $root -Recurse -Directory -Force -ErrorAction SilentlyContinue | Where-Object { $_.Attributes -band [IO.FileAttributes]::ReparsePoint } | ForEach-Object { [IO.Directory]::Delete($_.FullName, $false) }
        Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
    }
}
if ($script:failed) { Write-Host "$($script:failed) failed"; exit 1 }
Write-Host 'all passed'
exit 0
