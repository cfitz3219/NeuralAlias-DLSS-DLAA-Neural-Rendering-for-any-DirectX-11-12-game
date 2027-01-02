# Report a Bug sends text logs to a fixed Google Apps Script deployment.
# The service chooses the recipient and builds the ZIP. No mail credentials travel with the installer.
param(
    [Parameter(Mandatory = $true)] [string] $MessageFile,   # the player's words, UTF-8
    [string] $Reply = '',
    [string] $ResultFile = '',
    [string] $Build = '',
    [string] $Gpu = '',
    [string] $DataRoot = (Join-Path $env:LOCALAPPDATA 'NeuralAlias'),
    [switch] $DryRun)                                        # build the request, send nothing (tests)
$ErrorActionPreference = 'Stop'
$deployment = 'AKfycbzInLSLKZFkoETXEElgNlm_XjbR26k87ETiSMA1j63uZQf3NGriwtnP1fRpDWmz8SdO'
function Write-Result([bool] $ok, [string] $id, [string] $why) {
    if (-not $ResultFile) { return }
    [IO.File]::WriteAllText($ResultFile, ([ordered]@{ ok = $ok; id = $id; why = $why } | ConvertTo-Json -Compress), (New-Object Text.UTF8Encoding($false)))
}
try {
    $state = Join-Path $DataRoot 'installer'
    New-Item -ItemType Directory -Force -Path $state | Out-Null
    $stamp = Join-Path $state 'last-report.txt'
    if (-not $DryRun -and (Test-Path -LiteralPath $stamp) -and ((Get-Date) - (Get-Item -LiteralPath $stamp).LastWriteTime).TotalMinutes -lt 3) {
        Write-Result $false '' 'A report was sent a moment ago. Please wait a few minutes before sending another.'; exit 1
    }
    if (-not $DryRun -and $deployment -cnotmatch '^[A-Za-z0-9_-]{40,256}$') {
        Write-Result $false '' 'This copy of the installer is not set up to send reports.'; exit 1
    }
    $Reply = $Reply.Trim()
    if ($Reply -and ($Reply.Length -gt 254 -or $Reply -notmatch '^[a-z0-9_.+-]+@[a-z0-9_-]+(?:\.[a-z0-9_-]+)+$')) {
        Write-Result $false '' 'Check your email address or leave it blank.'; exit 1
    }

    $chars = 'ABCDEFGHJKLMNPQRSTUVWXYZ23456789'.ToCharArray()
    $id = 'NA-' + (-join (1..8 | ForEach-Object { $chars | Get-Random }))
    $logs = New-Object System.Collections.Generic.List[object]

    # Logs from the last 6 hours, with the Windows user name taken out.
    $user = $env:USERNAME
    $since = (Get-Date).AddHours(-6)
    $crashSince = (Get-Date).AddDays(-7)
    $crashFiles = New-Object System.Collections.Generic.List[IO.FileInfo]
    $budget = 20MB
    $installed = New-Object System.Collections.Generic.List[string]
    $sources = New-Object System.Collections.Generic.List[IO.FileInfo]
    # Every game's log folder: the installer's own (runs\<game>) and the ones earlier packages used (<DataRoot>\<name>).
    # DirectoryInfo returns file sizes and timestamps with each directory listing.
    # Avoid a PowerShell provider lookup and multiple pipelines per historical session.
    $logDirs = New-Object System.Collections.Generic.List[IO.DirectoryInfo]
    $runs = Join-Path $DataRoot 'runs'
    if ([IO.Directory]::Exists($runs)) { $logDirs.AddRange(([IO.DirectoryInfo]$runs).GetDirectories()) }
    foreach ($dir in ([IO.DirectoryInfo]$DataRoot).GetDirectories()) {
        if ($dir.Name -notin 'runs', 'builds', 'installer') { $logDirs.Add($dir) }
    }
    foreach ($d in $logDirs) {
        if ($d.Attributes -band ([IO.FileAttributes]::Hidden -bor [IO.FileAttributes]::ReparsePoint)) { continue }
        try { $files = $d.GetFiles() } catch { continue }
        $crashPids = @{}
        foreach ($f in $files) {
            if ($f.Attributes -band ([IO.FileAttributes]::Hidden -bor [IO.FileAttributes]::ReparsePoint)) { continue }
            if ($f.Name -eq 'manifest.json') {
                try {
                    $j = [IO.File]::ReadAllText($f.FullName) | ConvertFrom-Json
                    if (-not $j.restoredUtc) { $installed.Add("$($d.Name): build $($j.sourceCommit)") }
                } catch { }
            }
            if ($f.LastWriteTime -ge $since -and ($f.Name -match '^(status|startup)(-\d+)?\.log$' -or $f.Name -in 'manifest.json', 'NeuralAliasHost.ini')) {
                $sources.Add($f)
            }
            if ($f.LastWriteTime -ge $crashSince -and $f.Name -match '^NeuralAlias-(?:crash-(?<session>\d+)(?:-seen)?|dred-(?<session>\d+))\.txt$') {
                $crashFiles.Add($f)
                $crashPids[$Matches.session] = $true
            }
        }
        # Crash sessions also get their own startup/status logs outside the six-hour window.
        if ($crashPids.Count) {
            foreach ($f in $files) {
                if ($f.Attributes -band ([IO.FileAttributes]::Hidden -bor [IO.FileAttributes]::ReparsePoint)) { continue }
                if ($f.Name -match '^(?:status|startup)-(\d+)\.log$' -and $crashPids.ContainsKey($Matches[1])) { $crashFiles.Add($f) }
            }
        }
    }
    $il = Join-Path $state 'install-log.txt'
    if (Test-Path -LiteralPath $il) { $sources.Add((Get-Item -LiteralPath $il)) }
    $skipped = 0
    $crashCount = @($crashFiles | Where-Object { $_.Name -like 'NeuralAlias-*' }).Count
    $ordered = @($crashFiles | Sort-Object LastWriteTime -Descending) + @($sources | Sort-Object LastWriteTime -Descending)
    $taken = @{}
    foreach ($f in $ordered) {
        if ($taken.ContainsKey($f.FullName)) { continue }
        $taken[$f.FullName] = $true
        if ($logs.Count -ge 256 -or $f.Length -gt 8MB -or $f.Length -gt $budget) { $skipped++; continue }
        # A running game may still be writing the file: read it alongside the writer, and leave out what cannot be read.
        try {
            $fs = [IO.File]::Open($f.FullName, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete)
            try { $text = (New-Object IO.StreamReader($fs)).ReadToEnd() } finally { $fs.Dispose() }
        } catch { $skipped++; continue }
        if ($user) { $text = [regex]::Replace($text, [regex]::Escape($user), '<user>', 'IgnoreCase') }
        $length = [Text.Encoding]::UTF8.GetByteCount($text)
        if ($length -gt 8MB -or $length -gt $budget -or $text.Contains([char]0)) { $skipped++; continue }
        $budget -= $length
        $folder = $f.Directory.Name -replace '[^A-Za-z0-9_-]', '_'
        $folder = $folder.Substring(0, [Math]::Min(96, $folder.Length))
        $logs.Add(@{ name = $folder + '__' + $f.Name; text = $text })
    }
    # What the scene search saw: the end of each game's discovery record and the newest frame listings. Without them a
    # report can say that no scene was chosen, but not what the game drew. Only the last megabyte of a record is taken.
    $extra = New-Object System.Collections.Generic.List[object]
    foreach ($d in $logDirs) {
        $rec = Join-Path $d.FullName 'discovery.jsonl'
        if ([IO.File]::Exists($rec)) { $fi = [IO.FileInfo]$rec; if ($fi.LastWriteTime -ge $since) { $extra.Add(@{ file = $fi; name = 'discovery-tail.log'; tail = 1MB }) } }
    }
    $captures = Join-Path $DataRoot 'captures'
    if ([IO.Directory]::Exists($captures)) {
        try {
            $dumps = @(([IO.DirectoryInfo]$captures).GetDirectories('framedump-p*') | Where-Object { $_.LastWriteTime -ge $since } | Sort-Object LastWriteTime -Descending | Select-Object -First 3)
            foreach ($dd in $dumps) {
                foreach ($fi in @($dd.GetFiles('frame-*.txt') | Sort-Object LastWriteTime -Descending | Select-Object -First 2)) { $extra.Add(@{ file = $fi; name = $fi.Name; tail = 2MB }) }
            }
        } catch { }
    }
    foreach ($e in $extra) {
        $f = $e.file
        if ($f.Attributes -band ([IO.FileAttributes]::Hidden -bor [IO.FileAttributes]::ReparsePoint)) { continue }
        if ($logs.Count -ge 256 -or $budget -lt 64KB) { $skipped++; continue }
        try {
            $fs = [IO.File]::Open($f.FullName, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete)
            try {
                $take = [int][Math]::Min([Math]::Min([long]$e.tail, [long]$budget), $fs.Length)
                $cut = $fs.Length -gt $take
                [void]$fs.Seek(-$take, [IO.SeekOrigin]::End)
                $buf = New-Object byte[] $take
                $got = 0
                while ($got -lt $take) { $n = $fs.Read($buf, $got, $take - $got); if ($n -le 0) { break }; $got += $n }
                $text = [Text.Encoding]::UTF8.GetString($buf, 0, $got)
            } finally { $fs.Dispose() }
        } catch { $skipped++; continue }
        if ($cut) { $nl = $text.IndexOf("`n"); if ($nl -ge 0) { $text = $text.Substring($nl + 1) } }   # start at a whole line
        if ($user) { $text = [regex]::Replace($text, [regex]::Escape($user), '<user>', 'IgnoreCase') }
        $length = [Text.Encoding]::UTF8.GetByteCount($text)
        if (-not $length -or $length -gt $budget -or $text.Contains([char]0)) { $skipped++; continue }
        $budget -= $length
        $folder = $f.Directory.Name -replace '[^A-Za-z0-9_-]', '_'
        $folder = $folder.Substring(0, [Math]::Min(96, $folder.Length))
        $logs.Add(@{ name = $folder + '__' + $e.name; text = $text })
    }
    $words = [IO.File]::ReadAllText($MessageFile)
    # What the program measured in each game: does Windows enlarge the game's picture (display scaling)?
    $scaling = @()
    try {
        $sk = [Microsoft.Win32.Registry]::CurrentUser.OpenSubKey('Software\NeuralAlias\Scaling')
        if ($sk) { foreach ($n in $sk.GetSubKeyNames()) { $r = $sk.OpenSubKey($n); $line = [string]$r.GetValue('Measured', ''); if ($line) { $scaling += "$line, fix $(if ([int]$r.GetValue('On', 0)) { 'on' } else { 'off' })" }; $r.Close() } }
    } catch { }
    $body = @(
        "Report $id",
        "Sent: $((Get-Date).ToUniversalTime().ToString('u'))",
        "Reply to: $(if ($Reply) { $Reply } else { '(none given)' })",
        "Installer build: $Build",
        "Graphics card: $Gpu",
        "Windows: $([Environment]::OSVersion.VersionString)",
        "Game window: $(if ($scaling.Count) { ($scaling | Sort-Object -Descending | Select-Object -First 8) -join '; ' } else { 'not measured yet' })",
        "Installed in games: $(if ($installed.Count) { $installed -join '; ' } else { 'none recorded' })",
        "Log files attached: $($logs.Count)$(if ($skipped) { " ($skipped skipped)" })",
        "Crash records (last 7 days): $crashCount",
        '', 'What happened:', $words) -join "`r`n"
    $report = [ordered]@{ version = 1; id = $id; body = $body; reply = $Reply; files = $logs.ToArray() }
    $json = $report | ConvertTo-Json -Depth 4 -Compress
    $bytes = [Text.Encoding]::UTF8.GetBytes($json)
    if ($body.Length -gt 48000 -or $bytes.Length -gt 32MB) {
        Write-Result $false '' 'This report is too large to send. Please save a local report instead.'; exit 1
    }
    if ($DryRun) { Write-Result $true $id ''; Write-Host "DRYRUN $id $($logs.Count) files, $($bytes.Length) bytes"; exit 0 }

    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    $uri = "https://script.google.com/macros/s/$deployment/exec"
    $response = Invoke-RestMethod -Method Post -Uri $uri -ContentType 'application/json; charset=utf-8' -Body $bytes -TimeoutSec 120
    # Google can return HTTP 200 for an error page or a rejected submission.
    if ($response.ok -isnot [bool] -or -not $response.ok -or $response.id -cne $id) {
        $why = switch ($response.reason) {
            'busy' { 'The report service is busy. Please try again in a few minutes.' }
            'quota' { 'The report inbox has reached its daily limit. Please try again tomorrow.' }
            'invalid' { 'The report service could not accept this report. Please save a local report instead.' }
            default { 'Delivery could not be confirmed. Please save a local report or try again later.' }
        }
        Write-Result $false '' $why; exit 1
    }
    Set-Content -LiteralPath $stamp -Value $id -ErrorAction SilentlyContinue
    Write-Result $true $id ''
    exit 0
} catch {
    # Network errors may include a response body. Keep it out of logs sent with later reports.
    try { Add-Content -LiteralPath (Join-Path $DataRoot 'installer\install-log.txt') -Value ("[{0}] Report delivery unconfirmed ({1})" -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), $_.Exception.GetType().Name) } catch { }
    Write-Result $false '' 'Delivery could not be confirmed. Check your internet connection and try again later.'
    exit 1
}
