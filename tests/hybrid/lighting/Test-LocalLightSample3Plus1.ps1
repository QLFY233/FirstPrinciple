# P0-4 Stage 1: RenderLab Offline Single-Variable A/B for In-Cluster 3+1 Positive-Probability Tail Sampling
# Compares:
#   - game              (in-game top-4 rays + visibility cache)
#   - game-sample3plus1 (top-3 rays + 1 defensive-mixture tail ray, visibility cache hard-disabled)
#   - reference         (pre-truncation full-light linear FP32 ground truth)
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
$root = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutDir)
if (Test-Path -LiteralPath $root) {
    throw "Use a fresh output directory ($root)."
}
New-Item -ItemType Directory -Path $root -Force | Out-Null

$scenesDir = Join-Path $root 'scenes'
$runsDir = Join-Path $root 'runs'
$cmpDir = Join-Path $root 'compare'
New-Item -ItemType Directory -Path $scenesDir, $runsDir, $cmpDir -Force | Out-Null

# Small C# helper for fast, exact FP32 multi-frame statistics on RGBA32F local-direct-linear.bin buffers.
if (-not ('HybridLinearStatsHelper' -as [type])) {
    Add-Type -TypeDefinition @"
using System;
using System.IO;

public class LinearMultiFrameMetrics {
    public int Width;
    public int Height;
    public int FrameCount;
    public int ProbeX;
    public int ProbeY;

    // All lit pixels (refLuma > 1e-4)
    public long LitPixels;
    public double LitMeanRefLuma;
    public double LitMeanEstLuma;
    public double LitMeanRatio;
    public double LitMeanTemporalVar;
    public double LitMeanTemporalStd;
    public double LitMeanRelStd;
    public double LitMaxSpikeRatio;
    public double LitP99SpikeRatio;
    public double LitFrameAvgRmse;
    public long DarkLeakPixels;
    public double DarkMaxRgb;

    // Right-half counterexample region (x >= width/2 && refLuma > 1e-4; in front6-occluded only light 7 is visible)
    public long RightLitPixels;
    public double RightMeanRefLuma;
    public double RightMeanEstLuma;
    public double RightMeanRatio;
    public double RightMeanTemporalVar;
    public double RightMeanTemporalStd;
    public double RightMeanRelStd;
    public double RightMaxSpikeRatio;
    public double RightP99SpikeRatio;
    public double RightFrameAvgRmse;

    // Single probe pixel (ProbeX, ProbeY) temporal statistics across all frames
    public double ProbeRefLuma;
    public double ProbeMeanLuma;
    public double ProbeMeanRatio;
    public double ProbeTemporalVar;
    public double ProbeTemporalStd;
    public double ProbeRelStd;
    public double ProbeMaxLuma;
    public double ProbeMaxSpikeRatio;
    public int ProbeNonZeroFrames;
}

public static class HybridLinearStatsHelper {
    private static float[] ReadRgba32f(string path, int expectedFloats) {
        byte[] bytes = File.ReadAllBytes(path);
        if (bytes.Length != expectedFloats * 4) {
            throw new InvalidOperationException("Unexpected byte length in " + path + ": " + bytes.Length);
        }
        float[] floats = new float[expectedFloats];
        Buffer.BlockCopy(bytes, 0, floats, 0, bytes.Length);
        return floats;
    }

    private static double Luma(float r, float g, float b) {
        double rr = r > 0.0f ? r : 0.0;
        double gg = g > 0.0f ? g : 0.0;
        double bb = b > 0.0f ? b : 0.0;
        return rr * 0.2126 + gg * 0.7152 + bb * 0.0722;
    }

    public static LinearMultiFrameMetrics ComputeMultiFrameStats(
        string refBinPath,
        string[] candBinPaths,
        int width,
        int height,
        int probeX,
        int probeY)
    {
        int nPx = width * height;
        int nFrames = candBinPaths.Length;
        float[] refData = ReadRgba32f(refBinPath, nPx * 4);

        double[] sumL = new double[nPx];
        double[] sumL2 = new double[nPx];
        double[] maxL = new double[nPx];
        double darkMaxRgb = 0.0;
        long darkLeakPixels = 0;
        bool[] darkLeaked = new bool[nPx];

        int probeIdx = probeY * width + probeX;
        int probeNonZero = 0;

        for (int f = 0; f < nFrames; ++f) {
            float[] c = ReadRgba32f(candBinPaths[f], nPx * 4);
            for (int i = 0; i < nPx; ++i) {
                int o = i * 4;
                if (refData[o + 3] <= 0.5f) continue;
                float r = c[o + 0], g = c[o + 1], b = c[o + 2];
                double luma = Luma(r, g, b);
                sumL[i] += luma;
                sumL2[i] += luma * luma;
                if (luma > maxL[i]) maxL[i] = luma;

                double refLuma = Luma(refData[o + 0], refData[o + 1], refData[o + 2]);
                if (refLuma <= 1e-6) {
                    double mx = Math.Max(r, Math.Max(g, b));
                    if (mx > darkMaxRgb) darkMaxRgb = mx;
                    if (mx > 1e-6 && !darkLeaked[i]) {
                        darkLeaked[i] = true;
                        darkLeakPixels++;
                    }
                }
                if (i == probeIdx && luma > 1e-6) {
                    probeNonZero++;
                }
            }
        }

        var res = new LinearMultiFrameMetrics {
            Width = width,
            Height = height,
            FrameCount = nFrames,
            ProbeX = probeX,
            ProbeY = probeY,
            DarkLeakPixels = darkLeakPixels,
            DarkMaxRgb = darkMaxRgb,
            ProbeNonZeroFrames = probeNonZero
        };

        double litSumRef = 0, litSumEst = 0, litSumVar = 0, litSumStd = 0, litSumRelStd = 0, litSumSqErr = 0;
        double rightSumRef = 0, rightSumEst = 0, rightSumVar = 0, rightSumStd = 0, rightSumRelStd = 0, rightSumSqErr = 0;
        double[] litSpikes = new double[nPx];
        double[] rightSpikes = new double[nPx];
        int litCount = 0, rightCount = 0;
        int halfW = width / 2;

        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                int i = y * width + x;
                int o = i * 4;
                if (refData[o + 3] <= 0.5f) continue;
                double refLuma = Luma(refData[o + 0], refData[o + 1], refData[o + 2]);
                if (refLuma <= 1e-4) continue;

                double mean = sumL[i] / nFrames;
                double varPop = Math.Max(0.0, (sumL2[i] / nFrames) - (mean * mean));
                double varUnbiased = (nFrames > 1) ? (varPop * nFrames / (nFrames - 1.0)) : 0.0;
                double std = Math.Sqrt(varUnbiased);
                double spike = maxL[i] / refLuma;
                double diff = mean - refLuma;

                litSumRef += refLuma;
                litSumEst += mean;
                litSumVar += varUnbiased;
                litSumStd += std;
                litSumRelStd += std / refLuma;
                litSumSqErr += diff * diff;
                litSpikes[litCount++] = spike;
                if (spike > res.LitMaxSpikeRatio) res.LitMaxSpikeRatio = spike;

                if (x >= halfW) {
                    rightSumRef += refLuma;
                    rightSumEst += mean;
                    rightSumVar += varUnbiased;
                    rightSumStd += std;
                    rightSumRelStd += std / refLuma;
                    rightSumSqErr += diff * diff;
                    rightSpikes[rightCount++] = spike;
                    if (spike > res.RightMaxSpikeRatio) res.RightMaxSpikeRatio = spike;
                }
            }
        }

        if (litCount > 0) {
            Array.Sort(litSpikes, 0, litCount);
            int p99Idx = Math.Min(litCount - 1, (int)Math.Ceiling(0.99 * litCount) - 1);
            res.LitPixels = litCount;
            res.LitMeanRefLuma = litSumRef / litCount;
            res.LitMeanEstLuma = litSumEst / litCount;
            res.LitMeanRatio = litSumEst / litSumRef;
            res.LitMeanTemporalVar = litSumVar / litCount;
            res.LitMeanTemporalStd = litSumStd / litCount;
            res.LitMeanRelStd = litSumRelStd / litCount;
            res.LitP99SpikeRatio = litSpikes[p99Idx];
            res.LitFrameAvgRmse = Math.Sqrt(litSumSqErr / litCount);
        }
        if (rightCount > 0) {
            Array.Sort(rightSpikes, 0, rightCount);
            int p99Idx = Math.Min(rightCount - 1, (int)Math.Ceiling(0.99 * rightCount) - 1);
            res.RightLitPixels = rightCount;
            res.RightMeanRefLuma = rightSumRef / rightCount;
            res.RightMeanEstLuma = rightSumEst / rightCount;
            res.RightMeanRatio = rightSumEst / rightSumRef;
            res.RightMeanTemporalVar = rightSumVar / rightCount;
            res.RightMeanTemporalStd = rightSumStd / rightCount;
            res.RightMeanRelStd = rightSumRelStd / rightCount;
            res.RightP99SpikeRatio = rightSpikes[p99Idx];
            res.RightFrameAvgRmse = Math.Sqrt(rightSumSqErr / rightCount);
        }

        int po = probeIdx * 4;
        double pRef = Luma(refData[po + 0], refData[po + 1], refData[po + 2]);
        double pMean = sumL[probeIdx] / nFrames;
        double pVarPop = Math.Max(0.0, (sumL2[probeIdx] / nFrames) - (pMean * pMean));
        double pVar = (nFrames > 1) ? (pVarPop * nFrames / (nFrames - 1.0)) : 0.0;
        double pStd = Math.Sqrt(pVar);
        res.ProbeRefLuma = pRef;
        res.ProbeMeanLuma = pMean;
        res.ProbeMeanRatio = (pRef > 1e-9) ? (pMean / pRef) : 0.0;
        res.ProbeTemporalVar = pVar;
        res.ProbeTemporalStd = pStd;
        res.ProbeRelStd = (pRef > 1e-9) ? (pStd / pRef) : 0.0;
        res.ProbeMaxLuma = maxL[probeIdx];
        res.ProbeMaxSpikeRatio = (pRef > 1e-9) ? (maxL[probeIdx] / pRef) : 0.0;

        return res;
    }
}
"@
}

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

