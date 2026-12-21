# Offline integration test, run with Windows PowerShell and Node.js.
$ErrorActionPreference = 'Stop'
$work = Join-Path ([IO.Path]::GetTempPath()) ('na-report-test-' + [guid]::NewGuid().ToString('N'))
$null = New-Item -ItemType Directory -Path "$work\runs\fixture", "$work\installer"
try {
    $script = Join-Path $PSScriptRoot '..\..\installer\engine\na-bug-report.ps1'
    $copy = Join-Path $work 'offline.ps1'
    $source = [IO.File]::ReadAllText($script)
    $mock = @'
function Invoke-RestMethod {
    param($Method, $Uri, $ContentType, $Body, $TimeoutSec)
    if ($Method -ne 'Post' -or $Uri -notlike 'https://script.google.com/macros/s/*/exec') { throw 'Unexpected endpoint' }
    [IO.File]::WriteAllBytes("$DataRoot\post.json", $Body)
    switch ($Build) {
        'reject' { return @{ok = $false; reason = 'quota'} }
        'wrong'  { return @{ok = $true; id = 'NA-WRONG'} }
        'page'   { return '<html>Sign in</html>' }
        'error'  { throw 'synthetic failure' }
        default  { return @{ok = $true; id = $id} }
    }
}
'@
    $start = $source.IndexOf('function Write-Result')
    if ($start -lt 0) { throw 'Missing test insertion point' }
    $source = $source.Insert($start, $mock + [Environment]::NewLine)
    $source = $source -replace '(?m)^\$deployment = .+$', ('$deployment = ''' + ('x' * 64) + '''')
    if ($source.Contains('AKfy')) { throw 'Test copy must never use the deployed web app' }
    [IO.File]::WriteAllText($copy, $source)
    $log = "$work\runs\fixture\status-42.log"
    [IO.File]::WriteAllText($log, "Synthetic $env:USERNAME")
    $old = (Get-Date).AddDays(-2)
    $game = "$work\runs\fixture"
    $legacy = (New-Item -ItemType Directory -Path "$work\older-build").FullName
    foreach ($name in 'startup-7.log','status-7.log','status-8.log','status-99.log','NeuralAlias-crash-7-seen.txt','NeuralAlias-dred-8.txt') {
        [IO.File]::WriteAllText("$game\$name", 'synthetic')
        [IO.File]::SetLastWriteTime("$game\$name", $old)
    }
    [IO.File]::WriteAllText("$legacy\status.log", 'legacy')
    [IO.Directory]::SetLastWriteTime($legacy, $old)
    [IO.File]::WriteAllText("$game\NeuralAlias-crash-99.txt", 'expired')
    [IO.File]::SetLastWriteTime("$game\NeuralAlias-crash-99.txt", (Get-Date).AddDays(-9))
    [IO.File]::WriteAllText("$work\runs\fixture\mail.dat", 'DO_NOT_SEND')
    [IO.File]::WriteAllText("$work\words.txt", "Test $([char]0x2713)")
    $resultFile = "$work\installer\result.json"
    $stamp = "$work\installer\last-report.txt"
    foreach ($case in 'reject','wrong','page','error','accept','cooldown') {
        & $copy -MessageFile "$work\words.txt" -DataRoot $work -Build $case -ResultFile $resultFile -Reply 'tester@example.invalid'
        $result = [IO.File]::ReadAllText($resultFile) | ConvertFrom-Json
        if ($result.ok -ne ($case -eq 'accept')) { throw "Bad result for $case" }
        if ($case -eq 'cooldown' -and $result.why -notlike '*moment ago*') { throw 'Cooldown missing' }
        if ((Test-Path -LiteralPath $stamp) -ne ($case -in 'accept','cooldown')) { throw "Bad receipt for $case" }
    }
    $raw = [IO.File]::ReadAllText("$work\post.json")
    $request = $raw | ConvertFrom-Json
    $expected = @('fixture__status-42.log','installer__install-log.txt','older-build__status.log',
        'fixture__startup-7.log','fixture__status-7.log','fixture__status-8.log',
        'fixture__NeuralAlias-crash-7-seen.txt','fixture__NeuralAlias-dred-8.txt')
    if (Compare-Object $expected @($request.files.name)) { throw 'Missing or unexpected crash/legacy files' }
    if ($request.files[0].name -notmatch '-(7|8)(-seen)?\.') { throw 'Crash logs lost priority' }
    if ($raw.Contains('DO_NOT_SEND') -or $raw.Contains('synthetic failure') -or
        $raw.Contains("Synthetic $env:USERNAME") -or !$raw.Contains([char]0x2713)) { throw 'Data selection or redaction failed' }
    & node "$PSScriptRoot\test.cjs" "$work\post.json"
    if ($LASTEXITCODE) { throw 'Service contract test failed' }
    Write-Output 'Passed offline Windows sender, redaction, receipt, failure and cooldown checks.'
} finally {
    if ((Split-Path -Leaf $work) -match '^na-report-test-[0-9a-f]{32}$' -and
        (Split-Path -Parent $work) -eq [IO.Path]::GetTempPath().TrimEnd('\')) {
        Remove-Item -LiteralPath $work -Recurse -Force
    }
}
