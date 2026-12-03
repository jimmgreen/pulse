param(
    [Parameter(Mandatory)][string]$DeliveryRoot,
    [string]$TestExe = "$PSScriptRoot\..\build\pulse_dialog_auto_repair_test.exe"
)
$ErrorActionPreference = 'Stop'
$repo = [IO.Path]::GetFullPath("$PSScriptRoot\..")
$bench = [IO.Path]::Combine($repo, 'bench_data')
# Keep manifest descendants within MAX_PATH for the non-long-path-aware test process.
$scratch = [IO.Path]::Combine($bench, 'rb-' + [Guid]::NewGuid().ToString('N').Substring(0, 12))
$source = (Resolve-Path -LiteralPath $DeliveryRoot).Path
$digest = '1cf6021fb89bdc29c9230c4dd9ebcf1180deedab06a90bad5cbea4da433f5e83'
$tree = Join-Path $scratch 'Pulse\DialogBridge'
function TestRoot([string]$id) { Join-Path $tree ("1.0.60-delivery-" + ($id * 32)) }
$junction = TestRoot '3'
[IO.Directory]::CreateDirectory($bench) | Out-Null
New-Item -ItemType Directory -Path $scratch -ErrorAction Stop | Out-Null
Push-Location $repo
try {
    foreach ($id in '1','2','4') {
        $bridge = [IO.Directory]::CreateDirectory((Join-Path (TestRoot $id) 'DialogBridge')).FullName
        Copy-Item -LiteralPath (Join-Path $source "DialogBridge\$digest") -Destination $bridge -Recurse
    }
    # Modify independent copies only. Do not create hard links to a registered server.
    [IO.File]::WriteAllText((Join-Path (TestRoot '2') "DialogBridge\$digest\PulseDialogAuto64.dll"), 'replacement')
    [IO.File]::AppendAllText((Join-Path (TestRoot '4') "DialogBridge\$digest\manifest.json"), ' ')
    New-Item -ItemType Junction -Path $junction -Target (TestRoot '1') | Out-Null
    & $TestExe --delivery $source $scratch
    $code = $LASTEXITCODE
} finally {
    Pop-Location
    if ([IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($scratch)) -ne $bench) { throw 'Unexpected scratch location' }
    if (Test-Path -LiteralPath $junction) { [IO.Directory]::Delete($junction) }
    if (Test-Path -LiteralPath $scratch) { Remove-Item -LiteralPath $scratch -Recurse -Force }
}
exit $code
