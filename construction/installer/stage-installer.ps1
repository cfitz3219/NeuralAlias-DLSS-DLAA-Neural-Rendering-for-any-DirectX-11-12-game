# Puts a ready-to-run desktop installer folder together on the build PC.
#   -Installer   folder holding NeuralAliasInstaller.exe with its ui, engine and catalog.json (the build output)
#   -Dx11Dll     NeuralAliasDXGI.dll for DirectX 11 games (the plain build)
#   -Dx12Dll     NeuralAliasDXGI.dll for DirectX 12 games (built with NA_GAME_ADAPTER_LIB=na_discovery_diagnostics)
#   -ThirdParty  a folder that already holds NVIDIA's and AMD's files as the test packages carry them:
#                nvngx_dlss.dll, nvngx_dlssg.dll, nvngx_dlssnr.dll, fsr316\, AMD-OpticalFlow-LICENSE.txt
#   -NAProfile   NAProfile.exe (puts the Frame Generation driver entry back on uninstall)
#   -Commit      the build these files were made from
# NVIDIA's and AMD's files are copied from the PC, never from this repository. The Report a Bug mail account
# is copied from -MailFile when that file exists; it is never committed.
param(
    [Parameter(Mandatory = $true)] [string] $Installer,
    [Parameter(Mandatory = $true)] [string] $Dx11Dll,
    [string] $Dx12Dll = '',
    [Parameter(Mandatory = $true)] [string] $ThirdParty,
    [string] $NAProfile = '',
    [Parameter(Mandatory = $true)] [string] $Commit,
    [string] $Out = '',
    [string] $MailFile = (Join-Path $env:USERPROFILE 'Documents\NeuralAliasAbundance-SDKs\bug-report-gmail.txt'))
