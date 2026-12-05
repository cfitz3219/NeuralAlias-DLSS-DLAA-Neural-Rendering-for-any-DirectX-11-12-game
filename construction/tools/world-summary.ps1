# "World drawn small": what the native DX11 or DX12 route delivered. Read by deploy-native11.ps1 (Results).
function Get-WorldSmallSection([string[]] $lines) {
    $out = New-Object System.Collections.Generic.List[string]
    $out.Add('')
    $out.Add('== World drawn small')
    $routes = @($lines | Where-Object { $_ -match 'src=code (native11|dx12)_world_route ' })
    $checks = @($lines | Where-Object { $_ -match 'src=code (native11|dx12)_world_check ' })
    if (-not $routes -and -not $checks) {
        $out.Add('  No DX11 or DX12 world route events in this run.')
        return $out
    }
    $field = { param($line, $rx) $m = [regex]::Match($line, $rx); if ($m.Success) { $m.Groups[1].Value } else { $null } }
    $num = { param($s) if ($s -match '^\d+$') { [int64]$s } else { 0 } }

    # Frames: counters run per route session and restart at each new session ("state=off ..." closes one).
    [int64] $small = 0; [int64] $held = 0; [int64] $comparison = 0
    $curSmall = 0; $curHeld = 0; $curCmp = 0
    foreach ($l in $routes) {
        if ($l -match 'state=off .*small_frames=') {
            $small += & $num (& $field $l 'small_frames=(\d+)'); $held += & $num (& $field $l 'held_frames=(\d+)'); $comparison += & $num (& $field $l 'comparison_frames=(\d+)')
            $curSmall = 0; $curHeld = 0; $curCmp = 0
        } else {
            $s = & $field $l 'frames\{small=(\d+)'; $h = & $field $l 'frames\{[^}]*held=(\d+)'; $c = & $field $l 'frames\{[^}]*comparison=(\d+)'
            if ($null -ne $s) {
                $sv = & $num $s; $hv = & $num $h; $cv = & $num $c
                # A counter that goes down means a new session started without an "off" line.
                if ($sv -lt $curSmall -or $hv -lt $curHeld) { $small += $curSmall; $held += $curHeld; $comparison += $curCmp }
                $curSmall = $sv; $curHeld = $hv; $curCmp = $cv
            }
        }
    }
    $small += $curSmall; $held += $curHeld; $comparison += $curCmp

    # The last route line, in plain words.
    $last = if ($routes) { $routes[-1] } else { $null }
    if ($last) {
        $state = & $field $last 'state=(\S+)'; $level = & $field $last ' level=(\d+)'; $why = & $field $last 'why="([^"]*)"'
        $levelName = switch ($level) { '0' { 'DLAA (full size)' } '1' { 'Quality' } '2' { 'Performance' } '3' { 'Balanced' } default { if ($level) { "level $level" } else { 'no level named' } } }
        $out.Add("  At the end: state $state, level $levelName" + $(if ($why) { ", why: $why" } else { '' }))
        $fr = & $field $last '(frames\{[^}]*\})'
        if ($fr) { $out.Add("  Last frames: $fr") }
        elseif ($last -match 'state=off') { $out.Add("  Last session closed: " + ((& $field $last '(small_frames=\d+ comparison_frames=\d+ held_frames=\d+)'))) }
        $lf = & $field $last '(last_frame\{[^}]*\})'; $hb = & $field $last '(held_by\{[^}]*\})'; $sh = & $field $last '(shaders\{[^}]*\})'
        # The newest line that carries them, if the very last one (an "off" line) does not.
        $withParts = $routes | Where-Object { $_ -match 'last_frame\{' } | Select-Object -Last 1
        if (-not $lf -and $withParts) { $lf = & $field $withParts '(last_frame\{[^}]*\})'; $hb = & $field $withParts '(held_by\{[^}]*\})' }
        $withShaders = $routes | Where-Object { $_ -match 'shaders\{' } | Select-Object -Last 1
        if (-not $sh -and $withShaders) { $sh = & $field $withShaders '(shaders\{[^}]*\})' }
        $out.Add("  $(if ($lf) { $lf } else { 'last_frame{} not logged' })")
        $out.Add("  $(if ($hb) { $hb } else { 'held_by{} not logged' })")
        $out.Add("  $(if ($sh) { $sh } else { 'shaders{} not logged' })")
    }

    # Referee picture checks by verdict.
    $kinds = 'right', 'look-again', 'wrong:next-inputs', 'wrong:every-way', 'let-through-unjudged', 'look-again-after-rest'
    $counts = [ordered]@{}; foreach ($k in $kinds) { $counts[$k] = 0 }
    $other = @{}
    foreach ($l in $checks) {
        $v = & $field $l 'verdict=(\S+)'
        if ($v -and $counts.Contains($v)) { $counts[$v]++ } elseif ($v) { $other[$v] = 1 + [int]$other[$v] }
    }
    $out.Add('  Referee picture checks (' + $checks.Count + '): ' + (($counts.Keys | ForEach-Object { "$_ $($counts[$_])" }) -join ', ') + $(if ($other.Count) { '; other: ' + (($other.Keys | ForEach-Object { "$_ $($other[$_])" }) -join ', ') } else { '' }))

    # Every distinct reason seen, with how many route lines carried it.
    $whys = [ordered]@{}
    foreach ($l in $routes) { $w = & $field $l 'why="([^"]*)"'; if ($w) { $whys[$w] = 1 + [int]$whys[$w] } }
    if ($whys.Count) { $out.Add('  Reasons seen (route lines carrying each):'); foreach ($w in $whys.Keys) { $out.Add("    $($whys[$w])x  $w") } }
    else { $out.Add('  Reasons seen: none (no route line named a reason).') }

    # The one-sentence answer.
    $heldWhy = $null
    $heldLine = $routes | Where-Object { $_ -match 'state=held' -and $_ -match 'why="[^"]+"' } | Select-Object -Last 1
    if (-not $heldLine) { $heldLine = $routes | Where-Object { $_ -match 'why="[^"]+"' -and $_ -notmatch 'are being prepared|has not been proven yet' } | Select-Object -Last 1 }
    if ($heldLine) { $heldWhy = & $field $heldLine 'why="([^"]*)"' }
    $foldLine = $routes | Where-Object { $_ -match '\bfold_frames=\d+' } | Select-Object -Last 1
    if ($foldLine) {
        $fold = & $num (& $field $foldLine 'fold_frames=(\d+)')
        $out.Add("  Physical DLSS delivered $small frames. Fold delivered $fold frames.")
        $out.Add("  Physical route held for $held frames. Reason when held: $(if ($heldWhy) { $heldWhy } else { 'none given' }).")
    } else {
        $out.Add("  The smaller 3D picture was delivered on $small frames; the Fold or the full-size picture carried $held frames. Reason when held: $(if ($heldWhy) { $heldWhy } else { 'none given' }).")
    }
    $out.Add("  (Referee comparison frames: $comparison.)")
    return $out
}

