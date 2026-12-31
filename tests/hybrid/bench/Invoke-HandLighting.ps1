#Requires -Version 7.2
# Run only with the offline test launcher. Each run creates its own flat world.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$McRoot,
    [Parameter(Mandatory)][string]$BuildInfo
)
$ErrorActionPreference = 'Stop'
$version = '26.4.1-Fabric_0.20.1'
$game = Join-Path $McRoot "versions/$version"
$launcher = Join-Path $McRoot 'launch-m0-test.ps1'
$meta = Get-Content -LiteralPath $BuildInfo -Raw | ConvertFrom-Json
$jar = @(Get-ChildItem "$game/mods/radiante*.jar" -File)
if ($jar.Count -ne 1 -or $meta.GITHUB_REPOSITORY -ne 'QLFY233/FirstPrinciple' -or
    $meta.GITHUB_SHA -notmatch '^[a-f0-9]{40}$' -or (Get-FileHash $jar[0].FullName).Hash -ne $meta.jar_sha256) {
    throw 'Expected the verified CI jar in an isolated test instance'
}
if (!(Test-Path -LiteralPath $launcher) -or (Get-Process java,javaw -ErrorAction SilentlyContinue)) {
    throw 'Expected exclusive access to the offline Minecraft test launcher'
}
$tag = Get-Date -Format 'yyyyMMdd_HHmmss_fff'
$world = "RadianteHand_$tag"
if (Test-Path -LiteralPath "$game/saves/$world") { throw "Refusing to reuse $world" }
$out = [IO.Path]::GetFullPath("$PSScriptRoot/../../../results/bench/hand_$tag")
New-Item -ItemType Directory -Path $out | Out-Null
Copy-Item -LiteralPath $BuildInfo -Destination "$out/build-info.json"
Write-Host "Hand evidence $out"

