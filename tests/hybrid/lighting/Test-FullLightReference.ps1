# P0-1: Pre-truncation Full-Light Linear Reference & Game-Homologous Breakpoint Diagnostic Suite
# Compatible with Windows PowerShell 5.1 and PowerShell 7+.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$RenderLab,
    [Parameter(Mandatory)][string]$OutDir,
    [switch]$SkipLegacyRegression
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$exe = (Resolve-Path -LiteralPath $RenderLab).Path
$root = [IO.Path]::GetFullPath($OutDir, $PWD.Path)
if (Test-Path -LiteralPath $root) {
    throw "Use a fresh output directory ($root)."
}
New-Item -ItemType Directory -Path $root -Force | Out-Null

$scenesDir = Join-Path $root 'scenes'
$refsDir = Join-Path $root 'references'
$diagsDir = Join-Path $root 'diagnostics'
$legacyDir = Join-Path $root 'legacy-regression'
New-Item -ItemType Directory -Path $scenesDir, $refsDir, $diagsDir -Force | Out-Null

function Invoke-RenderLab {
    param([string[]]$Arguments)
    & $exe @Arguments | Out-Host
    if ($LASTEXITCODE -ne 0) {
        throw "renderlab failed (exit=$LASTEXITCODE): $($Arguments -join ' ')"
    }
}

function Read-JsonFile {
    param([string]$Path)
    return (Get-Content -LiteralPath $Path -Raw -Encoding UTF8 | ConvertFrom-Json)
}

function Get-GpuP50Ms {
    param([string]$RunDir)
    $t = Read-JsonFile (Join-Path $RunDir 'gpu-timings.json')
    return [pscustomobject]@{
        lightingP50Ms = [double]$t.summary.sunShadowRayQueryMs.p50Ms
        totalP50Ms    = [double]$t.summary.gpuTotalMs.p50Ms
    }
}

function Format-SkipReasons {
    param($SkipCounts)
    $parts = @()
    foreach ($p in $SkipCounts.PSObject.Properties) {
        $parts += "$($p.Name)=$($p.Value)"
    }
    return ($parts -join ', ')
}

$summary = [ordered]@{
    schema             = 'renderlab.p0-1-summary/1'
    renderlabExe       = $exe
    outDir             = $root
    analyticalCheck    = @()
    localBreakpoints   = @()
    counterexampleA    = $null
    globalBreakpoints  = @()
    softConvergence    = @()
    softGameBaseline   = $null
    legacyRegression   = $null
}

Write-Host '=== [1/6] Local Breakpoints (1, 4, 5, 6, 7, 8, 9 equal lights) + Analytical Cross-Check ==='
$localCounts = @(1, 4, 5, 6, 7, 8, 9)
$oneLightRefLuma = $null

