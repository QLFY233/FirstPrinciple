#Requires -Version 7.2
# Compare fixed views from Invoke-GameDdgi. Measurements are post-tonemap RGB8.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Directory)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$dir = (Resolve-Path -LiteralPath $Directory).Path
$ddgi = (Get-Content -Raw -LiteralPath "$dir/steps.txt").Contains('.ddgi:render_pipeline.true')
Add-Type -AssemblyName System.Drawing

function Read-DdgiPixels([string]$Name) {
    $image = [Drawing.Bitmap]::new("$dir/$Name.png")
    try {
        if ($image.Width -ne 1920 -or $image.Height -ne 1080) { throw "Unexpected dimensions for $Name" }
        $bounds = [Drawing.Rectangle]::new(0,0,1920,1080)
        $data = $image.LockBits($bounds, [Drawing.Imaging.ImageLockMode]::ReadOnly, [Drawing.Imaging.PixelFormat]::Format32bppArgb)
        try {
            if ($data.Stride -ne 1920*4) { throw "Unsupported pixel format for $Name" }
            $pixels = [byte[]]::new($data.Stride * $image.Height)
            [Runtime.InteropServices.Marshal]::Copy($data.Scan0,$pixels,0,$pixels.Length)
            return ,$pixels
        } finally { $image.UnlockBits($data) }
    } finally { $image.Dispose() }
}

if (!('GameDdgiStats' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
public sealed class GameDdgiStats {
    public string Shot { get; }
    public string Region { get; }
    public string Control { get; }
    public int Pixels { get; }
    public double R { get; }
    public double G { get; }
    public double B { get; }
    public double Luma { get; }
    public double DeltaLuma { get; }
    public double DeltaRedMinusGreen { get; }
    public double RGB_MAE { get; }
    public int MaxDelta { get; }
    public int ChangedPixels { get; }
    public int RedDominant { get; }
    public int GreenDominant { get; }
    public int BlueDominant { get; }
    public GameDdgiStats(string shot, string region, string control,
                         byte[] image, byte[] reference, int[] rect) {
        Shot = shot; Region = region; Control = control;
        long sr=0, sg=0, sb=0, dr=0, dg=0, db=0, error=0;
        for (int y=rect[1]; y<rect[3]; ++y) for (int x=rect[0]; x<rect[2]; ++x) {
            int i=(y*1920+x)*4;
            int b=image[i], g=image[i+1], r=image[i+2];
            int er=r-reference[i+2], eg=g-reference[i+1], eb=b-reference[i];
            int delta=Math.Max(Math.Abs(er),Math.Max(Math.Abs(eg),Math.Abs(eb)));
            sr+=r; sg+=g; sb+=b; dr+=er; dg+=eg; db+=eb;
            error+=Math.Abs(er)+Math.Abs(eg)+Math.Abs(eb);
            MaxDelta=Math.Max(MaxDelta,delta);
            if (delta>0) ChangedPixels++;
            if (r>g && r>b) RedDominant++;
            if (g>r && g>b) GreenDominant++;
            if (b>g && b>r) BlueDominant++;
            Pixels++;
        }
        double n=Pixels;
        R=sr/n; G=sg/n; B=sb/n;
        Luma=0.2126*R+0.7152*G+0.0722*B;
        DeltaLuma=(0.2126*dr+0.7152*dg+0.0722*db)/n;
        DeltaRedMinusGreen=(dr-dg)/n;
        RGB_MAE=error/(3*n);
    }
}
'@
}

function Measure-DdgiGroup([string[]]$Labels,[string]$View,[Collections.IDictionary]$Regions) {
    $control = "$($Labels[0])_$View"
    $reference = Read-DdgiPixels $control
    foreach ($label in $Labels) {
        $shot = "${label}_$View"
        $image = $reference
        if ($shot -ne $control) { $image = Read-DdgiPixels $shot }
        foreach ($key in $Regions.Keys) {
            [GameDdgiStats]::new($shot,$key,$control,$image,$reference,$Regions[$key])
        }
    }
}

# Half-open pixel bounds. Include both the source and its shadow in the whole-frame
# comparison, but isolate the unlit floor behind the plinth for the bounce test.
$room = [ordered]@{
    frame=0,0,1920,1080
    rear_wall=700,180,1150,550
    floor_shadow=1200,650,1430,695
}
$cornell = [ordered]@{
    frame=0,0,1920,1080
    left_wall=160,260,580,560
    right_wall=1340,260,1760,560
    left_box=700,355,815,605
    right_box=1050,485,1240,670
    left_floor=480,730,660,830
    right_floor=1340,735,1490,830
    rear_wall=870,240,1160,420
}
$rows = @(
    $views = @('final')
    if ($ddgi) { $views += 'indirect','probes' }
    foreach ($view in $views) {
        Measure-DdgiGroup @('d03_dark','d03_lamp','d03_extinguished','d03_open','d03_shut') $view $room
        Measure-DdgiGroup @('d03b_dark','d03b_lamp','d03b_extinguished') $view $room
        Measure-DdgiGroup @('d04_gray','d04_color','d04_gray_again') $view $cornell
    }
    Measure-DdgiGroup @('d04_gray','d04_color','d04_gray_again') albedo $cornell
    Measure-DdgiGroup @('d04_gray','d04_color') depth $cornell
)
$rows | Export-Csv -LiteralPath "$dir/measurements.csv"
$rows | Where-Object {
    ($_.Shot -like 'd03*' -and $_.Region -eq 'frame') -or
    ($_.Shot -like 'd04_color*' -and $_.Region -match '_(box|floor)$')
} | Select-Object Shot,Region,Luma,DeltaLuma,DeltaRedMinusGreen,RGB_MAE,MaxDelta
