param(
    [string]$Output = 'bench_data/content_match_kernel',
    [switch]$NoTiming,
    [switch]$Guarded
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
Push-Location $root
try {
    if ($Guarded) { $Output += '_v2' }
    $dir = [IO.Path]::GetFullPath((Join-Path $root $Output))
    New-Item -ItemType Directory -Force $dir | Out-Null
    $rs = Join-Path $PSScriptRoot 'kernel.rs'
    $lib = Join-Path $dir 'pulse_match_rust.lib'
    $test = Join-Path $dir 'kernel_test.exe'
    $probe = Join-Path $dir 'probe.exe'
    rustc -vV | Tee-Object (Join-Path $dir 'rust-version.txt')
    if ($LASTEXITCODE) { throw 'rustc version failed' }
    rustc --edition 2021 --crate-type staticlib -C opt-level=3 -C panic=abort $rs -o $lib
    if ($LASTEXITCODE) { throw 'staticlib compile failed' }
    rustc --edition 2021 --test -O $rs -o $test
    if ($LASTEXITCODE) { throw 'Rust test compile failed' }
    & $test | Tee-Object (Join-Path $dir 'rust-test.txt')
    if ($LASTEXITCODE) { throw 'Rust test failed' }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
    $vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (!$vs) { throw 'MSVC not found' }
    $vcvars = Join-Path $vs 'VC/Auxiliary/Build/vcvars64.bat'
    $source = Join-Path $PSScriptRoot 'kernel_probe.cpp'
    $command = 'call "{0}" >nul && cl /nologo /EHsc /W4 /permissive- /utf-8 /O2 /DNDEBUG /std:c++20 "{1}" /Fo"{2}\probe.obj" /Fe"{3}" "{4}"' -f $vcvars,$source,$dir,$probe,$lib
    if ($Guarded) { $command = $command.Replace(' /DNDEBUG ', ' /DNDEBUG /DPROBE_V2 ') }
    & cmd /d /c $command | Tee-Object (Join-Path $dir 'probe-build.txt')
    if ($LASTEXITCODE) { throw 'probe compile failed' }
    & $probe --check | Tee-Object (Join-Path $dir 'correctness.txt')
    if ($LASTEXITCODE) { throw 'same-input differential failed' }
    if (!$NoTiming) {
        & $probe --bench > (Join-Path $dir 'timings.txt')
        if ($LASTEXITCODE) { throw 'benchmark checksum mismatch' }
        Select-String -LiteralPath (Join-Path $dir 'timings.txt') -Pattern '^MEDIAN'
    }
} finally { Pop-Location }
