# Runs Pulse test executables from an AddressSanitizer build and reports
# which ones exited badly or printed an ASan report.
#   scripts/run_asan_tests.ps1 -BuildDir build-asan [-Tests a,b] [-TimeoutSec 120]
# Run it from a vcvars prompt so clang_rt.asan_dynamic-x86_64.dll is on PATH,
# at normal integrity: tests with temp-folder fixtures fail at Low integrity
# (e.g. a build directory under a Low-labelled folder) with or without ASan.
# Some pulse_*_test targets are probes that need a file argument and exit 2
# without one (folder_grid_name, xls/office_native_view); leave them out.
param(
    [Parameter(Mandatory = $true)][string]$BuildDir,
    [string[]]$Tests = @(),
    [int]$TimeoutSec = 120,
    [string]$LogDir = ""
)
$ErrorActionPreference = "Stop"
$BuildDir = (Resolve-Path $BuildDir).Path
if (-not $LogDir) { $LogDir = Join-Path $BuildDir "asan-logs" }
New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
$Tests = @($Tests | ForEach-Object { $_ -split "," } | Where-Object { $_ })
if ($Tests.Count -eq 0) {
    $Tests = Get-ChildItem $BuildDir -Filter "pulse_*_test.exe" | ForEach-Object { $_.BaseName }
}
# Most tests put their fixtures under bench_data\ next to the executables and
# throw (abort, 0xC0000409) when it is missing.
New-Item -ItemType Directory -Force -Path (Join-Path $BuildDir "bench_data") | Out-Null
if (-not $env:ASAN_OPTIONS) { $env:ASAN_OPTIONS = "halt_on_error=1:print_summary=1" }
$results = @()
foreach ($name in $Tests) {
    $exe = Join-Path $BuildDir "$name.exe"
    if (-not (Test-Path $exe)) { $results += [pscustomobject]@{ Test = $name; Result = "not built"; Exit = "" }; continue }
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $exe
    $psi.WorkingDirectory = $BuildDir
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $p = [System.Diagnostics.Process]::Start($psi)
    $out = $p.StandardOutput.ReadToEndAsync()
    $err = $p.StandardError.ReadToEndAsync()
    $done = $p.WaitForExit($TimeoutSec * 1000)
    if (-not $done) { try { $p.Kill() } catch {} ; $p.WaitForExit() }
    $text = $out.Result + "`n--- stderr ---`n" + $err.Result
    Set-Content -Path (Join-Path $LogDir "$name.log") -Value $text -Encoding UTF8
    $asan = $text -match "ERROR: AddressSanitizer"
    $result = if ($asan) { "ASAN" } elseif (-not $done) { "timeout" } elseif ($p.ExitCode -ne 0) { "exit" } else { "ok" }
    $results += [pscustomobject]@{ Test = $name; Result = $result; Exit = if ($done) { $p.ExitCode } else { "" } }
    Write-Host ("{0,-8} {1}" -f $result, $name)
}
$results | Export-Csv -NoTypeInformation -Encoding UTF8 (Join-Path $LogDir "summary.csv")
$bad = @($results | Where-Object { $_.Result -eq "ASAN" })
Write-Host ("{0} run, {1} ok, {2} with ASan reports, {3} other failures, {4} not built" -f `
    $results.Count, @($results | ? Result -eq "ok").Count, $bad.Count,
    @($results | ? { $_.Result -in "exit", "timeout" }).Count, @($results | ? Result -eq "not built").Count)
if ($bad.Count -gt 0) { exit 1 }
