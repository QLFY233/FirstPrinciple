#Requires -Version 7.2
# Measurements in display-code units on the fixed 1920x1080 views in Invoke-LightingRegression.
param([Parameter(Mandatory)][string]$Directory)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

function Open-LightingFrame([string]$Name) {
    $file = Get-Item -LiteralPath (Join-Path $Directory "$Name.png")
    $frame = [Drawing.Bitmap]::new($file.FullName)
    if ($frame.Width -ne 1920 -or $frame.Height -ne 1080) {
        $frame.Dispose()
        throw "Expected a native 1920x1080 screenshot for $Name"
    }
    return $frame
}

# The top edge of the sea-lantern shadow on the back wall. Use the same rectangle in both
# builds, including unchanged pixels. Measure successive saved frames, not FPS or linear energy.
$previous = Open-LightingFrame shadow155
$sum = 0L
$changed = 0
$peak = 0
$count = 0
try {
    foreach ($t in 158,162,167,171) {
        $current = Open-LightingFrame "shadow$t"
        try {
            for ($y=280; $y -lt 420; $y++) {
                for ($x=510; $x -lt 720; $x++) {
                    $a = $previous.GetPixel($x,$y)
                    $b = $current.GetPixel($x,$y)
                    $d = [Math]::Abs([int]$a.G - $b.G)
                    $peak = [Math]::Max($peak,$d)
                    $sum += $d
                    if ($d -gt 0) { $changed++ }
                    $count++
                }
            }
        } catch {
            $current.Dispose()
            throw
        }
        $previous.Dispose()
        $previous = $current
    }
} finally {
    $previous.Dispose()
}

# A horizontal scan on the wall, to the right of the warm torch, away from both particle clouds.
# When the third source drops out the red channel jumps at the candidate crossover.
$wall = Open-LightingFrame three
$jump = 0
try {
    for ($x=860; $x -lt 1080; $x++) {
        $jump = [Math]::Max($jump, [Math]::Abs([int]$wall.GetPixel($x,310).R - $wall.GetPixel(($x+1),310).R))
    }
} finally {
    $wall.Dispose()
}
[pscustomobject]@{
    shadowSamples = $count
    shadowChanged = $changed
    shadowGreenMAE = [math]::Round($sum/$count,6)
    shadowGreenPeak = $peak
    threeLightRedMaxStep = $jump
}

function Measure-FrameChanges($Names, $X0, $Y0, $X1, $Y1) {
    $previous = Open-LightingFrame $Names[0]
    $peak = $sum = $count = $changed = 0
    try {
        foreach ($frameName in $Names[1..($Names.Count-1)]) {
            $current = Open-LightingFrame $frameName
            try {
                for ($y=$Y0; $y -lt $Y1; $y++) {
                    for ($x=$X0; $x -lt $X1; $x++) {
                        $d = [Math]::Abs([int]$previous.GetPixel($x,$y).G - $current.GetPixel($x,$y).G)
                        $peak = [Math]::Max($peak,$d)
                        $sum += $d
                        if ($d -gt 0) { $changed++ }
                        $count++
                    }
                }
            } finally {
                $previous.Dispose()
                $previous = $current
            }
        }
    } finally { $previous.Dispose() }

    [pscustomobject]@{
        sequence = $Names[0]
        samples = $count
        changed = $changed
        greenMAE = [math]::Round($sum/$count,6)
        greenPeak = $peak
    }
}

if (Test-Path -LiteralPath "$Directory/wall4a.png") {
    # Bare wall below the upper torch, clear of the sticks and flame particles.
    Measure-FrameChanges @('wall4a','wall4b','wall4c','wall4d','wall4e') 780 365 1140 630
    if (Test-Path -LiteralPath "$Directory/baseA.png") {
        Measure-FrameChanges @('baseA','baseB','baseC','baseD','torchBase') 850 580 1070 704
        Measure-FrameChanges @('wallA','wallB','wallC','wallD','single') 810 580 1110 790
    }
    # Second differences on the floor on both sides of the shaft, excluding its silhouette.
    $floor = Open-LightingFrame torchBase
    $energy = 0.0
    $samples = 0
    try {
        for ($y=580; $y -lt 704; $y++) {
            for ($x=850; $x -lt 1070; $x++) {
                if ($x -ge 924 -and $x -lt 996) { continue }
                $d = [int]$floor.GetPixel(($x-1),$y).G + $floor.GetPixel(($x+1),$y).G - 2*$floor.GetPixel($x,$y).G
                $energy += $d*$d
                $samples++
            }
        }
    } finally { $floor.Dispose() }
    [pscustomobject]@{
        floorGreenSecondDifferenceRMS = [math]::Round([math]::Sqrt($energy/$samples),3)
    }
}

if (Test-Path -LiteralPath "$Directory/behindOn.png") {
    $on = Open-LightingFrame behindOn
    $off = Open-LightingFrame behindOff
    $corner = Open-LightingFrame glowCorner
    try {
        $peak = $sum = $count = 0
        for ($y=0; $y -lt 1080; $y+=4) {
            for ($x=0; $x -lt 1920; $x+=4) {
                $a = $on.GetPixel($x,$y)
                $b = $off.GetPixel($x,$y)
                $d = [Math]::Max([Math]::Abs([int]$a.R - $b.R),
                    [Math]::Max([Math]::Abs([int]$a.G - $b.G),[Math]::Abs([int]$a.B - $b.B)))
                $peak = [Math]::Max($peak,$d)
                $sum += $d
                $count++
            }
        }
        # Wall immediately to the right of the glowstone and a second patch farther out.
        $near = $far = 0
        for ($y=530; $y -lt 540; $y++) {
            for ($x=1080; $x -lt 1090; $x++) {
                $near += $corner.GetPixel($x,$y).G
                $far += $corner.GetPixel(($x+40),$y).G
            }
        }
        [pscustomobject]@{
            behindSamples = $count
            behindMaxChannelMAE = [math]::Round($sum/$count,6)
            behindPeak = $peak
            cornerNearGreen = $near/100
            cornerFarGreen = $far/100
        }
    } finally {
        $on.Dispose()
        $off.Dispose()
        $corner.Dispose()
    }
}

if (Test-Path -LiteralPath "$Directory/single.png") {
    # Fixed display levels on the right penumbra, 21 rows just below the wall torch.
    foreach ($name in 'single','returned','settled') {
        $b = Open-LightingFrame $name
        try {
            $energy = 0.0
            $lo = $hi = $null
            for ($x=960; $x -lt 1140; $x++) {
                $sum = 0
                for ($y=600; $y -le 620; $y++) {
                    $v = [int]$b.GetPixel($x,$y).G
                    $sum += $v
                    $d = [int]$b.GetPixel(($x-1),$y).G + $b.GetPixel(($x+1),$y).G - 2*$v
                    $energy += $d*$d
                }
                if ($null -eq $lo -and $sum -ge 25*21) { $lo = $x }
                if ($null -eq $hi -and $sum -ge 60*21) { $hi = $x }
            }
            [pscustomobject]@{
                frame = $name
                widthGreen25to60 = if ($null -ne $lo -and $null -ne $hi) { $hi-$lo }
                greenSecondDifferenceRMS = [math]::Round([math]::Sqrt($energy/(180*21)),3)
            }
        } finally { $b.Dispose() }
    }
}
