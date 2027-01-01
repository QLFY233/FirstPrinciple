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

if (Test-Path -LiteralPath "$Directory/wall4a.png") {
    # Bare wall below the upper torch, clear of the sticks and flame particles.
    $previous = Open-LightingFrame wall4a
    $peak = $sum = $count = $changed = 0
    try {
        foreach ($suffix in 'b','c','d','e') {
            $current = Open-LightingFrame "wall4$suffix"
            try {
                for ($y=365; $y -lt 630; $y++) {
                    for ($x=780; $x -lt 1140; $x++) {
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
        wallSamples = $count
        wallChanged = $changed
        wallGreenMAE = [math]::Round($sum/$count,6)
        wallGreenPeak = $peak
        floorGreenSecondDifferenceRMS = [math]::Round([math]::Sqrt($energy/$samples),3)
    }
}
