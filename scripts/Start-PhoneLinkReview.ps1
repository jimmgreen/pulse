param([switch]$Verify, [string]$LanAddress, [string]$BorrowPairingFrom, [switch]$Detach)
$ErrorActionPreference = 'Stop'

$package = (Get-Item -LiteralPath $PSScriptRoot).FullName
$bin = Join-Path $package 'bin'
$pulse = Join-Path $bin 'pulse.exe'
$helper = Join-Path $bin 'Pulse.Link.exe'
if (-not (Test-Path -LiteralPath $pulse -PathType Leaf) -or -not (Test-Path -LiteralPath $helper -PathType Leaf)) {
    throw 'The preview directory must contain both Pulse executables.'
}

if ($BorrowPairingFrom -and -not $LanAddress) {
    throw 'An existing pairing can only be used with an explicit LAN address.'
}
if ($LanAddress) {
    $ip = $null
    if (-not [Net.IPAddress]::TryParse($LanAddress,[ref]$ip) -or $ip.ToString() -ne $LanAddress -or
        $LanAddress -notmatch '^(10\.|192\.168\.|172\.(1[6-9]|2[0-9]|3[01])\.)' -or
        -not (Get-NetIPAddress -IPAddress $LanAddress -AddressFamily IPv4 -AddressState Preferred -ErrorAction SilentlyContinue)) {
        throw 'Choose a private IPv4 address assigned to this computer.'
    }
    $port = if ($BorrowPairingFrom) { 39537 } else { 39638 }
    if (-not $Verify -and
        (Get-NetTCPConnection -LocalPort $port -State Listen -ErrorAction SilentlyContinue)) {
        throw "The Phone Link test port $port is already in use."
    }
    if ($BorrowPairingFrom) {
        $state = Get-Item -LiteralPath $BorrowPairingFrom
        if (-not $state.PSIsContainer -or
            -not (Test-Path -LiteralPath (Join-Path $state.FullName 'identity.dpapi') -PathType Leaf) -or
            -not (Test-Path -LiteralPath (Join-Path $state.FullName 'trusted.json') -PathType Leaf)) {
            throw 'The existing pairing directory must contain identity.dpapi and trusted.json.'
        }
        $BorrowPairingFrom = $state.FullName
    }
}

$profile = Join-Path $package 'review-profile'
$null = [IO.Directory]::CreateDirectory($profile)
if ((Get-Item -LiteralPath $profile).Attributes -band [IO.FileAttributes]::ReparsePoint) {
    throw 'Review preferences must be in a regular directory inside the preview.'
}
$marker = Join-Path $profile '.pulse-phone-link-review'
if (-not (Test-Path -LiteralPath $marker)) {
    [IO.File]::WriteAllText($marker, 'Pulse Phone Link isolated review')
}
if (-not (Test-Path -LiteralPath $marker -PathType Leaf) -or
    ((Get-Item -LiteralPath $marker).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw 'The review profile marker is invalid.'
}

$appJson = Join-Path $profile 'app.json'
if (-not (Test-Path -LiteralPath $appJson)) {
    $preferences = @{ phone_link_enabled = $true; phone_link_at_sign_in = $false }
    [IO.File]::WriteAllText($appJson, (ConvertTo-Json $preferences), [Text.UTF8Encoding]::new($false))
} elseif (-not (Test-Path -LiteralPath $appJson -PathType Leaf) -or
    ((Get-Item -LiteralPath $appJson).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw 'The review preferences file is invalid.'
}

$files = Join-Path $profile 'sample-files'
$null = [IO.Directory]::CreateDirectory($files)
if ((Get-Item -LiteralPath $files).Attributes -band [IO.FileAttributes]::ReparsePoint) {
    throw 'The review sample directory is invalid.'
}

$env:PULSE_TEST_DATA_DIR = $profile
$env:PULSE_PHONE_LINK_TEST = '1'
Remove-Item Env:PULSE_TEST_PERSIST -ErrorAction SilentlyContinue
if ($LanAddress) {
    $env:PULSE_PHONE_LINK_LAN = $LanAddress
    $env:LANCLIP_NETWORK_DIAGNOSTICS = '1'
} else {
    Remove-Item Env:PULSE_PHONE_LINK_LAN -ErrorAction SilentlyContinue
}
$env:PULSE_PHONE_LINK_BORROW_STATE = $BorrowPairingFrom
$entry = if ($Verify) { '--check-phone-link-review' } else { $files }
$windowStyle = if ($Verify) { 'Hidden' } else { 'Normal' }
$process = Start-Process -FilePath $pulse -ArgumentList @('--test-instance', ('"{0}"' -f $entry)) `
    -WorkingDirectory $bin -WindowStyle $windowStyle -PassThru -Wait:($Verify -or -not $Detach)
if ($Detach -and -not $Verify) {
    Write-Output "Started the isolated Pulse review (PID $($process.Id))."
    exit 0
}
exit $process.ExitCode
