#Requires -Version 7.2
# Run only with the offline test launcher. Each run creates its own flat world.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$McRoot,
    [Parameter(Mandatory)][string]$BuildInfo,
    [switch]$ExpectOverlap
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
$world = "RadianteBars_$tag"
if (Test-Path -LiteralPath "$game/saves/$world") { throw "Refusing to reuse $world" }
$out = [IO.Path]::GetFullPath("$PSScriptRoot/../../../results/bench/bars_$tag")
New-Item -ItemType Directory -Path $out | Out-Null
Copy-Item -LiteralPath $BuildInfo -Destination "$out/build-info.json"
Write-Host "Bars evidence $out"

$steps = @(
    '2:framegen=0','3:vsync=false','4:rd=12','5:fov=70','6:hud=false',
    '7:cmd=/gamerule minecraft:spawn_mobs false','8:cmd=/gamerule minecraft:advance_time false',
    '9:cmd=/weather clear','10:cmd=/time set 6000','11:cmd=/gamemode creative @s',
    '15:pipe=renderer:hybrid:strict','35:pipe=preset:render_pipeline.preset.rt_nrd',
    '45:cmd=/tp @s 0.5 4 0.5 0 10','48:cmd=/difficulty normal',
    '55:cmd=/fill -4 3 -1 4 3 6 white_concrete',
    '58:cmd=/setblock 0 4 3 iron_bars',
    '64:cmd=/tp @s -0.176 4 2.05 -25 41',
    '70:pipe=mattr:render_pipeline.module.hybrid.name:render_pipeline.module.hybrid.attribute.soft_shadows:render_pipeline.true',
    '72:pipe=mattr:render_pipeline.module.hybrid.name:render_pipeline.module.hybrid.attribute.debug_view:off',
    '130:shot=y4','135:shot=y4repeat'
)
$t = 140
foreach ($y in 15,16,31,64) {
    $floor = $y - 1
    $steps += @(
        "${t}:cmd=/fill -4 $floor -1 4 $floor 6 white_concrete",
        "$($t+4):cmd=/setblock 0 $y 3 iron_bars",
        "$($t+8):cmd=/tp @s -0.176 $y 2.05 -25 41",
        "$($t+53):shot=y$y"
    )
    $t += 58
}
$steps += @(
    '375:cmd=/fill -4 63 -1 4 63 2 air',
    '380:cmd=/fill -4 62 -1 4 62 2 white_concrete',
    '385:cmd=/tp @s 0.19 63 2.65 -20 32','435:shot=close',
    '440:cmd=/tp @s 0.81 63 2.65 20 32','490:shot=mirror',
    '495:cmd=/setblock 0 63 3 air','545:shot=exposed','555:quit'
)
$steps = $steps -replace ':shot=', ":shot=${tag}_"
$backup = @{}
foreach ($f in 'options.txt','radiante/options.properties','radiante/pipeline.yaml') {
    if (Test-Path -LiteralPath "$game/$f") { $backup[$f] = [IO.File]::ReadAllBytes("$game/$f") }
}
try {
    & pwsh -NoProfile -File $launcher -McRoot $McRoot -VersionId $version -LogDir $out -RunTag bars `
        -Width 1920 -Height 1080 -PreScript "140:testworld=$world" -DevScript ($steps -join ';') |
        Out-File "$out/launcher.log"
    if ($LASTEXITCODE) { throw "Client failed. See $out" }
    $log = Get-Content -LiteralPath "$out/bars-stdout.log" -Raw
    if (!$log.Contains("Saving chunks for level 'ServerLevel[$world]'") -or
        !$log.Contains('[dev] fov 70') -or !$log.Contains('[dev] render distance 12 ') -or
        !$log.Contains('[dev] frame generation 0 ') -or !$log.Contains('requested=hybrid active=hybrid fallback=none') -or
        !$log.Contains('[Hybrid] built 1920x1080 (jitter=off, sun_shadow=ray_query, transparent_sun_shadows=on, soft_shadows=on') -or
        $log -match 'renderer strict check failed|<--\[HERE\]|\[dev\] frame generation [1-9]' -or
        (Get-FileHash "$game/radiante/prismrt.dll").Hash -ne $meta.dll_sha256) {
        throw "Invalid session. Inspect $out/bars-stdout.log"
    }
    foreach ($step in $steps) {
        if ($step -match ":shot=${tag}_(\w+)$") {
            $name = $Matches[1]
            Copy-Item -LiteralPath "$game/screenshots/${tag}_$name.png" -Destination "$out/$name.png"
        }
    }
} finally {
    foreach ($f in $backup.Keys) { [IO.File]::WriteAllBytes("$game/$f", $backup[$f]) }
}

# Sample the cap beside the vertical blades. Calibrated for this white concrete scene only.
Add-Type -AssemblyName System.Drawing
$rows = foreach ($name in 'y4','y4repeat','y15','y16','y31','y64','close','mirror','exposed') {
    $x, $y = switch ($name) {
        'close' { 966,584 }
        'mirror' { 943,584 }
        'exposed' { 943,584 }
        default { 962,607 }
    }
    $bmp = [Drawing.Bitmap]::FromFile("$out/$name.png")
    try {
        if ($bmp.Width -ne 1920 -or $bmp.Height -ne 1080) { throw "Invalid size for $name" }
        $green = foreach ($i in $x..($x+7)) {
            foreach ($j in $y..($y+4)) { $bmp.GetPixel($i,$j).G }
        }
        $stats = $green | Measure-Object -Minimum -Maximum
        [pscustomobject]@{ View=$name; X=$x; Y=$y; MinG=$stats.Minimum; MaxG=$stats.Maximum; DarkPixels=@($green | Where-Object { $_ -lt 95 }).Count }
    } finally { $bmp.Dispose() }
}
$rows | Export-Csv -Path "$out/contact.csv"
$rows
foreach ($row in $rows) {
    $expected = if ($ExpectOverlap -or $row.View -eq 'exposed') { 40 } else { 0 }
    if ($row.DarkPixels -ne $expected) { throw "Check $out/$($row.View).png and contact.csv" }
}
