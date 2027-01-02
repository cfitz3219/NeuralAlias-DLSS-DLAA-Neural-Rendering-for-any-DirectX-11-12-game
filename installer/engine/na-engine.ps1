# The install step behind the desktop installer's Install and Uninstall bar.
# The game is a parameter, never code. It does what the numbered .cmd test packages do (same files, same
# settings file, same installation record), for any game the window hands it:
#   - additive only: nothing the game ships is overwritten or removed;
#   - everything added is written down first, and Uninstall removes exactly that;
#   - every file is checked against its fingerprint before and after it is copied.
# The window reads -ProgressFile (one "step N" line per step) and -ResultFile (one line of JSON).
param(
    [Parameter(Mandatory = $true)] [ValidateSet('Deploy', 'Rollback')] [string] $Action,
    [Parameter(Mandatory = $true)] [string] $GameDir,        # the folder the game's exe sits in
    [Parameter(Mandatory = $true)] [string] $Exe,            # e.g. Game.exe
    [Parameter(Mandatory = $true)] [string] $Label,          # short name for this game's record, letters/digits/dashes
    [string] $Title = $Label,
    [ValidateSet('Dx11', 'Dx12')] [string] $Api = 'Dx11',
    [string] $Parts = 'dlss',                                # dlss, fsr or dlss,fsr
    [string] $Store = '',                                    # the build this installer carries (package.json + files)
    [string] $ResultFile = '',
    [string] $ProgressFile = '',
    [string] $AlsoClose = '',                                # other exe names of the same game, comma separated
    [string] $Record = '',                                   # Uninstall: the installation record to use (found by the window)
    [switch] $NoRecord,                                      # Uninstall: no record survives; remove our own files only
    [string] $DataRoot = (Join-Path $env:LOCALAPPDATA 'NeuralAlias'))
$ErrorActionPreference = 'Stop'
# Windows' own PowerShell runs this. An installer started from PowerShell 7 hands on that program's module folders, and
# basic commands such as Get-FileHash then come from there and do not load: look in our own first.
$env:PSModulePath = "$PSHOME\Modules;$env:PSModulePath"

$RunsRoot = Join-Path $DataRoot 'runs'
$Evid = Join-Path $RunsRoot $Label
$Manifest = if ($Record) { $Record } else { Join-Path $Evid 'manifest.json' }
if ($Record) { $Evid = Split-Path -Parent $Record }
$LogDir = Join-Path $DataRoot 'installer'
$Log = Join-Path $LogDir 'install-log.txt'
$ExeBase = [IO.Path]::GetFileNameWithoutExtension($Exe)
$Owned = 'dxgi.dll', 'nvngx_dlss.dll', 'NeuralAliasDlaa64.exe', 'NeuralAliasHost.ini', 'NeuralAliasHost-status.log', 'NeuralAlias-AMD-OpticalFlow-LICENSE.txt'
$FsrOwned = 'amd_fidelityfx_upscaler_dx12.dll', 'amd_fidelityfx_framegeneration_dx12.dll', 'LICENSE.md'
$Marker = 'NeuralAliasHost.ini' # every build of our dxgi.dll carries this name; no other add-on's does
$script:step = 0

