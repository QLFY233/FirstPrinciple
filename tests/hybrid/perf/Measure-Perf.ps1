#Requires -Version 7.2
param([Parameter(Mandatory)][string]$Directory)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$dir = (Get-Item -LiteralPath $Directory).FullName
$plan = Get-Content "$dir/plan.json" -Raw | ConvertFrom-Json
$route = Get-Content "$dir/route.json" -Raw | ConvertFrom-Json
$build = Get-Content "$dir/build-info.json" -Raw | ConvertFrom-Json
$ddgiMode = if ($plan.PSObject.Properties['ddgi']) { $plan.ddgi } else { 'Default' }
if ($ddgiMode -notin 'Default','Off','On','Feedback') { throw 'Invalid DDGI mode' }
$ddgiEnabled = $ddgiMode -in 'On','Feedback'
$feedback = $ddgiMode -eq 'Feedback'
if ($plan.schema -ne 1 -or $plan.routeSha256 -ne (Get-FileHash "$dir/route.json").Hash) { throw 'Unexpected plan or modified route' }

function Get-FrameStats([string]$Path, [int]$Count) {
    $rows = @(Import-Csv -LiteralPath $Path)
    if ($rows.Count -ne $Count -or $Count -lt 10) { throw "Incomplete frame CSV $Path" }
    $times = [long[]]::new($Count)
    [long]$sum = 0
    for ($i=0; $i -lt $Count; $i++) {
        $times[$i] = [long]$rows[$i].frame_ns
        if ($rows[$i].frame -cne "$i" -or $times[$i] -le 0 -or [long]$rows[$i].level_ns -lt 0) {
            throw "Invalid frame $i in $Path"
        }
        $sum += $times[$i]
    }
    [array]::Sort($times)
    $worst = [int][math]::Max(1.0,[math]::Floor($Count / 100))
    [long]$tail = 0
    for ($i=$Count-$worst; $i -lt $Count; $i++) { $tail += $times[$i] }
    $median = $times[[math]::Floor($Count * .50)]
    $slow = @($rows | Sort-Object { [long]$_.frame_ns } -Descending -Top 8)
    [ordered]@{
        frames=$Count; seconds=[math]::Round($sum / 1e9,4)
        fps=[math]::Round($Count * 1e9 / $sum,2); low1=[math]::Round($worst * 1e9 / $tail,2)
        meanMs=[math]::Round($sum / 1e6 / $Count,4); p50Ms=$median/1e6
        p95Ms=$times[[math]::Floor($Count*.95)]/1e6; p99Ms=$times[[math]::Floor($Count*.99)]/1e6
        maxMs=$times[-1]/1e6; over16ms67=@($times -gt 16670000).Count; hitches=@($times -gt (2*$median)).Count
        slowest=@(foreach ($row in $slow) {
            [ordered]@{ frame=[int]$row.frame; ms=[long]$row.frame_ns/1e6; levelMs=[long]$row.level_ns/1e6 }
        })
    }
}

function Confirm-State([string]$Line, $Scene, [string]$Preset) {
    $state = @{}
    foreach ($m in [regex]::Matches($Line,' (\w+)=("[^"]*"|\S+)')) { $state[$m.Groups[1].Value]=$m.Groups[2].Value.Trim('"') }
    $expected = @{
        renderer='hybrid'; requested_renderer='hybrid'; fallback='none'; fg='1x'; fg_active='false'; fg_backend='none'
        dim="minecraft:$($Scene.dimension)"; rd=12; effective_rd=12; fov=70; rt='true'; view='off'
        preset="render_pipeline.preset.$preset"; out='1920x1080'; win='1920x1080'; camera='FIRST_PERSON'; mode='SPECTATOR'
    }
    if ($Scene.dimension -eq 'overworld') {
        $expected.daytime=6000
        $expected.raining=($Scene.weather -ne 'clear').ToString()
        $expected.thundering=($Scene.weather -eq 'thunder').ToString()
    }
    foreach ($key in $expected.Keys) {
        if ($state[$key] -ne $expected[$key]) { throw "Unexpected $key ($($state[$key])) in $Line" }
    }
    # Teleport coordinates refer to the feet. The first-person spectator camera is at eye height.
    $xyz = $state.xyz.Split(',')
    $pose = [double[]]@($xyz[0],([double]$xyz[1]-1.62),$xyz[2],$state.yaw,$state.pitch)
    for ($i=0; $i -lt 5; $i++) {
        $errorAmount = [math]::Abs($pose[$i] - $Scene.pose[$i])
        if ($i -eq 3 -and $errorAmount -eq 360) { continue }
        if ($errorAmount -gt 0.02) { throw "Pose mismatch in $Line" }
    }
    $state
}

