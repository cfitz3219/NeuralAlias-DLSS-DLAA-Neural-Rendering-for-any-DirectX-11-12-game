$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../../tools/referee-summary.ps1')

function Frame([int]$ordinal, [bool]$early) {
    $laterLabel = if ($early) { 'picture' } else { 'SELECTED picture' }
    $earlyLabel = if ($early) { 'SELECTED other' } else { 'other' }
    $later = "[$laterLabel fmt=9 draws=207 multi=6 first=2105 last=2400 first_read=2312 read_after=2401 last_read=2407 float=1 same_size=1]"
    $earlier = "[$earlyLabel fmt=9 draws=67 multi=64 first=1347 last=2390 first_read=2104 read_after=2391 last_read=2399 float=1 same_size=1]"
    $candidates = if ($early) { "$later $earlier" } else { "$earlier $later" }
    return "event src=code native11_scene frame=$ordinal rule=after-layers candidates: $candidates"
}

function Check([string]$name, [string[]]$lines, [bool]$expected) {
    $result = @(Get-RefereeSummary $lines | Where-Object { $_ -like '*DX11 layer order*' })
    if (($result.Count -gt 0) -ne $expected) { throw "Unexpected result for $name" }
}

$alternating = @(1..8 | ForEach-Object { Frame $_ ($_ % 2 -eq 0) })
Check 'alternating with reversed candidate order' $alternating $true
Check 'fixed selection' @(1..12 | ForEach-Object { Frame $_ $false }) $false
Check 'short burst' $alternating[0..5] $false
Check 'missing ordinal' ($alternating[0..3] + $alternating[5..7] + (Frame 9 $false)) $false
Check 'resources used concurrently' ($alternating -replace 'read_after=2391', 'read_after=2405') $false
Check 'additional plausible target' ($alternating | ForEach-Object { $_ + ' [other fmt=9 draws=8 multi=1 first=10 last=30 first_read=20 read_after=31 last_read=35 float=1 same_size=1]' }) $false
Check 'other extent' ($alternating -replace 'last_read=2399 float=1 same_size=1','last_read=2399 float=1 same_size=0') $false
Check 'scene rule changes' ($alternating[0..3] + ($alternating[4..7] -replace 'rule=after-layers ', 'rule=after-layers-second-depth ')) $false
Write-Output 'Referee layer-order summary passed all eight cases.'
$enabledWithoutEvidence = @(Get-RefereeSummary @(
    'event src=code settings_all j2_scale_mode=0 referee_enabled=0'
    'event src=panel setting referee_enabled=1 was=0'
    'event src=panel setting referee_enabled=0 was=1'
))
if ($enabledWithoutEvidence -notlike '*enabled during this run*no screen or delivery checks*') {
    throw 'Lost the Referee setting change when no screen checks ran'
}
foreach ($case in @(
    @('event referee_start automatic_dlaa=1 gpu_checks=1 enabled=1', '*started automatically*no screen*'),
    @('event referee_start automatic_dlaa=1 gpu_checks=0 enabled=0', '*lacks the GPU checks*'),
    @('event settings_all referee_enabled=0', '*recorded off*')
)) {
    if (-not (@(Get-RefereeSummary @($case[0])) -like $case[1])) { throw "Wrong startup description for $($case[0])" }
}
$coverage = @(Get-RefereeSummary @('event referee_coverage dx12_scene=90 dx12_submitted=0 dx11_presents=25 dx11_submitted=22'))
if (($coverage -like '*not running*') -or -not ($coverage -like '*DX12 submitted DLAA on 0 of 90*') -or
    -not ($coverage -like '*DX11 submitted DLAA on 22 of 25*')) { throw 'Lost coverage before first qualified image' }
$active = @(Get-RefereeSummary @('event native11_lit_role frame=200 role_deliveries=64 scene_stream=4'))
if (-not ($active -like '*at least 64 submissions*') -or ($active -like '*not running*')) { throw 'Missing observed lighting-route delivery' }
$unproven = @(Get-RefereeSummary @('event native11_lit_role frame=201 reader=adaptive_candidate_mid_scene'))
if ($unproven -like '*used the screen-verified lighting route*') { throw 'Reported an unverified lighting route as active' }

