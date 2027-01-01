#Requires -Version 7.2
# Compare fixed views from Invoke-GameDdgi. Measurements are post-tonemap RGB8.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Directory,
    [switch]$NoExport,
    [switch]$ColorReport
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$dir = (Resolve-Path -LiteralPath $Directory).Path
$steps = Get-Content -Raw -LiteralPath "$dir/steps.txt"
$ddgi = $steps.Contains('.ddgi:render_pipeline.true')
$assist = $steps.Contains('.ddgi_sky_assist:render_pipeline.true')
$isolated = $steps.Contains('frames=start:d04_green')
$windowTest = $steps.Contains('frames=start:d03_window_open')
$windows = @('open','sky','rb','br','red','blue','shut') | ForEach-Object { "d03_window_$_" }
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
        bool atWall=region.EndsWith("_wall_foot",StringComparison.Ordinal);
        for (int x=rect[0]; x<rect[2]; ++x) {
          // Fit from the fixed gray/color albedo silhouettes, not the lit image.
          int edge=atWall ? (int)Math.Ceiling(850-0.36*Math.Min(x,1919-x)) : 0;
          for (int y=edge+rect[1]; y<edge+rect[3]; ++y) {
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
    # White front faces nearest each colored wall. Also track the two narrow
    # inward-facing sides separately; their normals face the opposite wall.
    left_box_edge=690,340,722,610
    right_box_edge=1223,480,1255,675
    left_box_side=845,365,857,594
    right_box_side=1009,487,1018,635
    # Vertical coordinates here are offsets below the wall/floor boundary.
    left_wall_foot=160,10,636,42
    right_wall_foot=1284,10,1760,42
}
$wallShots = @('d04_gray','d04_color','d04_gray_again')
if ($isolated) { $wallShots += 'd04_green','d04_gray_middle','d04_red','d04_gray_end' }
$rows = @(
    $views = @('final')
    if ($ddgi) { $views += 'indirect','probes' }
    if ($assist) { $views += 'sky_assist' }
    foreach ($view in $views) {
        Measure-DdgiGroup @('d03_dark','d03_lamp','d03_extinguished','d03_open','d03_shut') $view $room
        Measure-DdgiGroup @('d03b_dark','d03b_lamp','d03b_extinguished') $view $room
        Measure-DdgiGroup $wallShots $view $cornell
    }
    Measure-DdgiGroup $wallShots albedo $cornell
    Measure-DdgiGroup ($wallShots | Where-Object { $isolated -or $_ -ne 'd04_gray_again' }) depth $cornell
    if ($windowTest) {
        $receivers = [ordered]@{
            frame=0,0,1920,1080
            rear_wall=700,270,1150,490
            left_patch=850,614,880,632
            right_patch=945,614,975,632
        }
        foreach ($view in 'final','indirect','sun_vis','albedo','depth','probes') {
            Measure-DdgiGroup $windows $view $receivers
        }
    }
    if ($assist) {
        # Two equal patches on the same white wall. The right patch is under a roof.
        $far = [ordered]@{ exposed=770,460,885,520; roofed=1035,460,1150,520 }
        foreach ($view in 'final','probes','indirect','sky_assist','albedo','depth') {
            Measure-DdgiGroup @('assist_off','assist_on') $view $far
        }
    }
)
if (!$NoExport) { $rows | Export-Csv -LiteralPath "$dir/measurements.csv" }
$sample = @{}
foreach ($row in $rows) { $sample["$($row.Shot)/$($row.Region)"] = $row }

# A black room is only informative if the neighboring lamp was actually active.
$log = Get-Content -Raw -LiteralPath "$dir/ddgi-stdout.log"
$roomViews = if ($ddgi) { 'final','indirect' } else { 'final' }
foreach ($label in 'd03_dark','d03_lamp','d03_extinguished','d03_open','d03_shut','d03b_dark','d03b_lamp','d03b_extinguished') {
    $start = $log.IndexOf("[dev] bench $label start ")
    $end = $log.IndexOf("[dev] bench $label stop ")
    if ($start -lt 0 -or $end -le $start) { throw "Missing capture window for $label" }
    $lights = @([regex]::Matches($log.Substring($start,$end-$start),'\[HybridLocalLight\] active=(\d+)') |
        ForEach-Object { [int]$_.Groups[1].Value } | Sort-Object -Unique)
    if ($lights.Count -ne 1 -or $lights[0] -ne [int]$label.EndsWith('_lamp')) { throw "Unexpected active light count for $label" }
    foreach ($view in $roomViews) {
        $frame = $sample["${label}_$view/frame"]
        if ($label -in 'd03_lamp','d03_open') {
            if ($frame.DeltaLuma -le 0 -or $sample["${label}_$view/rear_wall"].DeltaLuma -le 0) {
                throw "Missing illumination in ${label}_$view"
            }
        } elseif ($frame.ChangedPixels -or ($ddgi -and $frame.Luma -ne 0)) {
            throw "Residual light or a change behind the partition in ${label}_$view"
        }
    }
    if ($ddgi) {
        foreach ($region in $room.Keys) {
            $probe = $sample["${label}_probes/$region"]
            if ($probe.GreenDominant + $probe.BlueDominant -eq 0) { throw "No probe coverage for $label/$region" }
        }
    }
    if ($assist -and $sample["${label}_sky_assist/frame"].Luma -ne 0) {
        throw "Unexpected sky estimate on a covered room surface at $label"
    }
}

if ($windowTest) {
    foreach ($label in $windows) {
        $start = $log.IndexOf("[dev] bench $label start ")
        $end = $log.IndexOf("[dev] bench $label stop ")
        if ($start -lt 0 -or $end -le $start) { throw "Missing capture window for $label" }
        $body = $log.Substring($start,$end-$start)
        if ($body -notmatch '\[HybridLocalLight\] active=0\b' -or $body -match '\[HybridLocalLight\] active=[1-9]') {
            throw "Expected no local lamps for $label"
        }
        if ($steps.Contains('attribute.method.reinhard')) {
            $method = 'render_pipeline.module.tone_mapping.attribute.method'
            $fixed = $body.IndexOf("[settings] ${method}: $method.bedrock_provisional -> $method.reinhard")
            $restored = $body.IndexOf("[settings] ${method}: $method.reinhard -> $method.bedrock_provisional")
            if ($fixed -lt 0 -or $restored -le $fixed) { throw "Missing receiver curve changes for $label" }
        }
        foreach ($region in 'left_patch','right_patch','rear_wall') {
            if ($sample["${label}_albedo/$region"].MaxDelta -gt 1 -or $sample["${label}_depth/$region"].MaxDelta -gt 1) {
                throw "Changed receiver for $label/$region"
            }
            $probe = $sample["${label}_probes/$region"]
            if ($probe.GreenDominant + $probe.BlueDominant -eq 0) { throw "Missing probe coverage for $label/$region" }
        }
        if ($sample["${label}_sun_vis/rear_wall"].Luma -ne 0) { throw "Direct solar visibility on rear wall at $label" }
    }
    foreach ($view in 'sun_vis','indirect','final') {
        if ($sample["d03_window_shut_$view/frame"].Luma -ne 0) { throw "Residual window light in $view" }
    }
    if ($sample['d03_window_sky_sun_vis/frame'].Luma -ne 0 -or $sample['d03_window_sky_indirect/rear_wall'].Luma -le 0) {
        throw 'Failed to isolate skylight under the canopy.'
    }
    foreach ($patch in 'left_patch','right_patch') {
        if ($sample["d03_window_open_sun_vis/$patch"].Luma -le 0) { throw "No direct sun on $patch" }
        foreach ($pattern in 'rb','br') {
            $sun = $sample["d03_window_${pattern}_sun_vis/$patch"]
            $expectRed = ($patch -eq 'left_patch') -eq ($pattern -eq 'rb')
            if (($expectRed -and $sun.R -le $sun.B) -or (!$expectRed -and $sun.B -le $sun.R)) {
                throw "Window pattern not reproduced at $pattern/$patch"
            }
        }
    }
    foreach ($view in 'indirect','final') {
        $red = $sample["d03_window_red_$view/rear_wall"]
        $blue = $sample["d03_window_blue_$view/rear_wall"]
        if ($red.R -le $blue.R -or $blue.B -le $red.B) { throw "No rear wall color response in $view" }
    }
}

if ($assist) {
    foreach ($region in 'exposed','roofed') {
        foreach ($state in 'on','off') {
            $coverage = $sample["assist_${state}_probes/$region"]
            if ($coverage.RedDominant -ne $coverage.Pixels -or $sample["assist_${state}_indirect/$region"].Luma -ne 0) {
                throw "The distant receiver has probe evidence at $region"
            }
        }
        if ($sample["assist_on_albedo/$region"].MaxDelta -gt 1 -or $sample["assist_on_depth/$region"].MaxDelta -gt 1) {
            throw "Distant receiver geometry or material changed at $region"
        }
        if ($sample["assist_off_sky_assist/$region"].Luma -ne 0) { throw "Sky estimate survived deactivation at $region" }
    }
    if ($sample['assist_on_sky_assist/roofed'].Luma -ne 0 -or $sample['assist_on_final/roofed'].MaxDelta -gt 1) {
        throw 'Sky estimate leaked through the roof'
    }
    if ($sample['assist_on_sky_assist/exposed'].Luma -le 0 -or $sample['assist_on_final/exposed'].DeltaLuma -le 0) {
        throw 'No sky estimate on the exposed far receiver'
    }
}

# The colored side walls are input controls only. Never use their radiance as a
# measure of bounced light. Keep raw RGB and a scale-invariant chromaticity.
function Get-RedGreenIndex($Row) {
    $sum = $Row.R + $Row.G + $Row.B
    if ($sum -eq 0) { return [double]::NaN }
    return 100 * ($Row.R - $Row.G) / $sum
}
function Measure-WallShift([string]$Before,[string]$Treatment,[string]$After) {
    $red = $sample["${Treatment}_albedo/left_wall"]
    $green = $sample["${Treatment}_albedo/right_wall"]
    $wallsChanged = ($Treatment -eq 'd04_green' ? $red.MaxDelta -le 1 : $red.DeltaRedMinusGreen -gt 0) -and
        ($Treatment -eq 'd04_red' ? $green.MaxDelta -le 1 : $green.DeltaRedMinusGreen -lt 0)
    foreach ($gray in $Before,$After) {
        if ($sample["${gray}_albedo/left_wall"].MaxDelta -gt 1 -or $sample["${gray}_albedo/right_wall"].MaxDelta -gt 1) {
            $wallsChanged = $false
        }
    }
    foreach ($region in $cornell.Keys) {
        if ($region -in 'frame','left_wall','right_wall') { continue }
        $albedo = $depth = 0
        foreach ($shot in $Before,$Treatment,$After) {
            $albedo = [Math]::Max($albedo,$sample["${shot}_albedo/$region"].MaxDelta)
            if ($isolated -or $shot -ne 'd04_gray_again') {
                $depth = [Math]::Max($depth,$sample["${shot}_depth/$region"].MaxDelta)
            }
        }
        foreach ($view in $roomViews) {
            $first = $sample["${Before}_$view/$region"]
            $color = $sample["${Treatment}_$view/$region"]
            $last = $sample["${After}_$view/$region"]
            $a = Get-RedGreenIndex $first
            $b = Get-RedGreenIndex $color
            $c = Get-RedGreenIndex $last
            [pscustomobject]@{
                Region=$region; View=$view; Treatment=$Treatment
                ControlsOK=($wallsChanged -and $albedo -le 1 -and $depth -le 1 -and [double]::IsFinite($a+$b+$c))
                AlbedoPeak=$albedo; DepthPeak=$depth
                Gray=$a; Color=$b; GrayAgain=$c
                Shift=$b-($a+$c)/2; GraySpan=[Math]::Abs($c-$a)
                FromFirst=$b-$a; FromLast=$b-$c
                RawRGShift=$color.DeltaRedMinusGreen-($first.DeltaRedMinusGreen+$last.DeltaRedMinusGreen)/2
                LumaShift=$color.Luma-($first.Luma+$last.Luma)/2; GrayLumaSpan=[Math]::Abs($last.Luma-$first.Luma)
            }
        }
    }
}
$colors = @(
    Measure-WallShift d04_gray d04_color d04_gray_again
    if ($isolated) {
        Measure-WallShift d04_gray_again d04_green d04_gray_middle
        Measure-WallShift d04_gray_middle d04_red d04_gray_end
    }
)
if (!$NoExport) { $colors | Export-Csv -LiteralPath "$dir/d04-color.csv" }
if ($ColorReport) { return $colors }
$rows | Where-Object {
    $_.Shot -like 'assist_on_*' -or
    ($_.Shot -like 'd03*' -and $_.Region -eq 'frame') -or
    ($_.Shot -like 'd04_color*' -and $_.Region -match '_(box|floor)$')
} | Select-Object Shot,Region,Luma,DeltaLuma,DeltaRedMinusGreen,RGB_MAE,MaxDelta
