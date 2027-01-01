#Requires -Version 7.2
# Synthetic timing fixture only. No game, downloaded build or graphics driver needed.
$ErrorActionPreference = 'Stop'
$dir = [IO.Path]::Combine([IO.Path]::GetTempPath(), "radiante-test-$([guid]::NewGuid())")
New-Item -ItemType Directory -Path $dir | Out-Null
try {
    Copy-Item "$PSScriptRoot/route.json" $dir
    @{ GITHUB_SHA='fixture'; GITHUB_RUN_ID='local'; jar_sha256='fixture'; dll_sha256='fixture' } |
        ConvertTo-Json | Set-Content "$dir/build-info.json"
    @{ schema=1; routeSha256=(Get-FileHash "$dir/route.json").Hash; dlssSha256='fixture'
        entries=@(@{ run='Quality_1'; label='Quality_1_rain'; mode='Quality'; round=1; scene='rain'; seconds=5 })
    } | ConvertTo-Json -Depth 4 | Set-Content "$dir/plan.json"
    @'
renderer: hybrid
  - name: render_pipeline.module.hybrid.attribute.sun_shadow_mode
    type: enum
    value: ray_query
  - name: render_pipeline.module.hybrid.attribute.transparent_sun_shadows
    type: bool
    value: render_pipeline.true
  - name: render_pipeline.module.hybrid.attribute.cave_ambient_brightness
    type: float
    value: '1.0'
  - name: render_pipeline.module.hybrid.attribute.water_effect_strength
    type: float
    value: '1.0'
  - name: render_pipeline.module.hybrid.attribute.debug_view
    type: enum
    value: 'off'
  - name: render_pipeline.module.dlss.attribute.ray_reconstruction
    type: bool
    value: render_pipeline.false
  - name: render_pipeline.module.dlss.attribute.mode
    type: enum
    value: render_pipeline.module.dlss.attribute.mode.quality
'@ | Set-Content "$dir/Quality_1.yaml"
    $csv = "$dir/Quality_1_rain.csv"
    @('frame,frame_ns,level_ns'; foreach ($i in 0..499) {
        $ns = if ($i -lt 495) { 10000000 } else { 20000000 }
        "$i,$ns,1200000"
    }) | Set-Content $csv
    $state = 'dim=minecraft:overworld xyz=163.500,72.620,-333.500 yaw=-180 pitch=18 raining=true thundering=false daytime=6000 renderer=hybrid requested_renderer=hybrid fallback=none fg=1x fg_active=false fg_backend=none rd=12 effective_rd=12 fov=70 rt=true preset=render_pipeline.preset.rt_nrd_dlss view=off camera=FIRST_PERSON mode=SPECTATOR win=1920x1080 out=1920x1080'
    $gpu = '[gpu profile] 5.100 ms in all: hybrid:gbuffer=1.100 hybrid:lighting=1.000 struct DLSSModuleContext=3.000 samples=60'
    $log = @"
Using graphics device: Fixture RTX (NVIDIA)
Using graphics backend Vulkan, using drivers: 1.4.0 NVIDIA Test
[dev] frame generation 0 (max 5)
[dev] vsync false
[dev] reflex mode 0
[dev] renderer requested=hybrid active=hybrid fallback=none
[DLSS] creating super resolution at 1280x720 -> 1920x1080
[Hybrid] built 1280x720 (jitter=on, sun_shadow=ray_query)
[dev] fps begin_Quality_1_rain 90 presented 0 gpu 5.10 ms vram 1400 MB
[23:59:58] [dev] bench Quality_1_rain start $state effective_fov=77.00 hdr=false
$gpu
$gpu
$gpu
[profile] fps 99 uniforms=0.10ms submit=0.99ms | per frame: instances=11 layers=20 vertices=390 |
[profile] fps 99 uniforms=0.10ms submit=0.15ms | per frame: instances=10 layers=20 vertices=390 |
[dev] frames Quality_1_rain: 500 frames, avg 99.0 fps
[00:00:03] [dev] bench Quality_1_rain stop $state effective_fov=77.00 hdr=false frames=500 dropped=0 truncated=false
[dev] fps end_Quality_1_rain 91 presented 0 gpu 5.10 ms vram 1500 MB
"@
    '2026/12/31 00:00:00.150, Fixture RTX, 87, 70, 2400, 80, 2500' | Set-Content "$dir/Quality_1-gpu.csv"
    function Test-Sample([string]$Content,[string]$ExpectedError='') {
        $run = (Get-Content "$dir/plan.json" -Raw | ConvertFrom-Json).entries[0].run
        $Content | Set-Content "$dir/$run-stdout.log"
        try { & "$PSScriptRoot/Measure-Perf.ps1" $dir | Out-Null }
        catch {
            if ($ExpectedError -and $_.Exception.Message -match $ExpectedError) { return }
            throw
        }
        if ($ExpectedError) { throw "Invalid input accepted ($ExpectedError)" }
    }
    Test-Sample $log
    $r = (Get-Content "$dir/report.json" -Raw | ConvertFrom-Json).results[0]
    if ($r.sensors.powerW.mean -ne 80 -or $r.profile.cpuMs.submit.mean -ne .15 -or $r.profile.entities.instances.mean -ne 10 -or
        $r.frame.fps -ne 99.01 -or $r.frame.low1 -ne 50 -or $r.frame.p95Ms -ne 10 -or
        $r.frame.p99Ms -ne 20 -or $r.profile.gpuRank[0] -ne 'DLSS' -or $r.profile.gpuWindows -ne 2 -or
        $null -ne $r.profile.ddgiMs) {
        throw "Incorrect statistics in $dir"
    }
    & "$PSScriptRoot/Compare-Perf.ps1" -Before $dir -After $dir | Out-Null
    & "$PSScriptRoot/Write-PerfChart.ps1" -Directory $dir
    if ((Get-Content "$dir/perf.html" -Raw) -notmatch 'const data=\[\{') { throw 'Missing chart data' }
    $diff=(Get-Content "$dir/versions.json" -Raw | ConvertFrom-Json).differences[0]
    if ($diff.meanChangePct -ne 0 -or $diff.assessment -ne 'exploratory') { throw 'Invalid comparison' }
    Test-Sample ($log.Replace('fg=1x','fg=2x')) 'Unexpected fg'
    Test-Sample ($log.Replace('raining=true','raining=false')) 'Unexpected raining'
    Test-Sample ($log.Replace('minecraft:overworld','minecraft:the_nether')) 'Unexpected dim'
    Test-Sample ($log.Replace('truncated=false','truncated=true')) 'Truncated'
    Test-Sample ($log.Replace('DLSSModuleContext','FSRUpscalerModuleContext')) 'Unexpected GPU path'
    Test-Sample ($log.Replace('3.000 samples','0.000 samples')) 'Unexpected GPU path'
    Test-Sample ($log.Replace('creating super resolution','creating ray reconstruction')) 'Wrong final DLSS feature'
    Test-Sample ("[DLSS Error] NGX_VULKAN_EVALUATE_DLSS_EXT`n" + $log) 'Invalid NGX result'
    Test-Sample ($log.Replace('fallback=none fg','fallback=unavailable fg')) 'Unexpected fallback'
    Test-Sample ($log.Replace('163.500','164.500')) 'Pose mismatch'
    Test-Sample ($log.Replace('built 1280x720','built 960x540')) 'Wrong internal size'
    Test-Sample ($log.Replace('frames=500','frames=499')) 'Interrupted recording'
    Add-Content -LiteralPath $csv -Value '500,10000000,1200000'
    Test-Sample $log 'Incomplete frame'
    # Reuse the fixture at 720p input, with RR replacing SR and the Hybrid denoiser.
    $plan = Get-Content "$dir/plan.json" -Raw | ConvertFrom-Json
    $plan | Add-Member dlssdSha256 'fixture'
    $plan.entries[0].mode='QualityRR'
    $plan.entries[0].run='QualityRR_1'
    $plan.entries[0].label='QualityRR_1_rain'
    $plan | ConvertTo-Json -Depth 4 | Set-Content "$dir/plan.json"
    Get-Content $csv -TotalCount 501 | Set-Content "$dir/QualityRR_1_rain.csv"
    (Get-Content "$dir/Quality_1.yaml" -Raw).Replace('render_pipeline.false','render_pipeline.true') |
        Set-Content "$dir/QualityRR_1.yaml"
    @'
  - name: render_pipeline.module.hybrid.attribute.soft_shadows
    type: bool
    value: render_pipeline.true
'@ | Add-Content "$dir/QualityRR_1.yaml"
    $rrLog = $log.Replace('Quality_1','QualityRR_1').Replace('rt_nrd_dlss','rt_dlss').Replace(
        'super resolution','ray reconstruction').Replace('sun_shadow=ray_query)',
        'sun_shadow=ray_query, soft_shadows=on, ray_reconstruction=on, debug_view=off)')
    Test-Sample $rrLog
    Test-Sample ($rrLog.Replace('ray_reconstruction=on','ray_reconstruction=off')) 'Wrong Hybrid shadow path'
    Test-Sample ($rrLog.Replace('struct DLSS','hybrid:shadow_denoise=0.800 struct DLSS')) 'Unexpected GPU path'
    $giLog = $rrLog.Replace('struct DLSS','hybrid:ddgi_update=0.500 hybrid:ddgi_resolve=0.300 struct DLSS')
    Test-Sample $giLog 'Unexpected DDGI GPU path'
    $plan | Add-Member ddgi 'On'
    $plan | ConvertTo-Json -Depth 4 | Set-Content "$dir/plan.json"
    Test-Sample $giLog 'Unexpected Hybrid ddgi'
    @'
  - name: render_pipeline.module.hybrid.attribute.ddgi
    type: bool
    value: render_pipeline.true
'@ | Add-Content "$dir/QualityRR_1.yaml"
    Test-Sample $giLog 'Missing or unstable DDGI state'
    $giLog = "[HybridDDGI] enabled=1 requested=1 ready=1 size=1280x720" + [Environment]::NewLine +
        "[HybridDDGI] traced=1800 relocated=90 disabled=248 reused=10" + [Environment]::NewLine + $giLog
    Test-Sample $giLog
    $last = $giLog.LastIndexOf('hybrid:ddgi_update=')
    $opposite = $giLog.Substring($last).Replace('ddgi_update=0.500','ddgi_update=0.200').Replace('ddgi_resolve=0.300','ddgi_resolve=0.600')
    Test-Sample ($giLog.Substring(0,$last) + $opposite)
    $profile = (Get-Content "$dir/report.json" -Raw | ConvertFrom-Json).results[0].profile
    if ($profile.ddgiMs.n -ne 2 -or $profile.ddgiMs.mean -ne 0.8 -or $profile.ddgiMs.p95 -ne 0.8 -or
        $profile.gpuMs.'hybrid:ddgi_resolve'.p95 -ne 0.6 -or $profile.gpuRank[0] -ne 'DLSS') {
        throw 'DDGI combined costs must pair GPU windows before taking percentiles.'
    }
    Test-Sample ($giLog.Replace('hybrid:ddgi_update=0.500','')) 'Unexpected DDGI GPU path'
    Test-Sample ($giLog.Replace('hybrid:ddgi_resolve=0.300','hybrid:ddgi_resolve=0.000')) 'Unexpected DDGI GPU path'
    Test-Sample ($giLog.Replace('ready=1','ready=0')) 'Missing or unstable DDGI state'
    @'
  - name: render_pipeline.module.hybrid.attribute.ddgi_feedback
    type: bool
    value: render_pipeline.false
'@ | Add-Content "$dir/QualityRR_1.yaml"
    $single = $giLog.Replace('ready=1 size=1280x720','ready=1 size=1280x720 feedback=0')
    Test-Sample $single
    $multi = $single.Replace('feedback=0','feedback=1')
    Test-Sample $multi 'Missing or unstable DDGI state'
    $plan.ddgi='Feedback'
    $plan | ConvertTo-Json -Depth 4 | Set-Content "$dir/plan.json"
    Test-Sample $multi 'Unexpected Hybrid ddgi_feedback'
    (Get-Content "$dir/QualityRR_1.yaml" -Raw).Replace('render_pipeline.false','render_pipeline.true') |
        Set-Content "$dir/QualityRR_1.yaml"
    Test-Sample $single 'Missing or unstable DDGI state'
    Test-Sample $multi
    $history = New-Item -ItemType Directory -Path "$dir/history"
    $state = 'renderer=hybrid requested_renderer=hybrid fallback=none fg=1x fg_active=false fg_backend=none'
    $sample = '[HybridDDGI] traced=1800 relocated=90 disabled=248 reused=100 environmentReused=1500'
    $recording = @"
[HybridDDGI] enabled=1 requested=1 ready=1 size=1280x720 feedback=1
[dev] bench history start $state
$sample samples=300 resets=12 geometry=10 generation=0 lightChange=1 camera=1 sky=1 settings=1 localOnly=1
$sample samples=600 resets=15 geometry=13 generation=0 lightChange=2 camera=1 sky=1 settings=1 localOnly=8
[dev] bench history stop $state
"@
    $recording | Set-Content "$history/test-stdout.log"
    $analyzer = "$PSScriptRoot/../ddgi/Measure-DdgiHistory.ps1"
    $counts = & $analyzer -Directory $history.FullName
    if ($counts.IntervalFrames -ne 300 -or $counts.Resets -ne 3 -or $counts.geometry -ne 3 -or
        $counts.lightChange -ne 1 -or $counts.localOnly -ne 7) { throw 'Bad DDGI readback deltas' }
    $recording.Replace('geometry=13','geometry=10') | Set-Content "$history/test-stdout.log"
    try {
        & $analyzer -Directory $history.FullName | Out-Null
        throw 'Accepted missing reset causes'
    } catch {
        if ($_.Exception.Message -notmatch 'Unexplained environment resets') { throw }
    }
    Write-Host 'PASS: statistics and rejected invalid recordings'
} finally {
    Remove-Item -LiteralPath $dir -Recurse -Force
}