$trial = @(
    'event native11_route_trial next_frame=301 phase=baseline region=0 stops=0.000/0.000/0.000 why='
    'event native11_route_trial next_frame=603 phase=kept region=36 stops=0.246/0.000/0.246 why=measured improvement'
)
$outcome = @(Get-RefereeSummary $trial)
if (-not ($outcome -like '*Replacement kept. measured improvement*') -or -not ($outcome -like '*0.246/0.000/0.246*')) {
    throw 'Missing pixel comparison verdict'
}
$rollback = @(Get-RefereeSummary ($trial + 'event native11_route_trial next_frame=647 phase=rejected region=36 stops=0.246/0.000/0.246 why=lost reader'))
if (-not ($rollback -like '*Ordinary route restored. lost reader*') -or ($rollback -like '*Replacement kept*')) {
    throw 'Missing latest fallback verdict'
}
$sequence = @(Get-RefereeSummary @(
    'event referee_recovery frame=100 first_stage=input region=36 tool=retired_input_control phase=restored ruled_out=1 stops=0.24/0.25/0.00 why=the replacement did not improve the presented picture'
    'event referee_recovery frame=200 first_stage=input region=36 tool=current_frame_ambient_shading phase=kept ruled_out=1 stops=0.24/0.01/0.24 why=the replacement reduced flicker'
    'event referee_recovery frame=300 first_stage=composition region=20 tool=observe phase=no_matching_tool ruled_out=0 stops=0/0/0 why=no submitted control matches the measured stage'
))
if (-not ($sequence -like '*after trying a retired input control*') -or -not ($sequence -like '*Kept current-frame ambient shading*') -or
    -not ($sequence -like '*no submitted control matches*')) { throw 'Missing stage-specific recovery sequence' }

$regional = @(Get-RefereeSummary @(
    'event referee_composite frame=98 path=native11 input_xy=81,32 control_xy=240,46 tile_size=32 input_mask=1 output_mask=28'
    'event native11_route_trial next_frame=201 phase=kept region=11 stops=0.000/0.000/0.000 regional=1 why=the original bypass returned on recheck'
))
if (-not ($regional -like '*81,32*240,46*') -or -not ($regional -like '*Replacement kept*original bypass*') -or
    ($regional -like '*brightness change in stops*')) { throw 'Regional replacement evidence was lost in the results' }

$dx12 = @(Get-RefereeSummary @(
    'event dx12_route_trial next_frame=202 phase=kept region=11 stops=0.000/0.000/0.000 regional=1 why=the original bypass returned on recheck'
))
if (-not ($dx12 -like '*Replacement kept*original bypass*')) { throw 'DX12 placement trial was lost in the results' }

$residual = @(Get-RefereeSummary @(
    'event dx12_route_trial next_frame=202 phase=kept region=11 stops=0.25/0.06/0.25 regional=0 verified_reduction=0.76 why=measured improvement'
    'event referee_recovery frame=200 first_stage=composition region=12 tool=reduce_sharpening phase=kept ruled_out=0 stops=0.06/0.01/0.06 reduction=0.8333 total=0.9600 why=the replacement reduced flicker'
    'event referee_jitter_geometry frame=201 tile_xy=1120,380 samples=8 phase_residual_screen_px=0.2200 phase_residual_dlaa_px=0.2000'
))
if (-not ($residual -like '*region 11, below the 90% target*') -or -not ($residual -like '*Both corrections reduced the original flicker*in region 12*') -or
    -not ($residual -like '*Jitter-aligned edge movement measured at (1120,380)*')) { throw 'Lost verified reduction or geometry in the results' }
$ended = @(Get-RefereeSummary @(
    'event dx12_route_trial next_frame=900 phase=rejected region=18 stops=0.250/0.070/0.000 regional=0 verified_reduction=-1.0000 why=timed out: the view kept changing'
    'event referee_evidence owner=dx12_route frame=900 phase=replacement now=rejected outcome=insufficient_evidence receipts=8 used=0 decisive=view_changed retries=0 refused=view_changed:8'
))
if (-not ($ended -like '*not enough evidence (1)*') -or
    -not ($ended -like '*0 of 8 screen checks were usable; main blocker: the view kept changing. It can be tried again.*')) {
    throw 'Missing the reason an ended comparison lacked evidence'
}
# Black dropouts: said plainly, with what the Referee did about them.
$dropout = 'event src=code referee_dropout frame=4100 path=native11 phase={0} move_still_meshes={1} why="{2}" pair{{gone=6 back=0 cells=12384}} onsets=3 returns=2 black_samples_px="0.039,-0.441 0.323,-0.452" trial{{pairs={3} events={4} challenges={5}}} recurred=0'
foreach ($case in @(
    @(($dropout -f 'trial', 1, 'surfaces go black on some samples and return on others', 0, 0, 0), '*BLACK DROPOUTS*Still checking*0.039,-0.441*'),
    @(($dropout -f 'kept', 1, 'no dropout on the samples that produced them', 30, 0, 5), '*BLACK DROPOUTS*kept the move*'),
    @(($dropout -f 'ruled_out', 0, 'dropouts continued with the meshes moved', 12, 3, 2), '*BLACK DROPOUTS*took the move back*NEEDS A LOOK*'),
    @('event referee_jitter_geometry frame=201 tile_xy=1120,380 samples=8 phase_residual_screen_px=0.2200 phase_residual_dlaa_px=0.2000', '*Black dropouts*none reported*')
)) {
    if (-not (@(Get-RefereeSummary @($case[0])) -like $case[1])) { throw "Black dropout summary lost: $($case[1])" }
}
Write-Output 'Referee black-dropout summary passed four cases.'