function Get-WindowStats($Windows) {
    $stats = [ordered]@{}
    $names = @($Windows | ForEach-Object { $_.Keys } | Sort-Object -Unique)
    foreach ($name in $names) {
        $values = [double[]]@(foreach ($w in $Windows) { if ($w.Contains($name)) { $w[$name] } })
        [array]::Sort($values)
        $stats[$name] = [ordered]@{
            n=$values.Count; mean=[math]::Round(($values | Measure-Object -Average).Average,4)
            p50=$values[[math]::Floor($values.Count*.5)]; p95=$values[[math]::Floor($values.Count*.95)]
            p99=$values[[math]::Floor($values.Count*.99)]
        }
    }
    $stats
}

function Read-Profile([string]$Body, [bool]$Dlss, [bool]$RR, [bool]$CheckShadow) {
    # Discard the first window of each profiler because it can include warm-up frames.
    $gpu = @(foreach ($m in ([regex]::Matches($Body,'(?m)^\[gpu profile\] ([\d.]+) ms in all: (.+?) samples=(\d+)\r?$') | Select-Object -Skip 1)) {
        if ($m.Groups[3].Value -ne '60') { throw 'Unexpected GPU window length' }
        $w = [ordered]@{total=[double]$m.Groups[1].Value}
        foreach ($p in [regex]::Matches($m.Groups[2].Value,'(?:struct |class )?([\w:]+?)(?:ModuleContext)?=([\d.]+)')) {
            $w[$p.Groups[1].Value] = [double]$p.Groups[2].Value
        }
        if (!$w.Contains('hybrid:gbuffer') -or !$w.Contains('hybrid:lighting') -or $w.Contains('DLSS') -ne $Dlss -or
            ($Dlss -and $w.DLSS -le 0) -or ($CheckShadow -and $w.Contains('hybrid:shadow_denoise') -eq $RR) -or
            $w.Contains('FSRUpscaler') -or $w.Contains('XessSr') -or $w.Contains('Nrd')) { throw "Unexpected GPU path $m" }
        foreach ($pass in 'hybrid:ddgi_update','hybrid:ddgi_resolve') {
            if ($w.Contains($pass) -ne $ddgiEnabled -or ($ddgiEnabled -and $w[$pass] -le 0)) {
                throw "Unexpected DDGI GPU path $m"
            }
        }
        $w
    })
    if (!$gpu.Count) { throw 'Missing complete GPU profiling windows' }
    $cpu = @(foreach ($m in ([regex]::Matches($Body,'\[profile\] fps \d+ ([^|]+)\| per frame: ([^|]+)') | Select-Object -Skip 1)) {
        $w = [ordered]@{}
        foreach ($p in [regex]::Matches($m.Groups[1].Value,'(\w+)=([\d.,]+)ms')) {
            $w[$p.Groups[1].Value] = [double]$p.Groups[2].Value.Replace(',','.')
        }
        $w
    })
    $costs = Get-WindowStats $gpu
    # Pair update and resolve from the same 60-frame window before computing
    # percentiles. Keep this subtotal out of the per-pass ranking.
    $ddgiMs = $null
    if ($ddgiEnabled) {
        $paired = @(foreach ($window in $gpu) {
            [ordered]@{ combined=[math]::Round($window['hybrid:ddgi_update'] + $window['hybrid:ddgi_resolve'], 4) }
        })
        $ddgiMs = (Get-WindowStats $paired).combined
    }
    $geometry = @(foreach ($m in ([regex]::Matches($Body,'\[profile\] fps [^\r\n]+?per frame: instances=(\d+) layers=(\d+) vertices=(\d+)') | Select-Object -Skip 1)) {
        [ordered]@{ instances=[int]$m.Groups[1].Value; layers=[int]$m.Groups[2].Value; vertices=[int]$m.Groups[3].Value }
    })
    $rank = @($costs.Keys | Where-Object { $_ -ne 'total' -and $costs[$_].n -eq $gpu.Count } | Sort-Object { $costs[$_].mean } -Descending)
    [ordered]@{
        gpuWindows=$gpu.Count; gpuWindowFrames=60; gpuMs=$costs; gpuRank=$rank; ddgiMs=$ddgiMs
        cpuWindows=$cpu.Count; cpuWindowSeconds=5; cpuMs=(Get-WindowStats $cpu); entities=(Get-WindowStats $geometry)
    }
}