function Log([string] $m) {
    $line = "[{0}] {1}" -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), $m
    Write-Host $line
    try { Add-Content -LiteralPath $Log -Value $line -Encoding UTF8 } catch { }
}
function Step([int] $n) {
    $script:step = $n
    if ($ProgressFile) { try { Add-Content -LiteralPath $ProgressFile -Value "step $n" -Encoding ascii } catch { } }
}
# A stop the player can act on: what happened, and what to do about it.
function Stop-With([string] $why, [string] $todo) { throw ("NA|{0}|{1}" -f $why, $todo) }
function Write-Result([bool] $ok, [string] $why, [string] $todo, [string] $commit) {
    if (-not $ResultFile) { return }
    $o = [ordered]@{ ok = $ok; step = $script:step; why = $why; todo = $todo; commit = $commit; log = $Log }
    [IO.File]::WriteAllText($ResultFile, ($o | ConvertTo-Json -Compress), (New-Object Text.UTF8Encoding($false)))
}
# 0x8664 = 64-bit, 0x014c = 32-bit. A program of the wrong kind is never loaded by the game, silently.
function Get-PEMachine([string] $path) {
    $fs = [IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
    try {
        $br = New-Object IO.BinaryReader($fs)
        $fs.Position = 0x3c; $pe = $br.ReadInt32()
        $fs.Position = $pe; if ($br.ReadUInt32() -ne 0x4550) { throw "Not a Windows program: $path" }
        return $br.ReadUInt16()
    } finally { $fs.Dispose() }
}
function Bits([int] $machine) { switch ($machine) { 0x8664 { '64-bit' } 0x014c { '32-bit' } default { 'unknown kind 0x{0:x}' -f $machine } } }
function Test-OurDll([string] $path) {
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { return $false }
    $bytes = [IO.File]::ReadAllBytes($path)
    $text = [Text.Encoding]::GetEncoding(28591).GetString($bytes)
    if ($text.Contains($Marker)) { return $true }
    return $text.Contains(($Marker.ToCharArray() -join [string][char]0))
}
function Get-Snapshot([string] $dir) {
    @(Get-ChildItem -LiteralPath $dir -Force | ForEach-Object { "{0}|{1}" -f $_.Name, $(if ($_.PSIsContainer) { 'dir' } else { $_.Length }) })
}
function Assert-PrivateFolder([string] $folder) {
    if (Test-Path -LiteralPath $folder) {
        $item = Get-Item -LiteralPath $folder -Force
        if (-not $item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            Stop-With 'A folder NeuralAlias needs in the game folder is not an ordinary folder.' "Look at $folder, then try again."
        }
    }
}
# Many games name their program alike (Game.exe, Launcher.exe): only one that runs from this game's folder counts. Where
# Windows does not say where it runs from, or shows the folder under another path, the file itself decides: a program that
# runs cannot be opened for writing.
function Test-RunsHere($process) {
    $path = $null
    try { $path = $process.Path } catch { }
    if (-not $path -or [IO.Path]::GetDirectoryName($path).TrimEnd('\') -ieq $GameDir.TrimEnd('\')) { return $true }
    $file = Join-Path $GameDir ($process.ProcessName + '.exe')
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { return $false }
    try { [IO.File]::Open($file, 'Open', 'Write', 'ReadWrite').Dispose(); return $false }
    catch [UnauthorizedAccessException] { return $false }
    catch { return $true }
}
function Assert-GameClosed {
    $names = @($ExeBase) + @($AlsoClose -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ } | ForEach-Object { [IO.Path]::GetFileNameWithoutExtension($_) })
    if (@(Get-Process -Name $names -ErrorAction SilentlyContinue | Where-Object { Test-RunsHere $_ }).Count) { Stop-With "$Title is running." 'Save and close the game, then try again. Nothing was changed.' }
}

# Frame Generation models are stored in NVIDIA's driver entry for the game's program. The values from before
# NeuralAlias's first change are kept in FG-profile-before.ini; the oldest complete backup holds the true originals.
function Restore-FgProfile([string] $tool) {
    $exeName = [IO.Path]::GetFileName($Exe)
    $cands = @(@(Get-ChildItem -LiteralPath $DataRoot -Filter 'FG-profile-before.ini' -File -ErrorAction SilentlyContinue) +
        @(Get-ChildItem -LiteralPath $DataRoot -Directory -ErrorAction SilentlyContinue | ForEach-Object { Get-ChildItem -LiteralPath $_.FullName -Filter 'FG-profile-before.ini' -File -ErrorAction SilentlyContinue }) |
        Where-Object { $_ } | Where-Object {
            $t = [IO.File]::ReadAllText($_.FullName).Replace([string][char]0, '')
            $mm = [regex]::Match($t, '(?m)^exe=([^\r\n]+)'); $mm.Success -and $mm.Groups[1].Value.Trim() -ieq $exeName
        } | Sort-Object LastWriteTime)
    if (-not $cands) { return }
    $complete = @($cands | Where-Object { [IO.File]::ReadAllText($_.FullName).Replace([string][char]0, '') -match '(?m)^complete=1' })
    if (-not $complete) { Log "Frame Generation driver entry: $($cands.Count) incomplete backup(s) for $exeName left in place."; return }
    $oldest = $complete[0]
    if (-not $tool -or -not (Test-Path -LiteralPath $tool)) { Log "Frame Generation driver entry: NAProfile.exe is not available, so the values in $($oldest.FullName) were NOT put back."; return }
    $out = (& $tool restore $exeName $oldest.FullName 2>&1 | Out-String).Trim()
    $r = [regex]::Match($out, 'result=(-?\d+)')
    if ($r.Success -and $r.Groups[1].Value -eq '0') {
        Log "Frame Generation driver entry for $exeName put back from $($oldest.FullName)."
        foreach ($f in $cands) { Remove-Item -LiteralPath $f.FullName -Force }
    } else { Log "Frame Generation driver entry for ${exeName}: NOT put back ($out). The backups stay." }
}
# "Fix for this game" in the menu sets Windows' own display scaling choice for the game's program and writes down what was
# there before (HKCU\Software\NeuralAlias\Scaling). Uninstall puts it back; installing again, as an update does, turns it
# on again, like the other settings that are kept for a game.
$LayersKey = 'Software\Microsoft\Windows NT\CurrentVersion\AppCompatFlags\Layers'
function Set-WindowsScaling([bool] $on) {
    try {
        $user = [Microsoft.Win32.Registry]::CurrentUser
        $all = $user.OpenSubKey('Software\NeuralAlias\Scaling')
        if (-not $all) { return }
        foreach ($name in $all.GetSubKeyNames()) {
            $rec = $user.OpenSubKey("Software\NeuralAlias\Scaling\$name", $true)
            $exe = [string]$rec.GetValue('Exe', '')
            if (-not $exe -or -not $exe.StartsWith($GameDir.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) { $rec.Close(); continue }
            $layers = $user.CreateSubKey($LayersKey)
            $now = [string]$layers.GetValue($exe, '')
            $rest = (@($now -split ' ' | Where-Object { $_ -and $_ -notin 'HIGHDPIAWARE', 'DPIUNAWARE', 'GDIDPISCALING' }) -join ' ')
            if ($rest -eq '~') { $rest = '' }
            if (-not $on -and [int]$rec.GetValue('On', 0) -ne 0) {
                $back = if ($now -eq [string]$rec.GetValue('Wrote', '')) { [string]$rec.GetValue('Before', '') } elseif (($now -split ' ') -contains 'HIGHDPIAWARE') { $rest } else { $now }
                if ($back) { $layers.SetValue($exe, $back) } else { $layers.DeleteValue($exe, $false) }
                $rec.SetValue('On', 0); $rec.SetValue('Again', 1)
                Log "Windows display scaling for $([IO.Path]::GetFileName($exe)) is back to what it was."
            } elseif ($on -and [int]$rec.GetValue('Again', 0) -ne 0) {
                $wrote = if ($rest) { "$rest HIGHDPIAWARE" } else { '~ HIGHDPIAWARE' }
                $rec.SetValue('Before', $now); $rec.SetValue('Wrote', $wrote); $rec.SetValue('On', 1); $rec.DeleteValue('Again', $false)
                $layers.SetValue($exe, $wrote)
                Log "Full size on a scaled screen is on again for $([IO.Path]::GetFileName($exe))."
            }
            $layers.Close(); $rec.Close()
        }
    } catch { Log "NOTE: Windows display scaling was left as it is: $($_.Exception.Message)" }
}
function Find-ProfileTool {
    $c = @()
    if ($Store) { $c += (Join-Path $Store 'NAProfile.exe') }
    $c += @(Get-ChildItem -LiteralPath (Join-Path $DataRoot 'builds') -Directory -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | ForEach-Object { Join-Path $_.FullName 'NAProfile.exe' })
    foreach ($p in $c) { if (Test-Path -LiteralPath $p) { return $p } }
    return ''
}

# Removes exactly what one installation record says was added. Reads both record layouts in use:
# the test packages' DirectX 11 one (folderSnapshot, privateDlss) and DirectX 12 one (binSnapshot, existed/backup).
# After an install that stopped half way ($unfinished), only the files that install itself brought in go, damaged or not:
# their places were empty when it began.
function Invoke-Rollback([string] $manifestPath, [string] $evidDir, [switch] $unfinished) {
    if (-not (Test-Path -LiteralPath $manifestPath)) { Log 'No installation record found; nothing to remove.'; return }
    $m = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
    if ($m.restoredUtc) { Log 'Already removed.'; return }
    if ($unfinished) { $m.files = @($m.files | Where-Object { $script:arrived -contains $_.path }) }
    $root = $GameDir.TrimEnd('\')
    $private = Join-Path $root 'NeuralAlias-DLSS'
    $fsrDir = Join-Path $root 'fsr316'
    if ($m.privateDlss) { Assert-PrivateFolder $private }
    foreach ($f in $m.files) {
        $full = [IO.Path]::GetFullPath($f.path); $name = [IO.Path]::GetFileName($full); $dir = [IO.Path]::GetDirectoryName($full)
        $mine = ($dir -ieq $root -and $name -in $Owned) -or
                ($dir -ieq $fsrDir -and $name -in $FsrOwned) -or
                ($full -ieq (Join-Path $private 'nvngx_dlss.dll')) -or
                ($f.component -and $full.StartsWith($root + '\', [StringComparison]::OrdinalIgnoreCase))
        if (-not $mine) { Stop-With 'The installation record does not match this game folder.' 'Nothing was removed. Use Report a Bug so we can look at it.' }
        if ($f.existed -and (-not $f.backup -or -not (Test-Path -LiteralPath $f.backup -PathType Leaf))) { Stop-With "The saved copy of $name is missing." 'Nothing was removed. Use Report a Bug so we can look at it.' }
    }
    foreach ($f in $m.files) {
        if ($unfinished) { break }
        if ([IO.Path]::GetFileName($f.path) -eq 'NeuralAliasHost.ini') { continue } # menu settings are saved into it: no fingerprint guard
        if ($f.deployedHash -and (Test-Path -LiteralPath $f.path) -and (Get-FileHash -LiteralPath $f.path).Hash -ne $f.deployedHash) {
            Stop-With "$([IO.Path]::GetFileName($f.path)) in the game folder changed since NeuralAlias was installed." 'It was left untouched. Use Report a Bug so we can look at it.'
        }
    }
    Step 1
    foreach ($f in $m.files) {
        if (-not (Test-Path -LiteralPath $f.path)) { continue }
        if ([IO.Path]::GetFileName($f.path) -eq 'NeuralAliasHost.ini') { Copy-Item -LiteralPath $f.path -Destination (Join-Path $evidDir 'NeuralAliasHost-saved.ini') -Force }
        if (-not $f.existed) { Remove-Item -LiteralPath $f.path -Force }
    }
    Step 2
    foreach ($f in $m.files) { if ($f.existed) { Copy-Item -LiteralPath $f.backup -Destination $f.path -Force } }
    foreach ($d in @($(if ($m.createdPrivateDirectory) { $private }), $(if ($m.createdFsrDirectory) { $fsrDir }))) {
        if ($d -and (Test-Path -LiteralPath $d -PathType Container) -and @(Get-ChildItem -LiteralPath $d -Force).Count -eq 0) { [IO.Directory]::Delete($d, $false) }
    }
    Step 3
    $before = if ($m.folderSnapshot) { $m.folderSnapshot } else { $m.binSnapshot }
    if ($before) {
        $diff = Compare-Object -ReferenceObject @($before) -DifferenceObject (Get-Snapshot $root)
        if ($diff) { Log ("NOTE: the game folder differs from before the install: " + (($diff | ForEach-Object { "$($_.SideIndicator) $($_.InputObject)" }) -join '; ')) }
        else { Log 'Game folder matches its pre-install snapshot exactly.' }
    }
    $m | Add-Member -NotePropertyName restoredUtc -NotePropertyValue ([DateTime]::UtcNow.ToString('o')) -Force
    $m | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $manifestPath
    Log "Removed: $Title is back to its own files."
}

# No record survives (for example its folder was cleaned away): remove only files that are provably ours.
function Invoke-RollbackWithoutRecord {
    $root = $GameDir.TrimEnd('\')
    if (-not (Test-OurDll (Join-Path $root 'dxgi.dll'))) { Stop-With 'NeuralAlias was not found in this game folder.' 'Press Sync to read the library again.' }
    $ini = Join-Path $root 'NeuralAliasHost.ini'
    if (Test-Path -LiteralPath $ini) { New-Item -ItemType Directory -Force -Path $Evid | Out-Null; Copy-Item -LiteralPath $ini -Destination (Join-Path $Evid 'NeuralAliasHost-saved.ini') -Force }
    Step 1
    foreach ($n in 'dxgi.dll', 'NeuralAliasHost.ini', 'NeuralAliasHost-status.log', 'NeuralAlias-AMD-OpticalFlow-LICENSE.txt', 'NeuralAliasDlaa64.exe') {
        $p = Join-Path $root $n; if (Test-Path -LiteralPath $p -PathType Leaf) { Remove-Item -LiteralPath $p -Force; Log "Removed $p" }
    }
    $private = Join-Path $root 'NeuralAlias-DLSS'
    if (Test-Path -LiteralPath $private -PathType Container) {
        $p = Join-Path $private 'nvngx_dlss.dll'; if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Force }
        if (@(Get-ChildItem -LiteralPath $private -Force).Count -eq 0) { [IO.Directory]::Delete($private, $false) }
    }
    Step 2
    Log 'No installation record was found, so files NeuralAlias may have added under other names (nvngx_dlss.dll, fsr316) were left in place.'
    Step 3
}

$commit = ''
$installStarted = $false
$script:arrived = @() # what this install has put in the game folder so far
try {
    New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
    if ($Label -notmatch '^[A-Za-z0-9-]{1,60}$') { throw 'Label must be letters, digits and dashes.' }
    if ($ProgressFile) { Set-Content -LiteralPath $ProgressFile -Value '' -Encoding ascii }
    Log "---- $Action for $Title ($Label), $Api, parts '$Parts'"
    Step 0
    if (-not (Test-Path -LiteralPath $GameDir -PathType Container)) { Stop-With 'The game folder was not found.' 'Press Sync to read the library again.' }
    $GameDir = (Resolve-Path -LiteralPath $GameDir).ProviderPath
    $gameExe = Join-Path $GameDir $Exe
    Assert-GameClosed

    if ($Action -eq 'Rollback') {
        if ($NoRecord) { Invoke-RollbackWithoutRecord } else { Invoke-Rollback $Manifest $Evid }
        Restore-FgProfile (Find-ProfileTool)
        Set-WindowsScaling $false
        Write-Result $true '' '' ''
        exit 0
    }

    if (-not (Test-Path -LiteralPath $gameExe)) { Stop-With 'The game program was not found in its folder.' 'Press Sync to read the library again.' }
    $package = Get-Content -LiteralPath (Join-Path $Store 'package.json') -Raw | ConvertFrom-Json
    $commit = [string]$package.source_commit
    if ($commit -notmatch '^[0-9a-f]{7,40}$') { Stop-With 'This installer does not name its build.' 'Download the installer again.' }
    $want = @($Parts -split ',' | ForEach-Object { $_.Trim().ToLowerInvariant() } | Where-Object { $_ })
    $wantDlss = $want -contains 'dlss'; $wantFsr = $want -contains 'fsr'
    if (-not ($wantDlss -or $wantFsr)) { Stop-With 'Nothing was selected to install.' 'Choose DLSS or FSR 3.1, then press Install.' }

    # The build is kept in one place on this PC, one folder per build, so a game never depends on the folder
    # the installer was started from. NVIDIA's Frame Generation and Neural Rendering files are read from there.
    $build = Join-Path (Join-Path $DataRoot 'builds') $commit.Substring(0, 7)
    foreach ($f in $package.files) {
        $rel = [string]$f.name
        if (-not $rel -or [IO.Path]::IsPathRooted($rel) -or $rel -match '(^|[\\/])\.\.([\\/]|$)') { Stop-With 'The installer names a file outside its own folder.' 'Download the installer again.' }
        $dst = Join-Path $build $rel
        if ((Test-Path -LiteralPath $dst) -and (Get-FileHash -LiteralPath $dst).Hash -eq $f.sha256) { continue }
        $src = Join-Path $Store $rel
        if (-not (Test-Path -LiteralPath $src) -or (Get-FileHash -LiteralPath $src).Hash -ne $f.sha256) { Stop-With "A file of this installer is missing or damaged: $rel." 'Download the installer again. Nothing was changed.' }
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dst) | Out-Null
        Copy-Item -LiteralPath $src -Destination $dst -Force
        if ((Get-FileHash -LiteralPath $dst).Hash -ne $f.sha256) { Stop-With "Copying $rel did not come out right." 'Try again. Nothing was changed in the game.' }
    }
    $names = @($package.files | ForEach-Object { ([string]$_.name).Replace('/', '\') })
    $flavour = if ($Api -eq 'Dx12') { 'dx12' } else { 'dx11' }
    $dllRel = "$flavour\NeuralAliasDXGI.dll"
    if ($names -notcontains $dllRel) { Stop-With "This build has no program for $(if ($Api -eq 'Dx12') { 'DirectX 12' } else { 'DirectX 11' }) games." 'Use Report a Bug so we can look at it.' }
    $dll = Join-Path $build $dllRel
    $gameBits = Bits (Get-PEMachine $gameExe); $proxyBits = Bits (Get-PEMachine $dll)
    Log "Build $commit. Game is $gameBits, program is $proxyBits."
    if ($gameBits -ne $proxyBits) { Stop-With "This is a $gameBits game and this build of NeuralAlias is $proxyBits." 'This game cannot be used with this build. Nothing was changed.' }
    $sdkDll = Join-Path $build 'nvngx_dlss.dll'
    $haveDlss = $wantDlss -and ($names -contains 'nvngx_dlss.dll')
    if ($wantDlss -and -not $haveDlss) { Stop-With 'This build does not carry the DLSS files.' 'Choose FSR 3.1, or use an installer that includes DLSS.' }
    $fsrFiles = @(if ($wantFsr) { $FsrOwned | Where-Object { $names -contains "fsr316\$_" } })
    if ($wantFsr -and $fsrFiles.Count -lt 2) { Stop-With 'This build does not carry the FSR 3.1 files.' 'Choose DLSS, or use an installer that includes FSR 3.1.' }

    # The level on screen chooses the DLSS model, so no letter is carried over.
    # Keep the player's existing picture settings when updating.
    $keep = @{ sharpness = '100'; mip_bias = '-1.0'; flow_loosen = '50' }
    if (Test-Path -LiteralPath $Manifest) {
        $old = Get-Content -LiteralPath $Manifest -Raw | ConvertFrom-Json
        if (-not $old.restoredUtc) { Log 'An earlier install of this game is recorded: removing it first.'; Invoke-Rollback $Manifest $Evid; Step 0 }
        $saved = Join-Path $Evid 'NeuralAliasHost-saved.ini'
        if (Test-Path -LiteralPath $saved) {
            $j2 = [regex]::Match((Get-Content -LiteralPath $saved -Raw), '(?ms)^\[j2\](.*?)(^\[|\z)').Groups[1].Value
            foreach ($k in @($keep.Keys)) { $mm = [regex]::Match($j2, "(?m)^$k=([^\r\n]+)"); if ($mm.Success) { $keep[$k] = $mm.Groups[1].Value.Trim() } }
        }
        Move-Item -LiteralPath $Evid -Destination ($Evid + '-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
    }
    Restore-FgProfile (Join-Path $build 'NAProfile.exe')
    New-Item -ItemType Directory -Force -Path $Evid | Out-Null

    # Files under names only NeuralAlias uses, with its program gone, are what an earlier version left behind. A DLSS
    # file goes with them only when it is byte for byte one of our own copies. They are moved beside this install's
    # record, once nothing else stands in the way.
    $leftover = @()
    if (-not (Test-Path -LiteralPath (Join-Path $GameDir 'dxgi.dll'))) {
        $ourNames = @('NeuralAliasHost.ini', 'NeuralAliasDlaa64.exe', 'NeuralAlias-AMD-OpticalFlow-LICENSE.txt')
        $beside = Join-Path $GameDir 'nvngx_dlss.dll'
        if ((Test-Path -LiteralPath (Join-Path $GameDir 'NeuralAliasHost.ini') -PathType Leaf) -and (Test-Path -LiteralPath $beside -PathType Leaf)) {
            $size = (Get-Item -LiteralPath $beside).Length
            $copies = @(Get-ChildItem -Path (Join-Path $DataRoot 'builds\*\nvngx_dlss.dll') -File -ErrorAction SilentlyContinue | Where-Object { $_.Length -eq $size })
            if ($copies -and (@($copies | ForEach-Object { (Get-FileHash -LiteralPath $_.FullName).Hash }) -contains (Get-FileHash -LiteralPath $beside).Hash)) { $ourNames += 'nvngx_dlss.dll' }
        }
        $leftover = @($ourNames | Where-Object { Test-Path -LiteralPath (Join-Path $GameDir $_) -PathType Leaf })
    }

    $private = Join-Path $GameDir 'NeuralAlias-DLSS'
    $privateDlss = $haveDlss -and ($leftover -notcontains 'nvngx_dlss.dll') -and (Test-Path -LiteralPath (Join-Path $GameDir 'nvngx_dlss.dll') -PathType Leaf)
    $createPrivateDirectory = $false
    $dlssDest = 'nvngx_dlss.dll'
    if ($privateDlss) { Assert-PrivateFolder $private; $createPrivateDirectory = -not (Test-Path -LiteralPath $private); $dlssDest = 'NeuralAlias-DLSS\nvngx_dlss.dll' }
    $inTheWay = @('dxgi.dll', 'd3d11.dll', 'NeuralAliasHost.ini', 'NeuralAliasDlaa64.exe', 'NeuralAlias-AMD-OpticalFlow-LICENSE.txt')
    if ($haveDlss) { $inTheWay += $dlssDest }
    if ($fsrFiles) { $inTheWay += 'fsr316' }
    $inTheWay = @($inTheWay | Where-Object { $leftover -notcontains $_ })
    foreach ($n in $inTheWay) {
        if (Test-Path -LiteralPath (Join-Path $GameDir $n)) {
            $ours = $n -eq 'dxgi.dll' -and (Test-OurDll (Join-Path $GameDir $n))
            if ($ours) { Stop-With 'NeuralAlias is already in this game folder.' 'Press Sync, then use Uninstall first.' }
            Stop-With "$n already exists in the game folder. NeuralAlias never replaces a game's files or another add-on." "Remove the add-on that put $n there, then press Sync. Nothing was changed."
        }
    }

    foreach ($n in $leftover) {
        $aside = Join-Path $Evid 'left-behind'
        New-Item -ItemType Directory -Force -Path $aside | Out-Null
        Move-Item -LiteralPath (Join-Path $GameDir $n) -Destination (Join-Path $aside $n) -Force
        Log "Left behind by an earlier NeuralAlias, moved to ${aside}: $n"
    }

    # The settings file. DirectX 11 and DirectX 12 games each get the settings the test packages proved on that kind.
    # The before/after Loupe window (Looking Glass) is switched on in both.
    $ini = Join-Path $Evid 'NeuralAliasHost.ini'
    $head = @"
[host]
build_commit=$commit
executable=$Exe
graphics_api=$(if ($Api -eq 'Dx12') { 'auto' })
start_after_factory=1
startup_log=$Evid\startup.log
status_log=$Evid\status.log
enabled=1
tag=NeuralAlias ($Title)
installed_parts=$(if ($haveDlss -and $fsrFiles) { 'dlss,fsr' } elseif ($haveDlss) { 'dlss' } else { 'fsr' })
[overlay]
enabled=1
menu=glass
looking_glass=1
[settings]
scope=$Label
[fsr]
enabled=0
replace=0
[xess]
enabled=0
replace=0
[dlss]
enabled=0
[nr]
enabled=0
[motion]
enabled=0
[fg]
enabled=0
live=1
search_path=$build
[diagnostics]
camera_inputs=1
"@
    $body = if ($Api -eq 'Dx12') { @"
[present]
proxy=0
render_small=0
native_hud=0
present_dlaa=0
size_probe=0
fullscreen_borderless=1
[adapter]
enabled=1
[observe]
profile_hooks=0
usage_log=1
producers=1
early_install=1
[discovery]
enabled=1
read_only=1
log=$Evid\discovery.jsonl
[j2]
enabled=1
depth_reads=1
native_scale=0
draw_replay=1
scale_mode=0
window=0
read_hook=0
flow=1
flow_loosen=$($keep['flow_loosen'])
mip_bias=$($keep['mip_bias'])
mip_bias_live=1
sharpness=$($keep['sharpness'])
preset=auto
preset_v2=auto
route=auto
capture_frames=12
capture_auto=0
capture_cooldown_seconds=20
"@ } else { @"
[dx11on12]
enabled=0
[native11]
enabled=1
[present]
proxy=0
render_small=0
native_hud=0
present_dlaa=0
size_probe=0
fullscreen_borderless=1
dx11_proxy=1
[adapter]
enabled=0
[observe]
profile_hooks=0
usage_log=1
producers=0
early_install=0
[discovery]
enabled=0
read_only=1
log=$Evid\discovery.jsonl
[j2]
enabled=1
native_scale=0
draw_replay=0
scale_mode=0
window=0
read_hook=0
flow=0
flow_loosen=$($keep['flow_loosen'])
mip_bias=$($keep['mip_bias'])
mip_bias_live=1
sharpness=$($keep['sharpness'])
preset=auto
preset_v2=auto
route=auto
capture_frames=12
capture_auto=0
capture_cooldown_seconds=20
"@ }
    # A program or Windows user name with other letters than English ones came out as "????", and NeuralAlias never started.
    $text = $head + "`r`n" + $body
    $text | Set-Content -LiteralPath $ini -Encoding $(if ($text -match '[^\x00-\x7F]') { 'Unicode' } else { 'ascii' })

    $core = [ordered]@{ 'dxgi.dll' = $dll; 'NeuralAliasHost.ini' = $ini }
    $lic = Join-Path $build 'AMD-OpticalFlow-LICENSE.txt'
    if (Test-Path -LiteralPath $lic) { $core['NeuralAlias-AMD-OpticalFlow-LICENSE.txt'] = $lic }
    $picked = [ordered]@{}
    if ($haveDlss) { $picked[$dlssDest] = $sdkDll }
    foreach ($n in $fsrFiles) { $picked["fsr316\$n"] = Join-Path $build "fsr316\$n" }
    $files = @()
    foreach ($n in $core.Keys) { $files += @{ path = (Join-Path $GameDir $n); source = $core[$n]; deployedHash = (Get-FileHash -LiteralPath $core[$n]).Hash; picked = $false } }
    foreach ($n in $picked.Keys) { $files += @{ path = (Join-Path $GameDir $n); source = $picked[$n]; deployedHash = (Get-FileHash -LiteralPath $picked[$n]).Hash; picked = $true } }
    $partList = @(); if ($haveDlss) { $partList += 'dlss' }; if ($fsrFiles) { $partList += 'fsr' }
    $createFsrDirectory = [bool]$fsrFiles
    @{ createdUtc = [DateTime]::UtcNow.ToString('o'); sourceCommit = $commit; installer = $true; api = $Api
       parts = $partList
       gameBits = $gameBits; proxyBits = $proxyBits; dlssRuntime = $haveDlss; gameDir = $GameDir; exe = $Exe; title = $Title
       privateDlss = $privateDlss; createdPrivateDirectory = $createPrivateDirectory; createdFsrDirectory = $createFsrDirectory
       folderSnapshot = (Get-Snapshot $GameDir); gameExeHash = (Get-FileHash -LiteralPath $gameExe).Hash; files = $files } |
        ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $Manifest
    $installStarted = $true
    Step 1
    foreach ($f in @($files | Where-Object { -not $_.picked })) {
        [IO.File]::Copy($f.source, $f.path, $false); $script:arrived += $f.path
    }
    Step 2
    if ($createPrivateDirectory) { New-Item -ItemType Directory -Path $private -ErrorAction Stop | Out-Null }
    if ($createFsrDirectory) { New-Item -ItemType Directory -Path (Join-Path $GameDir 'fsr316') -ErrorAction Stop | Out-Null }
    foreach ($f in @($files | Where-Object { $_.picked })) {
        [IO.File]::Copy($f.source, $f.path, $false); $script:arrived += $f.path
    }
    Step 3
    foreach ($f in $files) {
        if ((Get-FileHash -LiteralPath $f.path).Hash -ne $f.deployedHash) { Stop-With "$([IO.Path]::GetFileName($f.path)) did not arrive in the game folder intact." 'Everything was put back the way it was. Try again.' }
    }
    $installStarted = $false
    Log "READY: build $commit installed for $Title in $GameDir."
    Set-WindowsScaling $true
    Write-Result $true '' '' $commit
    exit 0
} catch {
    $msg = $_.Exception.Message
    $failedAt = $script:step
    $stuck = $false
    if ($installStarted) { try { Invoke-Rollback $Manifest $Evid -unfinished } catch { $stuck = $true; Log "Putting the folder back did not finish: $($_.Exception.Message)" } }
    $script:step = $failedAt
    $why = 'The step could not finish.'; $todo = 'Nothing was left half done. Try again, or use Save a report.'
    if ($msg -match '^NA\|([^|]*)\|(.*)$') { $why = $Matches[1]; $todo = $Matches[2] }
    elseif ($_.Exception -is [UnauthorizedAccessException] -or $msg -match 'denied') { $why = "Windows did not allow changes in the game's folder."; $todo = 'Close the game and its launcher, then try again. Everything was put back the way it was.' }
    elseif ($_.Exception -is [IO.IOException]) { $why = "A file in the game's folder is in use."; $todo = 'Close the game and its launcher, then try again. Everything was put back the way it was.' }
    if ($stuck) { $todo = "Some of NeuralAlias's files are still in the game folder. Close the game and its launcher, press Sync, then use Uninstall." }
    Log "STOPPED at step ${failedAt}: $msg"
    Write-Result $false $why $todo $commit
    exit 1
}