foreach ($n in $localCounts) {
    $scene = Join-Path $scenesDir "equal-${n}L"
    $refOut = Join-Path $refsDir "equal-${n}L"
    $gameOut = Join-Path $diagsDir "equal-${n}L-game"

    Invoke-RenderLab @('generate-fixture', '--preset', 'local-light-diag', '--scenario', 'equal', '--lights', "$n", '--frames', '16', '--out', $scene)
    Invoke-RenderLab @('replay', '--scene', $scene, '--require-renderer', 'hybrid', '--local-light-mode', 'reference',
                       '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--dump-frames', '0,14', '--out', $refOut)
    Invoke-RenderLab @('replay', '--scene', $scene, '--require-renderer', 'hybrid', '--local-light-mode', 'game',
                       '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--dump-frames', '0,14', '--out', $gameOut)

    $refDiag0 = Read-JsonFile (Join-Path $refOut 'frame_0000\probe-diagnostics.json')
    $refDiag14 = Read-JsonFile (Join-Path $refOut 'frame_0014\probe-diagnostics.json')
    $gameDiag0 = Read-JsonFile (Join-Path $gameOut 'frame_0000\probe-diagnostics.json')
    $gameDiag14 = Read-JsonFile (Join-Path $gameOut 'frame_0014\probe-diagnostics.json')

    $cmp0Dir = Join-Path $diagsDir "compare-equal-${n}L-f0"
    $cmp14Dir = Join-Path $diagsDir "compare-equal-${n}L-f14"
    Invoke-RenderLab @('compare', '--reference', (Join-Path $refOut 'frame_0000'), '--candidate', (Join-Path $gameOut 'frame_0000'),
                       '--expect-same-geometry', '--profile', 'inspect', '--out', $cmp0Dir)
    Invoke-RenderLab @('compare', '--reference', (Join-Path $refOut 'frame_0014'), '--candidate', (Join-Path $gameOut 'frame_0014'),
                       '--expect-same-geometry', '--profile', 'inspect', '--out', $cmp14Dir)

    $m0 = Read-JsonFile (Join-Path $cmp0Dir 'metrics.json')
    $m14 = Read-JsonFile (Join-Path $cmp14Dir 'metrics.json')
    $refTime = Get-GpuP50Ms $refOut
    $gameTime = Get-GpuP50Ms $gameOut

    # Analytical cross-check assertion on reference mode (exact FP32 precision against pixel-center analytical sum).
    $absErrAna = [double]$refDiag0.probePixel.maxAbsErrorVsAnalyticalUnoccluded
    $relErrAna = [double]$refDiag0.probePixel.relLumaErrorVsAnalyticalUnoccluded
    if ($absErrAna -gt 1e-5 -or $relErrAna -gt 1e-5) {
        throw "Analytical cross-check failed for equal-${n}L: absErr=$absErrAna relErr=$relErrAna"
    }
    $refLuma = [double]$refDiag0.probePixel.gpuLocalDirectLinearLuma
    if ($n -eq 1) {
        $oneLightRefLuma = $refLuma
    } else {
        # Half-pixel center offset on even 1280x720 grid (~0.0064 blocks) causes ~0.37% radial asymmetry vs 1L at +X.
        $scaleErr = [Math]::Abs($refLuma - ($oneLightRefLuma * $n)) / [Math]::Max($oneLightRefLuma * $n, 1e-9)
        if ($scaleErr -gt 0.01) {
            throw "Linearity check failed for equal-${n}L: refLuma=$refLuma vs $n * $oneLightRefLuma (relErr=$scaleErr)"
        }
    }

    $summary.analyticalCheck += [ordered]@{
        lights                    = $n
        analyticalUnoccludedRgb   = $refDiag0.probePixel.analyticalUnoccludedSumRgb
        gpuReferenceLinearRgb     = $refDiag0.probePixel.gpuLocalDirectLinearRgb
        maxAbsError               = $absErrAna
        relLumaError              = $relErrAna
    }

    # Breakpoint assertions
    $probeRatio0 = if ($refLuma -gt 1e-9) { [double]$gameDiag0.probePixel.gpuLocalDirectLinearLuma / $refLuma } else { 0.0 }
    $probeRatio14 = if ($refLuma -gt 1e-9) { [double]$gameDiag14.probePixel.gpuLocalDirectLinearLuma / $refLuma } else { 0.0 }
    if ($n -le 4) {
        if ([Math]::Abs($probeRatio0 - 1.0) -gt 1e-4 -or [Math]::Abs($probeRatio14 - 1.0) -gt 1e-4) {
            throw "Expected exact match for $n <= 4 lights, got ratio f0=$probeRatio0 f14=$probeRatio14"
        }
    } elseif ($n -le 6) {
        if ($probeRatio0 -gt 0.90) {
            throw "Expected cold-start deficit for $n lights, got f0 ratio=$probeRatio0"
        }
        if ([Math]::Abs($probeRatio14 - 1.0) -gt 0.02) {
            throw "Expected warmed cache recovery for $n lights at f14, got ratio=$probeRatio14"
        }
    } else {
        $expectedSteady = 6.0 / [double]$n
        if ([Math]::Abs($probeRatio14 - $expectedSteady) -gt 0.02) {
            throw "Expected steady ratio ~$expectedSteady for $n lights, got $probeRatio14"
        }
    }

    $row = [ordered]@{
        lights                 = $n
        refProbeLuma           = $refLuma
        coldGameProbeLuma      = [double]$gameDiag0.probePixel.gpuLocalDirectLinearLuma
        coldProbeRatio         = $probeRatio0
        coldLinearMae          = [double]$m0.localDirectLinear.meanAbsError
        coldLinearRelLumaErr   = [double]$m0.localDirectLinear.relativeLumaError
        coldLinearSignedBias   = [double]$m0.localDirectLinear.signedLumaBiasRatio
        coldLeakPixels         = [long]$m0.localDirectLinear.leakPixels
        coldDeficitPixels      = [long]$m0.localDirectLinear.deficitPixels
        coldFinalMae           = [double]$m0.final.meanAbsDiff
        coldSkipReasons        = Format-SkipReasons $gameDiag0.summary.skipReasonCounts
        steadyGameProbeLuma    = [double]$gameDiag14.probePixel.gpuLocalDirectLinearLuma
        steadyProbeRatio       = $probeRatio14
        steadyLinearMae        = [double]$m14.localDirectLinear.meanAbsError
        steadyLinearRelLumaErr = [double]$m14.localDirectLinear.relativeLumaError
        steadyLinearSignedBias = [double]$m14.localDirectLinear.signedLumaBiasRatio
        steadyLeakPixels       = [long]$m14.localDirectLinear.leakPixels
        steadyDeficitPixels    = [long]$m14.localDirectLinear.deficitPixels
        steadyFinalMae         = [double]$m14.final.meanAbsDiff
        steadySkipReasons      = Format-SkipReasons $gameDiag14.summary.skipReasonCounts
        refLightingP50Ms       = $refTime.lightingP50Ms
        gameLightingP50Ms      = $gameTime.lightingP50Ms
    }
    $summary.localBreakpoints += $row
    Write-Host ("  equal-{0}L: coldRatio={1:N4} steadyRatio={2:N4} steadyRelErr={3:P2} | f14: {4}" -f $n, $probeRatio0, $probeRatio14, $row.steadyLinearRelLumaErr, $row.steadySkipReasons)
}

