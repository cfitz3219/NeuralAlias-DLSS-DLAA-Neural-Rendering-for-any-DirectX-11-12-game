# Report a Bug: sends the player's words with the last day's NeuralAlias logs (design: construction/docs/INSTALLER-BUILD-PLAN.md section 10).
# Delivery: an email-sending service (Resend) with a send-only key. mail.dat beside the installer holds the
# owner's address and that key; it is never in this repository. The owner's mail password is never used.
param(
    [Parameter(Mandatory = $true)] [string] $MessageFile,   # the player's words, UTF-8
    [string] $Reply = '',
    [string] $CredFile = '',
    [string] $ResultFile = '',
    [string] $Build = '',
    [string] $Gpu = '',
    [string] $DataRoot = (Join-Path $env:LOCALAPPDATA 'NeuralAlias'),
    [switch] $DryRun)                                        # build the report and the zip, send nothing (tests)
$ErrorActionPreference = 'Stop'
function Write-Result([bool] $ok, [string] $id, [string] $why) {
    if (-not $ResultFile) { return }
    [IO.File]::WriteAllText($ResultFile, ([ordered]@{ ok = $ok; id = $id; why = $why } | ConvertTo-Json -Compress), (New-Object Text.UTF8Encoding($false)))
}
$work = $null
try {
    $state = Join-Path $DataRoot 'installer'
    New-Item -ItemType Directory -Force -Path $state | Out-Null
    $stamp = Join-Path $state 'last-report.txt'
    if (-not $DryRun -and (Test-Path -LiteralPath $stamp) -and ((Get-Date) - (Get-Item -LiteralPath $stamp).LastWriteTime).TotalMinutes -lt 3) {
        Write-Result $false '' 'A report was sent a moment ago. Please wait a few minutes before sending another.'; exit 1
    }
    $address = ''; $secret = ''
    if ($CredFile -and (Test-Path -LiteralPath $CredFile)) {
        $t = Get-Content -LiteralPath $CredFile -Raw
        $m = [regex]::Match($t, '[\w.+-]+@[\w-]+\.[\w.-]+'); if ($m.Success) { $address = $m.Value }
        $m = [regex]::Match($t, 're_[A-Za-z0-9_]{8,}'); if ($m.Success) { $secret = $m.Value }
    }
    if (-not $DryRun -and (-not $address -or -not $secret)) { Write-Result $false '' 'This copy of the installer is not set up to send reports.'; exit 1 }

    $chars = 'ABCDEFGHJKLMNPQRSTUVWXYZ23456789'.ToCharArray()
    $id = 'NA-' + (-join (1..4 | ForEach-Object { $chars | Get-Random }))
    $work = Join-Path ([IO.Path]::GetTempPath()) ("na-report-" + [Guid]::NewGuid().ToString('N'))
    $logs = Join-Path $work 'logs'
    New-Item -ItemType Directory -Force -Path $logs | Out-Null

    # Logs from the last 6 hours, with the Windows user name taken out.
    $user = $env:USERNAME
    $since = (Get-Date).AddHours(-6)
    $budget = 20MB
    $installed = New-Object System.Collections.Generic.List[string]
    $sources = @()
    # Every game's log folder: the installer's own (runs\<game>) and the ones earlier packages used (<DataRoot>\<name>).
    $logDirs = @()
    $runs = Join-Path $DataRoot 'runs'
    if (Test-Path -LiteralPath $runs) { $logDirs += @(Get-ChildItem -LiteralPath $runs -Directory -ErrorAction SilentlyContinue) }
    if (Test-Path -LiteralPath $DataRoot) {
        $logDirs += @(Get-ChildItem -LiteralPath $DataRoot -Directory -ErrorAction SilentlyContinue | Where-Object { $_.Name -notin 'runs', 'builds', 'installer' })
    }
    foreach ($d in $logDirs) {
        $mf = Join-Path $d.FullName 'manifest.json'
        if (Test-Path -LiteralPath $mf) {
            try { $j = Get-Content -LiteralPath $mf -Raw | ConvertFrom-Json; if (-not $j.restoredUtc) { $installed.Add("$($d.Name): build $($j.sourceCommit)") } } catch { }
        }
        $sources += @(Get-ChildItem -LiteralPath $d.FullName -File -ErrorAction SilentlyContinue |
            Where-Object { $_.LastWriteTime -ge $since -and ($_.Name -match '^(status|startup)(-\d+)?\.log$' -or $_.Name -in 'manifest.json', 'NeuralAliasHost.ini') })
    }
    $il = Join-Path $state 'install-log.txt'
    if (Test-Path -LiteralPath $il) { $sources += Get-Item -LiteralPath $il }
    $skipped = 0
    foreach ($f in @($sources | Sort-Object LastWriteTime -Descending)) {
        if ($f.Length -gt 8MB -or $budget - $f.Length -lt 0) { $skipped++; continue }
        $budget -= $f.Length
        $text = [IO.File]::ReadAllText($f.FullName)
        if ($user) { $text = [regex]::Replace($text, [regex]::Escape($user), '<user>', 'IgnoreCase') }
        $dst = Join-Path $logs ((Split-Path -Leaf (Split-Path -Parent $f.FullName)) + '__' + $f.Name)
        [IO.File]::WriteAllText($dst, $text, (New-Object Text.UTF8Encoding($false)))
    }
    $words = [IO.File]::ReadAllText($MessageFile)
    $body = @(
        "Report $id",
        "Sent: $((Get-Date).ToUniversalTime().ToString('u'))",
        "Reply to: $(if ($Reply) { $Reply } else { '(none given)' })",
        "Installer build: $Build",
        "Graphics card: $Gpu",
        "Windows: $([Environment]::OSVersion.VersionString)",
        "Installed in games: $(if ($installed.Count) { $installed -join '; ' } else { 'none recorded' })",
        "Log files attached: $(@(Get-ChildItem -LiteralPath $logs -File).Count)$(if ($skipped) { " ($skipped left out for size)" })",
        '', 'What happened:', $words) -join "`r`n"
    [IO.File]::WriteAllText((Join-Path $logs 'report.txt'), $body, (New-Object Text.UTF8Encoding($false)))
    $zip = Join-Path $work "$id-logs.zip"
    Compress-Archive -Path (Join-Path $logs '*') -DestinationPath $zip -Force
    if ((Get-Item -LiteralPath $zip).Length -gt 24MB) { Remove-Item -LiteralPath $zip -Force; $zip = $null }

    if ($DryRun) { Write-Result $true $id ''; Write-Host "DRYRUN $id $zip"; exit 0 }
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    $mail = [ordered]@{ from = 'NeuralAlias Bug Report <onboarding@resend.dev>'; to = @($address); subject = "[NA-BUG] $id"; text = $body }
    if ($Reply -match '^[\w.+-]+@[\w-]+\.[\w.-]+$') { $mail.reply_to = $Reply }
    if ($zip) { $mail.attachments = @(@{ filename = "$id-logs.zip"; content = [Convert]::ToBase64String([IO.File]::ReadAllBytes($zip)) }) }
    $json = $mail | ConvertTo-Json -Depth 4 -Compress
    $headers = @{ Authorization = "Bearer $secret" }
    Invoke-RestMethod -Method Post -Uri 'https://api.resend.com/emails' -Headers $headers -ContentType 'application/json; charset=utf-8' `
        -Body ([Text.Encoding]::UTF8.GetBytes($json)) -TimeoutSec 120 | Out-Null
    Set-Content -LiteralPath $stamp -Value $id
    Write-Result $true $id ''
    exit 0
} catch {
    try { Add-Content -LiteralPath (Join-Path $DataRoot 'installer\install-log.txt') -Value ("[{0}] Report a Bug could not send: {1}" -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), $_.Exception.Message) } catch { }
    Write-Result $false '' 'The report could not be sent. Check your internet connection and try again.'
    exit 1
} finally {
    if ($work -and (Test-Path -LiteralPath $work)) { Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue }
}