function Read-Sensors([string]$Path, [string]$Log, $StartMarker, $EndMarker, [string]$Device) {
    if (!(Test-Path -LiteralPath $Path)) { return $null }
    # The game logs only whole seconds. Omit both partial seconds and handle midnight.
    $bounds = @(foreach ($marker in $StartMarker,$EndMarker) {
        $line = $Log.Substring($Log.LastIndexOf([char]10,$marker.Index)+1,10)
        if ($line -match '^\[(\d\d:\d\d:\d\d)\]') { [timespan]::Parse($Matches[1]).TotalSeconds }
    })
    if ($bounds.Count -ne 2) { return $null }
    $duration = ($bounds[1]-$bounds[0]+86400)%86400
    $points = @(foreach ($line in Get-Content -LiteralPath $Path) {
        $parts = $line -split ',\s*'
        if ($parts.Count -ne 7 -or !$Device.StartsWith($parts[1]) -or $parts[0] -notmatch ' (\d\d:\d\d:\d\d)') { continue }
        $offset = ([timespan]::Parse($Matches[1]).TotalSeconds-$bounds[0]+86400)%86400
        if ($offset -gt 0 -and $offset -lt $duration) {
            $point = [ordered]@{}
            $keys = 'utilPercent','temperatureC','clockMHz','powerW','memoryMiB'
            for ($i=0; $i -lt $keys.Count; $i++) {
                if ($parts[$i+2] -match '^[\d.]+$') { $point[$keys[$i]]=[double]$parts[$i+2] }
            }
            $point
        }
    })
    if (!$points.Count) { return $null }
    Get-WindowStats $points
}