Write-Host '=== [2/6] Counterexample A: Front 6 Occluded, 7th Visible ==='
$ceAScene = Join-Path $scenesDir 'front6-occluded'
$ceARef = Join-Path $refsDir 'front6-occluded'
$ceAGame = Join-Path $diagsDir 'front6-occluded-game'
Invoke-RenderLab @('generate-fixture', '--preset', 'local-light-diag', '--scenario', 'front6-occluded', '--frames', '16', '--out', $ceAScene)
Invoke-RenderLab @('replay', '--scene', $ceAScene, '--require-renderer', 'hybrid', '--local-light-mode', 'reference',
                   '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--dump-frames', '0,14', '--out', $ceARef)
Invoke-RenderLab @('replay', '--scene', $ceAScene, '--require-renderer', 'hybrid', '--local-light-mode', 'game',
                   '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--dump-frames', '0,14', '--out', $ceAGame)
$ceACmp0 = Join-Path $diagsDir 'compare-front6-occluded-f0'
$ceACmp14 = Join-Path $diagsDir 'compare-front6-occluded-f14'
Invoke-RenderLab @('compare', '--reference', (Join-Path $ceARef 'frame_0000'), '--candidate', (Join-Path $ceAGame 'frame_0000'),
                   '--expect-same-geometry', '--profile', 'inspect', '--out', $ceACmp0)
Invoke-RenderLab @('compare', '--reference', (Join-Path $ceARef 'frame_0014'), '--candidate', (Join-Path $ceAGame 'frame_0014'),
                   '--expect-same-geometry', '--profile', 'inspect', '--out', $ceACmp14)

$ceARefDiag14 = Read-JsonFile (Join-Path $ceARef 'frame_0014\probe-diagnostics.json')
$ceAGameDiag0 = Read-JsonFile (Join-Path $ceAGame 'frame_0000\probe-diagnostics.json')
$ceAGameDiag14 = Read-JsonFile (Join-Path $ceAGame 'frame_0014\probe-diagnostics.json')
$ceAM0 = Read-JsonFile (Join-Path $ceACmp0 'metrics.json')
$ceAM14 = Read-JsonFile (Join-Path $ceACmp14 'metrics.json')

