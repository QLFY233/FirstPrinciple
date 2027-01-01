#Requires -Version 7.2
# Run one native-resolution fixed-exposure sweep in a disposable test installation.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$BuildInfo,
    [Parameter(Mandatory)][ValidatePattern('^[a-f0-9]{40}$')][string]$ExpectedSha,
    [ValidatePattern('^[0-9]+$')][string]$ExpectedRunId,
    [ValidateSet('Baseline','Ddgi','Feedback','SkyAssist')][string]$Mode = 'Ddgi',
    [switch]$IsolateWalls,
    [switch]$WindowTest,
    [string]$McRoot = 'E:\FirstPrinciple_MC'
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if ($WindowTest -and $Mode -notin 'Ddgi','Feedback') { throw 'Window tests require unassisted DDGI.' }
$version = '26.4.1-Fabric_0.20.1'
$source = Join-Path $McRoot "versions/$version"
$save = Join-Path $source 'saves/RadianteHybridBench'
$launcher = Join-Path $McRoot 'launch-m0-test.ps1'
$build = Get-Content -Raw -LiteralPath $BuildInfo | ConvertFrom-Json
if ($build.GITHUB_REPOSITORY -cne 'QLFY233/FirstPrinciple' -or $build.GITHUB_SHA -cne $ExpectedSha -or
    ($ExpectedRunId -and $build.GITHUB_RUN_ID -cne $ExpectedRunId) -or
    $build.target -ne 'windows-x64-fabric' -or $build.minecraft_version -ne '26.4.1' -or
    $build.artifact -notmatch '^radiante-fabric-[a-z0-9._+-]+\.jar$' -or $build.dll_sha256 -notmatch '^[a-f0-9]{64}$') {
    throw 'Unexpected Fabric artifact metadata.'
}
$jar = Join-Path (Split-Path -Parent (Resolve-Path -LiteralPath $BuildInfo).Path) $build.artifact
if ((Get-FileHash -LiteralPath $jar).Hash -ne $build.jar_sha256) { throw 'Fabric JAR hash mismatch.' }
$api = @(Get-ChildItem -LiteralPath "$source/mods" -Filter 'fabric-api-*.jar' -File)
if ($api.Count -ne 1 -or !(Test-Path -LiteralPath $launcher) -or !(Test-Path -LiteralPath "$save/level.dat") -or
    !(Test-Path -LiteralPath "$save/datapacks/hybrid_bench/data/bench/function/d04.mcfunction") -or
    (Get-ChildItem -LiteralPath $save -Recurse -Attributes ReparsePoint)) {
    throw 'Expected a local, self-contained RadianteHybridBench test world and offline test launcher.'
}
if ((Get-Process -Name java,javaw -ErrorAction SilentlyContinue) -or
    $env:RADIANTE_GPU_EXACT -or $env:RADIANTE_FRAME_GENERATION) {
    throw 'The offline launcher needs exclusive access without forced GPU/FG overrides.'
}

