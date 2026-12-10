[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $StatusLog,
    [string] $StartupLog,
    [Parameter(Mandatory)] [ValidatePattern('^[0-9a-fA-F]{7,40}$')] [string] $Commit,
    [Parameter(Mandatory)] [string] $Game,
    [Parameter(Mandatory)] [ValidateSet('Pass', 'Fail', 'Inconclusive')] [string] $Result,
    [Parameter(Mandatory)] [string] $Observed,
    [switch] $HudIntact,
    [switch] $MenuRecovered,
    [switch] $ScopeOrMapRecovered,
    [switch] $EffectStayedOrRecovered,
    [ValidateRange(0, 86400)] [int] $SmoothSeconds,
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
    if (!$HudIntact -or !$MenuRecovered -or !$ScopeOrMapRecovered -or !$EffectStayedOrRecovered -or $SmoothSeconds -lt 600) {
        throw 'A pass requires an intact HUD, an effect that stays active or returns through the menu and scope or map, and ten observed smooth minutes.'
    }
    if (($ledger -join "`n") -match '\b(overlaps|rapid|exposed_unqualified)=[1-9]\d*\b') {
        throw 'The ledger recorded an overlapping experiment, rapid change, or unqualified picture.'
    }
    $verification = @($ledger | Where-Object { $_ -match '\bverification=1\b' })
    $pattern = '\bverification=1 pid=(?<pid>\d+) first_ms=(?<first>\d+) present_ms=(?<present>\d+) frames=(?<frames>\d+) overlaps=(?<overlap>\d+) rapid=(?<rapid>\d+) exposed_unqualified=(?<exposed>\d+) looks=(?<looks>\d+)$'
    $records = @(foreach ($line in $verification) {
        $m = [regex]::Match($line, $pattern)
        if (!$m.Success) { throw 'An incomplete verification record cannot establish a pass.' }
        [pscustomobject]@{
            Pid = $m.Groups['pid'].Value
            First = [uint64]$m.Groups['first'].Value
            Present = [uint64]$m.Groups['present'].Value
            Frames = [uint64]$m.Groups['frames'].Value
            Overlaps = [uint64]$m.Groups['overlap'].Value
            Rapid = [uint64]$m.Groups['rapid'].Value
            Exposed = [uint64]$m.Groups['exposed'].Value
            Looks = [uint64]$m.Groups['looks'].Value
        }
    })
    if ($records.Count -lt 2 -or $records[0].Frames -ne 1 -or $records[0].First -ne $records[0].Present) {
        throw 'A pass needs the opening presentation and subsequent complete verification records.'
    }
    $initial = $records[0]
    if (!$StartupLog) { throw 'Supply the startup log for the same process to verify the frozen build.' }
    $startup = Get-Item -LiteralPath $StartupLog
    $expectedProcess = '-' + $initial.Pid + '.log'
    if ($startup.PSIsContainer -or $startup.DirectoryName -ne $source.DirectoryName -or
        !$startup.Name.EndsWith($expectedProcess) -or !$source.Name.EndsWith($expectedProcess) -or
        !(Select-String -LiteralPath $startup.FullName -Quiet -Pattern ('\bNeuralAlias build ' + [regex]::Escape($Commit) + '\s*$'))) {
        throw 'The startup and status logs must come from the same process and identify the frozen build.'
    }
    $previous = $null
    foreach ($record in $records) {
        if ($record.Pid -ne $initial.Pid -or $record.First -ne $initial.First -or
            ($previous -and ($record.Frames -le $previous.Frames -or $record.Present -le $previous.Present -or
                $record.Present -gt ($previous.Present + 30000)))) {
            throw 'A pass needs one continuous process with the verification records in order.'
        }
        if ($record.Overlaps -or $record.Rapid -or $record.Exposed -or $record.Looks -gt ($record.Frames / 50)) {
            throw 'The ledger recorded an overlap, rapid change, unqualified picture, or comparison count above the allowance.'
        }
        $previous = $record
    }
    $position = 0
    $determinations = @(foreach ($line in $inquiry) {
        ++$position
        $m = [regex]::Match($line, 'event t=(?<time>\d+).*?\bpid=(?<pid>\d+)\b.*?event="(?<decision>settled|choice withdrawn)" unknown=did_effect_reach_world alive=\d+ chosen=(?<choice>-?\d+)\b')
        if ($m.Success -and $m.Groups['pid'].Value -eq $initial.Pid) {
            [pscustomobject]@{
                Time = [uint64]$m.Groups['time'].Value
                Position = $position
                Delivered = $m.Groups['decision'].Value -eq 'settled' -and $m.Groups['choice'].Value -eq '0'
            }
        }
    })
    $determinations = @($determinations | Sort-Object Time,Position)
    $first = $determinations | Where-Object Delivered | Select-Object -First 1
    if (!$first -or $first.Time -lt $initial.First -or $first.Time -gt ($initial.First + 60000) -or
        $records[-1].Present -lt ($first.Time + 600000)) {
        throw 'The log must show delivery within sixty seconds and ten more minutes of accepted presentations.'
    }
    if (!$determinations[-1].Delivered) {
        throw 'The last measured world picture did not establish delivery after a contradiction.'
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
    "HUD intact $($HudIntact.IsPresent), menu recovered $($MenuRecovered.IsPresent), scope or map recovered $($ScopeOrMapRecovered.IsPresent), effect stayed or recovered $($EffectStayedOrRecovered.IsPresent), smooth play $SmoothSeconds seconds."
    ''
    '## Referee evidence'
    ''
    "Status log $($source.FullName)"
    $(if ($StartupLog) { "Startup log $StartupLog" })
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