function Assert-ZeroCacheAccess {
    param([string]$RunDir, [string]$Label)
    $rows = @(Import-Csv -LiteralPath (Join-Path $RunDir 'frames.csv'))
    $hits = ($rows | Measure-Object -Property vis_cache_hits -Sum).Sum
    $misses = ($rows | Measure-Object -Property vis_cache_misses -Sum).Sum
    $writes = ($rows | Measure-Object -Property vis_cache_writes -Sum).Sum
    if ($hits -ne 0 -or $misses -ne 0 -or $writes -ne 0) {
        throw "${Label}: expected zero visibility cache activity in game-sample3plus1, got hits=$hits misses=$misses writes=$writes"
    }
    $eff = Read-JsonFile (Join-Path $RunDir 'effective-config.json')
    if ($eff.'local_light.vis_cache' -ne $false) {
        throw "${Label}: expected effective-config local_light.vis_cache=false"
    }
    return [pscustomobject]@{
        totalHits   = [long]$hits
        totalMisses = [long]$misses
        totalWrites = [long]$writes
        f0Rays      = [long]$rows[0].local_rays_dispatched
        f0Skipped   = [long]$rows[0].skipped_no_evidence
        fLastRays   = [long]$rows[-1].local_rays_dispatched
        fLastSkipped = [long]$rows[-1].skipped_no_evidence
    }
}