$tag = Get-Date -Format 'yyyyMMdd_HHmmss_fff'
$world = "RadianteM5_" + [guid]::NewGuid().ToString('N').Substring(0,8)
$out = [IO.Path]::GetFullPath("$PSScriptRoot/../../../results/ddgi/${Mode}_$tag")
$root = Join-Path $out 'instance'
$game = Join-Path $root "versions/$version"
Write-Host "DDGI evidence $out"
New-Item -ItemType Directory -Path $out | Out-Null
New-Item -ItemType Directory -Path "$game/mods","$game/saves","$game/radiante" -Force | Out-Null
Copy-Item -LiteralPath $BuildInfo -Destination "$out/build-info.json"
# Even settings, caches, Java natives and save locks belong solely to this run.
foreach ($dir in 'assets','libraries') {
    Copy-Item -LiteralPath "$McRoot/$dir" -Destination "$root/$dir" -Recurse
}
Copy-Item -LiteralPath $save -Destination "$game/saves/$world" -Recurse
# Give the copied level an equally long ASCII name so no NBT length changes.
$level = "$game/saves/$world/level.dat"
$sourceLevel = [IO.File]::OpenRead($level)
$plain = [IO.MemoryStream]::new()
try {
    $gz = [IO.Compression.GZipStream]::new($sourceLevel,[IO.Compression.CompressionMode]::Decompress)
    try { $gz.CopyTo($plain) } finally { $gz.Dispose() }
    $data = $plain.ToArray()
} finally { $sourceLevel.Dispose(); $plain.Dispose() }
$needle = [string][char]8 + [char]0 + [char]9 + "LevelName" + [char]0 + [char]19 + "RadianteHybridBench"
$nbt = [Text.Encoding]::Latin1.GetString($data)
$index = $nbt.IndexOf($needle,[StringComparison]::Ordinal)
if ($index -lt 0 -or $index -ne $nbt.LastIndexOf($needle,[StringComparison]::Ordinal) -or $world.Length -ne 19) {
    throw "Unexpected bench LevelName tag."
}
[Text.Encoding]::ASCII.GetBytes($world).CopyTo($data, $index + $needle.Length - 19)
$targetLevel = [IO.File]::Create($level)
try {
    $gz = [IO.Compression.GZipStream]::new($targetLevel,[IO.Compression.CompressionMode]::Compress)
    try { $gz.Write($data,0,$data.Length) } finally { $gz.Dispose() }
} finally { $targetLevel.Dispose() }
foreach ($file in "$version.jar","$version.json",'radiante/options.properties') {
    Copy-Item -LiteralPath "$source/$file" -Destination "$game/$file"
}
Copy-Item -LiteralPath $api[0].FullName,$jar -Destination "$game/mods"
$settings = Get-Content -LiteralPath "$source/options.txt" -Raw
$settings = $settings -replace '(?m)^fullscreen:true','fullscreen:false' -replace '(?m)^pauseOnLostFocus:true','pauseOnLostFocus:false'
$settings = $settings -replace '(?m)^resourcePacks:.*','resourcePacks:[]'
Set-Content -LiteralPath "$game/options.txt" -Value $settings -NoNewline -Encoding utf8NoBOM
# Do not inherit a source instance's upscaler or cached module attributes.
@'
!!com.g2806.radiante.client.pipeline.Pipeline$PipelineConfigStorage
mode: PRESET
presetName: render_pipeline.preset.rt_nrd
renderer: hybrid
'@ | Set-Content -LiteralPath "$game/radiante/pipeline.yaml" -Encoding utf8NoBOM

