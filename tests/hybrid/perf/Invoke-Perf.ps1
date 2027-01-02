#Requires -Version 7.2
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$BuildInfo,
    [string]$McRoot = 'E:\FirstPrinciple_MC',
    [ValidateSet('Native','Quality','Both','DlaaSR','DlaaRR','QualityRR','RRMatrix')][string]$Mode = 'Both',
    [ValidateRange(1,9)][int]$Rounds = 1,
    [ValidateRange(5,60)][int]$Seconds = 31,
    [ValidateSet('Default','Off','On','Feedback')][string]$Ddgi = 'Default',
    [string[]]$Scene = @(),
    [switch]$Quick
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if ($Quick) {
    if (!$PSBoundParameters.ContainsKey('Scene')) { $Scene = @('coast','thunder','nether') }
    if (!$PSBoundParameters.ContainsKey('Seconds')) { $Seconds = 10 }
    if (!$PSBoundParameters.ContainsKey('Mode')) { $Mode = 'Native' }
}
$version = '26.4.1-Fabric_0.20.1'
$game = Join-Path $McRoot "versions/$version"
$launcher = Join-Path $McRoot 'launch-m0-test.ps1'
$routeFile = Join-Path $PSScriptRoot 'route.json'
$route = Get-Content -Raw -LiteralPath $routeFile | ConvertFrom-Json
$world = $route.world
if ($world -cne 'RadianteM3dTerrainV1' -or !(Test-Path -LiteralPath $launcher)) { throw 'Expected isolated M3d test launcher and world' }
if (Get-Process -Name java,javaw -ErrorAction SilentlyContinue) { throw 'Another Java process is active. Keep the test instance exclusive.' }
if ($env:RADIANTE_GPU_EXACT -or $env:RADIANTE_FRAME_GENERATION) { throw 'Remove GPU_EXACT and FRAME_GENERATION overrides before benchmarking' }
$save = "$game/saves/$world"
$marker = "$save/.m3d"
if ((Test-Path -LiteralPath $save) -and (!(Test-Path -LiteralPath "$save/level.dat") -or
    !(Test-Path -LiteralPath $marker) -or (Get-Content -LiteralPath $marker -Raw).Trim() -ne "$($route.seed)")) {
    throw "Refusing to reuse an unmarked or incomplete world at $save"
}
foreach ($id in $Scene) {
    if ($id -cnotin $route.scenes.id) { throw "Unknown scene $id" }
}
$scenes = @($route.scenes | Where-Object { !$Scene.Count -or $_.id -cin $Scene })
$build = Get-Content -LiteralPath $BuildInfo -Raw | ConvertFrom-Json
$jar = @(Get-ChildItem "$game/mods/radiante*.jar" -File)
if ($jar.Count -ne 1 -or $build.GITHUB_REPOSITORY -ne 'QLFY233/FirstPrinciple' -or
    $build.GITHUB_SHA -notmatch '^[a-f0-9]{40}$' -or (Get-FileHash $jar[0].FullName).Hash -ne $build.jar_sha256) {
    throw 'Installed test JAR does not match the selected CI build'
}
$supportsFeedback = $false
$supportsSkyAssist = $false
if ($Ddgi -ne 'Default') {
    $archive = [IO.Compression.ZipFile]::OpenRead($jar[0].FullName)
    try {
        $reader = [IO.StreamReader]::new($archive.GetEntry('modules/hybrid.yaml').Open())
        try { $module = $reader.ReadToEnd() } finally { $reader.Dispose() }
    } finally { $archive.Dispose() }
    if ($module -notmatch 'module\.hybrid\.attribute\.ddgi\b') { throw 'Build has no DDGI setting' }
    $supportsFeedback = $module -match 'module\.hybrid\.attribute\.ddgi_feedback\b'
    $supportsSkyAssist = $module -match 'module\.hybrid\.attribute\.ddgi_sky_assist\b'
    if ($Ddgi -eq 'Feedback' -and !$supportsFeedback) { throw 'Build has no DDGI feedback setting' }
}
$modes = switch ($Mode) {
    Both { 'Native','Quality' }
    RRMatrix { 'DlaaRR','DlaaSR','Native','QualityRR' }
    default { @('Native','Quality','DlaaSR','DlaaRR','QualityRR') -eq $Mode }
}
$checkShadow = $Mode -in 'RRMatrix','DlaaRR','DlaaSR','QualityRR'
$dlss = $null
$dlssd = $null
if ($modes -match 'RR$') {
    $dlssd = (Get-FileHash -LiteralPath "$game/radiante/dlss/nvngx_dlssd.dll").Hash
    if ($dlssd -ne 'b49435ae346f227feafe7bbe937d88277ea0ee7323975ec06488f377fdb46cee') {
        throw 'Unexpected DLSS RR library'
    }
}
if (@($modes) -ne 'Native') {
    $dlss = (Get-FileHash -LiteralPath "$game/radiante/dlss/nvngx_dlss.dll").Hash
    if ($dlss -ne 'd00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e') {
        throw 'Expected the DLSS SR library pinned in UpscalerDownloads.java'
    }
}
$tag = Get-Date -Format 'yyyyMMdd_HHmmss_fff'
$out = [IO.Path]::GetFullPath("$PSScriptRoot/../../../results/perf/$tag")
New-Item -ItemType Directory -Path $out | Out-Null
Write-Host "Local evidence $out"
Copy-Item -LiteralPath $BuildInfo -Destination "$out/build-info.json"
Copy-Item -LiteralPath $routeFile -Destination "$out/route.json"
$settings = @('options.txt','radiante/options.properties','radiante/pipeline.yaml','radiante/radiante-pt.zip.txt')
$backup = @{}
foreach ($file in $settings) {
    if (Test-Path -LiteralPath "$game/$file") {
        $backup[$file] = [IO.File]::ReadAllBytes("$game/$file")
        [IO.File]::WriteAllBytes("$out/before-$([IO.Path]::GetFileName($file))", $backup[$file])
    }
}
$previous = @{}
foreach ($key in 'RADIANTE_GPU_PROFILE','RADIANTE_DEV_PROFILE','RADIANTE_BENCH_DIR') {
    $previous[$key] = [Environment]::GetEnvironmentVariable($key)
}
$plan = @()
$smi = Get-Command nvidia-smi.exe -ErrorAction SilentlyContinue
try {
    $env:RADIANTE_GPU_PROFILE = '1'
    $env:RADIANTE_DEV_PROFILE = '1'
    $env:RADIANTE_BENCH_DIR = $out
    for ($i=1; $i -le $Rounds; $i++) {
        $order = @($modes)
        if ($i % 2 -eq 0) { [array]::Reverse($order) }
        foreach ($variant in $order) {
            $run = "$($variant)_$i"
            $preset = if ($variant -match 'RR$') { 'rt_dlss' } elseif ($variant -ne 'Native') { 'rt_nrd_dlss' } else { 'rt_nrd' }
            $steps = @('2:framegen=0','3:vsync=false','4:reflex=0','5:rd=12','6:fov=70','7:hud=false',
                '8:cmd=/gamerule minecraft:advance_time false','9:cmd=/gamerule minecraft:advance_weather false',
                '10:cmd=/time set 6000','11:cmd=/weather clear','12:cmd=/gamemode spectator @s','13:cmd=/seed',
                '15:pipe=renderer:hybrid:strict',"35:pipe=preset:render_pipeline.preset.$preset")
            if ($variant -ne 'Native') {
                $index = if ($variant -like 'Dlaa*') { 4 } else { 3 }
                $steps += "55:pipe=dlss:$index",'65:pipe=mattr:render_pipeline.module.dlss.name:render_pipeline.module.dlss.attribute.render_scale:0.0'
            }
            $t = 75
            $attributes = 'sun_shadow_mode:ray_query','transparent_sun_shadows:render_pipeline.true',
                'cave_ambient_brightness:1.0','water_effect_strength:1.0','debug_view:off'
            if ($checkShadow) { $attributes += 'soft_shadows:render_pipeline.true' }
            if ($Ddgi -ne 'Default') {
                $attributes += 'ddgi:render_pipeline.' + ($Ddgi -ne 'Off').ToString().ToLowerInvariant()
                if ($supportsFeedback) {
                    $attributes += 'ddgi_feedback:render_pipeline.' + ($Ddgi -eq 'Feedback').ToString().ToLowerInvariant()
                }
                if ($supportsSkyAssist) { $attributes += 'ddgi_sky_assist:render_pipeline.false' }
            }
            foreach ($setting in $attributes) {
                $steps += "$($t):pipe=mattr:render_pipeline.module.hybrid.name:render_pipeline.module.hybrid.attribute.$setting"
                $t += 2
            }
            foreach ($s in $scenes) {
                $label = "$($run)_$($s.id)"
                $weather = if ($s.weather) { $s.weather } else { 'clear' }
                $steps += "$($t):cmd=/weather $weather"
                $steps += "$($t+3):cmd=/execute in minecraft:$($s.dimension) run tp @s $($s.pose -join ' ')"
                $warmupShot = if ($Quick) { 140 } else { 243 }
                $warmupDone = if ($Quick) { 160 } else { 283 }
                $steps += "$($t+$warmupShot):shot=$($tag)_$label"
                $t += $warmupDone
                $steps += "$($t):fps=begin_$label","$($t):frames=start:$label"
                $t += $Seconds * 20
                $steps += "$($t):frames=stop","$($t):fps=end_$label"
                $t += 8
                $plan += [ordered]@{ run=$run; label=$label; mode=$variant; round=$i; scene=$s.id; seconds=$Seconds }
            }
            $steps += "$($t):cmd=/weather clear","$($t+2):cmd=/execute in minecraft:overworld run tp @s 0.5 68 0.5 125 12","$($t+60):quit"
            $script = $steps -join ';'
            $script | Set-Content -LiteralPath "$out/$run.txt"
            Write-Host "Running $run"
            $monitor = $null
            try {
                if ($smi) {
                    $query = '--query-gpu=timestamp,name,utilization.gpu,temperature.gpu,clocks.gr,power.draw,memory.used'
                    # A killed nvidia-smi -l loses its last buffered block on Windows.
                    $monitor = Start-ThreadJob -ArgumentList $smi.Source,$query,"$out/$run-gpu.csv" -ScriptBlock {
                        param($exe,$fields,$path)
                        while ($true) {
                            & $exe $fields '--format=csv,noheader,nounits' | Add-Content -LiteralPath $path
                            if ($LASTEXITCODE) { break }
                            Start-Sleep -Seconds 2
                        }
                    }
                }
                $timeout = 180 + [int]($t/10)
                & pwsh -NoProfile -File $launcher -McRoot $McRoot -VersionId $version -LogDir $out -RunTag $run `
                    -TimeoutSeconds $timeout -Width 1920 -Height 1080 -PreScript "140:testworld=$world" -DevScript $script |
                    Out-File "$out/$run-launch.log"
            } finally {
                if ($monitor) { $monitor | Stop-Job; $monitor | Remove-Job }
            }
            if ($LASTEXITCODE -ne 0) { throw "Launcher failed ($LASTEXITCODE). See $out" }
            $log = Get-Content -LiteralPath "$out/$run-stdout.log" -Raw
            if ($log -notmatch "Seed: \[$($route.seed)\]" -or $log -notmatch "Saving chunks for level 'ServerLevel\[$world\]'" -or
                (Get-FileHash "$game/radiante/prismrt.dll").Hash -ne $build.dll_sha256) {
                throw "World, seed or loaded DLL mismatch in $run"
            }
            if (!(Test-Path -LiteralPath $marker)) { Set-Content -LiteralPath $marker -Value $route.seed }
            Copy-Item -LiteralPath "$game/radiante/pipeline.yaml" -Destination "$out/$run.yaml"
            Copy-Item -LiteralPath "$game/radiante/options.properties" -Destination "$out/$run.properties"
            foreach ($s in $scenes) {
                $label = "$($run)_$($s.id)"
                Copy-Item -LiteralPath "$game/screenshots/$($tag)_$label.png" -Destination "$out/$label.png"
            }
            [ordered]@{ schema=1; routeSha256=(Get-FileHash "$out/route.json").Hash; dlssSha256=$dlss
                dlssdSha256=$dlssd; checkShadow=$checkShadow; ddgi=$Ddgi; entries=$plan } |
                ConvertTo-Json -Depth 5 | Set-Content "$out/plan.json"
            & "$PSScriptRoot/Measure-Perf.ps1" -Directory $out
        }
    }
    & "$PSScriptRoot/Write-PerfChart.ps1" -Directory $out
    if ($Mode -eq 'Both') { & "$PSScriptRoot/Compare-Perf.ps1" -After $out }
} finally {
    foreach ($key in $previous.Keys) { [Environment]::SetEnvironmentVariable($key,$previous[$key]) }
    foreach ($file in $settings) {
        if ($backup.ContainsKey($file)) { [IO.File]::WriteAllBytes("$game/$file",$backup[$file]) }
        elseif (Test-Path -LiteralPath "$game/$file") { Move-Item -LiteralPath "$game/$file" -Destination $out }
    }
}
