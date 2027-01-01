#Requires -Version 7.2
# Without -Before, compare Quality against Native in the same capture.
param([Parameter(Mandatory)][string]$After, [string]$Before)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$right = Get-Content -LiteralPath "$After/report.json" -Raw | ConvertFrom-Json -AsHashtable
$left = if ($Before) { Get-Content -LiteralPath "$Before/report.json" -Raw | ConvertFrom-Json -AsHashtable } else { $right }
if ($left.schema -ne 'radiante.hybrid.perf/1' -or $right.schema -ne $left.schema -or
    $left.route -ne $right.route -or $left.seed -ne $right.seed) { throw 'Incompatible benchmark schema or route' }
$beforeGi = if ($left.ddgi -in 'On','Feedback') { $left.ddgi } else { 'Off' }
$afterGi = if ($right.ddgi -in 'On','Feedback') { $right.ddgi } else { 'Off' }
if ($beforeGi -ne $afterGi -and $left.jar -ne $right.jar) {
    throw 'Measure a DDGI setting change on the same build.'
}

function Get-Median([double[]]$Values) {
    [array]::Sort($Values)
    $n=$Values.Count
    ($Values[[math]::Floor(($n-1)/2)] + $Values[[math]::Floor($n/2)])/2
}

function Get-Representative($Group) {
    $sample = $Group[0]
    $profile = [ordered]@{}
    foreach ($pass in $sample.profile.gpuMs.Keys) {
        $times = @(foreach ($r in $Group) {
            $s=$r.profile.gpuMs[$pass]
            if ($s -and $s.n -eq $r.profile.gpuWindows) { $s.mean }
        })
        if ($times.Count -eq $Group.Count) { $profile[$pass]=Get-Median $times }
    }
    [ordered]@{
        mode=$sample.mode; rounds=$Group.Count; fps=(Get-Median $Group.frame.fps)
        meanMs=(Get-Median $Group.frame.meanMs); p99Ms=(Get-Median $Group.frame.p99Ms)
        low1=(Get-Median $Group.frame.low1); gpuMs=$profile
    }
}

$deltas = @(foreach ($group in ($right.results | Group-Object { "$($_.scene)/$($_.mode)" })) {
    $r = $group.Group[0]
    if (!$Before -and $r.mode -ne 'Quality') { continue }
    $baseMode = if ($Before) { $r.mode } else { 'Native' }
    $base = @($left.results | Where-Object { $_.scene -eq $r.scene -and $_.mode -eq $baseMode })
    if (!$base.Count) { throw "Missing $baseMode for $($r.scene)" }
    if ($Before -and $r.mode -eq 'Quality' -and $left.dlss -ne $right.dlss) { throw 'Different DLSS libraries' }
    $all = $base + @($group.Group)
    foreach ($item in $all) {
        if (!$item.device -or !$item.driver -or $item.device -ne $r.device -or $item.driver -ne $r.driver -or
            $item.start.hdr -ne $r.start.hdr -or $item.start.fg_active -ne 'false' -or
            $item.start.effective_fov -ne $r.start.effective_fov) { throw 'Different GPU, driver, HDR, FG state or FOV' }
    }
    $a=Get-Representative $base
    $b=Get-Representative $group.Group
    $change=[math]::Round(($b.meanMs/$a.meanMs-1)*100,2)
    $tail=[math]::Round(($b.p99Ms/$a.p99Ms-1)*100,2)
    $note = if (!$Before) { 'mode_comparison' }
        elseif ($beforeGi -ne $afterGi) { 'ddgi_comparison' }
        elseif ($a.rounds -lt 3 -or $b.rounds -lt 3 -or @($all | Where-Object { $_.frame.seconds -lt 30 }).Count) { 'exploratory' }
        elseif ($change -gt 5 -or $tail -gt 10) { 'retest' } else { 'within_threshold' }
    $passDelta = [ordered]@{}
    foreach ($key in $b.gpuMs.Keys) {
        if ($a.gpuMs.Contains($key)) { $passDelta[$key]=[math]::Round($b.gpuMs[$key]-$a.gpuMs[$key],4) }
    }
    [pscustomobject]@{
        scene=$r.scene; before=$a; after=$b; fpsDelta=[math]::Round($b.fps-$a.fps,2)
        meanChangePct=$change; p99ChangePct=$tail; gpuDeltaMs=$passDelta; assessment=$note
    }
})
if (!$deltas.Count) { throw 'Need both modes for a within-run comparison' }
$file = if ($Before) { 'versions' } else { 'modes' }
@{ beforeSha=$left.sha; afterSha=$right.sha; beforeDdgi=$beforeGi; afterDdgi=$afterGi; route=$right.route; differences=$deltas } |
    ConvertTo-Json -Depth 8 | Set-Content -LiteralPath "$After/$file.json"
$deltas | Format-Table scene, fpsDelta, meanChangePct, p99ChangePct, assessment