$summary = [ordered]@{
    schema              = 'renderlab.p0-4-sample3plus1-summary/1'
    renderlabExe        = $exe
    outDir              = $root
    argGuardCheck       = $null
    equalSweep          = @()
    front6Fast64f       = @()
    front6FullRes16f    = @()
    allOccluded         = $null
    p01Regression       = $null
}

Write-Host '=== [1/5] CLI Guard Check: reject max_rays != 4 under game-sample3plus1 ==='
$guardScene = Join-Path $scenesDir 'guard-equal-5L'
$guardOut = Join-Path $runsDir 'guard-invalid-max-rays'
Invoke-RenderLab @('generate-fixture', '--preset', 'local-light-diag', '--scenario', 'equal', '--lights', '5', '--frames', '2', '--out', $guardScene)
& $exe replay --scene $guardScene --require-renderer hybrid --local-light-mode game-sample3plus1 --set local_light.max_rays=2 --out $guardOut | Out-Host
$guardExit = $LASTEXITCODE
if ($guardExit -ne 2) {
    throw "Expected exit code 2 for game-sample3plus1 with local_light.max_rays=2, got $guardExit"
}
$summary.argGuardCheck = [ordered]@{
    command  = 'game-sample3plus1 + local_light.max_rays=2'
    exitCode = $guardExit
    status   = 'PASS'
}
Write-Host "  Guard check PASS (exitCode=$guardExit)"

