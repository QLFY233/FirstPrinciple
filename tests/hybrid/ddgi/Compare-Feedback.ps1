#Requires -Version 7.2
# Compare two successful Test-Ddgi outputs from one build, with only feedback changed.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Single,
    [Parameter(Mandatory)][string]$Feedback
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$a = Get-Content -Raw -LiteralPath "$Single/ddgi/run.json" | ConvertFrom-Json
$b = Get-Content -Raw -LiteralPath "$Feedback/ddgi/run.json" | ConvertFrom-Json
if (!$a.ddgi -or !$b.ddgi -or $a.ddgiFeedback -or !$b.ddgiFeedback -or
    $a.frameGeneration -or $b.frameGeneration -or $a.framesRendered -ne 256 -or $b.framesRendered -ne 256 -or
    $a.activeRenderer -ne 'hybrid' -or $b.activeRenderer -ne 'hybrid' -or
    ($a.shaders | ConvertTo-Json -Compress) -cne ($b.shaders | ConvertTo-Json -Compress)) {
    throw 'Expected two 256-frame runs using identical Hybrid shaders and opposite feedback settings.'
}
foreach ($path in 'scene/manifest.json','scene/events.jsonl') {
    if ((Get-FileHash -LiteralPath "$Single/$path").Hash -ne (Get-FileHash -LiteralPath "$Feedback/$path").Hash) {
        throw "Different fixture data in $path"
    }
}
$first = Import-Csv -LiteralPath "$Single/measurements.csv"
$second = Import-Csv -LiteralPath "$Feedback/measurements.csv"
if ($first.Count -ne 30 -or $first.Count -ne $second.Count) { throw 'Incomplete measurements.' }
$report = for ($i=0; $i -lt $first.Count; ++$i) {
    $before = $first[$i]
    $after = $second[$i]
    $f = [int]$before.Frame
    $dir = 'ddgi/frame_{0:d4}' -f $f
    if ($before.Frame -ne $after.Frame -or $before.Near -ne $after.Near -or $before.Mid -ne $after.Mid) {
        throw "Mismatched coverage at $f"
    }
    $files = @('depth.bin','albedo.png','probes.png')
    # Cold or fully invalidated cells have no completed bank to sample.
    if ($f -in 0,16,48,64,96,112) { $files += 'indirect.bin' }
    foreach ($file in $files) {
        if ((Get-FileHash -LiteralPath "$Single/$dir/$file").Hash -ne (Get-FileHash -LiteralPath "$Feedback/$dir/$file").Hash) {
            throw "Unexpected difference in $file at frame $f"
        }
    }
    $singleLuma = ([double]$before.Left + [double]$before.Right) / 2
    $feedbackLuma = ([double]$after.Left + [double]$after.Right) / 2
    if ($f -in 15,31,47,63,79,95,111,143,175,207 -and $feedbackLuma -le $singleLuma) {
        throw "No additional indirect illumination on the floor at frame $f"
    }
    if ($f -in 112,127,144,159,176,191,240,255 -and [int]$after.Lit -ne 0) {
        throw "Stale or leaking light at frame $f"
    }
    [pscustomobject]@{Frame=$f; Single=$singleLuma; Feedback=$feedbackLuma; Delta=$feedbackLuma-$singleLuma
        SinglePeak=[double]$before.Peak; FeedbackPeak=[double]$after.Peak}
}
$report | Export-Csv -LiteralPath "$Feedback/feedback-comparison.csv"
$report
