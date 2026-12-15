# Build a local report from recent NeuralAlias diagnostics. No mail account, network or game access.
param(
    [Parameter(Mandatory = $true)] [string] $MessageFile,
    [string] $ResultFile = '',
    [string] $Build = '',
    [string] $Gpu = '',
    [string] $DataRoot = (Join-Path $env:LOCALAPPDATA 'NeuralAlias'),
    [string] $OutputDir = '',
    [switch] $DryRun)
$ErrorActionPreference = 'Stop'
$utf8 = [Text.UTF8Encoding]::new($false)
$work = $null
$pending = $null
$why = 'The report could not be prepared. Check that you can write to your temporary folder.'
function Write-Result([bool] $ok, [string] $why, [string] $id = '', [string] $summary = '') {
    if (-not $ResultFile) { return }
    $result = [ordered]@{ ok=$ok; why=$why; id=$id; summary=$summary; logs=$written; skipped=$skipped; shortened=$shortened }
    [IO.File]::WriteAllText($ResultFile, ($result | ConvertTo-Json -Compress), $utf8)
}
function Test-Ordinary($item) {
    return $item -and -not ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)
}
function Protect-Text([string] $value) {
    $value = $value -replace '(?i)([A-Z]:[\\/]+Users[\\/]+)[^\\/\r\n]+', '$1<user>'
    if ($env:USERNAME) {
        $value = $value -replace ('(?i)(?<![\w])' + [regex]::Escape($env:USERNAME) + '(?![\w])'), '<user>'
    }
    return ($value -replace '(?i)(?<![\w.+-])[\w.+-]+@[\w.-]+\.[a-z]{2,}', '<email>')
}

# Keep the most recent bytes even when the game is still writing or the log is very large.
function Read-RecentText($file, [int] $limit) {
    $stream = [IO.File]::Open($file.FullName, 'Open', 'Read', 'ReadWrite,Delete')
    try {
        $take = [int][Math]::Min($stream.Length, [long]$limit)
        $stream.Position = $stream.Length - $take
        $truncated = $stream.Position -gt 0
        $buffer = [byte[]]::new($take)
        $read = 0
        while ($read -lt $take) {
            $n = $stream.Read($buffer, $read, $take - $read)
            if (-not $n) { break }
            $read += $n
        }
        $text = $utf8.GetString($buffer, 0, $read).TrimStart([char]0xfeff)
        if ($truncated) {
            $script:shortened++
            $nl = $text.IndexOf("`n")
            if ($nl -ge 0 -and $nl+1 -lt $text.Length) { $text = $text.Substring($nl+1) }
            $text = "[Earlier lines omitted]`r`n" + $text
        }
        return $text
    } finally { $stream.Dispose() }
}