# "Optical flow and Object Replay": which optical flow engine measured motion and why, when Object
# Replay switched on or off and why, and each NVIDIA optical flow working set made beside the game.
function Get-FlowReplaySection([string[]] $lines) {
    $out = New-Object System.Collections.Generic.List[string]
    $out.Add('')
    $out.Add('== Optical flow and Object Replay')
    $picked = @($lines | Where-Object { $_ -match 'src=code (flow_engine|object_replay) ' -or $_ -match 'NVIDIA optical flow working set' })
    if (-not $picked) { $out.Add('  No flow_engine, object_replay or NVIDIA optical flow working set lines in this run.'); return $out }
    foreach ($kind in 'flow_engine', 'object_replay', 'NVIDIA optical flow working set') {
        $these = @($picked | Where-Object { $_ -match [regex]::Escape($kind) })
        $out.Add("  $kind`: $($these.Count) line(s)")
        # Repeated lines are shown once with their count, in first-seen order; at most 40 distinct ones.
        $seen = [ordered]@{}
        foreach ($l in $these) { $t = ($l -replace '^event t=\d+ frame=\d+ thread=\d+ src=code ', '').Trim(); $seen[$t] = 1 + [int]$seen[$t] }
        $n = 0
        foreach ($t in $seen.Keys) { if (++$n -gt 40) { $out.Add("    ... and $($seen.Count - 40) more distinct line(s) in the status log"); break }; $out.Add("    $(if ($seen[$t] -gt 1) { "$($seen[$t])x " })$t") }
    }
    return $out
}

function Get-WorldSmallSummary([string[]] $lines) {
    $out = New-Object System.Collections.Generic.List[string]
    foreach ($l in (Get-WorldSmallSection $lines)) { $out.Add($l) }
    foreach ($l in (Get-FlowReplaySection $lines)) { $out.Add($l) }
    return $out
}