Write-Host '=== [2/5] equal-1 / 4 / 5 / 6 / 7 / 8 (1280x720, F0 Cold & F14 Steady): game vs game-sample3plus1 vs reference ==='
$equalCounts = @(1, 4, 5, 6, 7, 8)
foreach ($n in $equalCounts) {
    $scene = Join-Path $scenesDir "equal-${n}L"
    $refOut = Join-Path $runsDir "equal-${n}L-ref"
    $gameOut = Join-Path $runsDir "equal-${n}L-game"
    $sampOut = Join-Path $runsDir "equal-${n}L-sample3plus1"

    Invoke-RenderLab @('generate-fixture', '--preset', 'local-light-diag', '--scenario', 'equal', '--lights', "$n", '--frames', '16', '--out', $scene)
    Invoke-RenderLab @('replay', '--scene', $scene, '--require-renderer', 'hybrid', '--local-light-mode', 'reference',
                       '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--dump-frames', '0,14', '--out', $refOut)
    Invoke-RenderLab @('replay', '--scene', $scene, '--require-renderer', 'hybrid', '--local-light-mode', 'game',
                       '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--dump-frames', '0,14', '--out', $gameOut)
    Invoke-RenderLab @('replay', '--scene', $scene, '--require-renderer', 'hybrid', '--local-light-mode', 'game-sample3plus1',
                       '--set', 'local_light.sample_alpha=0.25', '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--dump-frames', '0,14', '--out', $sampOut)

    $cacheCheck = Assert-ZeroCacheAccess $sampOut "equal-${n}L-sample3plus1"

    $cmpGame0 = Join-Path $cmpDir "equal-${n}L-game-f0"
    $cmpGame14 = Join-Path $cmpDir "equal-${n}L-game-f14"
    $cmpSamp0 = Join-Path $cmpDir "equal-${n}L-sample-f0"
    $cmpSamp14 = Join-Path $cmpDir "equal-${n}L-sample-f14"
    Invoke-RenderLab @('compare', '--reference', (Join-Path $refOut 'frame_0000'), '--candidate', (Join-Path $gameOut 'frame_0000'), '--expect-same-geometry', '--profile', 'inspect', '--out', $cmpGame0)
    Invoke-RenderLab @('compare', '--reference', (Join-Path $refOut 'frame_0014'), '--candidate', (Join-Path $gameOut 'frame_0014'), '--expect-same-geometry', '--profile', 'inspect', '--out', $cmpGame14)
    Invoke-RenderLab @('compare', '--reference', (Join-Path $refOut 'frame_0000'), '--candidate', (Join-Path $sampOut 'frame_0000'), '--expect-same-geometry', '--profile', 'inspect', '--out', $cmpSamp0)
    Invoke-RenderLab @('compare', '--reference', (Join-Path $refOut 'frame_0014'), '--candidate', (Join-Path $sampOut 'frame_0014'), '--expect-same-geometry', '--profile', 'inspect', '--out', $cmpSamp14)

    $mg0 = Read-JsonFile (Join-Path $cmpGame0 'metrics.json')
    $mg14 = Read-JsonFile (Join-Path $cmpGame14 'metrics.json')
    $ms0 = Read-JsonFile (Join-Path $cmpSamp0 'metrics.json')
    $ms14 = Read-JsonFile (Join-Path $cmpSamp14 'metrics.json')

    $refDiag0 = Read-JsonFile (Join-Path $refOut 'frame_0000\probe-diagnostics.json')
    $gameDiag0 = Read-JsonFile (Join-Path $gameOut 'frame_0000\probe-diagnostics.json')
    $gameDiag14 = Read-JsonFile (Join-Path $gameOut 'frame_0014\probe-diagnostics.json')
    $sampDiag0 = Read-JsonFile (Join-Path $sampOut 'frame_0000\probe-diagnostics.json')
    $sampDiag14 = Read-JsonFile (Join-Path $sampOut 'frame_0014\probe-diagnostics.json')

    $refLin0 = Read-JsonFile (Join-Path $refOut 'frame_0000\local-direct-linear.json')
    $gameLin0 = Read-JsonFile (Join-Path $gameOut 'frame_0000\local-direct-linear.json')
    $gameLin14 = Read-JsonFile (Join-Path $gameOut 'frame_0014\local-direct-linear.json')
    $sampLin0 = Read-JsonFile (Join-Path $sampOut 'frame_0000\local-direct-linear.json')
    $sampLin14 = Read-JsonFile (Join-Path $sampOut 'frame_0014\local-direct-linear.json')

    $refTime = Get-GpuP50Ms $refOut
    $gameTime = Get-GpuP50Ms $gameOut
    $sampTime = Get-GpuP50Ms $sampOut
    $gameCsv = @(Import-Csv -LiteralPath (Join-Path $gameOut 'frames.csv'))

    # Validate probe metadata for sample3plus1
    if ($sampDiag0.pipelineFeatures.sample3Plus1 -ne $true -or [Math]::Abs([double]$sampDiag0.pipelineFeatures.sampleUniformAlpha - 0.25) -gt 1e-6) {
        throw "equal-${n}L: unexpected sample3Plus1 pipelineFeatures in probe-diagnostics.json"
    }
    if ($n -le 4) {
        if ([double]$ms0.localDirectLinear.meanAbsError -gt 1e-5 -or [double]$ms14.localDirectLinear.meanAbsError -gt 1e-5) {
            throw "equal-${n}L: expected exact match for N <= 4 in sample3plus1, got f0 MAE=$($ms0.localDirectLinear.meanAbsError) f14 MAE=$($ms14.localDirectLinear.meanAbsError)"
        }
    } else {
        $sampledTailLights = @($sampDiag0.lights | Where-Object { $_.sampledTail -eq $true })
        $notSampledTailLights = @($sampDiag0.lights | Where-Object { $_.skipReason -eq 'not_sampled_tail' })
        if ($sampledTailLights.Count -ne 1 -or $notSampledTailLights.Count -ne ($n - 4)) {
            throw "equal-${n}L: expected 1 sampledTail and $($n - 4) not_sampled_tail, got $($sampledTailLights.Count) and $($notSampledTailLights.Count)"
        }
        # Spatial mean across 1280x720 = 921,600 pixels must be unbiased (~100% of ref mean luma) on BOTH F0 and F14!
        $meanRatioF0 = [double]$sampLin0.meanLuma / [double]$refLin0.meanLuma
        $meanRatioF14 = [double]$sampLin14.meanLuma / [double]$refLin0.meanLuma
        if ([Math]::Abs($meanRatioF0 - 1.0) -gt 0.01 -or [Math]::Abs($meanRatioF14 - 1.0) -gt 0.01) {
            throw "equal-${n}L: sample3plus1 frame spatial mean ratio biased! F0=$meanRatioF0 F14=$meanRatioF14"
        }
    }

    $refProbeLuma = [double]$refDiag0.probePixel.gpuLocalDirectLinearLuma
    $row = [ordered]@{
        lights                    = $n
        refProbeLuma              = $refProbeLuma
        refMeanLuma               = [double]$refLin0.meanLuma
        gameColdProbeRatio        = [double]$gameDiag0.probePixel.gpuLocalDirectLinearLuma / $refProbeLuma
        gameSteadyProbeRatio      = [double]$gameDiag14.probePixel.gpuLocalDirectLinearLuma / $refProbeLuma
        gameColdMeanRatio         = [double]$gameLin0.meanLuma / [double]$refLin0.meanLuma
        gameSteadyMeanRatio       = [double]$gameLin14.meanLuma / [double]$refLin0.meanLuma
        gameColdLinearMae         = [double]$mg0.localDirectLinear.meanAbsError
        gameSteadyLinearMae       = [double]$mg14.localDirectLinear.meanAbsError
        gameColdRelLumaErr        = [double]$mg0.localDirectLinear.relativeLumaError
        gameSteadyRelLumaErr      = [double]$mg14.localDirectLinear.relativeLumaError
        gameColdSignedBias        = [double]$mg0.localDirectLinear.signedLumaBiasRatio
        gameSteadySignedBias      = [double]$mg14.localDirectLinear.signedLumaBiasRatio
        gameF14Rays               = [long]$gameCsv[14].local_rays_dispatched
        gameF14CacheHits          = [long]$gameCsv[14].vis_cache_hits
        gameF14CacheWrites        = [long]$gameCsv[14].vis_cache_writes
        sampleColdProbeRatio      = [double]$sampDiag0.probePixel.gpuLocalDirectLinearLuma / $refProbeLuma
        sampleSteadyProbeRatio    = [double]$sampDiag14.probePixel.gpuLocalDirectLinearLuma / $refProbeLuma
        sampleColdMeanRatio       = [double]$sampLin0.meanLuma / [double]$refLin0.meanLuma
        sampleSteadyMeanRatio     = [double]$sampLin14.meanLuma / [double]$refLin0.meanLuma
        sampleColdLinearMae       = [double]$ms0.localDirectLinear.meanAbsError
        sampleSteadyLinearMae     = [double]$ms14.localDirectLinear.meanAbsError
        sampleColdLinearRmse      = [double]$ms0.localDirectLinear.rmse
        sampleSteadyLinearRmse    = [double]$ms14.localDirectLinear.rmse
        sampleColdRelLumaErr      = [double]$ms0.localDirectLinear.relativeLumaError
        sampleSteadyRelLumaErr    = [double]$ms14.localDirectLinear.relativeLumaError
        sampleColdSignedBias      = [double]$ms0.localDirectLinear.signedLumaBiasRatio
        sampleSteadySignedBias    = [double]$ms14.localDirectLinear.signedLumaBiasRatio
        sampleF0Rays              = $cacheCheck.f0Rays
        sampleF14Rays             = $cacheCheck.fLastRays
        sampleF14Skipped          = $cacheCheck.fLastSkipped
        sampleCacheHitsTotal      = $cacheCheck.totalHits
        sampleCacheWritesTotal    = $cacheCheck.totalWrites
        refLightingP50Ms          = $refTime.lightingP50Ms
        gameLightingP50Ms         = $gameTime.lightingP50Ms
        sampleLightingP50Ms       = $sampTime.lightingP50Ms
        gameTotalP50Ms            = $gameTime.totalP50Ms
        sampleTotalP50Ms          = $sampTime.totalP50Ms
    }
    $summary.equalSweep += $row
    Write-Host ("  equal-{0}L: game(F0={1:P1},F14={2:P1}, {3:N3}ms) | sample3+1(F0={4:P2},F14={5:P2}, MAE14={6:N4}, {7:N3}ms, cacheH/W=0/0)" -f `
        $n, $row.gameColdMeanRatio, $row.gameSteadyMeanRatio, $row.gameLightingP50Ms, `
        $row.sampleColdMeanRatio, $row.sampleSteadyMeanRatio, $row.sampleSteadyLinearMae, $row.sampleLightingP50Ms)
}