$steps = @(
    '2:framegen=0','3:vsync=false','4:rd=12','5:fov=70','6:hud=false',
    '7:cmd=/gamerule minecraft:spawn_mobs false','8:cmd=/gamerule minecraft:advance_time false',
    '9:cmd=/weather clear','10:cmd=/time set 6000','11:cmd=/gamemode creative @s',
    '15:pipe=renderer:hybrid:strict','35:pipe=preset:render_pipeline.preset.rt_nrd',
    '40:camera=first','41:slot=0','42:cmd=/clear @s','45:cmd=/tp @s 0.5 4 0.5 0 10',
    '53:cmd=/fill -1 3 -3 9 10 12 white_concrete hollow',
    '60:cmd=/time set midnight','65:cmd=/tp @s 0.55 4 10.63 -8 38',
    '70:pipe=mattr:render_pipeline.module.hybrid.name:render_pipeline.module.hybrid.attribute.soft_shadows:render_pipeline.true',
    '72:pipe=mattr:render_pipeline.module.hybrid.name:render_pipeline.module.hybrid.attribute.debug_view:off',
    '75:hud=true','140:shot=dark','142:pipe=mattr:render_pipeline.module.hybrid.name:render_pipeline.module.hybrid.attribute.debug_view:cluster_density',
    '165:shot=dark_density','167:cmd=/setblock 0 4 11 wall_torch[facing=north]'
)
# Wall at z=12, inner corner at x=0. Keep the torch below eye height, between the crosshair and right hand.
$cases = [ordered]@{
    tilt70 = @(70,'0.55 4 10.63 -8 38')
    tilt50 = @(50,'0.55 4 10.63 -8 38')
    tilt95 = @(95,'0.55 4 10.63 -8 38')
    near70 = @(70,'0.55 4 11.13 -8 56')
    steep70 = @(70,'0.55 4 11.13 -8 72')
}
$view = 'pipe=mattr:render_pipeline.module.hybrid.name:render_pipeline.module.hybrid.attribute.debug_view:'
$t = 170
foreach ($name in $cases.Keys) {
    $fov,$pose = $cases[$name]
    $steps += @(
        "${t}:fov=$fov","$($t+1):cmd=/tp @s $pose","$($t+3):${view}off",
        "$($t+54):shot=${name}_lit","$($t+56):${view}local_light","$($t+76):shot=${name}_local",
        "$($t+78):${view}normal","$($t+96):shot=${name}_normal",
        "$($t+98):${view}cluster_density","$($t+116):shot=${name}_density",
        "$($t+119):hud=false","$($t+132):shot=${name}_world",
        "$($t+134):${view}normal","$($t+152):shot=${name}_background","$($t+155):hud=true"
    )
    $t += 160
}
$steps += @("${t}:${view}off","$($t+10):quit")
$steps = $steps -replace ':shot=', ":shot=${tag}_"
$backup = @{}
foreach ($f in 'options.txt','radiante/options.properties','radiante/pipeline.yaml') {
    if (Test-Path -LiteralPath "$game/$f") { $backup[$f] = [IO.File]::ReadAllBytes("$game/$f") }
}
try {
    & pwsh -NoProfile -File $launcher -McRoot $McRoot -VersionId $version -LogDir $out -RunTag hand `
        -Width 1920 -Height 1080 -PreScript "140:testworld=$world" -DevScript ($steps -join ';') |
        Out-File "$out/launcher.log"
    if ($LASTEXITCODE) { throw "Client failed. See $out" }
    $log = Get-Content -LiteralPath "$out/hand-stdout.log" -Raw
    if (!$log.Contains("Saving chunks for level 'ServerLevel[$world]'") -or
        !$log.Contains('[dev] frame generation 0 ') -or !$log.Contains('requested=hybrid active=hybrid fallback=none') -or
        !$log.Contains('[Hybrid] built 1920x1080 (jitter=off, sun_shadow=ray_query, transparent_sun_shadows=on, soft_shadows=on') -or
        $log -match 'renderer strict check failed|<--\[HERE\]|\[dev\] frame generation [1-9]' -or
        (Get-FileHash "$game/radiante/prismrt.dll").Hash -ne $meta.dll_sha256) {
        throw "Invalid session. Inspect $out/hand-stdout.log"
    }
    $cursor = 0
    foreach ($step in $steps) {
        if ($step -match '^\d+:(pipe|fov|camera|hud|cmd)=(.+)$') {
            $action = $Matches[1]
            $value = $Matches[2]
            $event = switch ($action) {
                'pipe' { "pipeline $value rebuilt " }
                'cmd'  { "command $value" }
                default { "$action $value" }
            }
            $cursor = $log.IndexOf("[dev] $event", $cursor, [StringComparison]::Ordinal)
            if ($cursor -lt 0) { throw "Missing or out-of-order action: $step" }
            $cursor++
        }
        if ($step -match ":shot=${tag}_(\w+)$") {
            $name = $Matches[1]
            Copy-Item -LiteralPath "$game/screenshots/${tag}_$name.png" -Destination "$out/$name.png"
        }
    }
} finally {
    foreach ($f in $backup.Keys) { [IO.File]::WriteAllBytes("$game/$f", $backup[$f]) }
}


# Density encodes zero candidates as black and one as blue/cyan. Only count a dropout
# where the hand replaces a lit world pixel. A black beauty pixel alone proves nothing.
# Screenshots cannot distinguish a missing slice bit from failed cluster/light culling.
function Measure-HandDensity([string]$Name, [hashtable]$Images) {
    $tiles = @{}
    $hand = $eligible = $lost = $unknown = $dark = $edges = 0
    $previousRow = [int[]]::new(1920)
    # Exclude the creative hotbar, crosshair, chat and toast area at 1920x1080.
    for ($y = 656; $y -lt 1080; $y++) {
        $left = 0
        for ($x = 1344; $x -lt 1856; $x++) {
            $above = $previousRow[$x]
            $previousRow[$x] = 0
            $a = $Images.normal.GetPixel($x,$y)
            $b = $Images.background.GetPixel($x,$y)
            # The HUD adds a vignette even to normal debug output. Compare chromaticity
            # so a darkened wall cannot masquerade as a hand in the outer tiles.
            $sumA = [Math]::Max(1, $a.R + $a.G + $a.B)
            $sumB = [Math]::Max(1, $b.R + $b.G + $b.B)
            $delta = [Math]::Abs($a.R*$sumB - $b.R*$sumA) + [Math]::Abs($a.G*$sumB - $b.G*$sumA) +
                     [Math]::Abs($a.B*$sumB - $b.B*$sumA)
            if ($delta -lt 0.05*$sumA*$sumB) {
                $left = 0
                continue
            }
            $hand++
            $p = $Images.lit.GetPixel($x,$y)
            $value = 1 + (($p.R*54 + $p.G*183 + $p.B*19) -shr 8)
            if (($x%16 -eq 0 -and $left -and [Math]::Abs($value-$left) -ge 24) -or
                ($y%16 -eq 0 -and $above -and [Math]::Abs($value-$above) -ge 24)) { $edges++ }
            $left = $previousRow[$x] = $value
            $d = $Images.dark_density.GetPixel($x,$y)
            if ($d.R -le 12 -and $d.G -le 12 -and $d.B -le 12) { $dark++ }
            $w = $Images.world.GetPixel($x,$y)
            if ($w.B -lt 40 -or $w.B-$w.R -lt 20) { continue }
            $eligible++
            $c = $Images.density.GetPixel($x,$y)
            if ($c.B -ge 40 -and $c.B-$c.R -ge 20) { continue }
            if ($c.R -gt 12 -or $c.G -gt 12 -or $c.B -gt 12) { $unknown++; continue }
            $lost++
            $key = "$($x -shr 4),$($y -shr 4)"
            $tiles[$key]++
        }
    }
    $status = if ($hand -lt 10000 -or $dark -lt .95*$hand -or $eligible -lt .9*$hand) {
        'BLOCKED'
    } elseif ($lost) { 'FAIL' } elseif ($unknown) { 'REVIEW' } else { 'PASS' }
    [pscustomobject]@{
        case = $Name; densityStatus = $status; handPixels = $hand; darkControlBlack = $dark
        worldActive = $eligible; zeroCandidates = $lost; ambiguous = $unknown
        litGridEdgePixels = $edges; zeroPixelsByTileXY = $tiles
    }
}

$results = foreach ($name in $cases.Keys) {
    $images = @{}
    try {
        foreach ($kind in 'normal','background','density','world','lit','local','dark','dark_density') {
            $file = if ($kind.StartsWith('dark')) { $kind } else { "${name}_$kind" }
            $images[$kind] = [Drawing.Bitmap]::new("$out/$file.png")
            if ($images[$kind].Width -ne 1920 -or $images[$kind].Height -ne 1080) {
                throw "Unexpected screenshot size for $file"
            }
        }
        Measure-HandDensity $name $images
    } finally {
        foreach ($image in $images.Values) { $image.Dispose() }
    }
}
$results | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath "$out/hand-density.json"
$results | Format-Table -ExcludeProperty zeroPixelsByTileXY
if ($results.densityStatus -ne 'PASS') { throw "Inspect density results in $out/hand-density.json" }
