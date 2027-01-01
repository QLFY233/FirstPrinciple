#Requires -Version 7.2
# Use complete readback intervals within each recording. An isolated snapshot
# describes the sampled probes, but cannot estimate a per-frame reset rate.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Directory)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$dir = (Resolve-Path -LiteralPath $Directory).Path
$logs = @(Get-ChildItem -LiteralPath $dir -Filter '*-stdout.log' -File)
if (!$logs.Count) { throw 'Expected a local benchmark recording.' }
$causes = 'geometry','generation','lightChange','camera','sky','settings','localOnly'
$suffix = ($causes | ForEach-Object { " $_=(\d+)" }) -join ''
$pattern = '(?m)^\[HybridDDGI\] traced=(\d+) relocated=(\d+) disabled=(\d+) reused=(\d+)(?: environmentReused=(\d+))? samples=(\d+) resets=(\d+)' +
    "(?:$suffix)?\r?$"
$results = @(foreach ($file in $logs) {
    $log = Get-Content -Raw -LiteralPath $file.FullName
    if ($log -notmatch '\[HybridDDGI\] enabled=1 requested=1 ready=1') { throw "DDGI not active in $($file.Name)" }
    $markers = [regex]::Matches($log,'\[dev\] bench (\w+) (start|stop) ([^\r\n]+)')
    if (!$markers.Count -or $markers.Count % 2) { throw "Incomplete bench markers in $($file.Name)" }
    for ($i = 0; $i -lt $markers.Count; $i += 2) {
        $start = $markers[$i]
        $end = $markers[$i+1]
        $label = $start.Groups[1].Value
        if ($end.Groups[1].Value -ne $label -or $start.Groups[2].Value -ne 'start' -or $end.Groups[2].Value -ne 'stop') {
            throw "Mismatched bench markers for $label"
        }
        foreach ($marker in $start,$end) {
            if ($marker.Value -notmatch 'renderer=hybrid requested_renderer=hybrid fallback=none fg=1x fg_active=false fg_backend=none') {
                throw "Unexpected renderer or frame generation for $label"
            }
        }
        $body = $log.Substring($start.Index,$end.Index-$start.Index)
        if ($body -match '\[HybridDDGI\] enabled=|renderer strict check failed') { throw "Unstable renderer in $label" }
        $samples = [regex]::Matches($body,$pattern)
        if ($samples.Count -ne [regex]::Matches($body,'(?m)^\[HybridDDGI\] traced=').Count) {
            throw "Unrecognized DDGI readback in $label"
        }
        $hasCauses = $samples.Count -gt 0 -and $samples[0].Groups[8].Success
        $totals = [long[]]::new($causes.Count)
        $traced = $reused = $sky = $intervalFrames = $intervalResets = 0
        $hasSky = $false
        foreach ($s in $samples) {
            if ($hasCauses -ne $s.Groups[8].Success) { throw "Mixed reset counter versions in $label" }
            $n = [int]$s.Groups[1].Value
            $full = [int]$s.Groups[4].Value
            $hasSky = $s.Groups[5].Success
            $environment = if ($hasSky) { [int]$s.Groups[5].Value } else { $full }
            if ($n + [int]$s.Groups[3].Value -ne 2048 -or [int]$s.Groups[2].Value -gt $n -or
                $full -gt $environment -or $environment -gt $n) { throw "Invalid probe counts in $label" }
            $sampleIndex = [long]$s.Groups[6].Value
            $resets = [long]$s.Groups[7].Value
            if ($resets -gt $sampleIndex) { throw "Invalid cumulative resets in $label" }
            if ($s.Index -ne $samples[0].Index) {
                $elapsed = $sampleIndex - $previousIndex
                $delta = $resets - $previousResets
                if ($elapsed -le 0 -or $delta -lt 0 -or $delta -gt $elapsed) { throw "Discontinuous counts in $label" }
                $intervalFrames += $elapsed
                $intervalResets += $delta
                if ($hasCauses) {
                    $accounted = 0
                    for ($k = 0; $k -lt $causes.Count; ++$k) {
                        $increment = [long]$s.Groups[8+$k].Value - [long]$previous.Groups[8+$k].Value
                        $local = $causes[$k] -eq 'localOnly'
                        $limit = if ($local) { $elapsed - $delta } else { $delta }
                        if ($increment -lt 0 -or $increment -gt $limit) { throw "Invalid $($causes[$k]) delta in $label" }
                        $totals[$k] += $increment
                        if (!$local) { $accounted += $increment }
                    }
                    if ($accounted -lt $delta) { throw "Unexplained environment resets in $label" }
                }
            }
            $previous = $s
            $previousIndex = $sampleIndex
            $previousResets = $resets
            $traced += $n
            $reused += $full
            $sky += $environment
        }
        $row = [ordered]@{
            Label=$label; Snapshots=$samples.Count; IntervalFrames=$intervalFrames
            Resets=$(if ($intervalFrames) { $intervalResets })
            ResetPct=$(if ($intervalFrames) { [Math]::Round(100*$intervalResets/$intervalFrames,3) })
            FullReusePct=$(if ($traced) { [Math]::Round(100*$reused/$traced,3) })
            EnvironmentReusePct=$(if ($traced -and $hasSky) { [Math]::Round(100*$sky/$traced,3) })
        }
        for ($k = 0; $k -lt $causes.Count; ++$k) {
            $row[$causes[$k]] = if ($hasCauses -and $intervalFrames) { $totals[$k] }
        }
        [pscustomobject]$row
    }
})
if (!($results | Where-Object Snapshots -gt 0)) { throw 'No readback samples fall inside the measured windows.' }
$results | Export-Csv -LiteralPath "$dir/ddgi-history.csv"
$results
