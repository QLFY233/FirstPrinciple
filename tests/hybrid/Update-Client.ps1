#Requires -Version 7.2
# Deploy only an accepted Fabric build from an isolated game test.
param(
    [Parameter(Mandatory)][long]$RunId,
    [string]$TestGame = "$PSScriptRoot/../../results/m5-perf/versions/26.4.1-Fabric_0.20.1"
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$root = 'E:\FirstPrinciple_MC'
$game = "$root\versions\26.4.1-Fabric_0.20.1"
$info = @(Get-ChildItem "$PSScriptRoot/../../downloads/$RunId" -Recurse -Filter build-info.json)
if ($info.Count -ne 1) { throw 'Expected one build manifest' }
$m = Get-Content -Raw -LiteralPath $info[0].FullName | ConvertFrom-Json
$repo = 'QLFY233/FirstPrinciple'
$run = gh run view $RunId -R $repo --json headBranch,headSha,conclusion,url,workflowDatabaseId | ConvertFrom-Json
if ($LASTEXITCODE -or $run.headBranch -cne 'hybrid/dev' -or $run.conclusion -ne 'success' -or
    $run.headSha -cne $m.GITHUB_SHA -or $m.GITHUB_REPOSITORY -cne $repo -or
    $m.GITHUB_RUN_ID -ne "$RunId" -or $m.target -ne 'windows-x64-fabric' -or
    $m.artifact -cne 'radiante-fabric-1.4.0+26.4.1.jar') { throw 'Unexpected Fabric build' }
$workflow = gh api "repos/$repo/actions/workflows/$($run.workflowDatabaseId)" --jq .path
if ($LASTEXITCODE -or $workflow -cne '.github/workflows/hybrid-windows.yml') { throw 'Wrong workflow' }
$files = [ordered]@{ "mods\$($m.artifact)"=$m.jar_sha256; 'radiante\prismrt.dll'=$m.dll_sha256 }
function Assert-ClientPath {
    foreach ($path in $root,"$root\versions",$game,"$root\artifacts","$game\mods","$game\radiante") {
        if ((Get-Item -LiteralPath $path).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Linked path: $path" }
    }
    foreach ($key in $files.Keys) {
        if ((Get-Item -LiteralPath "$game\$key").Attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Linked file: $key" }
    }
}
function Get-ClientHash($path) { (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash }
Assert-ClientPath
$old = @{}
foreach ($key in $files.Keys) {
    if ((Get-ClientHash "$TestGame\$key") -ne $files[$key]) { throw "Unverified test file: $key" }
    $old[$key] = Get-ClientHash "$game\$key"
}
if (!($files.Keys | Where-Object { $old[$_] -ne $files[$_] })) { Write-Host "Already installed: $RunId"; return }
$dir = "$root\artifacts\client-$RunId-$(Get-Date -Format yyyyMMdd-HHmmss-fff)"
New-Item -ItemType Directory -Path $dir | Out-Null
Copy-Item -LiteralPath $info[0].FullName -Destination $dir
foreach ($key in $files.Keys) {
    $name = Split-Path $key -Leaf
    Copy-Item -LiteralPath "$game\$key" -Destination "$dir\old-$name"
    Copy-Item -LiteralPath "$TestGame\$key" -Destination "$dir\new-$name"
    if ((Get-ClientHash "$dir\old-$name") -ne $old[$key] -or
        (Get-ClientHash "$dir\new-$name") -ne $files[$key]) { throw "Staging failed: $key" }
}
Write-Host "Backup: $dir"
while ($true) {
    $busy = @(Get-Process -Name java,javaw -ErrorAction SilentlyContinue | Where-Object {
        $_.CommandLine -like "*$root*" -or ($_.Modules | Where-Object FileName -eq "$game\radiante\prismrt.dll")
    })
    if (!$busy.Count) { break }
    Write-Host "Waiting for game exit: $($busy.Id)"
    $busy | Wait-Process -ErrorAction SilentlyContinue
}
Assert-ClientPath
foreach ($key in $files.Keys) {
    if ((Get-ClientHash "$game\$key") -ne $old[$key]) { throw "Client changed while waiting: $key" }
}
$changed = [Collections.Generic.Stack[string]]::new()
try {
    foreach ($key in $files.Keys) {
        $name = Split-Path $key -Leaf
        if ((Get-ClientHash "$dir\new-$name") -ne $files[$key]) { throw "Staged file changed: $key" }
        [IO.File]::Replace("$dir\new-$name","$game\$key","$dir\rollback-$name")
        $changed.Push($key)
        if ((Get-ClientHash "$game\$key") -ne $files[$key]) { throw "Verification failed: $key" }
    }
} catch {
    while ($changed.Count) {
        $key = $changed.Pop()
        $name = Split-Path $key -Leaf
        [IO.File]::Replace("$dir\rollback-$name","$game\$key","$dir\failed-$name")
    }
    throw
}
foreach ($key in $files.Keys) { Remove-Item -LiteralPath "$dir\rollback-$(Split-Path $key -Leaf)" }
Write-Host "Verified installed build $RunId $($run.headSha)"
