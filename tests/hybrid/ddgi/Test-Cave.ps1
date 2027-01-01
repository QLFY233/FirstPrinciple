#requires -Version 7.2
# Offline S04. Derive a long passage from the procedural v1 box meshes.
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
if (Test-Path -LiteralPath $root) { throw "Use a fresh output directory ($root)." }
$scene = Join-Path $root 'scene'
$out = Join-Path $root 'ddgi'
& $exe generate-fixture --preset m5-ddgi --frames 128 --out $scene
if ($LASTEXITCODE) { throw 'Could not create geometry.' }
$manifest = Get-Content -Raw -LiteralPath "$scene/manifest.json" | ConvertFrom-Json -AsHashtable
$events = Get-Content -LiteralPath "$scene/events.jsonl" | ForEach-Object { $_ | ConvertFrom-Json -AsHashtable }
$gate = $events | Where-Object { $_.op -eq 'section.patch' -and $_.id -eq 'sec_3' }
$light = $events | Where-Object { $_.op -eq 'light.upsert' -and $_.kind -eq 2 } | Select-Object -First 1
$origin = $manifest.worldOriginBlocks
$manifest.id = 'synth-passage'
$manifest.weather.sunEnabled = $false
$manifest.buffers = @($manifest.buffers | Where-Object {
    $_.kind -eq 'frame_records' -or $_.id -match '^sec_[013]_r0_[iv]$'
})
# Stretch the left chamber only. The aperture now occupies x = [-13,-12].
# The camera looks along +X at y = 2.1, inside the aperture's vertical range.
$sequence = [Collections.Generic.List[string]]::new()
foreach ($buffer in $manifest.buffers) {
    $file = Join-Path $scene $buffer.path
    $bytes = [IO.File]::ReadAllBytes($file)
    if ($buffer.kind -eq 'vertex') {
        if ($buffer.stride -ne 64) { throw 'Expected v1 vertices.' }
        for ($offset = 0; $offset -lt $bytes.Length; $offset += 64) {
            $x = [BitConverter]::ToSingle($bytes, $offset)
            if ($x -le -3) { [BitConverter]::GetBytes([single]($x - 9)).CopyTo($bytes, $offset) }
        }
    } elseif ($buffer.kind -eq 'frame_records') {
        if ($buffer.stride -ne 256 -or $buffer.count -ne 128) { throw 'Expected v1 frames.' }
        [single[]]$view = @(0,0,-1,0, 0,1,0,0, 1,0,0,0, 0,0,0,1)
        for ($f = 0; $f -lt 128; ++$f) {
            $offset = $f * 256
            # Enter, close behind the camera, carry a lamp three blocks
            # further in and back, turn it off, reopen and walk out.
            $x = if ($f -lt 32) { -16 + 13 * $f / 31 }
                 elseif ($f -ge 48 -and $f -lt 80) { -3 + 3 * [Math]::Sin([Math]::PI * ($f-48) / 31) }
                 elseif ($f -ge 96) { -3 - 13 * ($f-96) / 31 }
                 else { -3 }
            [BitConverter]::GetBytes([double]($origin[0]+$x)).CopyTo($bytes, $offset+16)
            [BitConverter]::GetBytes([double]($origin[1]+2.1)).CopyTo($bytes, $offset+24)
            [BitConverter]::GetBytes([double]$origin[2]).CopyTo($bytes, $offset+32)
            [Buffer]::BlockCopy($view, 0, $bytes, $offset+40, 64)
            [BitConverter]::GetBytes([uint32]0).CopyTo($bytes, $offset+240)
            if ($f -eq 40) {
                $gate.frame = $f
                $sequence.Add(($gate | ConvertTo-Json -Compress))
            } elseif ($f -ge 48 -and $f -lt 80) {
                $light.frame = $f
                $light.position = @(($origin[0]+$x+0.5), ($origin[1]+1.6), ($origin[2]+0.3))
                $sequence.Add(($light | ConvertTo-Json -Compress))
            } elseif ($f -eq 80) {
                $sequence.Add((@{op='light.remove';id=$light.id;frame=$f;seq=0} | ConvertTo-Json -Compress))
            } elseif ($f -eq 88) {
                $sequence.Add((@{op='section.remove';id=$gate.id;frame=$f;seq=0} | ConvertTo-Json -Compress))
            }
        }
    } else { continue }
    [IO.File]::WriteAllBytes($file, $bytes)
    $buffer.sha256 = (Get-FileHash -LiteralPath $file).Hash.ToLowerInvariant()
}
$sequence | Set-Content -LiteralPath "$scene/events.jsonl" -Encoding utf8NoBOM
$manifest | ConvertTo-Json -Depth 32 | Set-Content -LiteralPath "$scene/manifest.json" -Encoding utf8NoBOM
& $exe validate --scene $scene
if ($LASTEXITCODE) { throw 'Invalid passage.' }
$frames = @(0,10,16,31,39,40,47,48,63,79,80,87,88,95,111,117,127)
& $exe replay --scene $scene --ddgi --require-renderer hybrid @feedbackArgs --dump-frames ($frames -join ',') --out $out
if ($LASTEXITCODE) { throw 'Passage replay failed.' }
$run = Get-Content -Raw -LiteralPath "$out/run.json" | ConvertFrom-Json
$enabled = $run.PSObject.Properties['ddgiFeedback'] -and $run.ddgiFeedback
if ($enabled -ne $Feedback.IsPresent) { throw 'Unexpected DDGI feedback mode.' }
if (!$run.ddgi -or $run.frameGeneration -or $run.activeRenderer -ne 'hybrid' -or $run.framesRendered -ne 128 -or
    $run.eventsApplied -ne 35 -or $run.resolution.width -ne 1280 -or $run.resolution.height -ne 720) {
    throw 'Unexpected passage replay parameters.'
}
if (-not ('PassageMeasurement' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;
public sealed class PassageMeasurement {
    public int Frame {get; set;}
    public double Luma {get; set;}
    public int Lit {get; set;}
    public int Covered {get; set;}
    public PassageMeasurement(string file, int frame) {
        Frame = frame;
        byte[] bytes = File.ReadAllBytes(file);
        if (bytes.Length != 1280*720*16) throw new InvalidDataException("Bad indirect buffer");
        float[] d = new float[bytes.Length/4];
        Buffer.BlockCopy(bytes, 0, d, 0, bytes.Length);
        for (int i=0; i<d.Length; i+=4) {
            if (!float.IsFinite(d[i]+d[i+1]+d[i+2]+d[i+3])) throw new InvalidDataException("Not finite");
            if (d[i]!=0 || d[i+1]!=0 || d[i+2]!=0) Lit++;
            if (d[i+3]!=0) Covered++;
            Luma += 0.2126*d[i]+0.7152*d[i+1]+0.0722*d[i+2];
        }
        Luma /= 1280*720;
    }
}
'@
}
$m = @{}
$measurements = foreach ($f in $frames) {
    $m[$f] = [PassageMeasurement]::new((Join-Path $out ('frame_{0:d4}/indirect.bin' -f $f)), $f)
    $m[$f]
}
$measurements | Export-Csv -LiteralPath "$root/measurements.csv"
$measurements | Format-Table -AutoSize
$rows = Import-Csv -LiteralPath "$out/frames.csv"
foreach ($f in 48..80) {
    if ($rows[$f].ddgiEnvironmentReset -ne '0' -or [int]$rows[$f].environmentReused -le 0 -or
        $rows[$f].ddgiReset -ne '1' -or [int]$rows[$f].probesReused -ne 0) {
        throw "Unexpected static or moving light history at $f"
    }
}
foreach ($f in 40,47,80,87) {
    if ($m[$f].Lit -ne 0 -or $m[$f].Covered -lt 800000) { throw "Residual light or missing samples at $f" }
}
foreach ($f in 48,63,79) {
    if ($m[$f].Luma -lt 0.005 -or $m[$f].Covered -lt 800000) { throw "Missing held light at $f" }
}
if ($m[10].Luma -lt $m[39].Luma + 0.002 -or $m[117].Luma -lt $m[95].Luma + 0.002) {
    throw 'The opening must receive more diffuse sky than the deep passage on entry and exit.'
}
foreach ($pair in @(@(0,127),@(10,117),@(16,111),@(39,95),@(48,79))) {
    $a = Join-Path $out ('frame_{0:d4}/depth.bin' -f $pair[0])
    $b = Join-Path $out ('frame_{0:d4}/depth.bin' -f $pair[1])
    if ((Get-FileHash $a).Hash -ne (Get-FileHash $b).Hash) { throw "Different geometry at $pair" }
}
Write-Output 'PASS - S04 passage, held light and sky'
