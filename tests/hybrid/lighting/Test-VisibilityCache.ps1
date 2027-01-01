#Requires -Version 7.2
# Compare fresh processes so that no history can leak between repetitions.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$RenderLab,
    [Parameter(Mandatory)][string]$OutDir,
    [ValidateRange(2,10)][int]$Repeats = 3,
    [switch]$Soft
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$exe = (Resolve-Path -LiteralPath $RenderLab).Path
$root = [IO.Path]::GetFullPath($OutDir, $PWD.Path)
if (Test-Path -LiteralPath $root) { throw "Use a fresh output directory ($root)." }
$scene = Join-Path $root 'scene'
& $exe generate-fixture --preset m4b-soft-shadow-cache --frames 60 --out $scene
if ($LASTEXITCODE) { throw 'Could not create the M4b scene.' }
$frames = 0,14,15,24,25,35,45,55
$files = 'albedo.png','depth-preview.png','depth.bin','final.png','material-id.bin','normal.png','sun-visibility.png'
$shadows = if ($Soft) { 'on' } else { 'off' }
$ref = @{}
$off = @{}
$errorsFound = [Collections.Generic.List[string]]::new()
for ($i = 0; $i -le $Repeats; ++$i) {
    $out = Join-Path $root "run$i"
    $enabled = [int]($i -gt 0)
    & $exe replay --scene $scene --require-renderer hybrid --dump-frames ($frames -join ',') --out $out `
        --set debug.view=local_light --set "local_light.vis_cache=$enabled" --set cluster.active_mask=1 `
        --set local_light.max_rays=2 --soft-shadows $shadows | Out-Host
    if ($LASTEXITCODE) { throw "Replay $i failed." }
    $config = Get-Content -LiteralPath "$out/effective-config.json" -Raw | ConvertFrom-Json
    if ($config.'debug.view' -ne 'local_light' -or $config.'local_light.vis_cache' -ne [bool]$enabled -or
        $config.'shadow.soft' -ne [bool]$Soft -or $config.'local_light.max_rays' -ne 2 -or
        !$config.'cluster.active_mask' -or $config.ddgi) { throw "Unexpected settings for run $i." }
    $rows = @(Import-Csv -LiteralPath "$out/frames.csv")
    if ($rows.Count -ne 60 -or $rows[0].frameIndex -ne '0' -or $rows[-1].frameIndex -ne '59') {
        throw "Incomplete replay $i."
    }
    if ([long]$rows[0].vis_cache_hits -ne 0) { $errorsFound.Add("run$i cold cache hit") }
    if ($enabled) {
        if ([long]$rows[0].vis_cache_writes -le 0 -or [long]$rows[14].vis_cache_hits -le 0) {
            $errorsFound.Add("run$i did not warm the cache")
        }
        foreach ($frame in 25,35) {
            if ([long]$rows[$frame].vis_cache_hits -ne 0 -or [long]$rows[$frame].vis_cache_writes -le 0) {
                $errorsFound.Add("run$i reused visibility across geometry change at $frame")
            }
        }
    } elseif ($rows | Where-Object { [long]$_.vis_cache_hits -or [long]$_.vis_cache_writes -or [long]$_.vis_cache_misses }) {
        throw 'The uncached control accessed the cache.'
    }
    foreach ($frame in $frames) {
        foreach ($file in $files) {
            $key = 'frame_{0:D4}/{1}' -f $frame,$file
            $digest = (Get-FileHash -LiteralPath "$out/$key").Hash
            if (!$enabled) { $off[$key] = $digest; continue }
            if (($frame -eq 0 -or $file -ne 'final.png') -and $off[$key] -ne $digest) {
                $errorsFound.Add("run$i control mismatch $key")
            }
            if ($i -eq 1) { $ref[$key] = $digest }
            elseif ($ref[$key] -ne $digest) { $errorsFound.Add("run$i repeat mismatch $key") }
        }
    }
    if ($enabled) {
        $counts = $rows | Select-Object frameIndex,vis_cache_hits,vis_cache_misses,vis_cache_writes,local_rays_dispatched,local_rays_lit,local_rays_occluded,skipped_no_evidence | ConvertTo-Csv
        if ($i -eq 1) { $firstCounts = $counts }
        elseif (Compare-Object $firstCounts $counts -SyncWindow 0) { $errorsFound.Add("run$i ray counts changed") }
    }
}
if ($errorsFound.Count) { throw ($errorsFound -join [Environment]::NewLine) }
Write-Host "PASS - $Repeats deterministic cached runs, $($ref.Count) files per run and 60 frames of counters, soft=$shadows"

# Inspect quality separately. Trace every candidate in a fresh diagnostic
# replay, leaving the fixture, previous references and test thresholds intact.
if (!$Soft) {
    & $exe replay --scene $scene --require-renderer hybrid --dump-frames 14 --out "$root/eight" `
        --set debug.view=local_light --set local_light.vis_cache=0 --set cluster.active_mask=1 `
        --set local_light.max_rays=8 --soft-shadows off | Out-Host
    if ($LASTEXITCODE) { throw 'All-candidate replay failed.' }
    $full = @(Import-Csv -LiteralPath "$root/eight/frames.csv")
    if ($full.Count -ne 60 -or [long]$full[14].skipped_no_evidence -or
        [long]$full[14].local_rays_dispatched -le [long]$rows[14].local_rays_dispatched) {
        throw 'The diagnostic replay did not trace the extra candidates.'
    }
    foreach ($run in 'run0','run1') {
        $compare = "$root/inspect-$run"
        & $exe compare --reference "$root/eight/frame_0014" --candidate "$root/$run/frame_0014" `
            --expect-same-geometry --profile inspect --out $compare | Out-Host
        if ($LASTEXITCODE) { throw "Could not compare frame 14 for $run." }
        $metrics = Get-Content -Raw -LiteralPath "$compare/metrics.json" | ConvertFrom-Json
        if (!$metrics.final.compared -or $metrics.depth.changedPixels -or $metrics.materialId.mismatchedPixels) {
            throw "Missing image comparison or changed geometry at $run."
        }
        if ($run -eq 'run1' -and ($metrics.final.changedPixels -or [long]$rows[14].skipped_no_evidence)) {
            throw 'The warmed hard-shadow cache missed a sample or differed from the full fixture at frame 14.'
        }
        if ($run -eq 'run0' -and !$metrics.final.changedPixels) { throw 'Uncached control was not sensitive.' }
    }
}