$written = $skipped = $shortened = 0
try {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $words = [IO.File]::ReadAllText($MessageFile).Trim()
    if (-not $words -or $words.Length -gt 4000) {
        Write-Result $false 'Describe what happened in 1 to 4,000 characters.'
        exit 1
    }
    $id = 'NA-' + [Guid]::NewGuid().ToString('N').Substring(0,8).ToUpperInvariant()
    $work = Join-Path ([IO.Path]::GetTempPath()) ('na-report-' + [Guid]::NewGuid().ToString('N'))
    $logs = Join-Path $work 'logs'
    [IO.Directory]::CreateDirectory($logs) | Out-Null
    $since = (Get-Date).AddHours(-6)
    $budget = 20MB
    $sources = @()
    $dirs = @()
    $root = Get-Item -LiteralPath $DataRoot -ErrorAction SilentlyContinue
    if (Test-Ordinary $root) {
        # Current and legacy run folders only. Do not recurse into captures or other user files.
        $dirs = @(Get-ChildItem -LiteralPath $DataRoot -Directory -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -notin 'runs','builds','installer','captures','reports' -and (Test-Ordinary $_) })
        $runs = Get-Item -LiteralPath (Join-Path $DataRoot 'runs') -ErrorAction SilentlyContinue
        if (Test-Ordinary $runs) {
            $dirs += @(Get-ChildItem -LiteralPath $runs.FullName -Directory -ErrorAction SilentlyContinue |
                Where-Object { Test-Ordinary $_ })
        }
        $state = Get-Item -LiteralPath (Join-Path $DataRoot 'installer') -ErrorAction SilentlyContinue
        if (Test-Ordinary $state) {
            $sources += @(Get-ChildItem -LiteralPath $state.FullName -File -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -eq 'install-log.txt' -and $_.LastWriteTime -ge $since -and (Test-Ordinary $_) })
        }
    }
    foreach ($dir in $dirs) {
        $sources += @(Get-ChildItem -LiteralPath $dir.FullName -File -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -match '^(?:(?:status|startup)(?:-\d+)?\.log|NeuralAliasHost\.ini)$' -and
                $_.LastWriteTime -ge $since -and (Test-Ordinary $_) })
    }

    $sessions = @{}
    foreach ($file in @($sources | Sort-Object LastWriteTime -Descending)) {
        if ($budget -le 0) { $skipped++; continue }
        try {
            $text = Read-RecentText $file ([Math]::Min([int]$budget, 8MB))
            $key = $file.DirectoryName
            if ($file.Name -eq 'install-log.txt') {
                # The install log spans many games and dates. Only include timestamped recent lines.
                $cut = $since.ToString('yyyy-MM-dd HH:mm:ss')
                $text = ($text -split '\r?\n' | Where-Object {
                    $_ -match '^\[(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d)\]' -and $Matches[1] -ge $cut
                }) -join "`r`n"
                $name = $file.Name
            } else {
                if (!$sessions.ContainsKey($key)) {
                    # Read the build and API, never copy a manifest with folder inventories or absolute paths.
                    $label = 'run-{0:D2}' -f ($sessions.Count + 1)
                    $info = 'Build unknown'
                    $mf = Get-Item -LiteralPath (Join-Path $key 'manifest.json') -ErrorAction SilentlyContinue
                    if ((Test-Ordinary $mf) -and $mf.Length -le 1MB) {
                        try {
                            $j = [IO.File]::ReadAllText($mf.FullName) | ConvertFrom-Json
                            if ($j.sourceCommit -match '^[a-f0-9]{7,40}$') { $info = 'Build ' + $j.sourceCommit }
                            if ($j.api -in 'Dx11','Dx12') { $info += ' ' + $j.api }
                            if ($j.title -is [string] -and $j.title.Length -le 150) {
                                $info += '  ' + (Protect-Text ($j.title -replace '[\r\n]', ' '))
                            }
                        } catch { }
                    }
                    $sessions[$key] = @{ label=$label; info=$info }
                }
                $name = $sessions[$key].label + '__' + $file.Name
            }
            if (-not $text) { continue }
            $clean = Protect-Text $text
            $size = $utf8.GetByteCount($clean)
            if ($size -gt $budget) { $skipped++; continue }
            [IO.File]::WriteAllText((Join-Path $logs $name), $clean, $utf8)
            $budget -= $size
            $written++
        } catch { $skipped++ }
    }

    $why = 'Could not save the report. Check free space and write access to Documents, then try again.'
    # Only this text is available to Copy summary. Leave diagnostic paths and run history in the ZIP.
    $description = (Protect-Text $words) -replace '(?i)(?:[a-z]:[\\/]|\\\\)[^\r\n]*', '<path>'
    $summary = @(
        "NeuralAlias $id",
        "Installer build $Build",
        "Graphics card  $Gpu",
        "Windows  $([Environment]::OSVersion.VersionString)",
        '',
        $description
    ) -join "`r`n"
    $details = @($summary, '', "Created $([DateTime]::UtcNow.ToString('u'))",
        "$written diagnostic files from the last 6 hours. $shortened shortened. $skipped skipped.")
    $details += @($sessions.Values | Sort-Object label | ForEach-Object { "$($_.label)  $($_.info)" })
    [IO.File]::WriteAllText((Join-Path $logs 'report.txt'), ($details -join "`r`n"), $utf8)
    if ($DryRun) { $OutputDir = $work }
    if (-not $OutputDir) {
        $documents = [Environment]::GetFolderPath('MyDocuments')
        if (-not $documents) { throw 'No Documents folder.' }
        $OutputDir = Join-Path $documents 'NeuralAlias Reports'
    }
    [IO.Directory]::CreateDirectory($OutputDir) | Out-Null
    $target = Join-Path $OutputDir "$id.zip"
    $pending = Join-Path $OutputDir ([Guid]::NewGuid().ToString('N') + '.partial')
    [IO.Compression.ZipFile]::CreateFromDirectory($logs, $pending)
    $verified = [IO.Compression.ZipFile]::OpenRead($pending)
    try {
        if (-not $verified.GetEntry('report.txt') -or $verified.Entries.Count -ne $written+1) { throw 'Incomplete report.' }
    } finally { $verified.Dispose() }
    [IO.File]::Move($pending, $target)
    Write-Result $true '' $id $summary
    if ($DryRun) { Write-Host "DRYRUN $id ($written logs)" }
    exit 0
} catch {
    Write-Result $false $why
    exit 1
} finally {
    if ($pending -and [IO.File]::Exists($pending)) { [IO.File]::Delete($pending) }
    if ($work -and [IO.Directory]::Exists($work) -and
            [IO.Path]::GetDirectoryName($work) -eq [IO.Path]::GetTempPath().TrimEnd('\') -and
            [IO.Path]::GetFileName($work) -match '^na-report-[a-f0-9]{32}$') {
        [IO.Directory]::Delete($work, $true)
    }
}
