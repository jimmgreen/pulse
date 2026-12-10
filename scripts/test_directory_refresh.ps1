param(
    [string]$BuildDir = 'build',
    [string]$Executable,
    [switch]$SkipBuild
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
Push-Location $root
try {
    $build = (Resolve-Path -LiteralPath $BuildDir).Path
    if (!$SkipBuild) {
        cmake --build $build --target pulse
        if ($LASTEXITCODE) { throw 'pulse build failed' }
    }

    $fixtureBuild = Join-Path $build 'refresh-current-fixture'
    cmake -S (Join-Path $root 'src/bench/native_sdk/refresh_current_fixture') -B $fixtureBuild -G Ninja -DCMAKE_BUILD_TYPE=Release
    if ($LASTEXITCODE) { throw 'fixture configure failed' }
    cmake --build $fixtureBuild
    if ($LASTEXITCODE) { throw 'fixture build failed' }

    $profile = Join-Path $build 'refresh-live-profile'
    Remove-Item $profile -Recurse -Force -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Path (Join-Path $profile 'extensions') -Force | Out-Null
    # Prepare the fixture before Pulse starts so its first tab is the test
    # folder; launching at C:\ made the initial enumeration dominate startup.
    $main = Join-Path $profile 'fixture-main'
    $other = Join-Path $profile 'fixture-other'
    New-Item -ItemType Directory -Path (Join-Path $main 'sub') -Force | Out-Null
    New-Item -ItemType Directory -Path $other -Force | Out-Null
    for ($i = 0; $i -lt 300; ++$i) {
        [IO.File]::WriteAllText((Join-Path $main ('file-{0:D3}.txt' -f $i)), 'fixture')
    }
    [IO.File]::WriteAllText((Join-Path $main '测试文件.txt'), 'fixture')
    for ($i = 0; $i -lt 50; ++$i) {
        [IO.File]::WriteAllText((Join-Path $other ('other-{0:D3}.txt' -f $i)), 'fixture')
    }

    $pkg = Join-Path $build 'refresh-fixture-package'
    Remove-Item $pkg -Recurse -Force -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Path $pkg | Out-Null
    Copy-Item (Join-Path $fixtureBuild 'pulse_refresh_fixture.dll') $pkg
    Copy-Item (Join-Path $root 'src/bench/native_sdk/refresh_current_fixture/manifest.json') $pkg
    $packed = Join-Path $pkg 'manifest.packed.json'
    python tools/extensions/pulse_ext.py --offline native-manifest (Join-Path $pkg 'manifest.json') --library (Join-Path $pkg 'pulse_refresh_fixture.dll') --output $packed
    if ($LASTEXITCODE) { throw 'native manifest failed' }
    Remove-Item (Join-Path $pkg 'manifest.json') -Force
    Move-Item $packed (Join-Path $pkg 'manifest.json')
    $archive = "$pkg.pulse-ext"
    Remove-Item $archive -Force -ErrorAction SilentlyContinue
    python tools/extensions/pulse_ext.py --offline pack (Join-Path $pkg 'manifest.json') --output $archive
    if ($LASTEXITCODE) { throw 'pack failed' }
    python tools/extensions/pulse_ext.py --offline install $archive --store (Join-Path $profile 'extensions') --accept-capabilities --allow-native
    if ($LASTEXITCODE) { throw 'install failed' }
    python tools/extensions/pulse_ext.py --offline enable test.refresh-current --store (Join-Path $profile 'extensions') --allow-native
    if ($LASTEXITCODE) { throw 'enable failed' }

    $exe = if ($Executable) { (Resolve-Path -LiteralPath $Executable).Path } else { Join-Path $build 'pulse.exe' }
    if (!(Test-Path -LiteralPath $exe)) { throw "Pulse executable not found: $exe" }

    $env:PULSE_TEST_DATA_DIR = $profile
    $env:PULSE_REFRESH_FIXTURE_LOG = Join-Path $profile 'refresh-plugin.log'
    $env:PULSE_REFRESH_FIXTURE_COMMAND = Join-Path $profile 'refresh-command.txt'
    $env:PULSE_DIRECTORY_REFRESH_LIVE_TEST = '1'
    Remove-Item $env:PULSE_REFRESH_FIXTURE_LOG -Force -ErrorAction SilentlyContinue
    $process = Start-Process -FilePath $exe -ArgumentList '--test-instance', $main -WorkingDirectory $build -PassThru -Wait
    $code = $process.ExitCode
    $report = Join-Path $profile 'refresh-live-report.txt'
    if (Test-Path -LiteralPath $report) {
        Write-Host '--- report ---'
        Get-Content -LiteralPath $report
    } else {
        Write-Host "No report was written: $report"
        if (!$code) { $code = 1 }
    }
    if (Test-Path -LiteralPath $env:PULSE_REFRESH_FIXTURE_LOG) {
        Write-Host '--- fixture log ---'
        Get-Content -LiteralPath $env:PULSE_REFRESH_FIXTURE_LOG
    }
    exit $code
} finally {
    Pop-Location
}
