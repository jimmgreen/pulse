# Checks an enhancement pack's assets in -PackDir against their
# <key>-pack-assets.json (written with the catalog by pulse_pack_catalog):
# this version, exactly the pack executables, every LZMS asset with the pinned
# size and SHA-256. With -BuildDir, the executables there must be the very
# files the catalog pins - signing after the catalog was generated fails here.
# -Key content (default): content search; -Key ai: the AI pack.
param(
    [Parameter(Mandatory = $true)]
    [string]$PackDir,
    [string]$BuildDir,
    [ValidateSet('content', 'ai', 'dialog')]
    [string]$Key = 'content'
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
. "$PSScriptRoot/release_payload.ps1"
$version = (Get-Content -LiteralPath (Join-Path $repo 'version.txt') -TotalCount 1).Trim()
$label = if ($Key -eq 'dialog') { 'Dialog pack' } elseif ($Key -eq 'ai') { 'AI pack' } else { 'Content pack' }
$executables = if ($Key -eq 'dialog') { $PulseDialogPackExecutables } elseif ($Key -eq 'ai') { $PulseAiPackExecutables } else { $PulseContentPackExecutables }
$manifestPath = Join-Path $PackDir "$Key-pack-assets.json"
if (-not (Test-Path -LiteralPath $manifestPath)) { throw "Missing $label manifest: $manifestPath" }
$pack = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
if ($pack.key -ne $Key) { throw "Unexpected $label key: $($pack.key)" }
if ($pack.version -ne $version) { throw "$label is version $($pack.version), expected $version" }
if ($pack.base_url -ne "https://github.com/jimmgreen/pulse/releases/download/v$version/") {
    throw "$label points at another release: $($pack.base_url)"
}
$names = @($pack.files | ForEach-Object { $_.name } | Sort-Object)
# The dialog pack may carry its 32-bit members, but then all of them.
$x86Names = @()
if ($Key -eq 'dialog' -and @($names | Where-Object { $PulseDialogPackX86Executables -contains $_ }).Count -gt 0) {
    $x86Names = $PulseDialogPackX86Executables
}
$expected = @($executables + $x86Names | Sort-Object)
if (($names -join '|') -ne ($expected -join '|')) { throw "$label files differ: $($names -join ', ')" }
if ($Key -eq 'dialog' -and -not $x86Names) { Write-Warning "$label has no 32-bit members: 32-bit programs keep the system dialog." }

function Get-Sha256([string]$path) { (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant() }

# Where the build put a pack member: x86 members come from PULSE_DIALOG_X86_DIR,
# except the renamed explorer bridge copy under <build>/dialog-pack-x86.
function Get-PackBinary([string]$name) {
    if ($x86Names -notcontains $name) { return Join-Path $BuildDir $name }
    if ($name -eq 'pulse_explorer_bridge32.exe') { return Join-Path $BuildDir "dialog-pack-x86/$name" }
    $cache = Join-Path $BuildDir 'CMakeCache.txt'
    $line = Select-String -LiteralPath $cache -Pattern '^PULSE_DIALOG_X86_DIR:PATH=(.+)$' | Select-Object -First 1
    if (-not $line) { throw "$label has 32-bit members but $cache sets no PULSE_DIALOG_X86_DIR" }
    Join-Path $line.Matches[0].Groups[1].Value.Trim() $name
}

# IMAGE_FILE_HEADER.Machine: a 32-bit member in a 64-bit slot (or the reverse)
# would only fail later, inside some other program.
function Get-PeMachine([string]$path) {
    # .NET resolves relative paths against the process directory, not $PWD.
    $bytes = [System.IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $path).ProviderPath)
    $pe = [BitConverter]::ToInt32($bytes, 0x3C)
    if ($pe -lt 0 -or $pe + 6 -gt $bytes.Length -or [BitConverter]::ToUInt32($bytes, $pe) -ne 0x4550) { return 0 }
    [BitConverter]::ToUInt16($bytes, $pe + 4)
}

foreach ($file in $pack.files) {
    if ($file.asset -ne "$Key-$($pack.channel)-$($file.name).lzms") { throw "Unexpected asset name: $($file.asset)" }
    $asset = Join-Path $PackDir $file.asset
    if (-not (Test-Path -LiteralPath $asset)) { throw "Missing $label asset: $asset" }
    $item = Get-Item -LiteralPath $asset
    if ($item.Length -ne [int64]$file.packed_size -or (Get-Sha256 $asset) -ne $file.packed_sha256) {
        throw "$label asset does not match its catalog: $($file.asset)"
    }
    if ($BuildDir) {
        $binary = Get-PackBinary $file.name
        if (-not (Test-Path -LiteralPath $binary)) { throw "Missing $label binary: $binary" }
        if ((Get-Item -LiteralPath $binary).Length -ne [int64]$file.size -or (Get-Sha256 $binary) -ne $file.sha256) {
            throw "$($file.name) changed after its catalog was generated; rebuild the pulse target"
        }
        if ($Key -eq 'dialog') {
            $machine = Get-PeMachine $binary
            $want = if ($x86Names -contains $file.name) { 0x14c } else { 0x8664 }
            if ($machine -ne $want) { throw ("{0} is machine 0x{1:x}, expected 0x{2:x}" -f $file.name, $machine, $want) }
        }
    }
}
$bytes = ($pack.files | Measure-Object -Property packed_size -Sum).Sum
Write-Output "$label check passed: $($pack.channel) $version, $($pack.files.Count) files, $bytes download bytes."