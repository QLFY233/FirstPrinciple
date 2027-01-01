#requires -Version 7.2
# Offline only. The caller supplies a verified RenderLab artifact.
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
if (Test-Path -LiteralPath $root) { throw "Choose a fresh output directory for this run ($root)." }
$scene = Join-Path $root 'scene'
$out = Join-Path $root 'ddgi'
$frames = @(0,15,16,31,47,48,63,64,79,95,96,111,112,127,128,143,144,159,160,175,176,191,192,207,215,223,224,239,240,255)

& $exe generate-fixture --preset m5-ddgi --out $scene
if ($LASTEXITCODE) { throw 'Could not create the M5 fixture.' }
& $exe validate --scene $scene
if ($LASTEXITCODE) { throw 'Invalid fixture.' }
& $exe replay --scene $scene --require-renderer hybrid --ddgi @feedbackArgs --dump-frames ($frames -join ',') --out $out
if ($LASTEXITCODE) { throw 'DDGI replay failed.' }
$run = Get-Content -Raw -LiteralPath "$out/run.json" | ConvertFrom-Json
$enabled = $run.PSObject.Properties['ddgiFeedback'] -and $run.ddgiFeedback
if ($enabled -ne $Feedback.IsPresent) { throw 'Unexpected DDGI feedback mode.' }
if (!$run.ddgi -or $run.frameGeneration -or $run.activeRenderer -ne 'hybrid' -or $run.framesRendered -ne 256 -or
    $run.eventsApplied -ne 27 -or $run.resolution.width -ne 1280 -or $run.resolution.height -ne 720) {
    throw 'Unexpected renderer, frame range, event count or dimensions.'
}