$records = @(foreach ($entry in $plan.entries) {
    $run = $entry.run
    $label = $entry.label
    if ($run -cnotmatch '^(Quality|Native|DlaaSR|DlaaRR|QualityRR)_[1-9]$' -or $label -cne "$($entry.mode)_$($entry.round)_$($entry.scene)" -or
        $run -cne "$($entry.mode)_$($entry.round)" -or $entry.scene -cnotin $route.scenes.id) { throw 'Invalid plan entry' }
    $scene = $route.scenes | Where-Object id -eq $entry.scene
    $quality = $entry.mode -like 'Quality*'
    $dlss = $entry.mode -ne 'Native'
    $rr = $entry.mode -like '*RR'
    $preset = if ($rr) { 'rt_dlss' } elseif ($dlss) { 'rt_nrd_dlss' } else { 'rt_nrd' }
    $expectedSize = if ($quality) { '1280x720' } else { '1920x1080' }
    $checkShadow = $rr -or $entry.mode -eq 'DlaaSR' -or
        ($plan.PSObject.Properties['checkShadow'] -and $plan.checkShadow) -or
        ($plan.PSObject.Properties['dlssdSha256'] -and $plan.dlssdSha256)
    $log = Get-Content -LiteralPath "$dir/$run-stdout.log" -Raw
    $yaml = Get-Content -LiteralPath "$dir/$run.yaml" -Raw
    if ($log -notmatch '\[dev\] frame generation 0 ' -or $log -notmatch '\[dev\] vsync false' -or
        $log -notmatch '\[dev\] reflex mode 0' -or $log -notmatch '\[dev\] renderer requested=hybrid active=hybrid fallback=none' -or
        $log -match '\[dev\] frames \S+ frame generation|<--\[HERE\]|renderer strict check failed|\[dev\] frame generation [1-9]' -or
        $yaml -notmatch '(?m)^renderer: hybrid\r?$') { throw "Invalid session $run" }
    if ($dlss) {
        $feature = if ($rr) { 'ray reconstruction' } else { 'super resolution' }
        $modeName = if ($quality) { 'quality' } else { 'dlaa' }
        $stderr = if (Test-Path -LiteralPath "$dir/$run-stderr.log") { Get-Content -LiteralPath "$dir/$run-stderr.log" -Raw }
        if ("$log $stderr" -match '\[DLSS Error\]' -or
            $yaml -notmatch "value: render_pipeline\.module\.dlss\.attribute\.mode\.$modeName\s" -or
            $yaml -notmatch "attribute\.ray_reconstruction\s+type: bool\s+value: render_pipeline\.$rr\s") {
            throw "Invalid NGX result or saved DLSS settings in $run"
        }
    }
    $settings=@{sun_shadow_mode='ray_query'; transparent_sun_shadows='render_pipeline.true'
        cave_ambient_brightness='1.0'; water_effect_strength='1.0'; debug_view='off'}
    if ($checkShadow) { $settings.soft_shadows='render_pipeline.true' }
    if ($ddgiMode -ne 'Default' -or $yaml -match 'module\.hybrid\.attribute\.ddgi\s') {
        $settings.ddgi = 'render_pipeline.' + $ddgiEnabled.ToString().ToLowerInvariant()
    }
    if ($feedback -or ($ddgiMode -ne 'Default' -and $yaml -match 'module\.hybrid\.attribute\.ddgi_feedback\s')) {
        $settings.ddgi_feedback = 'render_pipeline.' + $feedback.ToString().ToLowerInvariant()
    }
    if ($ddgiMode -ne 'Default' -and $yaml -match 'module\.hybrid\.attribute\.ddgi_sky_assist\s') {
        $settings.ddgi_sky_assist = 'render_pipeline.false'
    }
    foreach ($key in $settings.Keys) {
        $field = [regex]::Match($yaml,"(?m)module\.hybrid\.attribute\.$key\s+type: [^\r\n]+\s+value: '?([^'\s]+)'?\r?$")
        if (!$field.Success -or $field.Groups[1].Value -ne $settings[$key]) { throw "Unexpected Hybrid $key in $run" }
    }
    $start = [regex]::Matches($log,"\[dev\] bench $label start [^\r\n]+")
    $stop = [regex]::Matches($log,"\[dev\] bench $label stop [^\r\n]+")
    if ($start.Count -ne 1 -or $stop.Count -ne 1 -or $start[0].Index -ge $stop[0].Index) { throw "Missing or duplicated markers for $label" }
    $before = $log.Substring(0,$start[0].Index)
    $sizes = [regex]::Matches($before,'\[Hybrid\] built (\d+x\d+) \(jitter=(on|off),[^\r\n]+')
    $jitter = if ($dlss) { 'on' } else { 'off' }
    if (!$sizes.Count -or $sizes[-1].Groups[1].Value -ne $expectedSize -or $sizes[-1].Groups[2].Value -ne $jitter) {
        throw "Wrong internal size or jitter in $label"
    }
    if ($dlss) {
        $creates = [regex]::Matches($before,'\[DLSS\] creating [^\r\n]+')
        if (!$creates.Count -or $creates[-1].Value -ne "[DLSS] creating $feature at $expectedSize -> 1920x1080") {
            throw "Wrong final DLSS feature in $label"
        }
    }
    $flag = if ($rr) { 'on' } else { 'off' }
    if ($checkShadow -and $sizes[-1].Value -notmatch "soft_shadows=on, ray_reconstruction=$flag,") {
        throw "Wrong Hybrid shadow path in $label"
    }
    $from = Confirm-State $start[0].Value $scene $preset
    $to = Confirm-State $stop[0].Value $scene $preset
    if (!$from.effective_fov -or $from.effective_fov -eq 'none' -or $from.effective_fov -ne $to.effective_fov) {
        throw "Missing or unstable projection FOV in $label"
    }
    if ($to.truncated -ne 'false' -or $to.dropped -ne '0') { throw "Truncated recording $label" }
    $body = $log.Substring($start[0].Index,$stop[0].Index-$start[0].Index)
    if ($body -match '\[HybridSkyAssist\] enabled=1') { throw "Sky assist active in $label" }
    if ($ddgiEnabled) {
        $ddgiStates = [regex]::Matches($before,'\[HybridDDGI\] enabled=[^\r\n]+')
        $expectedState = "[HybridDDGI] enabled=1 requested=1 ready=1 size=$expectedSize"
        if ($settings.ContainsKey('ddgi_feedback')) { $expectedState += " feedback=$([int]$feedback)" }
        if (!$ddgiStates.Count -or $ddgiStates[-1].Value -ne $expectedState -or
            $body -match '\[HybridDDGI\] enabled=' -or $log -notmatch '\[HybridDDGI\] traced=[1-9]') {
            throw "Missing or unstable DDGI state in $label"
        }
    }
    if ($body -match 'script held|pipeline rebuilt|\[compile\] building|fallback=(?!none)|\[DLSS\] creating|\[Hybrid\] built' -or
        $body -notmatch "\[dev\] frames $($label): $($to.frames) frames, avg ([\d.]+) fps") { throw "Interrupted recording $label" }
    $loggedFps = [double]$Matches[1]
    $frames = Get-FrameStats "$dir/$label.csv" ([int]$to.frames)
    if ([math]::Abs($frames.fps-$loggedFps) -gt .06 -or $frames.seconds -lt $entry.seconds-0.5) { throw "Duration or FPS mismatch for $label" }
    $profile = Read-Profile $body $dlss $rr $checkShadow
    $vram = @([regex]::Matches($log,"\[dev\] fps (?:begin|end)_$label \d+ presented 0 gpu .*? vram (\d+) MB") | ForEach-Object { [int]$_.Groups[1].Value })
    if ($vram.Count -ne 2) { throw "Missing endpoints or FG active in $label" }
    $device = [regex]::Match($log,'Using graphics device: ([^\r\n]+)').Groups[1].Value
    $driver = [regex]::Match($log,'using drivers: ([^\r\n]+)').Groups[1].Value
    [ordered]@{
        label=$label; mode=$entry.mode; scene=$entry.scene; round=$entry.round; device=$device; driver=$driver
        settings=$settings; internal=$expectedSize; pipelineSha256=(Get-FileHash "$dir/$run.yaml").Hash
        start=$from; stop=$to; frame=$frames; profile=$profile; vramEndpointsMB=$vram
        sensors=(Read-Sensors "$dir/$run-gpu.csv" $log $start[0] $stop[0] $device)
    }
})
$summary = @(foreach ($r in $records) {
    $f=$r.frame
    [pscustomobject]@{
        label=$r.label; fps=$f.fps; low1=$f.low1; meanMs=$f.meanMs; p50Ms=$f.p50Ms; p95Ms=$f.p95Ms; p99Ms=$f.p99Ms
        maxMs=$f.maxMs; gpuMs=$r.profile.gpuMs.total.mean; topGpu=$r.profile.gpuRank[0]
        topMs=$r.profile.gpuMs[$r.profile.gpuRank[0]].mean; vramEndMB=$r.vramEndpointsMB[1]
    }
})
[ordered]@{
    schema='radiante.hybrid.perf/1'; sha=$build.GITHUB_SHA; runId=$build.GITHUB_RUN_ID
    jar=$build.jar_sha256; dll=$build.dll_sha256; dlss=$plan.dlssSha256; route=$plan.routeSha256
    dlssd=$(if ($plan.PSObject.Properties['dlssdSha256']) { $plan.dlssdSha256 })
    seed=$route.seed; ddgi=$ddgiMode; results=$records
} | ConvertTo-Json -Depth 10 | Set-Content -LiteralPath "$dir/report.json"
$summary | Export-Csv "$dir/summary.csv"
$summary | Format-Table -AutoSize
