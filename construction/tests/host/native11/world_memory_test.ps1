param([Parameter(Mandatory)] [string] $Fixture)

$ErrorActionPreference = 'Stop'
$scope = [guid]::NewGuid().ToString('N')
foreach ($phase in 'train', 'relaunch', 'stale') {
    Write-Output "World launch memory fixture $phase, scope RefereeMemory-$scope"
    & $Fixture --world-direct $phase $scope
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
