param(
    [string]$InputRoot = 'F:\OSGB-04\OSGB-04',
    [string]$OutputRoot = 'F:\OSGB-04out',
    [ValidateRange(1, 32)][int]$Jobs = 12
)

$ErrorActionPreference = 'Stop'
$toolRoot = Split-Path -Parent $PSScriptRoot
$release = Join-Path $toolRoot 'cmake-build-full-proxy-vs\Release'
$runner = Join-Path $release 'FullProxyRunner.exe'
$data = Join-Path $InputRoot 'Data'
if (!(Test-Path $runner) -or !(Test-Path $data)) { throw 'Runner or Data directory is missing.' }
New-Item -ItemType Directory -Force $OutputRoot, (Join-Path $OutputRoot 'Manifests') | Out-Null
$logs = Join-Path $OutputRoot 'logs\full-proxy-v40'
New-Item -ItemType Directory -Force $logs | Out-Null
$pipelineLog = Join-Path $logs 'pipeline.log'
function Log([string]$message) { "$(Get-Date -Format o) $message" | Tee-Object -FilePath $pipelineLog -Append }

$tiles = Get-ChildItem $data -Directory -Filter 'Tile_*' | Sort-Object Name
if (!$tiles) { throw 'No Tile_* directories found.' }
Log "conversion-start expected_tiles=$($tiles.Count) jobs=$Jobs runner=$runner"
$running = @()
foreach ($tile in $tiles) {
    while (($running | Where-Object { -not $_.HasExited }).Count -ge $Jobs) { Start-Sleep -Seconds 2; $running = @($running | Where-Object { -not $_.HasExited }) }
    $name = $tile.Name
    $stdout = Join-Path $logs "$name.out.log"
    $stderr = Join-Path $logs "$name.err.log"
    $manifest = Join-Path $OutputRoot "Manifests\$name.json"
    Log "queue tile=$name"
    $p = Start-Process -FilePath $runner -WorkingDirectory $release -WindowStyle Hidden -PassThru -RedirectStandardOutput $stdout -RedirectStandardError $stderr -ArgumentList @('--input',$InputRoot,'--output',$OutputRoot,'--threads','1','--tile',$name,'--manifest',$manifest)
    $running += $p
}
while (($running | Where-Object { -not $_.HasExited }).Count -gt 0) { Start-Sleep -Seconds 3; $running = @($running | Where-Object { -not $_.HasExited }) }
$completed = @(Get-ChildItem (Join-Path $OutputRoot 'Tiles') -Directory -ErrorAction SilentlyContinue | Where-Object { Test-Path (Join-Path $_.FullName 'content-report.json') }).Count
Log "conversion-finished completed_tiles=$completed expected_tiles=$($tiles.Count)"
if ($completed -gt 0) {
    $middleOut = Join-Path $logs 'lod-ladder.out.log'
    $middleErr = Join-Path $logs 'lod-ladder.err.log'
    Log "lod-ladder-start completed_tiles=$completed"
    $middle = Start-Process -FilePath $runner -WorkingDirectory $release -WindowStyle Hidden -Wait -PassThru `
        -RedirectStandardOutput $middleOut -RedirectStandardError $middleErr `
        -ArgumentList @('--input',$InputRoot,'--output',$OutputRoot,'--build-lod-ladder','--lod-levels','16,17,18,19')
    if ($middle.ExitCode -ne 0) { Log "lod-ladder-partial exit_code=$($middle.ExitCode); continuing-to-top-pyramid" }
    $topOut = Join-Path $logs 'top-model.out.log'
    $topErr = Join-Path $logs 'top-model.err.log'
    Log "model-pyramid-start completed_tiles=$completed expected_tiles=$($tiles.Count)"
    $top = Start-Process -FilePath $runner -WorkingDirectory $release -WindowStyle Hidden -Wait -PassThru `
        -RedirectStandardOutput $topOut -RedirectStandardError $topErr `
        -ArgumentList @('--input',$InputRoot,'--output',$OutputRoot,'--build-top-pyramid')
    if ($top.ExitCode -ne 0) { throw "Model pyramid failed; see $topErr" }
    Log "pipeline-complete entry=$(Join-Path $OutputRoot 'tileset.json')"
} else {
    throw 'All source tiles failed; model pyramid was not published.'
}