Write-Host '=== [3/5] front6-occluded Multi-Frame Unbiasedness, Variance & Spike Analysis (No Temporal History) ==='
$f6Scene64 = Join-Path $scenesDir 'front6-occluded-64f'
Invoke-RenderLab @('generate-fixture', '--preset', 'local-light-diag', '--scenario', 'front6-occluded', '--frames', '64', '--out', $f6Scene64)

$dump64 = (0..63) -join ','
$f6Ref320 = Join-Path $runsDir 'front6-320x180-ref'
Invoke-RenderLab @('replay', '--scene', $f6Scene64, '--width', '320', '--height', '180', '--frames', '0:0', '--dump-frames', '0',
                   '--require-renderer', 'hybrid', '--local-light-mode', 'reference',
                   '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--out', $f6Ref320)

# Game control at 320x180 (64 frames)
$f6Game320 = Join-Path $runsDir 'front6-320x180-game'
Invoke-RenderLab @('replay', '--scene', $f6Scene64, '--width', '320', '--height', '180', '--frames', '0:63', '--dump-frames', $dump64,
                   '--require-renderer', 'hybrid', '--local-light-mode', 'game',
                   '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--out', $f6Game320)

$refBin320 = Join-Path $f6Ref320 'frame_0000\local-direct-linear.bin'
$gameBins320 = @(0..63 | ForEach-Object { Join-Path $f6Game320 ('frame_{0:D4}\local-direct-linear.bin' -f $_) })
$gameStats320 = [HybridLinearStatsHelper]::ComputeMultiFrameStats($refBin320, $gameBins320, 320, 180, 160, 90)
$gameTime320 = Get-GpuP50Ms $f6Game320
$summary.front6Fast64f += [ordered]@{
    mode                     = 'game'
    alpha                    = $null
    resolution               = '320x180'
    frames                   = 64
    rightLitPixels           = $gameStats320.RightLitPixels
    rightMeanRatio           = $gameStats320.RightMeanRatio
    rightMeanTemporalVar     = $gameStats320.RightMeanTemporalVar
    rightMeanTemporalStd     = $gameStats320.RightMeanTemporalStd
    rightMeanRelStd          = $gameStats320.RightMeanRelStd
    rightMaxSpikeRatio       = $gameStats320.RightMaxSpikeRatio
    rightP99SpikeRatio       = $gameStats320.RightP99SpikeRatio
    litMeanRatio             = $gameStats320.LitMeanRatio
    litMeanTemporalStd       = $gameStats320.LitMeanTemporalStd
    litMaxSpikeRatio         = $gameStats320.LitMaxSpikeRatio
    probeRefLuma             = $gameStats320.ProbeRefLuma
    probeMeanRatio           = $gameStats320.ProbeMeanRatio
    probeTemporalStd         = $gameStats320.ProbeTemporalStd
    probeRelStd              = $gameStats320.ProbeRelStd
    probeMaxSpikeRatio       = $gameStats320.ProbeMaxSpikeRatio
    probeNonZeroFrames       = $gameStats320.ProbeNonZeroFrames
    occludedWallLightsLeakFrames = 0
    lightingP50Ms            = $gameTime320.lightingP50Ms
}
Write-Host ("  [320x180 x 64f] game: rightMean/ref={0:P2} probeMean/ref={1:P2} probeNonZero={2}/64" -f `
    $gameStats320.RightMeanRatio, $gameStats320.ProbeMeanRatio, $gameStats320.ProbeNonZeroFrames)

$alphas = @('0.0', '0.25', '1.0')
foreach ($alphaStr in $alphas) {
    $tag = $alphaStr.Replace('.', 'p')
    $out320 = Join-Path $runsDir "front6-320x180-sample-a${tag}"
    Invoke-RenderLab @('replay', '--scene', $f6Scene64, '--width', '320', '--height', '180', '--frames', '0:63', '--dump-frames', $dump64,
                       '--require-renderer', 'hybrid', '--local-light-mode', 'game-sample3plus1',
                       '--set', "local_light.sample_alpha=$alphaStr", '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--out', $out320)
    $null = Assert-ZeroCacheAccess $out320 "front6-320x180-a${tag}"

    # Verify wall-occluded lights id=2001..2006 have strictly 0 contribution across ALL 64 frames at probe pixel!
    $wallLeakFrames = 0
    $probeLight7Prob = 0.0
    for ($fi = 0; $fi -lt 64; ++$fi) {
        $pd = Read-JsonFile (Join-Path $out320 ('frame_{0:D4}\probe-diagnostics.json' -f $fi))
        foreach ($lt in $pd.lights) {
            if ([long]$lt.stableId -ge 2001 -and [long]$lt.stableId -le 2006) {
                $mx = [Math]::Max([double]$lt.contributedRgb[0], [Math]::Max([double]$lt.contributedRgb[1], [double]$lt.contributedRgb[2]))
                if ($mx -gt 0.0) { $wallLeakFrames++ }
            } elseif ([long]$lt.stableId -eq 2007) {
                $probeLight7Prob = [double]$lt.proposalProb
            }
        }
    }
    if ($wallLeakFrames -ne 0) {
        throw "front6-occluded alpha=${alphaStr}: occluded lights 2001..2006 leaked on $wallLeakFrames frames!"
    }

    $candBins = @(0..63 | ForEach-Object { Join-Path $out320 ('frame_{0:D4}\local-direct-linear.bin' -f $_) })
    $st = [HybridLinearStatsHelper]::ComputeMultiFrameStats($refBin320, $candBins, 320, 180, 160, 90)
    $tm = Get-GpuP50Ms $out320

    # Region-wide 64-frame mean across right-half counterexample region MUST be unbiased (~100% of ref)
    if ([Math]::Abs($st.RightMeanRatio - 1.0) -gt 0.025) {
        throw "front6-occluded alpha=${alphaStr}: right-region mean ratio biased ($($st.RightMeanRatio))"
    }
    if ($st.DarkLeakPixels -ne 0 -or $st.DarkMaxRgb -gt 0.0) {
        throw "front6-occluded alpha=${alphaStr}: dark pixel leak detected ($($st.DarkLeakPixels), maxRgb=$($st.DarkMaxRgb))"
    }

    $summary.front6Fast64f += [ordered]@{
        mode                         = 'game-sample3plus1'
        alpha                        = [double]$alphaStr
        resolution                   = '320x180'
        frames                       = 64
        probeLight7ProposalProb      = $probeLight7Prob
        theoreticalProbeSpike        = if ($probeLight7Prob -gt 1e-9) { 1.0 / $probeLight7Prob } else { 0.0 }
        rightLitPixels               = $st.RightLitPixels
        rightMeanRatio               = $st.RightMeanRatio
        rightMeanTemporalVar         = $st.RightMeanTemporalVar
        rightMeanTemporalStd         = $st.RightMeanTemporalStd
        rightMeanRelStd              = $st.RightMeanRelStd
        rightMaxSpikeRatio           = $st.RightMaxSpikeRatio
        rightP99SpikeRatio           = $st.RightP99SpikeRatio
        rightFrameAvgRmse            = $st.RightFrameAvgRmse
        litMeanRatio                 = $st.LitMeanRatio
        litMeanTemporalVar           = $st.LitMeanTemporalVar
        litMeanTemporalStd           = $st.LitMeanTemporalStd
        litMeanRelStd                = $st.LitMeanRelStd
        litMaxSpikeRatio             = $st.LitMaxSpikeRatio
        litP99SpikeRatio             = $st.LitP99SpikeRatio
        probeRefLuma                 = $st.ProbeRefLuma
        probeMeanRatio               = $st.ProbeMeanRatio
        probeTemporalVar             = $st.ProbeTemporalVar
        probeTemporalStd             = $st.ProbeTemporalStd
        probeRelStd                  = $st.ProbeRelStd
        probeMaxSpikeRatio           = $st.ProbeMaxSpikeRatio
        probeNonZeroFrames           = $st.ProbeNonZeroFrames
        occludedWallLightsLeakFrames = $wallLeakFrames
        lightingP50Ms                = $tm.lightingP50Ms
    }
    Write-Host ("  [320x180 x 64f] sample3+1 alpha={0}: rightMean/ref={1:P2} relStd={2:N3} maxSpike={3:N2}x | probe(p7={4:N4}, mean/ref={5:P1}, spike={6:N2}x, hit={7}/64, wallLeak=0)" -f `
        $alphaStr, $st.RightMeanRatio, $st.RightMeanRelStd, $st.RightMaxSpikeRatio, $probeLight7Prob, $st.ProbeMeanRatio, $st.ProbeMaxSpikeRatio, $st.ProbeNonZeroFrames)
}