$ceARefLuma = [double]$ceARefDiag14.probePixel.gpuLocalDirectLinearLuma
$ceAGameLuma0 = [double]$ceAGameDiag0.probePixel.gpuLocalDirectLinearLuma
$ceAGameLuma14 = [double]$ceAGameDiag14.probePixel.gpuLocalDirectLinearLuma
$light7Game = $ceAGameDiag14.lights | Where-Object { $_.stableId -eq 2007 } | Select-Object -First 1
if ($ceARefLuma -le 0.01) { throw "Counterexample A reference failed to illuminate probe pixel ($ceARefLuma)." }
if ($ceAGameLuma0 -gt 1e-6 -or $ceAGameLuma14 -gt 1e-6) { throw "Counterexample A expected 0 in game mode, got f0=$ceAGameLuma0 f14=$ceAGameLuma14." }
if ($light7Game.skipReason -ne 'skipped_over_probe_limit_6') { throw "Counterexample A light 2007 expected skipped_over_probe_limit_6, got $($light7Game.skipReason)." }

$summary.counterexampleA = [ordered]@{
    refProbeLuma           = $ceARefLuma
    coldGameProbeLuma      = $ceAGameLuma0
    steadyGameProbeLuma    = $ceAGameLuma14
    probeLinearLossRatio   = 1.0 - ($ceAGameLuma14 / $ceARefLuma)
    light7StableId         = $light7Game.stableId
    light7PixelRank        = $light7Game.pixelRank
    light7SkipReason       = $light7Game.skipReason
    coldImageRelLumaErr    = [double]$ceAM0.localDirectLinear.relativeLumaError
    steadyImageRelLumaErr  = [double]$ceAM14.localDirectLinear.relativeLumaError
    steadyDeficitPixels    = [long]$ceAM14.localDirectLinear.deficitPixels
    steadyFinalMae         = [double]$ceAM14.final.meanAbsDiff
    coldSkipReasons        = Format-SkipReasons $ceAGameDiag0.summary.skipReasonCounts
    steadySkipReasons      = Format-SkipReasons $ceAGameDiag14.summary.skipReasonCounts
}
Write-Host ("  front6-occluded: refProbeLuma={0:N5} gameCold={1:N5} gameSteady={2:N5} light7(rank={3})={4}" -f $ceARefLuma, $ceAGameLuma0, $ceAGameLuma14, $light7Game.pixelRank, $light7Game.skipReason)