$ErrorActionPreference = 'Stop'
if ($Commit -notmatch '^[0-9a-f]{7,40}$') { throw 'Commit must be a build hash.' }
if (-not $Out) { $Out = Join-Path $env:USERPROFILE ("Documents\NeuralAlias-Installer-" + $Commit.Substring(0, 7)) }
if ((Split-Path -Leaf $Out) -notmatch '^NeuralAlias-Installer-[0-9a-f]{7}(-[a-z0-9]+)?$') { throw "Refusing to write to $Out. The folder must be named NeuralAlias-Installer-<build>." }
if (Test-Path -LiteralPath $Out) { throw "$Out already exists. Choose another -Out (for example add -b) or remove it yourself." }
foreach ($need in 'NeuralAliasInstaller.exe', 'ui\index.html', 'ui\app.js', 'ui\style.css', 'ui\fonts\OFL.txt', 'engine\na-engine.ps1', 'engine\na-bug-report.ps1', 'catalog.json') {
    if (-not (Test-Path -LiteralPath (Join-Path $Installer $need))) { throw "The installer build is incomplete: $need is missing in $Installer." }
}
function Get-PEMachine([string] $path) {
    $fs = [IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
    try { $br = New-Object IO.BinaryReader($fs); $fs.Position = 0x3c; $pe = $br.ReadInt32(); $fs.Position = $pe + 4; return $br.ReadUInt16() } finally { $fs.Dispose() }
}
if ((Get-PEMachine $Dx11Dll) -ne 0x8664) { throw "-Dx11Dll is not a 64-bit program: $Dx11Dll" }
if ($Dx12Dll -and (Get-PEMachine $Dx12Dll) -ne 0x8664) { throw "-Dx12Dll is not a 64-bit program: $Dx12Dll" }
if ($Dx12Dll -and (Get-FileHash -LiteralPath $Dx12Dll).Hash -eq (Get-FileHash -LiteralPath $Dx11Dll).Hash) { throw 'The DirectX 12 program is the same file as the DirectX 11 one. DirectX 12 games need the build with the game adapter.' }

New-Item -ItemType Directory -Path $Out | Out-Null
Copy-Item -LiteralPath (Join-Path $Installer 'NeuralAliasInstaller.exe') -Destination $Out
Copy-Item -LiteralPath (Join-Path $Installer 'catalog.json') -Destination $Out
Copy-Item -LiteralPath (Join-Path $Installer 'ui') -Destination $Out -Recurse
Copy-Item -LiteralPath (Join-Path $Installer 'engine') -Destination $Out -Recurse
$store = Join-Path $Out 'store'
New-Item -ItemType Directory -Path (Join-Path $store 'dx11') | Out-Null
Copy-Item -LiteralPath $Dx11Dll -Destination (Join-Path $store 'dx11\NeuralAliasDXGI.dll')
if ($Dx12Dll) { New-Item -ItemType Directory -Path (Join-Path $store 'dx12') | Out-Null; Copy-Item -LiteralPath $Dx12Dll -Destination (Join-Path $store 'dx12\NeuralAliasDXGI.dll') }
foreach ($n in 'nvngx_dlss.dll', 'nvngx_dlssg.dll', 'nvngx_dlssnr.dll', 'AMD-OpticalFlow-LICENSE.txt') {
    $src = Join-Path $ThirdParty $n
    if (Test-Path -LiteralPath $src) { Copy-Item -LiteralPath $src -Destination $store } else { Write-Host "NOTE: $n is not in $ThirdParty; this installer will not carry it." -ForegroundColor Yellow }
}
$fsr = Join-Path $ThirdParty 'fsr316'
if (Test-Path -LiteralPath $fsr -PathType Container) {
    New-Item -ItemType Directory -Path (Join-Path $store 'fsr316') | Out-Null
    foreach ($n in 'amd_fidelityfx_upscaler_dx12.dll', 'amd_fidelityfx_framegeneration_dx12.dll', 'LICENSE.md') {
        if (Test-Path -LiteralPath (Join-Path $fsr $n)) { Copy-Item -LiteralPath (Join-Path $fsr $n) -Destination (Join-Path $store 'fsr316') }
    }
} else { Write-Host "NOTE: no fsr316 folder in $ThirdParty; this installer will not offer FSR 3.1." -ForegroundColor Yellow }
if ($NAProfile -and (Test-Path -LiteralPath $NAProfile)) { Copy-Item -LiteralPath $NAProfile -Destination (Join-Path $store 'NAProfile.exe') }

$files = @(Get-ChildItem -LiteralPath $store -Recurse -File | ForEach-Object {
    [ordered]@{ name = $_.FullName.Substring($store.Length + 1); sha256 = (Get-FileHash -LiteralPath $_.FullName).Hash; bytes = $_.Length } })
[ordered]@{ source_commit = $Commit; architecture = 'x64'; made = (Get-Date).ToUniversalTime().ToString('o'); files = $files } |
    ConvertTo-Json -Depth 5 | Set-Content -LiteralPath (Join-Path $store 'package.json') -Encoding UTF8
if (Test-Path -LiteralPath $MailFile) { Copy-Item -LiteralPath $MailFile -Destination (Join-Path $Out 'mail.dat'); Write-Host 'Report a Bug: the mail account file was copied in.' }
else { Write-Host "NOTE: $MailFile not found; Report a Bug will say it is not set up." -ForegroundColor Yellow }
@"
NeuralAlias desktop installer, build $($Commit.Substring(0, 7))

Start NeuralAliasInstaller.exe. Keep this folder whole; the program reads the folders beside it.
What it does to a game folder is written to %LOCALAPPDATA%\NeuralAlias\installer\install-log.txt.
The test packages' numbered .cmd files keep working beside it.
"@ | Set-Content -LiteralPath (Join-Path $Out 'READ-ME.txt') -Encoding UTF8
Write-Host "Staged: $Out" -ForegroundColor Green
$files | ForEach-Object { '{0,14:N0}  {1}' -f $_.bytes, $_.name }