# Full-res 1280x720 16-frame control on front6-occluded (game vs sample3plus1 alpha=0.25 vs reference)
Write-Host '=== [3b/5] front6-occluded Full-Res 1280x720 x 16f Control ==='
$dump16 = (0..15) -join ','
$f6Ref720 = Join-Path $runsDir 'front6-1280x720-ref'
$f6Game720 = Join-Path $runsDir 'front6-1280x720-game'
$f6Samp720 = Join-Path $runsDir 'front6-1280x720-sample-a0p25'
Invoke-RenderLab @('replay', '--scene', $f6Scene64, '--frames', '0:0', '--dump-frames', '0',
                   '--require-renderer', 'hybrid', '--local-light-mode', 'reference',
                   '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--out', $f6Ref720)
Invoke-RenderLab @('replay', '--scene', $f6Scene64, '--frames', '0:15', '--dump-frames', $dump16,
                   '--require-renderer', 'hybrid', '--local-light-mode', 'game',
                   '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--out', $f6Game720)
Invoke-RenderLab @('replay', '--scene', $f6Scene64, '--frames', '0:15', '--dump-frames', $dump16,
                   '--require-renderer', 'hybrid', '--local-light-mode', 'game-sample3plus1',
                   '--set', 'local_light.sample_alpha=0.25', '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--out', $f6Samp720)