Write-Host '=== [3/6] Global Breakpoint & Counterexample B (1024 vs 1025 Global Candidates) ==='
foreach ($gn in @(1024, 1025)) {
    $gScene = Join-Path $scenesDir "global-cap-${gn}L"
    $gRef = Join-Path $refsDir "global-cap-${gn}L"
    $gGame = Join-Path $diagsDir "global-cap-${gn}L-game"
    $gCmp = Join-Path $diagsDir "compare-global-cap-${gn}L-f2"

    Invoke-RenderLab @('generate-fixture', '--preset', 'local-light-diag', '--scenario', 'global-cap', '--lights', "$gn", '--frames', '4', '--out', $gScene)
    Invoke-RenderLab @('replay', '--scene', $gScene, '--require-renderer', 'hybrid', '--local-light-mode', 'reference',
                       '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--dump-frames', '0,2', '--out', $gRef)
    Invoke-RenderLab @('replay', '--scene', $gScene, '--require-renderer', 'hybrid', '--local-light-mode', 'game',
                       '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--dump-frames', '0,2', '--out', $gGame)
    Invoke-RenderLab @('compare', '--reference', (Join-Path $gRef 'frame_0002'), '--candidate', (Join-Path $gGame 'frame_0002'),
                       '--expect-same-geometry', '--profile', 'inspect', '--out', $gCmp)

    $gRefDiag = Read-JsonFile (Join-Path $gRef 'frame_0002\probe-diagnostics.json')
    $gGameDiag = Read-JsonFile (Join-Path $gGame 'frame_0002\probe-diagnostics.json')
    $gMetrics = Read-JsonFile (Join-Path $gCmp 'metrics.json')
    $gRefTime = Get-GpuP50Ms $gRef
    $gGameTime = Get-GpuP50Ms $gGame

    $visRef = $gRefDiag.lights | Where-Object { $_.stableId -eq 500001 } | Select-Object -First 1
    $visGame = $gGameDiag.lights | Where-Object { $_.stableId -eq 500001 } | Select-Object -First 1
    $gRefLuma = [double]$gRefDiag.probePixel.gpuLocalDirectLinearLuma
    $gGameLuma = [double]$gGameDiag.probePixel.gpuLocalDirectLinearLuma

    if ($gRefLuma -le 0.05) { throw "Global-cap ${gn}L reference failed to illuminate probe pixel ($gRefLuma)." }
    if ($gn -eq 1024) {
        if ([Math]::Abs($gGameLuma - $gRefLuma) / $gRefLuma -gt 1e-4 -or -not $visGame.enteredGlobal1024) {
            throw "Global-cap 1024L expected visible light 500001 to match reference."
        }
    } else {
        if ($gGameLuma -gt 1e-6 -or $visGame.enteredGlobal1024 -or $visGame.skipReason -ne 'dropped_global_1024_cap') {
            throw "Global-cap 1025L expected light 500001 dropped by global_1024_cap, got luma=$gGameLuma reason=$($visGame.skipReason)"
        }
    }

    $summary.globalBreakpoints += [ordered]@{
        totalCandidates        = $gn
        preTruncationLights    = [int]$gRefDiag.frameLightCounts.preTruncationLights
        global1024Lights       = [int]$gGameDiag.frameLightCounts.global1024Lights
        globalDroppedOverflow  = [int]$gGameDiag.frameLightCounts.globalDroppedOverflow
        refProbeLuma           = $gRefLuma
        gameProbeLuma          = $gGameLuma
        probeLinearLossRatio   = 1.0 - ($gGameLuma / $gRefLuma)
        visibleLightId         = 500001
        visibleLightGlobalRank = [int]$visGame.cpuGlobalRank
        enteredGlobal1024      = [bool]$visGame.enteredGlobal1024
        gameSkipReason         = $visGame.skipReason
        refSkipReason          = $visRef.skipReason
        imageLinearMae         = [double]$gMetrics.localDirectLinear.meanAbsError
        imageRelLumaErr        = [double]$gMetrics.localDirectLinear.relativeLumaError
        imageDeficitPixels     = [long]$gMetrics.localDirectLinear.deficitPixels
        finalMae               = [double]$gMetrics.final.meanAbsDiff
        refLightingP50Ms       = $gRefTime.lightingP50Ms
        gameLightingP50Ms      = $gGameTime.lightingP50Ms
    }
    Write-Host ("  global-cap-{0}L: refLuma={1:N5} gameLuma={2:N5} visibleLight500001(globalRank={3}, in1024={4})={5}" -f $gn, $gRefLuma, $gGameLuma, $visGame.cpuGlobalRank, $visGame.enteredGlobal1024, $visGame.skipReason)
}

Write-Host '=== [4/6] Soft Shadow Convergence (Independent Halton23+PCG QMC, FP32, Doubling SPP) ==='
$softScene = Join-Path $scenesDir 'soft-penumbra'
$softTruth = Join-Path $refsDir 'soft-penumbra-1024spp'
Invoke-RenderLab @('generate-fixture', '--preset', 'local-light-diag', '--scenario', 'soft-penumbra', '--frames', '2', '--out', $softScene)
Invoke-RenderLab @('replay', '--scene', $softScene, '--require-renderer', 'hybrid', '--local-light-mode', 'reference',
                   '--soft-shadows', 'on', '--ref-spp', '1024', '--ref-seed', '777',
                   '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--dump-frames', '0', '--out', $softTruth)

$sppLevels = @(16, 32, 64, 128, 256)
$prevRmse = [double]::PositiveInfinity
foreach ($spp in $sppLevels) {
    $sppOut = Join-Path $diagsDir "soft-penumbra-${spp}spp"
    $sppCmp = Join-Path $diagsDir "compare-soft-penumbra-${spp}spp"
    Invoke-RenderLab @('replay', '--scene', $softScene, '--require-renderer', 'hybrid', '--local-light-mode', 'reference',
                       '--soft-shadows', 'on', '--ref-spp', "$spp", '--ref-seed', '0',
                       '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--dump-frames', '0', '--out', $sppOut)
    Invoke-RenderLab @('compare', '--reference', (Join-Path $softTruth 'frame_0000'), '--candidate', (Join-Path $sppOut 'frame_0000'),
                       '--expect-same-geometry', '--profile', 'inspect', '--out', $sppCmp)
    $sm = Read-JsonFile (Join-Path $sppCmp 'metrics.json')
    $st = Get-GpuP50Ms $sppOut
    $rmse = [double]$sm.localDirectLinear.rmse
    if ($rmse -ge $prevRmse) {
        throw "Soft shadow RMSE did not monotonically converge at ${spp} spp: $rmse >= $prevRmse"
    }
    $prevRmse = $rmse
    $summary.softConvergence += [ordered]@{
        spp             = $spp
        seed            = 0
        vsTruthSpp      = 1024
        vsTruthSeed     = 777
        linearMae       = [double]$sm.localDirectLinear.meanAbsError
        linearRmse      = $rmse
        linearMaxErr    = [double]$sm.localDirectLinear.maxAbsError
        relLumaErr      = [double]$sm.localDirectLinear.relativeLumaError
        finalMae        = [double]$sm.final.meanAbsDiff
        lightingP50Ms   = $st.lightingP50Ms
    }
    Write-Host ("  soft-{0,3}spp vs 1024spp: linearRMSE={1:N6} linearMAE={2:N6} maxErr={3:N6} ({4:N3} ms)" -f $spp, $rmse, $sm.localDirectLinear.meanAbsError, $sm.localDirectLinear.maxAbsError, $st.lightingP50Ms)
}

