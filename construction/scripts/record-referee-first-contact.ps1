[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $StatusLog,
    [Parameter(Mandatory)] [ValidatePattern('^[0-9a-fA-F]{7,40}$')] [string] $Commit,
    [Parameter(Mandatory)] [string] $Game,
    [Parameter(Mandatory)] [ValidateSet('Pass', 'Fail', 'Inconclusive')] [string] $Result,
    [Parameter(Mandatory)] [string] $Observed,
    [datetime] $RunDate = (Get-Date),
    [string] $OutputDirectory = (Join-Path ([Environment]::GetFolderPath('MyDocuments')) 'NeuralAlias-Construction\log')
)

$ErrorActionPreference = 'Stop'
$source = Get-Item -LiteralPath $StatusLog
if ($source.PSIsContainer) { throw 'The status log must be a file.' }
$receipt = Get-FileHash -Algorithm SHA256 -LiteralPath $source.FullName
$lines = @(Get-Content -LiteralPath $source.FullName)
if ((Get-FileHash -Algorithm SHA256 -LiteralPath $source.FullName).Hash -ne $receipt.Hash) {
    throw 'The status log changed during the read. Use the completed run.'
}
$inquiry = @($lines | Where-Object { $_ -match '\bsrc=code referee_inquiry\b' })
$ledger = @($lines | Where-Object { $_ -match '\bsrc=code referee_ledger\b' })
if ($Result -eq 'Pass') {
    if (!$inquiry.Count -or !$ledger.Count) {
        throw 'A pass needs both inquiry and ledger evidence.'
    }
    if (($ledger -join "`n") -match '\b(overlaps|rapid|exposed_unqualified)=[1-9]\d*\b') {
        throw 'The ledger contains an overlapping experiment, rapid change, or unqualified picture. Preserve the result as a failure.'
    }
}

$name = ($Game -replace '[^\p{L}\p{N} _.-]', '_').Trim(' ', '.')
if (!$name) { throw 'Supply a game name.' }
$day = $RunDate.ToString('yyyy-MM-dd')
$path = Join-Path $OutputDirectory "$day first contact $name.md"
$report = @(
    "# First contact with $Game"
    ''
    "Run date $day. Frozen build $Commit. Result **$Result**."
    ''
    '## Played result'
    ''
    $Observed
    ''
    '## Referee evidence'
    ''
    "Status log $($source.FullName)"
    "SHA-256 $($receipt.Hash)"
    ''
    "$($inquiry.Count) inquiry lines and $($ledger.Count) ledger lines."
    ''
    '~~~text'
    ($lines | Where-Object { $_ -match '\bsrc=code referee_(inquiry|ledger)\b' })
    '~~~'
)
# CreateNew also protects the original result if two copies run concurrently.
$file = [IO.File]::Open($path, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::Read)
try {
    $encoding = [Text.UTF8Encoding]::new($false)
    $bytes = $encoding.GetBytes(($report -join "`n") + "`n")
    $file.Write($bytes, 0, $bytes.Length)
} finally {
    $file.Dispose()
}
Get-Item -LiteralPath $path
