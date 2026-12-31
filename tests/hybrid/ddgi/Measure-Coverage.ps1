#Requires -Version 7.2
# Classify the missing DDGI samples in RenderLab GPU dumps by their geometric grid bounds.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Directory)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$dir = (Resolve-Path -LiteralPath $Directory).Path
$run = Get-Content -LiteralPath "$dir/run.json" -Raw | ConvertFrom-Json
if (!$run.ddgi -or $run.activeRenderer -ne 'hybrid' -or $run.frameGeneration) { throw 'Expected a DDGI replay without FG.' }
$manifest = Get-Content -LiteralPath "$($run.sceneDir)/manifest.json" -Raw | ConvertFrom-Json
$cameras = @($manifest.buffers | Where-Object kind -eq 'frame_records')
if ($cameras.Count -ne 1 -or $cameras[0].stride -ne 256 -or $cameras[0].offset -ne 0) { throw 'Expected v1 frames.' }
$cameraFile = Join-Path $run.sceneDir $cameras[0].path
if ((Get-FileHash -LiteralPath $cameraFile).Hash -ne $cameras[0].sha256) { throw 'Camera data hash mismatch.' }
if (-not ('DdgiCoverage' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;
using System.Numerics;
using System.Runtime.InteropServices;
public sealed class DdgiCoverage {
    public int Frame { get; }
    public int Surfaces { get; }
    public int Near { get; }
    public int Mid { get; }
    public int Missing => Surfaces - Near - Mid;
    public int InsideNear { get; }
    public int InsideMidOnly { get; }
    public int OutsideBoth { get; }
    public int Boundary => Missing - InsideNear - InsideMidOnly - OutsideBoth;
    // The shader offsets the receiver along its normal by 0.015. Treat the margin
    // as ambiguous so that no estimate depends on the quantized normal preview.
    static int Classify(Vector3 p, Vector3 start, float spacing) {
        Vector3 d = p - start;
        Vector3 margin = Vector3.Min(d, new Vector3(23,11,23) * spacing - d);
        float m = Math.Min(margin.X, Math.Min(margin.Y, margin.Z));
        return m > 0.016f ? 1 : m < -0.016f ? -1 : 0;
    }
    public DdgiCoverage(string directory, byte[] cameras, int frame, int width, int height) {
        Frame = frame;
        int offset = checked(frame * 256);
        float Start(int axis, int half, int step) =>
            (float)((Math.Floor(BitConverter.ToDouble(cameras, offset+16+8*axis)/step) - half)*step
                  + 0.5 - BitConverter.ToDouble(cameras, offset+16+8*axis));
        Vector3 first = new Vector3(Start(0,12,1),Start(1,6,1),Start(2,12,1));
        Vector3 second = new Vector3(Start(0,12,4),Start(1,6,4),Start(2,12,4));
        // Reading column-major GLM data as row-major System.Numerics transposes
        // each transform, so row vectors multiply view then projection.
        var view = MemoryMarshal.Read<Matrix4x4>(cameras.AsSpan(offset+40));
        var proj = MemoryMarshal.Read<Matrix4x4>(cameras.AsSpan(offset+104));
        if (proj.M34 < 0 && proj.M43 < 0) {
            proj.M13 = proj.M14-proj.M13; proj.M23 = proj.M24-proj.M23;
            proj.M33 = proj.M34-proj.M33; proj.M43 = proj.M44-proj.M43;
        } else if (proj.M34 < 0 && proj.M43 > 0 && proj.M33 < 0) {
            proj.M13 = 2*proj.M13-proj.M14; proj.M23 = 2*proj.M23-proj.M24;
            proj.M33 = 2*proj.M33-proj.M34; proj.M43 = 2*proj.M43-proj.M44;
        }
        float aspect = (float)BitConverter.ToUInt32(cameras,offset+8) / BitConverter.ToUInt32(cameras,offset+12);
        proj.M11 *= aspect / ((float)width / height);
        if (!Matrix4x4.Invert(view * proj, out var inv)) throw new InvalidDataException("Singular projection");
        var depth = MemoryMarshal.Cast<byte,float>(File.ReadAllBytes(Path.Combine(directory,"depth.bin")).AsSpan());
        var indirect = MemoryMarshal.Cast<byte,Vector4>(File.ReadAllBytes(Path.Combine(directory,"indirect.bin")).AsSpan());
        if (depth.Length != width*height || indirect.Length != depth.Length) throw new InvalidDataException("Layer dimensions");
        for (int i=0; i<depth.Length; ++i) {
            if (depth[i] <= 0) continue;
            Surfaces++;
            if (indirect[i].W > 0) { Near++; continue; }
            if (indirect[i].W < 0) { Mid++; continue; }
            var clip = new Vector4((2*(i%width)+1f)/width-1, (2*(i/width)+1f)/height-1, depth[i], 1);
            var h = Vector4.Transform(clip, inv);
            var p = new Vector3(h.X,h.Y,h.Z)/h.W;
            if (!float.IsFinite(p.LengthSquared())) throw new InvalidDataException("Invalid receiver position");
            int near = Classify(p,first,1), mid = Classify(p,second,4);
            if (near > 0) InsideNear++;
            else if (near < 0 && mid > 0) InsideMidOnly++;
            else if (near < 0 && mid < 0) OutsideBoth++;
        }
    }
}
'@
}
$bytes = [IO.File]::ReadAllBytes($cameraFile)
$rows = foreach ($f in $run.dumpedFrames) {
    $path = Join-Path $dir ('frame_{0:d4}' -f $f)
    [DdgiCoverage]::new($path,$bytes,$f,$run.resolution.width,$run.resolution.height)
}
$rows | Export-Csv -LiteralPath "$dir/coverage.csv"
$rows
