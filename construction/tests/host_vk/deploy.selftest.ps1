# Run in a child Windows PowerShell process. No game or loader registry path is used.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$BuildDir,[Parameter(Mandatory)][string]$WorkDir,[switch]$IsolatedProcess)
if (-not $IsolatedProcess) {
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $PSCommandPath -BuildDir $BuildDir -WorkDir $WorkDir -IsolatedProcess
    if ($LASTEXITCODE) { throw 'Isolated deployment test failed.' }
    return
}
$ErrorActionPreference='Stop'
Set-StrictMode -Version Latest
$id=[Guid]::NewGuid().ToString('N')
$root=Join-Path ([IO.Path]::GetFullPath($WorkDir)) "deploy-selftest-$id"
$testKey="HKEY_CURRENT_USER\Software\NeuralAliasVulkanSelftest-$id"
$registryPath="Registry::$testKey"
$game=Join-Path $root 'game'
$package=Join-Path $root 'package'
$exe=Join-Path $game 'NeuralAliasSelfTest.exe'
$previousLocal=$env:LOCALAPPDATA
$previousImplicit=$env:VK_IMPLICIT_LAYER_PATH
function Assert-VulkanTest([bool]$condition,[string]$message) {
    if (-not $condition) { throw "FAIL $message" }
    Write-Output "PASS $message"
}
New-Item -ItemType Directory -Force -Path $game,$package | Out-Null
foreach($name in 'NeuralAliasVulkan.dll','NeuralAliasVulkan.json','nvngx_dlss.dll') {
    Copy-Item -LiteralPath (Join-Path $BuildDir $name) -Destination $package
}
$script=(Resolve-Path (Join-Path $PSScriptRoot '..\..\scripts\deploy-vulkan.ps1')).Path
Set-Content -LiteralPath $exe -Value 'fixture'
$proxy=Join-Path $game 'dxgi.dll'
$dx=Join-Path $game 'NeuralAliasHost.ini'
Set-Content -LiteralPath $proxy -Value 'foreign proxy'
Set-Content -LiteralPath $dx -Value '[native11]','enabled=1'
$hashes=@((Get-FileHash -LiteralPath $proxy).Hash,(Get-FileHash -LiteralPath $dx).Hash)
New-Item -Path $registryPath | Out-Null
try {
    # Shadow HKCU for this invocation. Registry:: remains available for cleanup.
    Remove-PSDrive -Name HKCU -Scope Global -Force
    New-PSDrive -Name HKCU -Scope Local -PSProvider Registry -Root $testKey -ErrorAction Stop | Out-Null
    Assert-VulkanTest ((Get-Item HKCU:\).Name -eq $testKey) 'installer registry is redirected to the disposable test key'
    $env:LOCALAPPDATA=Join-Path $root 'appdata'
    # The loader probe is read-only. Select the disposable manifest in this child process.
    $env:VK_IMPLICIT_LAYER_PATH=Join-Path $env:LOCALAPPDATA 'NeuralAlias\vulkan\layer'
    $logs=Join-Path $env:LOCALAPPDATA 'NeuralAlias\vulkan'
    New-Item -Type Directory -Force -Path $logs | Out-Null
    Set-Content -LiteralPath (Join-Path $logs 'historic.log') -Value 'unrelated previous run'
    & $script -Action Install -PackageRoot $package -GameExe $exe -Jitter
    $ini="$exe.NeuralAliasVulkan.ini"
    $reg='HKCU:\Software\Khronos\Vulkan\ImplicitLayers'
    $layerJson=Join-Path $logs 'layer\NeuralAliasVulkan.json'
    Assert-VulkanTest ((Test-Path -LiteralPath $ini) -and ((Get-ItemPropertyValue -LiteralPath $reg -Name $layerJson) -eq 0)) 'per-executable config and isolated layer registration exist'
    & $script -Action Status -PackageRoot $package
    Set-Content -LiteralPath (Join-Path $logs 'fixture.log') -Value "NeuralAlias Vulkan layer: on ($ini), pid 1"
    & $script -Action Collect -PackageRoot $package
    Assert-VulkanTest ((Test-Path (Join-Path $package 'logs\fixture.log')) -and -not (Test-Path (Join-Path $package 'logs\historic.log'))) 'collection includes only the matching fixture log'
    Set-ItemProperty -LiteralPath $reg -Name $layerJson -Value 1
    $refused=$false
    try { & $script -Action Rollback -PackageRoot $package } catch { $refused=$_.Exception.Message -like 'Shared Vulkan files or registration changed*' }
    Assert-VulkanTest ($refused -and (Test-Path $layerJson)) 'rollback preserves a changed registration and its layer'
    Set-ItemProperty -LiteralPath $reg -Name $layerJson -Value 0
    & $script -Action Rollback -PackageRoot $package
    Assert-VulkanTest (-not (Test-Path -LiteralPath $ini) -and -not (Test-Path -LiteralPath $layerJson) -and $null -eq (Get-ItemProperty -LiteralPath $reg -Name $layerJson -ErrorAction SilentlyContinue)) 'rollback removed the owned layer registration, files and Vulkan configuration'
    Assert-VulkanTest (((Get-FileHash -LiteralPath $proxy).Hash -eq $hashes[0]) -and ((Get-FileHash -LiteralPath $dx).Hash -eq $hashes[1]) -and (Test-Path (Join-Path $logs 'historic.log'))) 'existing DirectX proxy, settings, and historical log survived'
} finally {
    $env:LOCALAPPDATA=$previousLocal
    $env:VK_IMPLICIT_LAYER_PATH=$previousImplicit
    $target=(Get-Item -LiteralPath $registryPath).Name
    if ($target -ne $testKey -or $target -notmatch '^HKEY_CURRENT_USER\\Software\\NeuralAliasVulkanSelftest-[0-9a-f]{32}$') { throw "Unexpected cleanup path $target" }
    Remove-Item -LiteralPath $registryPath -Recurse -Force
}