$steps = [Collections.Generic.List[string]]::new()
$steps.AddRange([string[]]@(
    '2:framegen=0','3:vsync=false','4:reflex=0','5:rd=12','6:fov=70','7:hud=false',
    '8:cmd=/gamerule minecraft:advance_time false','9:cmd=/gamerule minecraft:advance_weather false',
    '10:cmd=/weather clear','11:cmd=/gamemode spectator @s',
    '15:pipe=renderer:hybrid:strict','35:pipe=preset:render_pipeline.preset.rt_nrd',
    '55:pipe=mattr:render_pipeline.module.tone_mapping.name:render_pipeline.module.tone_mapping.attribute.enable_auto_exposure:render_pipeline.false',
    '57:pipe=mattr:render_pipeline.module.tone_mapping.name:render_pipeline.module.tone_mapping.attribute.manual_exposure:1.0',
    '59:pipe=mattr:render_pipeline.module.tone_mapping.name:render_pipeline.module.tone_mapping.attribute.exposure_bias:0.0',
    '61:pipe=mattr:render_pipeline.module.hybrid.name:render_pipeline.module.hybrid.attribute.soft_shadows:render_pipeline.true',
    '63:pipe=mattr:render_pipeline.module.hybrid.name:render_pipeline.module.hybrid.attribute.sun_shadow_mode:ray_query',
    '65:pipe=mattr:render_pipeline.module.hybrid.name:render_pipeline.module.hybrid.attribute.debug_view:off'
))
$hybrid = 'pipe=mattr:render_pipeline.module.hybrid.name:render_pipeline.module.hybrid.attribute'
$toneMethod = 'render_pipeline.module.tone_mapping.attribute.method'
$setCurve = "pipe=mattr:render_pipeline.module.tone_mapping.name:${toneMethod}:$toneMethod"
$ddgi = $Mode -ne 'Baseline'
if ($ddgi) { $steps.Add("67:$hybrid.ddgi:render_pipeline.true") }
if ($Mode -eq 'Feedback') { $steps.Add("69:$hybrid.ddgi_feedback:render_pipeline.true") }
if ($Mode -eq 'SkyAssist') { $steps.Add("69:$hybrid.ddgi_sky_assist:render_pipeline.true") }
if ($WindowTest) {
    $steps.Add("71:$hybrid.transparent_sun_shadows:render_pipeline.true")
    # Local tone gain depends on the scene even at fixed manual exposure.
    $steps.Add('73:pipe=mattr:render_pipeline.module.tone_mapping.name:render_pipeline.module.tone_mapping.attribute.local_tone_mapping:0.0')
}
$shots = [Collections.Generic.List[string]]::new()
$t = 75
function Add-DdgiStep([string]$Action, [int]$WaitTicks = 2) {
    $steps.Add("$($script:t):$Action")
    $script:t += $WaitTicks
}
function Add-DdgiCapture([string]$Label, [string[]]$Views = @()) {
    Add-DdgiStep "frames=start:$Label" 10
    Add-DdgiStep "shot=${Label}_final" 5
    $shots.Add("${Label}_final")
    if ($ddgi) { $Views = @('indirect','probes') + $Views }
    if ($Mode -eq 'SkyAssist') { $Views += 'sky_assist' }
    # Bedrock rebuilds its curve from the whole frame even with manual exposure.
    # Only the two receiver controls need a scene-independent transfer function.
    $window = $Label.StartsWith('d03_window_')
    foreach ($v in $Views) {
        if ($window -and $v -eq 'albedo') { Add-DdgiStep "$setCurve.reinhard" }
        Add-DdgiStep "$hybrid.debug_view:$v" 10
        Add-DdgiStep "shot=${Label}_$v" 5
        $shots.Add("${Label}_$v")
    }
    if ($window) { Add-DdgiStep "$setCurve.bedrock_provisional" }
    if ($Views.Count) { Add-DdgiStep "$hybrid.debug_view:off" 10 }
    # Light counts arrive once per 300 rendered frames. Leave the camera and
    # lighting fixed after the last shot for the readback on slower GPUs.
    if ($WindowTest -and $Label.StartsWith('d03')) { $script:t += 60 }
    Add-DdgiStep 'frames=stop' 3
}
Add-DdgiStep 'cmd=/function bench:d03' 120
Add-DdgiStep 'cmd=/function bench:switch/wall_1'
Add-DdgiStep 'cmd=/function bench:switch/roof_shut'
Add-DdgiStep 'cmd=/function bench:switch/light_off' 60
Add-DdgiCapture 'd03_dark'
Add-DdgiStep 'cmd=/function bench:switch/light_on' 60
Add-DdgiCapture 'd03_lamp' @('local_light')
Add-DdgiStep 'cmd=/function bench:switch/light_off' 60
Add-DdgiCapture 'd03_extinguished'
Add-DdgiStep 'cmd=/function bench:switch/roof_open' 60
Add-DdgiCapture 'd03_open' @('sun_vis')
Add-DdgiStep 'cmd=/function bench:switch/roof_shut' 60
Add-DdgiCapture 'd03_shut'
if ($WindowTest) {
    # Keep the existing no-lamp d03 camera, but put the sun overhead so the two
    # columns of the 2x2 aperture project onto the floor, outside the rear ROI.
    $windowViews = @('sun_vis','albedo','depth')
    Add-DdgiStep 'cmd=/time set 6000' 60
    Add-DdgiStep 'cmd=/function bench:switch/roof_open' 80
    Add-DdgiCapture 'd03_window_open' $windowViews
    # Block the solar disk above the aperture while leaving the sides open.
    Add-DdgiStep 'cmd=/fill 318 15 -4 321 15 -1 black_concrete' 80
    Add-DdgiCapture 'd03_window_sky' $windowViews
    Add-DdgiStep 'cmd=/fill 318 15 -4 321 15 -1 air' 20
    foreach ($pattern in 'rb','br','red','blue') {
        $left = if ($pattern -in 'rb','red') { 'red' } else { 'blue' }
        $right = if ($pattern -in 'br','red') { 'red' } else { 'blue' }
        Add-DdgiStep "cmd=/fill 319 11 -3 319 11 -2 ${left}_stained_glass" 5
        # br -> red already has a red right column.
        if ($pattern -ne 'red') { Add-DdgiStep "cmd=/fill 320 11 -3 320 11 -2 ${right}_stained_glass" 5 }
        $t += 80
        Add-DdgiCapture "d03_window_$pattern" $windowViews
    }
    Add-DdgiStep 'cmd=/function bench:switch/roof_shut' 80
    Add-DdgiCapture 'd03_window_shut' $windowViews
}
Add-DdgiStep 'cmd=/function bench:d03b' 80
Add-DdgiCapture 'd03b_dark'
Add-DdgiStep 'cmd=/function bench:switch/light_on' 60
Add-DdgiCapture 'd03b_lamp' @('local_light')
Add-DdgiStep 'cmd=/function bench:switch/light_off' 60
Add-DdgiCapture 'd03b_extinguished'
Add-DdgiStep 'cmd=/function bench:switch/light_on' 10
Add-DdgiStep 'cmd=/function bench:d04' 120
Add-DdgiStep 'cmd=/function bench:switch/color_off' 60
Add-DdgiCapture 'd04_gray' @('albedo','depth')
Add-DdgiStep 'cmd=/function bench:switch/color_on' 60
Add-DdgiCapture 'd04_color' @('albedo','depth')
Add-DdgiStep 'cmd=/function bench:switch/color_off' 60
$grayViews = @('albedo')
if ($IsolateWalls) { $grayViews += 'depth' }
Add-DdgiCapture 'd04_gray_again' $grayViews
if ($IsolateWalls) {
    # Preserve the standard gray / both walls / gray sequence. Change just one
    # wall at a time, returning to gray between treatments.
    Add-DdgiStep 'cmd=/fill 485 4 -5 485 10 3 green_concrete' 60
    Add-DdgiCapture 'd04_green' @('albedo','depth')
    Add-DdgiStep 'cmd=/function bench:switch/color_off' 60
    Add-DdgiCapture 'd04_gray_middle' @('albedo','depth')
    Add-DdgiStep 'cmd=/fill 475 4 -5 475 10 3 red_concrete' 60
    Add-DdgiCapture 'd04_red' @('albedo','depth')
    Add-DdgiStep 'cmd=/function bench:switch/color_off' 60
    Add-DdgiCapture 'd04_gray_end' @('albedo','depth')
}
Add-DdgiStep 'cmd=/function bench:switch/color_on' 15
if ($Mode -eq 'SkyAssist') {
    # Both halves of the receiver are 61 blocks away (outside the mid grid).
    # Only the right half has a roof. All changes stay in this disposable world.
    Add-DdgiStep 'cmd=/tp @s 720.5 4 0.5 180 0' 160
    Add-DdgiStep 'cmd=/fill 696 4 -62 744 17 -62 white_concrete' 10
    Add-DdgiStep 'cmd=/fill 721 18 -62 744 18 -48 gray_concrete' 100
    Add-DdgiCapture 'assist_on' @('albedo','depth')
    Add-DdgiStep "$hybrid.ddgi_sky_assist:render_pipeline.false" 60
    Add-DdgiCapture 'assist_off' @('albedo','depth')
}
Add-DdgiStep 'quit'
$scriptText = $steps -join ';'
$scriptText | Set-Content -LiteralPath "$out/steps.txt"
$previous = @{}
foreach ($key in 'RADIANTE_GPU_PROFILE','RADIANTE_DEV_PROFILE','RADIANTE_BENCH_DIR') {
    $previous[$key] = [Environment]::GetEnvironmentVariable($key)
}
try {
    $env:RADIANTE_GPU_PROFILE = '1'
    $env:RADIANTE_DEV_PROFILE = '1'
    $env:RADIANTE_BENCH_DIR = $out
    if (Get-Process -Name java,javaw -ErrorAction SilentlyContinue) { throw 'An existing client may be active.' }
    & pwsh -NoProfile -File $launcher -McRoot $root -VersionId $version -LogDir $out -RunTag ddgi `
        -TimeoutSeconds 420 -Width 1920 -Height 1080 -PreScript "140:testworld=$world" -DevScript $scriptText |
        Out-File -LiteralPath "$out/launcher.log"
    if ($LASTEXITCODE) { throw "Client exited $LASTEXITCODE. See $out" }
} finally {
    foreach ($key in $previous.Keys) { [Environment]::SetEnvironmentVariable($key,$previous[$key]) }
}
$log = Get-Content -Raw -LiteralPath "$out/ddgi-stdout.log"
$pipeline = Get-Content -Raw -LiteralPath "$game/radiante/pipeline.yaml"
Copy-Item -LiteralPath "$game/radiante/pipeline.yaml" -Destination $out
if (!$log.Contains("[dev] open test world $world") -or !$log.Contains("Saving chunks for level 'ServerLevel[$world]'") -or
    !$log.Contains('[dev] frame generation 0 ') -or !$log.Contains('requested=hybrid active=hybrid fallback=none') -or
    !$log.Contains('[Hybrid] built 1920x1080 (jitter=off, sun_shadow=ray_query') -or
    $log -match 'renderer strict check failed|<--\[HERE\]|\[dev\] frame generation [1-9]|Failed to load function bench:|Unknown function .bench:' -or
    (Get-FileHash -LiteralPath "$game/radiante/prismrt.dll").Hash -ne $build.dll_sha256 -or
    (Get-FileHash -LiteralPath "$game/mods/$($build.artifact)").Hash -ne $build.jar_sha256) {
    throw "World, game commands, native resolution or artifact verification failed. Check $out"
}
$toneSettings = @('enable_auto_exposure:render_pipeline.false','manual_exposure:1.0','exposure_bias:0.0')
if ($WindowTest) { $toneSettings += 'local_tone_mapping:0.0' }
foreach ($entry in $toneSettings) {
    $key,$value = $entry.Split(':')
    if ($pipeline -notmatch ("tone_mapping\.attribute\.$key\s+type: [^\r\n]+\s+value: '?" + [regex]::Escape($value) + "'?\s")) {
        throw "Fixed exposure mismatch for $key"
    }
}
if ($ddgi -and ($log -notmatch '\[HybridDDGI\] enabled=1' -or $log -notmatch '\[HybridDDGI\] traced=[1-9]' -or
    $log -notmatch 'hybrid:ddgi_update=' -or $log -notmatch 'hybrid:ddgi_resolve=')) { throw 'Missing DDGI pipeline evidence.' }
$shaderState = 'Baseline'
$assistEnabled = $false
$assistStateKnown = $false
$expectedMode = if ($Mode -eq 'SkyAssist') { 'Ddgi' } else { $Mode }
$markers = @(foreach ($line in $log -split '\r?\n') {
    if ($line -match '\[HybridSkyAssist\] enabled=([01])') {
        $assistStateKnown = $true
        $assistEnabled = $Matches[1] -eq '1'
    }
    if ($line -match '\[HybridDDGI\] enabled=') {
        # Earlier single-bounce clients did not log a feedback field. An enabled
        # but incomplete state is never evidence of an active shader path.
        if ($line -match '\[HybridDDGI\] enabled=1 requested=1 ready=1 size=1920x1080(?: feedback=([01]))?\s*$') {
            $shaderState = if ($Matches[1] -eq '1') { 'Feedback' } else { 'Ddgi' }
        } elseif ($line -match '\[HybridDDGI\] enabled=0\b') { $shaderState = 'Baseline' }
        else { $shaderState = 'Unknown' }
    }
    if ($line -match '\[dev\] (bench (d0[34]\w+|assist_\w+) (start|stop) |screenshot (d0[34]\w+|assist_\w+)\.png)') {
        if ($shaderState -ne $expectedMode) { throw "Expected $expectedMode, found $shaderState at capture: $line" }
        $expectedAssist = $Mode -eq 'SkyAssist' -and $line -notmatch '(?:bench|screenshot) assist_off'
        if ($assistEnabled -ne $expectedAssist -or ($Mode -eq 'SkyAssist' -and !$assistStateKnown)) {
            throw "Unexpected sky light assist state at capture: $line"
        }
        if ($line.Contains('[dev] bench ')) { $line }
    }
})
$expectedMarkers = if ($Mode -eq 'SkyAssist') { 26 } else { 22 }
if ($IsolateWalls) { $expectedMarkers += 8 }
if ($WindowTest) { $expectedMarkers += 14 }
if ($markers.Count -ne $expectedMarkers) { throw "Incomplete camera state evidence ($($markers.Count) markers)." }
foreach ($step in $steps) {
    if ($step -match '^\d+:pipe=(mattr:.+)$' -and !$log.Contains("[dev] pipeline $($Matches[1]) rebuilt ")) {
        throw "Missing pipeline setting: $step"
    }
}
foreach ($line in $markers) {
    $state = @{}
    foreach ($match in [regex]::Matches($line,' (\w+)=(\S+)')) { $state[$match.Groups[1].Value] = $match.Groups[2].Value }
    $required = @{
        renderer='hybrid'; requested_renderer='hybrid'; fallback='none'; fg='1x'; fg_active='false'; fg_backend='none'
        rd='12'; effective_rd='12'; fov='70'; effective_fov='77.00'; rt='true'; preset='render_pipeline.preset.rt_nrd'; out='1920x1080'
        view='off'; dim='minecraft:overworld'
        win='1920x1080'; camera='FIRST_PERSON'; mode='SPECTATOR'; raining='false'; thundering='false'; hdr='false'
    }
    foreach ($key in $required.Keys) {
        if ($state[$key] -ne $required[$key]) { throw "Unexpected $key in $line" }
    }
    if (!$line.Contains('upscaler="Native (Radiante Hybrid)"')) { throw "Upscaling detected: $line" }
    if ($line -match 'bench (d0[34]\w+|assist_\w+) stop ') {
        if ([int]$state.frames -lt 1 -or $state.dropped -ne '0' -or $state.truncated -ne 'false' -or
            !(Test-Path -LiteralPath "$out/$($Matches[1]).csv" -PathType Leaf)) { throw "Incomplete frame evidence: $line" }
    }
    $pose = if ($line -match 'bench d03b_') { 330.5,4.5,6,3000 }
            elseif ($line -match 'bench d03_window_') { 320.5,4.5,6,6000 }
            elseif ($line -match 'bench d03_') { 320.5,4.5,6,3000 }
            elseif ($line -match 'bench assist_') { 720.5,0.5,0,6000 }
            else { 480.5,7.5,3,6000 }
    $xyz = [double[]]$state.xyz.Split(',')
    if ([math]::Abs($xyz[0]-$pose[0]) -gt 0.02 -or [math]::Abs($xyz[1]-5.62) -gt 0.02 -or
        [math]::Abs($xyz[2]-$pose[1]) -gt 0.02 -or [math]::Abs([math]::Abs([double]$state.yaw)-180) -gt 0.02 -or
        [math]::Abs([double]$state.pitch-$pose[2]) -gt 0.02 -or [int]$state.daytime -ne $pose[3]) { throw "Pose mismatch in $line" }
}
foreach ($name in $shots) {
    if (!$log.Contains("[dev] screenshot $name.png")) { throw "Missing screenshot marker for $name" }
    Copy-Item -LiteralPath "$game/screenshots/$name.png" -Destination $out
}
Write-Host "Validated $Mode client and $($shots.Count) shots in $out"
