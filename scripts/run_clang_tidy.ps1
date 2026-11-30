# Runs clang-tidy (.clang-tidy at the repo root) over the sources in a CMake
# build's compile_commands.json and counts the findings per check.
#   scripts/run_clang_tidy.ps1 -BuildDir build-rel [-Filter '\\src\\index\\'] [-Jobs 8]
# Configure the build with -DCMAKE_EXPORT_COMPILE_COMMANDS=ON and run from a
# vcvars prompt (Visual Studio's clang-tidy, Windows SDK headers).
param(
    [Parameter(Mandatory = $true)][string]$BuildDir,
    [string]$Filter = '[\\/]src[\\/]',
    [string]$Exclude = '[\\/](bench|third_party)[\\/]',
    [int]$Jobs = [Math]::Max(2, [Environment]::ProcessorCount / 2),
    [int]$FileTimeoutSec = 1800,
    [string]$LogDir = "",
    [string]$ClangTidy = ""
)
$ErrorActionPreference = "Stop"
$BuildDir = (Resolve-Path $BuildDir).Path
if (-not $LogDir) { $LogDir = Join-Path $BuildDir "clang-tidy-logs" }
New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
if (-not $ClangTidy) {
    $ClangTidy = (Get-Command clang-tidy -ErrorAction SilentlyContinue).Source
    if (-not $ClangTidy -and $env:VCINSTALLDIR) { $ClangTidy = Join-Path $env:VCINSTALLDIR "Tools\Llvm\x64\bin\clang-tidy.exe" }
}
if (-not (Test-Path $ClangTidy)) { throw "clang-tidy not found; run from a vcvars prompt or pass -ClangTidy" }
$db = Get-Content (Join-Path $BuildDir "compile_commands.json") -Raw | ConvertFrom-Json
$files = @($db | ForEach-Object { $_.file } | Where-Object { $_ -match $Filter -and $_ -notmatch $Exclude } | Sort-Object -Unique)
Write-Host "$($files.Count) files, $Jobs at a time"
$queue = [System.Collections.Generic.Queue[string]]::new([string[]]$files)
$running = @()
$i = 0
while ($queue.Count -gt 0 -or $running.Count -gt 0) {
    while ($running.Count -lt $Jobs -and $queue.Count -gt 0) {
        $file = $queue.Dequeue(); $i++
        $log = Join-Path $LogDir (($file -replace '^.*[\\/]src[\\/]', '') -replace '[\\/:]', '_') 
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $ClangTidy
        $psi.Arguments = "-p `"$BuildDir`" --quiet `"$file`""
        $psi.UseShellExecute = $false
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $p = [System.Diagnostics.Process]::Start($psi)
        $running += [pscustomobject]@{ P = $p; Log = "$log.txt"; File = $file; Started = (Get-Date); Out = $p.StandardOutput.ReadToEndAsync(); Err = $p.StandardError.ReadToEndAsync() }
    }
    Start-Sleep -Milliseconds 200
    $still = @()
    foreach ($r in $running) {
        if ($r.P.HasExited) { Set-Content -Path $r.Log -Value ($r.Out.Result + $r.Err.Result) -Encoding UTF8 }
        elseif (((Get-Date) - $r.Started).TotalSeconds -gt $FileTimeoutSec) {
            # The static analyzer can run for hours on a few huge files.
            try { $r.P.Kill() } catch {}
            Set-Content -Path $r.Log -Value "TIMEOUT after $FileTimeoutSec s: $($r.File)" -Encoding UTF8
            Write-Host "timeout: $($r.File)"
        }
        else { $still += $r }
    }
    $running = $still
}
# Count findings per check, keeping one line per (file, line, check).
$seen = @{}
$byCheck = @{}
foreach ($log in Get-ChildItem $LogDir -Filter *.txt) {
    foreach ($line in Get-Content $log.FullName) {
        if ($line -match '^(.*?):(\d+):\d+: (warning|error): (.*) \[([\w\.\-,]+)\]$') {
            $path = [System.IO.Path]::GetFullPath($Matches[1]).ToLowerInvariant()
            $key = "$path|$($Matches[2])|$($Matches[5])"
            if ($seen.ContainsKey($key)) { continue }
            $seen[$key] = $line
            $byCheck[$Matches[5]] = 1 + [int]$byCheck[$Matches[5]]
        }
    }
}
$seen.Values | Sort-Object | Set-Content (Join-Path $LogDir "findings.txt") -Encoding UTF8
$byCheck.GetEnumerator() | Sort-Object Value -Descending | ForEach-Object { "{0,6}  {1}" -f $_.Value, $_.Key } |
    Tee-Object -FilePath (Join-Path $LogDir "summary.txt")
Write-Host "$($seen.Count) findings in $($files.Count) files"