Write-Host '=== [5/6] Soft Shadow Game 1-Sample Baseline vs 1024spp Reference ==='
$softGameOut = Join-Path $diagsDir 'soft-penumbra-game'
$softGameCmp = Join-Path $diagsDir 'compare-soft-penumbra-game'
Invoke-RenderLab @('replay', '--scene', $softScene, '--require-renderer', 'hybrid', '--local-light-mode', 'game',
                   '--soft-shadows', 'on', '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--dump-frames', '0', '--out', $softGameOut)
Invoke-RenderLab @('compare', '--reference', (Join-Path $softTruth 'frame_0000'), '--candidate', (Join-Path $softGameOut 'frame_0000'),
                   '--expect-same-geometry', '--profile', 'inspect', '--out', $softGameCmp)
$sgm = Read-JsonFile (Join-Path $softGameCmp 'metrics.json')
$sgt = Get-GpuP50Ms $softGameOut
$summary.softGameBaseline = [ordered]@{
    linearMae       = [double]$sgm.localDirectLinear.meanAbsError
    linearRmse      = [double]$sgm.localDirectLinear.rmse
    linearMaxErr    = [double]$sgm.localDirectLinear.maxAbsError
    relLumaErr      = [double]$sgm.localDirectLinear.relativeLumaError
    finalMae        = [double]$sgm.final.meanAbsDiff
    lightingP50Ms   = $sgt.lightingP50Ms
}
Write-Host ("  soft-game(1spp) vs 1024spp: linearRMSE={0:N6} linearMAE={1:N6} ({2:N3} ms)" -f $sgm.localDirectLinear.rmse, $sgm.localDirectLinear.meanAbsError, $sgt.lightingP50Ms)

if (-not $SkipLegacyRegression) {
    Write-Host '=== [6/6] Legacy Regression Protection (Test-VisibilityCache.ps1 Hard + Soft) ==='
    $visScript = Join-Path $PSScriptRoot 'Test-VisibilityCache.ps1'
    $pwshExe = Get-Command pwsh -ErrorAction SilentlyContinue
    if (-not $pwshExe) {
        throw "pwsh (PowerShell 7.2+) is required to run Test-VisibilityCache.ps1."
    }
    $legHard = Join-Path $legacyDir 'vis-cache-hard'
    $legSoft = Join-Path $legacyDir 'vis-cache-soft'
    & $pwshExe.Source -NoProfile -File $visScript -RenderLab $exe -OutDir $legHard | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "Legacy Test-VisibilityCache.ps1 (hard) failed with exit $LASTEXITCODE" }
    & $pwshExe.Source -NoProfile -File $visScript -RenderLab $exe -OutDir $legSoft -Soft | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "Legacy Test-VisibilityCache.ps1 (soft) failed with exit $LASTEXITCODE" }
    $summary.legacyRegression = [ordered]@{
        hardStatus = 'PASS'
        softStatus = 'PASS'
        hardDir    = $legHard
        softDir    = $legSoft
    }
}

$summaryPath = Join-Path $root 'p0-1-summary.json'
$summary | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $summaryPath -Encoding UTF8
Write-Host "PASS - All P0-1 full-light reference & diagnostic checks succeeded. Summary: $summaryPath"