$null = Assert-ZeroCacheAccess $f6Samp720 'front6-1280x720-sample-a0p25'

$refBin720 = Join-Path $f6Ref720 'frame_0000\local-direct-linear.bin'
foreach ($entry in @(
    @{ mode = 'game'; alpha = $null; dir = $f6Game720 },
    @{ mode = 'game-sample3plus1'; alpha = 0.25; dir = $f6Samp720 }
)) {
    $bins = @(0..15 | ForEach-Object { Join-Path $entry.dir ('frame_{0:D4}\local-direct-linear.bin' -f $_) })
    $st = [HybridLinearStatsHelper]::ComputeMultiFrameStats($refBin720, $bins, 1280, 720, 640, 360)
    $tm = Get-GpuP50Ms $entry.dir
    $summary.front6FullRes16f += [ordered]@{
        mode                 = $entry.mode
        alpha                = $entry.alpha
        resolution           = '1280x720'
        frames               = 16
        rightLitPixels       = $st.RightLitPixels
        rightMeanRatio       = $st.RightMeanRatio
        rightMeanTemporalVar = $st.RightMeanTemporalVar
        rightMeanTemporalStd = $st.RightMeanTemporalStd
        rightMeanRelStd      = $st.RightMeanRelStd
        rightMaxSpikeRatio   = $st.RightMaxSpikeRatio
        rightP99SpikeRatio   = $st.RightP99SpikeRatio
        litMeanRatio         = $st.LitMeanRatio
        litMeanRelStd        = $st.LitMeanRelStd
        litMaxSpikeRatio     = $st.LitMaxSpikeRatio
        probeMeanRatio       = $st.ProbeMeanRatio
        probeMaxSpikeRatio   = $st.ProbeMaxSpikeRatio
        probeNonZeroFrames   = $st.ProbeNonZeroFrames
        lightingP50Ms        = $tm.lightingP50Ms
        totalP50Ms           = $tm.totalP50Ms
    }
    Write-Host ("  [1280x720 x 16f] {0}: rightMean/ref={1:P2} relStd={2:N3} maxSpike={3:N2}x lightingP50={4:N3}ms" -f `
        $entry.mode, $st.RightMeanRatio, $st.RightMeanRelStd, $st.RightMaxSpikeRatio, $tm.lightingP50Ms)
}

Write-Host '=== [4/5] all-occluded (8 bright lights behind 1-block solid wall, 1280x720 x 16f): Zero Leak Verification ==='
$allOccScene = Join-Path $scenesDir 'all-occluded-8L'
$allOccRef = Join-Path $runsDir 'all-occluded-ref'
$allOccSamp = Join-Path $runsDir 'all-occluded-sample3plus1'
$allOccCmp = Join-Path $cmpDir 'all-occluded-f14'
Invoke-RenderLab @('generate-fixture', '--preset', 'local-light-diag', '--scenario', 'all-occluded', '--lights', '8', '--frames', '16', '--out', $allOccScene)
Invoke-RenderLab @('replay', '--scene', $allOccScene, '--frames', '0:15', '--dump-frames', '0,14',
                   '--require-renderer', 'hybrid', '--local-light-mode', 'reference',
                   '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--out', $allOccRef)
Invoke-RenderLab @('replay', '--scene', $allOccScene, '--frames', '0:15', '--dump-frames', $dump16,
                   '--require-renderer', 'hybrid', '--local-light-mode', 'game-sample3plus1',
                   '--set', 'local_light.sample_alpha=0.25', '--set', 'ambient.scale=0', '--set', 'debug.view=off', '--out', $allOccSamp)
$occCache = Assert-ZeroCacheAccess $allOccSamp 'all-occluded-sample3plus1'

$maxRgbAllFrames = 0.0
$probeCandCountMin = 999
$probeTracedMin = 999
$probeSampledTailFrames = 0
for ($fi = 0; $fi -lt 16; ++$fi) {
    $lin = Read-JsonFile (Join-Path $allOccSamp ('frame_{0:D4}\local-direct-linear.json' -f $fi))
    $mRgb = [double]$lin.maxRgb
    if ($mRgb -gt $maxRgbAllFrames) { $maxRgbAllFrames = $mRgb }
    if ($mRgb -gt 0.0) {
        throw "all-occluded frame ${fi}: light leak detected! maxRgb=$mRgb"
    }
    $pd = Read-JsonFile (Join-Path $allOccSamp ('frame_{0:D4}\probe-diagnostics.json' -f $fi))
    $cc = [int]$pd.probePixel.selection.candCount
    $tr = [int]$pd.summary.lightsRayTraced
    if ($cc -lt $probeCandCountMin) { $probeCandCountMin = $cc }
    if ($tr -lt $probeTracedMin) { $probeTracedMin = $tr }
    $stCount = @($pd.lights | Where-Object { $_.sampledTail -eq $true }).Count
    if ($stCount -eq 1) { $probeSampledTailFrames++ }
}
if ($probeCandCountMin -ne 8 -or $probeTracedMin -ne 4 -or $probeSampledTailFrames -ne 16) {
    throw "all-occluded failed to exercise 3+1 path on all 16 frames: minCand=$probeCandCountMin minTraced=$probeTracedMin sampledTailFrames=$probeSampledTailFrames"
}

Invoke-RenderLab @('compare', '--reference', (Join-Path $allOccRef 'frame_0014'), '--candidate', (Join-Path $allOccSamp 'frame_0014'),
                   '--expect-same-geometry', '--profile', 'inspect', '--out', $allOccCmp)
$occCmpM = Read-JsonFile (Join-Path $allOccCmp 'metrics.json')
if ([long]$occCmpM.localDirectLinear.leakPixels -ne 0 -or [double]$occCmpM.localDirectLinear.maxAbsError -gt 0.0) {
    throw "all-occluded compare failed: leakPixels=$($occCmpM.localDirectLinear.leakPixels) maxAbsError=$($occCmpM.localDirectLinear.maxAbsError)"
}
$occTime = Get-GpuP50Ms $allOccSamp
$summary.allOccluded = [ordered]@{
    lights                = 8
    frames                = 16
    maxRgbAcross16Frames  = $maxRgbAllFrames
    compareLeakPixels     = [long]$occCmpM.localDirectLinear.leakPixels
    compareMaxAbsError    = [double]$occCmpM.localDirectLinear.maxAbsError
    probeCandCountMin     = $probeCandCountMin
    probeRayTracedMin     = $probeTracedMin
    probeSampledTailFrames = $probeSampledTailFrames
    visCacheHitsTotal     = $occCache.totalHits
    visCacheWritesTotal   = $occCache.totalWrites
    lightingP50Ms         = $occTime.lightingP50Ms
    status                = 'PASS'
}
Write-Host ("  all-occluded (8L x 16f): maxRgb={0:N6} leakPixels={1} candCount={2} traced={3} sampledTailFrames={4}/16" -f `
    $maxRgbAllFrames, $occCmpM.localDirectLinear.leakPixels, $probeCandCountMin, $probeTracedMin, $probeSampledTailFrames)

if (-not $SkipLegacyRegression) {
    Write-Host '=== [5/5] Full P0-1 + Visibility Cache Regression Protection (Test-FullLightReference.ps1) ==='
    $p01Script = Join-Path $PSScriptRoot 'Test-FullLightReference.ps1'
    $p01Out = Join-Path $root 'p0-1-regression'
    $pwshExe = Get-Command pwsh -ErrorAction SilentlyContinue
    if ($pwshExe) {
        & $pwshExe.Source -NoProfile -File $p01Script -RenderLab $exe -OutDir $p01Out | Out-Host
    } else {
        & $p01Script -RenderLab $exe -OutDir $p01Out
    }
    if ($LASTEXITCODE -ne 0) {
        throw "Regression Test-FullLightReference.ps1 failed with exit $LASTEXITCODE"
    }
    $summary.p01Regression = [ordered]@{
        status = 'PASS'
        outDir = $p01Out
    }
}

$summaryPath = Join-Path $root 'p0-4-summary.json'
$summary | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $summaryPath -Encoding UTF8
Write-Host "PASS - All P0-4 3+1 positive-probability tail sampling A/B checks succeeded. Summary: $summaryPath"