# Scan the unquantized layer. RGB is pre-exposure reflected radiance.
# W encodes near (+) or mid (-) interpolation confidence. A black image
# with no usable probes must not pass a leak test.
if (-not ('DdgiMeasurement' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;
public sealed class DdgiMeasurement {
    public int Frame { get; set; }
    public double R { get; set; }
    public double G { get; set; }
    public double B { get; set; }
    public double Left { get; set; }
    public double Right { get; set; }
    public double Peak { get; set; }
    public int Lit { get; set; }
    public int Near { get; set; }
    public int Mid { get; set; }
    public int WallEdges { get; set; }
    public DdgiMeasurement(string path, int frame) {
        Frame = frame;
        byte[] bytes = File.ReadAllBytes(path);
        if (bytes.Length != 1280 * 720 * 16) throw new InvalidDataException("Unexpected DDGI buffer size");
        float[] data = new float[bytes.Length / 4];
        Buffer.BlockCopy(bytes, 0, data, 0, bytes.Length);
        for (int y = 0; y < 720; ++y) for (int x = 0; x < 1280; ++x) {
            int i = (y * 1280 + x) * 4;
            float r = data[i], g = data[i+1], b = data[i+2], w = data[i+3];
            if (!float.IsFinite(r+g+b+w) || Math.Min(Math.Min(r,g),b) < 0 || Math.Abs(w) > 1)
                throw new InvalidDataException("Invalid DDGI sample");
            if (w > 0) Near++;
            if (w < 0) Mid++;
            double peak = Math.Max(r, Math.Max(g,b));
            Peak = Math.Max(Peak, peak);
            if (peak > 0) Lit++;
            // The center wall is flat, with uniform albedo and no occluders.
            // Count large second differences on both axes of the linear layer.
            if (x >= 404 && x < 876 && y >= 203 && y < 516) {
                for (int step = 4; step <= 5120; step *= 1280) {
                    for (int c = 0; c < 3; ++c) {
                        if (Math.Abs(2*data[i+c] - data[i+c-step] - data[i+c+step]) > 0.005) {
                            WallEdges++;
                            break;
                        }
                    }
                }
            }
            // Equal areas of the same white floor, away from the glass and divider.
            if (y < 570 || y >= 650) continue;
            double luma = (0.2126*r + 0.7152*g + 0.0722*b) / (160*80);
            if (x >= 360 && x < 520) Left += luma;
            if (x >= 760 && x < 920) {
                Right += luma;
                R += r / (160.0*80); G += g / (160.0*80); B += b / (160.0*80);
            }
        }
    }
}
'@
}
$m = @{}
Add-Type -AssemblyName System.Drawing
$measurements = foreach ($f in $frames) {
    $folder = Join-Path $out ('frame_{0:d4}' -f $f)
    foreach ($file in 'probes.png','indirect.png','albedo.png') {
        if (!(Test-Path -LiteralPath "$folder/$file")) { throw "Missing $file at frame $f" }
    }
    if ($f -in 0,15,16,31,47,48,63,64,79,95,96,111) {
        $image = [Drawing.Bitmap]::new("$folder/albedo.png")
        try {
            for ($y = 570; $y -lt 650; $y++) {
                for ($x = 760; $x -lt 920; $x++) {
                    $pixel = $image.GetPixel($x,$y)
                    if ($pixel.R -ne 204 -or $pixel.G -ne 204 -or $pixel.B -ne 204) {
                        throw "Receiver albedo changed at frame $f, pixel ($x,$y)"
                    }
                }
            }
        } finally { $image.Dispose() }
    }
    $m[$f] = [DdgiMeasurement]::new("$folder/indirect.bin", $f)
    $m[$f]
}
$measurements | Export-Csv -LiteralPath "$root/measurements.csv"
$measurements | Format-Table Frame,R,G,B,Left,Right,Peak,Lit,Near,Mid,WallEdges -AutoSize
$errorsFound = [Collections.Generic.List[string]]::new()
function Assert-Ddgi([bool]$Pass, [string]$Name) {
    if (!$Pass) { $errorsFound.Add($Name) }
}
foreach ($f in $frames) {
    Assert-Ddgi (($m[$f].Near + $m[$f].Mid) -gt 0.85 * 1280 * 720) "Insufficient probe coverage at $f"
}
foreach ($f in 112,127,144,159,176,191,240,255) {
    Assert-Ddgi ($m[$f].Lit -eq 0) "Nonzero indirect light at $f"
}
foreach ($f in 0,15,31,47,63,79,95,111,143,207) {
    Assert-Ddgi ($m[$f].WallEdges -lt 296) "More than 0.1% sharp transitions on the flat wall at $f"
}
foreach ($pair in @(@(0,16),@(15,31),@(48,64),@(63,79))) {
    $red = $m[$pair[0]]
    $blue = $m[$pair[1]]
    Assert-Ddgi ($red.R -gt $blue.R + 0.001 -and $blue.B -gt $red.B + 0.001) "Tint swap at $pair"
}
foreach ($f in 96,111,128,143,160,175,192,207,215,223,224,239) {
    Assert-Ddgi ($m[$f].Left + $m[$f].Right -gt 0.001) "Missing bounce at $f"
}
Assert-Ddgi ($m[95].Right -gt $m[111].Right + 0.001) 'Sunlight through the opening'
Assert-Ddgi ($m[207].Left -gt $m[207].Right -and $m[223].Right -gt $m[223].Left) 'Held light motion'
$rows = Import-Csv -LiteralPath "$out/frames.csv"
Assert-Ddgi (($rows | Measure-Object -Property probesRelocated -Sum).Sum -gt 0) 'No probes relocated'
Assert-Ddgi (($rows | Measure-Object -Property probesDisabled -Sum).Sum -gt 0) 'No probes disabled in solid walls'
Assert-Ddgi ([int]$rows[15].probesReused -gt 0) 'No temporal reuse in static scene'
foreach ($row in $rows) {
    Assert-Ddgi (([int]$row.probesTraced + [int]$row.probesDisabled) -eq 2048) "Wrong probe count at $($row.frameIndex)"
    if ($row.ddgiReset -eq '1') {
        Assert-Ddgi ([int]$row.probesReused -eq 0) "Stale samples at $($row.frameIndex)"
    }
}
foreach ($f in 16,32,48,64,80,96,112,128,176,192,223,240) {
    Assert-Ddgi ($rows[$f].ddgiReset -eq '1') "Missing history reset at $f"
}
foreach ($f in 144,160,224,239) {
    Assert-Ddgi ($rows[$f].ddgiReset -eq '0') "Unexpected reset on camera motion at $f"
}
foreach ($f in 0,16,32,48,64,80,96,112) {
    Assert-Ddgi ($rows[$f].ddgiEnvironmentReset -eq '1' -and [int]$rows[$f].environmentReused -eq 0) "Stale sky or geometry at $f"
}
foreach ($f in (@(128,176,192,240) + (208..223))) {
    Assert-Ddgi ($rows[$f].ddgiEnvironmentReset -eq '0' -and [int]$rows[$f].environmentReused -gt 0) "Lost sky history at $f"
    Assert-Ddgi ($rows[$f].ddgiReset -eq '1' -and [int]$rows[$f].probesReused -eq 0) "Stale light history at $f"
}
# Reuse the saved configuration without passing --ddgi. Only the manifest ID
# differs. Preserve the original input and compare the entire floating layer.
$renamed = Join-Path $root 'renamed'
Copy-Item -LiteralPath $scene -Destination $renamed -Recurse
$manifestPath = Join-Path $renamed 'manifest.json'
$manifest = Get-Content -Raw -LiteralPath $manifestPath | ConvertFrom-Json -AsHashtable
$manifest.id = 'label-invariance'
$manifest | ConvertTo-Json -Depth 32 | Set-Content -LiteralPath $manifestPath -Encoding utf8NoBOM
& $exe replay --scene $renamed --config "$out/effective-config.json" --frames 0:15 --out "$root/roundtrip"
if ($LASTEXITCODE) { throw 'Replay of saved configuration failed.' }
foreach ($file in 'indirect.bin','albedo.png','depth.bin','final.png') {
    Assert-Ddgi ((Get-FileHash "$root/roundtrip/$file").Hash -eq (Get-FileHash "$out/frame_0015/$file").Hash) "Round trip mismatch in $file"
}
if ($errorsFound.Count) { throw ($errorsFound -join [Environment]::NewLine) }
Write-Output 'PASS - M5 fixed-exposure DDGI regression'
