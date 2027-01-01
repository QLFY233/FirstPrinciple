#Requires -Version 7.2
# Hold geometry, open sky and a dim red lamp fixed. Only the moving red lamp's power differs.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$RenderLab,
    [Parameter(Mandatory)][string]$OutDir,
    [switch]$Feedback
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$exe = (Resolve-Path -LiteralPath $RenderLab).Path
$feedbackArgs = @()
if ($Feedback) { $feedbackArgs += '--ddgi-feedback' }
$root = [IO.Path]::GetFullPath($OutDir, $PWD.Path)
if (Test-Path -LiteralPath $root) { throw "Choose a fresh directory ($root)." }
$frames = 191,192,207,208,215,223,224,239,240,241,245
foreach ($variant in 'control','moving') {
    $scene = "$root/$variant-scene"
    & $exe generate-fixture --preset m5-ddgi --frames 256 --out $scene
    if ($LASTEXITCODE) { throw 'Fixture generation failed.' }
    $events = foreach ($line in Get-Content -LiteralPath "$scene/events.jsonl") {
        $e = $line | ConvertFrom-Json -AsHashtable
        # Skip the shutter and the stationary lamp's removal.
        if ($e.frame -in 112,176) { continue }
        if ($e.op -eq 'light.upsert') {
            $power = if ($e.id -eq 1) { 0.2 } elseif ($variant -eq 'moving') { 12.0 } else { 0.0 }
            $e.color = @($power,0,0)
        }
        $e | ConvertTo-Json -Compress
    }
    $events | Set-Content -LiteralPath "$scene/events.jsonl" -Encoding utf8NoBOM
    & $exe validate --scene $scene
    if ($LASTEXITCODE) { throw "Invalid $variant fixture." }
    & $exe replay --scene $scene --ddgi --require-renderer hybrid --frames 180:245 @feedbackArgs --dump-frames ($frames -join ',') --out "$root/$variant"
    if ($LASTEXITCODE) { throw "Failed to replay $variant." }
    $run = Get-Content -Raw "$root/$variant/run.json" | ConvertFrom-Json
    $enabled = $run.PSObject.Properties['ddgiFeedback'] -and $run.ddgiFeedback
    if ($enabled -ne $Feedback.IsPresent) { throw 'Unexpected DDGI feedback mode.' }
    if (!$run.ddgi -or $run.activeRenderer -ne 'hybrid' -or $run.frameGeneration -or $run.framesRendered -ne 66 -or
        $run.resolution.width -ne 1280 -or $run.resolution.height -ne 720) { throw "Invalid $variant run." }
}

if (-not ('MovingLightDelta' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;
public sealed class MovingLightDelta {
    public int Frame { get; }
    public int ChangedRed { get; }
    public int ChangedOther { get; }
    public double MeanRedDelta { get; }
    public double MeanSkyGreen { get; }
    public MovingLightDelta(int frame, string control, string moving) {
        Frame = frame;
        byte[] a = File.ReadAllBytes(control), b = File.ReadAllBytes(moving);
        const int pixels = 1280 * 720;
        if (a.Length != pixels * 16 || b.Length != a.Length) throw new InvalidDataException("Layer size");
        for (int i = 0; i < a.Length; i += 16) {
            float delta = BitConverter.ToSingle(b, i) - BitConverter.ToSingle(a, i);
            float green = BitConverter.ToSingle(a, i+4);
            if (!float.IsFinite(delta) || !float.IsFinite(green)) throw new InvalidDataException("Invalid radiance");
            if (delta != 0) ChangedRed++;
            MeanRedDelta += delta / (double)pixels;
            MeanSkyGreen += green / (double)pixels;
            if (!a.AsSpan(i+4, 12).SequenceEqual(b.AsSpan(i+4, 12))) ChangedOther++;
        }
    }
}
'@
}
$rows = Import-Csv "$root/moving/frames.csv"
$measurements = foreach ($f in $frames) {
    $file = 'frame_{0:d4}/indirect.bin' -f $f
    [MovingLightDelta]::new($f, "$root/control/$file", "$root/moving/$file")
}
$measurements | Export-Csv "$root/measurements.csv"
foreach ($m in $measurements) {
    $f = $m.Frame
    $row = $rows[$f - 180]
    if ([int]$row.frameIndex -ne $f -or [int]$row.active_local_lights -lt 1) { throw "Missing control light at $f" }
    if ($m.ChangedOther -ne 0 -or $m.MeanSkyGreen -le 0) { throw "Sky or probe coverage changed at $f" }
    if ($f -lt 192 -or $f -ge 240) {
        if ($m.ChangedRed -ne 0) { throw "Residual moving lamp at $f" }
    } elseif ($m.MeanRedDelta -le 0.001) { throw "Moving lamp did not contribute at $f" }
}
foreach ($f in 208..223) {
    $row = $rows[$f - 180]
    if ([int]$row.environmentReused -le 0 -or [int]$row.probesReused -ne 0) { throw "Wrong history at $f" }
}
$measurements | Format-Table -AutoSize
Write-Output 'PASS - independent skylight, moving lamp and first-frame removal with another lamp present'
