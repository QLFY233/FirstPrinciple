#Requires -Version 7.2
# Run only with the offline test launcher. Each run creates its own flat world.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$McRoot,
    [Parameter(Mandatory)][string]$BuildInfo,
    [switch]$TorchRoom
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
$world = "RadianteLighting_$tag"
if (Test-Path -LiteralPath "$game/saves/$world") { throw "Refusing to reuse $world" }
$out = [IO.Path]::GetFullPath("$PSScriptRoot/../../../results/bench/lighting_$tag")
New-Item -ItemType Directory -Path $out | Out-Null
Copy-Item -LiteralPath $BuildInfo -Destination "$out/build-info.json"
Write-Host "Lighting evidence $out"

$steps = @(
    '2:framegen=0','3:vsync=false','4:rd=12','5:fov=70','6:hud=false',
    '7:cmd=/gamerule minecraft:spawn_mobs false','8:cmd=/gamerule minecraft:advance_time false',
    '9:cmd=/weather clear','10:cmd=/time set 6000','11:cmd=/gamemode creative @s',
    '15:pipe=renderer:hybrid:strict','35:pipe=preset:render_pipeline.preset.rt_nrd',
    '45:cmd=/tp @s 0.5 4 0.5 0 10','48:cmd=/difficulty normal',
    '55:cmd=/fill -7 3 -3 7 10 12 white_concrete hollow',
    '61:cmd=/setblock 1 4 6 white_concrete','62:cmd=/setblock -1 4 3 sea_lantern',
    '64:cmd=/tp @s 0.5 4 0.5 0 12',
    '70:pipe=mattr:render_pipeline.module.hybrid.name:render_pipeline.module.hybrid.attribute.soft_shadows:render_pipeline.true',
    '72:pipe=mattr:render_pipeline.module.hybrid.name:render_pipeline.module.hybrid.attribute.debug_view:off',
    # Fixed camera, still emitter and blocker. Compare the same penumbra across all five frames.
    '155:shot=shadow155','158:shot=shadow158','162:shot=shadow162','167:shot=shadow167','171:shot=shadow171',
    '177:cmd=/setblock 1 4 6 air','178:cmd=/setblock -1 4 3 air',
    '179:cmd=/setblock 0 4 3 end_rod','180:cmd=/tp @s 0.5 4 1.5 0 31','230:shot=rod',
    # Keep the two world lights fixed. Add a held soul torch as the third source.
    '234:cmd=/setblock 0 4 3 air','235:cmd=/setblock 2 5 11 wall_torch[facing=north]',
    '236:cmd=/setblock 0 4 9 soul_torch','237:cmd=/tp @s 0.5 4 6.5 -10 14','275:shot=two',
    '280:cmd=/item replace entity @s hotbar.0 with soul_torch','281:slot=0','330:shot=three',
    '335:cmd=/clear @s','337:cmd=/setblock 0 4 9 air','338:cmd=/fill 0 3 8 4 3 11 grass_block',
    '339:cmd=/tp @s 2.9 4 10.1 31 38','340:hud=true','390:shot=hand',
    '393:hud=false','394:cmd=/tp @s 2.9 4 9.4 18 41','430:shot=grass',
    # Daylight contact, entity transparency and a roofed corner.
    '434:cmd=/fill -6 10 -2 6 10 11 air','435:cmd=/setblock 2 5 11 air',
    '436:cmd=/setblock 0 4 3 iron_bars','437:cmd=/tp @s 0.5 4 1.9 0 41','481:shot=bars',
    '483:cmd=/setblock 0 4 3 air','484:cmd=/tp @s 0.5 4 0.5 0 15',
    '485:cmd=/summon slime 0.5 4 3.5 {Size:2,NoAI:1b,PersistenceRequired:1b,Rotation:[180f,0f]}',
    '531:shot=slime','535:cmd=/fill 2 8 7 6 8 11 white_concrete',
    '537:cmd=/tp @s 1.5 4 6.5 -45 -8','594:shot=corner',
    '598:cmd=/tp @s 2.9 4 10.65 24 18','600:cmd=/setblock 2 5 11 wall_torch[facing=north]',
    '602:hud=true','647:shot=close','655:quit'
)
if ($TorchRoom) {
    # Keep the standard sequence intact, then isolate three wall torches and a held fourth light.
    $steps = $steps[0..($steps.Length - 2)] + @(
        '650:hud=false','651:cmd=/kill @e[type=slime]',
        '652:cmd=/fill -7 3 -3 7 10 12 white_concrete hollow',
        '653:cmd=/tp @s 0.5 4 9.3 0 3',
        '655:cmd=/setblock -1 5 11 wall_torch[facing=north]',
        '656:cmd=/setblock 1 5 11 wall_torch[facing=north]',
        '657:cmd=/setblock 0 6 11 wall_torch[facing=north]',
        '710:shot=wall3','715:cmd=/item replace entity @s hotbar.0 with torch','716:slot=0',
        '780:shot=wall4a','783:shot=wall4b','787:shot=wall4c','792:shot=wall4d','798:shot=wall4e',
        '820:fps=begin_wall4','820:frames=start:wall4','1020:frames=stop','1020:fps=end_wall4',
        '1034:cmd=/clear @s','1035:cmd=/fill -1 5 11 1 6 11 air',
        '1036:cmd=/setblock 0 4 11 torch','1037:cmd=/tp @s 0.5 4 10.4 0 49',
        '1081:shot=baseA','1084:shot=baseB','1088:shot=baseC','1093:shot=baseD',
        '1100:shot=torchBase','1105:cmd=/setblock 0 4 11 air',
        '1106:cmd=/setblock 6 9 11 glowstone','1107:cmd=/tp @s 4.5 4 9.5 -45 -52',
        '1170:shot=glowCorner',
        # The adjacent room shares the one-block wall at x=7. Compare with and without the emitter.
        '1175:cmd=/fill 7 7 9 11 11 13 white_concrete hollow',
        '1180:cmd=/tp @s 9.6 8 11.5 90 3','1240:shot=behindOn',
        '1245:cmd=/setblock 6 9 11 air','1305:shot=behindOff',
        # Move across the wall torch, then return to the original pose to check history rejection.
        '1310:cmd=/setblock 0 5 11 wall_torch[facing=north]',
        '1312:cmd=/tp @s 0.5 4 10.2 0 12','1351:shot=wallA','1354:shot=wallB',
        '1358:shot=wallC','1363:shot=wallD','1370:shot=single',
        '1375:cmd=/tp @s 0.6 4 10.2 4 12','1378:cmd=/tp @s 0.7 4 10.2 8 12',
        '1380:shot=shift','1382:cmd=/tp @s 0.5 4 10.2 0 12',
        '1385:shot=returned','1430:shot=settled','1440:quit'
    )
}
$steps = $steps -replace ':shot=', ":shot=${tag}_"
$backup = @{}
foreach ($f in 'options.txt','radiante/options.properties','radiante/pipeline.yaml') {
    if (Test-Path -LiteralPath "$game/$f") { $backup[$f] = [IO.File]::ReadAllBytes("$game/$f") }
}
$profileEnv = @{}
try {
    if ($TorchRoom) {
        foreach ($key in 'RADIANTE_GPU_PROFILE','RADIANTE_DEV_PROFILE','RADIANTE_BENCH_DIR') {
            $profileEnv[$key] = [Environment]::GetEnvironmentVariable($key)
        }
        $env:RADIANTE_GPU_PROFILE = '1'
        $env:RADIANTE_DEV_PROFILE = '1'
        $env:RADIANTE_BENCH_DIR = $out
    }
    & pwsh -NoProfile -File $launcher -McRoot $McRoot -VersionId $version -LogDir $out -RunTag lighting `
        -Width 1920 -Height 1080 -PreScript "140:testworld=$world" -DevScript ($steps -join ';') |
        Out-File "$out/launcher.log"
    if ($LASTEXITCODE) { throw "Client failed. See $out" }
    $log = Get-Content -LiteralPath "$out/lighting-stdout.log" -Raw
    if (!$log.Contains("Saving chunks for level 'ServerLevel[$world]'") -or
        !$log.Contains('[dev] frame generation 0 ') -or !$log.Contains('requested=hybrid active=hybrid fallback=none') -or
        !$log.Contains('[Hybrid] built 1920x1080 (jitter=off, sun_shadow=ray_query, transparent_sun_shadows=on, soft_shadows=on') -or
        $log -match 'renderer strict check failed|<--\[HERE\]|\[dev\] frame generation [1-9]' -or
        (Get-FileHash "$game/radiante/prismrt.dll").Hash -ne $meta.dll_sha256) {
        throw "Invalid session. Inspect $out/lighting-stdout.log"
    }
    if ($TorchRoom -and ($log -notmatch '\[dev\] frames wall4: \d+ frames, avg [\d.]+ fps' -or
        !(Test-Path -LiteralPath "$out/wall4.csv"))) { throw "Missing wall recording in $out" }
    foreach ($step in $steps) {
        if ($step -match ":shot=${tag}_(\w+)$") {
            $name = $Matches[1]
            Copy-Item -LiteralPath "$game/screenshots/${tag}_$name.png" -Destination "$out/$name.png"
        }
    }
} finally {
    foreach ($key in $profileEnv.Keys) { [Environment]::SetEnvironmentVariable($key, $profileEnv[$key]) }
    foreach ($f in $backup.Keys) { [IO.File]::WriteAllBytes("$game/$f", $backup[$f]) }
}
