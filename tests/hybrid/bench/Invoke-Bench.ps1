#Requires -Version 7.0
# Uses the local, offline Radiante test launcher. Never rebuild an existing save.
param(
    [ValidateSet('Build','Capture')][string]$Action = 'Capture',
    [string[]]$View = @('d01'),
    [string]$McRoot = 'E:\FirstPrinciple_MC'
)
$ErrorActionPreference = 'Stop'
$launcher = Join-Path $McRoot 'launch-m0-test.ps1'
$version = '26.4.1-Fabric_0.20.1'
$game = Join-Path $McRoot "versions/$version"
$name = 'RadianteHybridBench'
$world = "$game/saves/$name"
$functions = "$world/datapacks/hybrid_bench/data/bench/function"
$tag = 'bench_' + (Get-Date -Format 'yyyyMMdd_HHmmss_fff')
$out = Join-Path $PSScriptRoot "../../../results/bench/$tag"
if (!(Test-Path -LiteralPath $launcher) -or !(Test-Path "$game/$version.jar")) {
    throw "Missing local test launcher or 26.4.1 client at $McRoot"
}

function Invoke-BenchClient([string]$Stage, [string[]]$Steps) {
    & pwsh -NoProfile -File $launcher -McRoot $McRoot -VersionId $version -LogDir $out -RunTag $Stage `
        -Width 1920 -Height 1080 -PreScript "140:testworld=$name" -DevScript ($Steps -join ';')
    if ($LASTEXITCODE -ne 0) { throw "Client failed. See $out" }
    $log = Get-Content -Raw "$out/$Stage-stdout.log"
    if ($log -notmatch 'Saving chunks for level .ServerLevel\[RadianteHybridBench\]' -or
        $log -match 'Failed to load function bench:|Unknown function .bench:|<--\[HERE\]') {
        throw "Check the world and commands in $out/$Stage-stdout.log"
    }
}

if ($Action -eq 'Build') {
    if (Test-Path -LiteralPath $world) { throw "Refusing to overwrite $world" }
    Invoke-BenchClient create @('2:framegen=0','5:cmd=/gamerule minecraft:spawn_mobs false','7:cmd=/difficulty peaceful','45:quit')
    & "$PSScriptRoot/New-BenchPack.ps1" -World $world
    $steps = @('2:framegen=0','4:hud=false','7:cmd=/function bench:setup')
    $t = 15
    foreach ($n in 1..8) {
        $steps += "${t}:cmd=/function bench:d0$n"
        $steps += "$($t+60):cmd=/function bench:build/d0$n"
        $t += 80
    }
    Invoke-BenchClient build ($steps + @("${t}:cmd=/function bench:d01","$($t+48):quit"))
    return
}

if (!(Test-Path "$world/level.dat") -or !(Test-Path "$functions/menu.mcfunction")) {
    throw "Missing bench save. Use -Action Build to create a fresh world."
}
$valid = @(Get-ChildItem "$functions/d0*.mcfunction" -File | Select-Object -ExpandProperty BaseName)
if ($View.Count -eq 1 -and $View[0] -eq 'all') { $View = $valid }
$steps = @('2:framegen=0','4:hud=false','5:fov=70','6:cmd=/gamemode spectator @s')
$t = 10
foreach ($id in $View) {
    if ($id -cnotin $valid -or $id -cnotmatch '^d0[1-8][bc]?$') { throw "Unknown view $id" }
    $steps += "${t}:cmd=/function bench:$id"
    $steps += "$($t+80):shot=${tag}_$id"
    $t += 90
}
Invoke-BenchClient capture ($steps + @("${t}:cmd=/function bench:d01","$($t+22):cmd=/gamemode creative @s","$($t+35):quit"))
foreach ($id in $View) {
    Copy-Item -LiteralPath "$game/screenshots/${tag}_$id.png" -Destination "$out/$id.png"
}
Write-Host "Screenshots and log: $out"
